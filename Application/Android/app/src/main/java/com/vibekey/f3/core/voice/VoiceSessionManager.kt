package com.vibekey.f3.core.voice

import android.Manifest
import android.content.ComponentName
import android.content.Context
import android.content.Intent
import android.content.pm.PackageManager
import android.media.AudioFormat
import android.media.AudioRecord
import android.media.MediaRecorder
import android.os.Build
import android.os.Bundle
import android.os.Handler
import android.os.Looper
import android.speech.RecognitionListener
import android.speech.RecognitionService
import android.speech.RecognizerIntent
import android.speech.SpeechRecognizer
import android.util.Log
import androidx.core.content.ContextCompat
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import org.vosk.Model
import org.vosk.Recognizer
import org.vosk.android.SpeechService
import org.vosk.android.StorageService
import java.io.ByteArrayOutputStream
import java.io.IOException

sealed interface VoiceUiState {
    data object Idle : VoiceUiState
    data class Listening(val partial: String = "") : VoiceUiState
    data class Processing(val partial: String = "") : VoiceUiState
    data class Result(val text: String) : VoiceUiState
    data class Error(val message: String) : VoiceUiState
}

/**
 * Owns the speech recognizer session. Only the final text and transient partial text live in
 * memory; raw audio is never written to disk or logs.
 *
 * Engines, in priority order:
 *  1. Doubao streaming cloud ASR (Volcengine 豆包流式语音识别模型2.0 over WebSocket) when the
 *     user configured an API Key / AppID + Access Token in the app. Audio is recorded with
 *     [AudioRecord] and streamed in 200 ms frames while the user speaks, so partial text appears
 *     live. If it fails (no network, auth/resource error, server error), the same recorded PCM
 *     is fed to the offline Vosk recognizer so the user does not have to speak again.
 *  2. System [SpeechRecognizer]. Some China-market ROMs leave
 *     [android.provider.Settings.Secure.VOICE_RECOGNITION_SERVICE] pointing at a missing OEM
 *     component, so the default recognizer is unavailable or cannot reach its server. We first
 *     use the default when available, then try explicitly discovered [RecognitionService]
 *     components (Android 12+).
 *  3. Bundled offline Vosk engine (Chinese small model in assets/model-cn). Used directly when no
 *     cloud credentials / usable system recognizer exist, or as automatic failover when the
 *     system recognizer fails before speech starts (bind failure, missing service, network
 *     unavailable).
 */
class VoiceSessionManager(private val context: Context) {
    private val appContext = context.applicationContext
    private val mainHandler = Handler(Looper.getMainLooper())
    private val _state = MutableStateFlow<VoiceUiState>(VoiceUiState.Idle)
    val state: StateFlow<VoiceUiState> = _state.asStateFlow()

    private val _lastResult = MutableStateFlow("")
    val lastResult: StateFlow<String> = _lastResult.asStateFlow()

    /** Last Doubao failure reason shown in the UI (e.g. missing resource grant); null after a success. */
    private val _cloudError = MutableStateFlow<String?>(null)
    val cloudError: StateFlow<String?> = _cloudError.asStateFlow()

    private var recognizer: SpeechRecognizer? = null
    private var generation: Int = 0
    private var attemptId: Int = 0
    private var candidates: List<ComponentName?> = emptyList()
    private var candidateIndex: Int = 0
    private var attemptAlive: Boolean = false
    private var lastAttemptError: String = ""
    private var timeoutRunnable: Runnable? = null
    private var readyTimeoutRunnable: Runnable? = null

    // Offline Vosk engine state
    private var offlineModel: Model? = null
    private var offlineRecognizer: Recognizer? = null
    private var offlineService: SpeechService? = null
    private var offlinePreparing: Boolean = false
    private var pendingOfflineGen: Int? = null
    private var offlineCommitted: StringBuilder = StringBuilder()

    // Doubao cloud ASR state (used first when credentials are configured)
    private var cloudSession: CloudSession? = null
    private var pendingPcmGen: Int = -1
    private var pendingPcmBytes: ByteArray? = null

    private class CloudSession(val gen: Int, val creds: DoubaoCredentials) {
        @Volatile var recording: Boolean = true
        @Volatile var stopRequested: Boolean = false
        @Volatile var streamError: String? = null
        var record: AudioRecord? = null
        var stream: DoubaoStreamClient? = null
        val pcm = ByteArrayOutputStream()
    }

    fun startListening() = onMain { startOnMain() }

    fun stopListening() = onMain { stopOnMain() }

    fun toggle() = onMain {
        when (_state.value) {
            is VoiceUiState.Listening -> stopOnMain()
            else -> startOnMain()
        }
    }

    fun cancel() = onMain {
        generation++
        pendingOfflineGen = null
        destroyRecognizer()
        _state.value = VoiceUiState.Idle
    }

    fun clear() = onMain {
        generation++
        pendingOfflineGen = null
        destroyRecognizer()
        _lastResult.value = ""
        _state.value = VoiceUiState.Idle
    }

    fun clearCloudError() {
        _cloudError.value = null
    }

    private fun stopOnMain() {
        val s = _state.value
        if (s !is VoiceUiState.Listening) return
        val cloud = cloudSession
        if (cloud != null) {
            cloud.stopRequested = true
            cloud.recording = false
            _state.value = VoiceUiState.Processing(s.partial)
            scheduleTimeout(cloud.gen, CLOUD_TIMEOUT_MS)
            return
        }
        if (offlinePreparing && offlineService == null && recognizer == null) {
            // Stop pressed while the model is still being unpacked/loaded.
            generation++
            pendingOfflineGen = null
            pendingPcmGen = -1
            pendingPcmBytes = null
            _state.value = VoiceUiState.Idle
            return
        }
        val svc = offlineService
        if (svc != null) {
            _state.value = VoiceUiState.Processing(s.partial)
            scheduleTimeout(generation, 6000L)
            try {
                svc.stop()
            } catch (t: Throwable) {
                finishError(generation, "结束识别失败：${t.message ?: "未知错误"}")
            }
            return
        }
        val r = recognizer ?: run {
            finishError(generation, "识别服务未就绪")
            return
        }
        _state.value = VoiceUiState.Processing(s.partial)
        scheduleTimeout(generation, 6000L)
        try {
            r.stopListening()
        } catch (t: Throwable) {
            finishError(generation, "结束识别失败：${t.message ?: "未知错误"}")
        }
    }

    private fun startOnMain() {
        generation++
        val gen = generation
        destroyRecognizer()
        val creds = VoiceSettings.load(appContext)
        if (creds.valid) {
            Log.i(TAG, "cloud: using Doubao ASR (${creds.modeLabel})")
            startCloud(gen, creds)
            return
        }
        candidates = resolveCandidates()
        candidateIndex = 0
        lastAttemptError = ""
        _state.value = VoiceUiState.Listening("")
        if (candidates.isNotEmpty()) {
            startAttempt(gen)
        } else {
            Log.i(TAG, "no system recognizer; using offline engine")
            startOffline(gen)
        }
    }

    // ---------------- Doubao cloud engine ----------------

    private fun hasRecordPermission(): Boolean =
        ContextCompat.checkSelfPermission(appContext, Manifest.permission.RECORD_AUDIO) ==
            PackageManager.PERMISSION_GRANTED

    private fun startCloud(gen: Int, creds: DoubaoCredentials) {
        if (gen != generation) return
        if (!hasRecordPermission()) {
            finishError(gen, "缺少麦克风权限")
            return
        }
        cleanupCloud()
        _state.value = VoiceUiState.Listening("")
        val session = CloudSession(gen, creds)
        cloudSession = session
        val stream = DoubaoStreamClient(
            creds,
            object : DoubaoStreamClient.Listener {
                override fun onReady() {
                    Log.i(TAG, "cloud stream: ready")
                }

                override fun onText(text: String, isFinal: Boolean) {
                    mainHandler.post { onCloudText(session, text, isFinal) }
                }

                override fun onError(message: String) {
                    mainHandler.post { onCloudStreamError(session, message) }
                }
            },
        )
        session.stream = stream
        try {
            stream.connect()
        } catch (t: Throwable) {
            Log.e(TAG, "cloud stream: connect failed", t)
            cloudSession = null
            fallbackToOfflineOrFail(gen, "无法连接豆包语音服务")
            return
        }
        val t = Thread({ captureCloudAudio(session) }, "vk-cloud-capture")
        try {
            t.start()
        } catch (t: Throwable) {
            Log.e(TAG, "cloud: capture thread start failed", t)
            cleanupCloud()
            fallbackToOfflineOrFail(gen, "无法启动录音")
        }
    }

    private fun captureCloudAudio(session: CloudSession) {
        val record = openAudioRecord()
        if (record == null) {
            mainHandler.post {
                if (session.gen == generation && cloudSession === session) {
                    cloudCaptureFailed(session, "无法启动麦克风")
                }
            }
            return
        }
        session.record = record
        try {
            record.startRecording()
            if (record.recordingState != AudioRecord.RECORDSTATE_RECORDING) {
                throw IllegalStateException("麦克风未进入录音状态")
            }
        } catch (t: Throwable) {
            Log.w(TAG, "cloud: startRecording failed", t)
            try {
                record.release()
            } catch (_: Throwable) {
            }
            session.record = null
            mainHandler.post {
                if (session.gen == generation && cloudSession === session) {
                    cloudCaptureFailed(session, "无法启动麦克风")
                }
            }
            return
        }
        val buffer = ByteArray(4096)
        try {
            while (session.recording && session.gen == generation) {
                val n = record.read(buffer, 0, buffer.size)
                if (n > 0) {
                    synchronized(session.pcm) { session.pcm.write(buffer, 0, n) }
                    if (session.streamError == null) {
                        try {
                            session.stream?.feed(buffer, 0, n)
                        } catch (t: Throwable) {
                            Log.w(TAG, "cloud stream: feed failed", t)
                        }
                    }
                } else if (n < 0) {
                    break
                }
            }
        } catch (t: Throwable) {
            Log.w(TAG, "cloud: capture loop error", t)
        }
        try {
            record.stop()
        } catch (_: Throwable) {
        }
        try {
            record.release()
        } catch (_: Throwable) {
        }
        session.record = null
        val stoppedByUser = session.stopRequested
        mainHandler.post {
            if (session.gen != generation || cloudSession !== session) return@post
            if (stoppedByUser) {
                finishCloudCapture(session)
            } else {
                cloudCaptureFailed(session, "录音中断")
            }
        }
    }

    private fun openAudioRecord(): AudioRecord? {
        val minBuf = try {
            AudioRecord.getMinBufferSize(
                CLOUD_SAMPLE_RATE,
                AudioFormat.CHANNEL_IN_MONO,
                AudioFormat.ENCODING_PCM_16BIT,
            )
        } catch (_: Throwable) {
            -1
        }
        val bufSize = maxOf(minBuf.coerceAtLeast(0) * 2, CLOUD_SAMPLE_RATE) // at least ~0.5s of 16-bit mono
        val sources = intArrayOf(MediaRecorder.AudioSource.VOICE_RECOGNITION, MediaRecorder.AudioSource.MIC)
        for (source in sources) {
            val rec = try {
                AudioRecord(
                    source,
                    CLOUD_SAMPLE_RATE,
                    AudioFormat.CHANNEL_IN_MONO,
                    AudioFormat.ENCODING_PCM_16BIT,
                    bufSize,
                )
            } catch (_: Throwable) {
                null
            } ?: continue
            if (rec.state == AudioRecord.STATE_INITIALIZED) return rec
            try {
                rec.release()
            } catch (_: Throwable) {
            }
        }
        return null
    }

    private fun cloudCaptureFailed(session: CloudSession, reason: String) {
        if (session.gen != generation || cloudSession !== session) return
        Log.w(TAG, "cloud: $reason; falling back to offline engine")
        cleanupCloud()
        fallbackToOfflineOrFail(session.gen, reason)
    }

    private fun finishCloudCapture(session: CloudSession) {
        val gen = session.gen
        if (gen != generation || cloudSession !== session) return
        val pcm = synchronized(session.pcm) { session.pcm.toByteArray() }
        if (pcm.size < MIN_CLOUD_PCM_BYTES) {
            cleanupCloud()
            finishError(gen, "说话时间太短，请重试")
            return
        }
        val err = session.streamError
        if (err != null) {
            Log.w(TAG, "cloud stream: failed ($err); falling back to offline with same audio")
            cleanupCloud()
            fallbackCloudToOfflinePcm(gen, pcm, err)
            return
        }
        val stream = session.stream
        if (stream == null) {
            cleanupCloud()
            fallbackCloudToOfflinePcm(gen, pcm, "云端识别不可用")
            return
        }
        Log.i(TAG, "cloud stream: captured ${pcm.size} bytes, sending final frame")
        try {
            stream.finish()
        } catch (t: Throwable) {
            Log.w(TAG, "cloud stream: finish failed", t)
            cleanupCloud()
            fallbackCloudToOfflinePcm(gen, pcm, "发送结束包失败")
        }
    }

    private fun onCloudText(session: CloudSession, text: String, isFinal: Boolean) {
        val gen = session.gen
        if (gen != generation || cloudSession !== session) return
        if (isFinal) {
            val finalText = text.trim()
            Log.i(TAG, "cloud stream: final textLength=${finalText.length}")
            cleanupCloud()
            if (finalText.isEmpty()) {
                finishError(gen, "未识别到内容")
            } else {
                _cloudError.value = null
                finishResult(gen, OfflineTranscript.clean(finalText))
            }
            return
        }
        if (text.isNotEmpty()) {
            when (val s = _state.value) {
                is VoiceUiState.Listening -> _state.value = s.copy(partial = text)
                is VoiceUiState.Processing -> _state.value = s.copy(partial = text)
                else -> Unit
            }
        }
    }

    private fun onCloudStreamError(session: CloudSession, message: String) {
        val gen = session.gen
        if (gen != generation || cloudSession !== session) return
        Log.w(TAG, "cloud stream: error ($message)")
        session.streamError = message
        _cloudError.value = message
        if (session.stopRequested) {
            // Capture already ended (or is ending): the final packet could not be delivered,
            // fall back to offline recognition on the same recorded audio.
            val pcm = synchronized(session.pcm) { session.pcm.toByteArray() }
            cleanupCloud()
            if (pcm.size < MIN_CLOUD_PCM_BYTES) {
                finishError(gen, "说话时间太短，请重试")
            } else {
                fallbackCloudToOfflinePcm(gen, pcm, message)
            }
        }
        // While still recording: keep capturing locally; finishCloudCapture() will fall back.
    }

    private fun cleanupCloud() {
        val s = cloudSession ?: return
        cloudSession = null
        s.recording = false
        s.stopRequested = true
        try {
            s.stream?.cancel()
        } catch (_: Throwable) {
        }
        val rec = s.record
        if (rec != null) {
            try {
                rec.stop()
            } catch (_: Throwable) {
            }
        }
    }

    private fun fallbackCloudToOfflinePcm(gen: Int, pcm: ByteArray, reason: String) {
        if (gen != generation) return
        pendingPcmGen = gen
        pendingPcmBytes = pcm
        _state.value = VoiceUiState.Processing("$reason\n已回退本地离线识别，请稍候…")
        scheduleTimeout(gen, OFFLINE_PCM_TIMEOUT_MS)
        val model = offlineModel
        if (model != null) {
            pendingPcmGen = -1
            pendingPcmBytes = null
            startVoskPcm(gen, model, pcm)
            return
        }
        if (!offlinePreparing) {
            Log.i(TAG, "offline: unpacking model for cloud fallback")
            loadOfflineModel()
        }
    }

    private fun startVoskPcm(gen: Int, model: Model, pcm: ByteArray) {
        if (gen != generation) return
        val worker = Thread({
            var rec: Recognizer? = null
            try {
                rec = Recognizer(model, CLOUD_SAMPLE_RATE.toFloat())
                val chunk = 4096
                val buf = ByteArray(chunk)
                var offset = 0
                while (offset < pcm.size && gen == generation) {
                    val n = minOf(chunk, pcm.size - offset)
                    System.arraycopy(pcm, offset, buf, 0, n)
                    rec.acceptWaveForm(buf, n)
                    offset += n
                }
                val text = OfflineTranscript.clean(OfflineTranscript.extract(rec.finalResult, "text"))
                mainHandler.post {
                    if (gen != generation) return@post
                    finishResult(gen, text)
                }
            } catch (t: Throwable) {
                Log.e(TAG, "offline pcm: recognize failed", t)
                mainHandler.post {
                    if (gen == generation) finishError(gen, "离线识别失败：${t.message ?: "未知错误"}")
                }
            } finally {
                try {
                    rec?.close()
                } catch (_: Throwable) {
                }
            }
        }, "vk-offline-pcm")
        try {
            worker.start()
        } catch (t: Throwable) {
            finishError(gen, "离线识别启动失败：${t.message ?: "未知错误"}")
        }
    }

    // ---------------- System recognizer ----------------

    private fun resolveCandidates(): List<ComponentName?> {
        val out = ArrayList<ComponentName?>()
        val systemAvailable = try {
            SpeechRecognizer.isRecognitionAvailable(appContext)
        } catch (_: Throwable) {
            false
        }
        if (systemAvailable) out.add(null)
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
            val services = try {
                appContext.packageManager.queryIntentServices(
                    Intent(RecognitionService.SERVICE_INTERFACE),
                    PackageManager.MATCH_DEFAULT_ONLY,
                )
            } catch (t: Throwable) {
                Log.w(TAG, "query RecognitionService failed", t)
                emptyList()
            }
            for (ri in services) {
                val si = ri.serviceInfo ?: continue
                if (!si.enabled) continue
                val cn = ComponentName(si.packageName, si.name)
                if (out.none { it == cn }) out.add(cn)
            }
        }
        Log.i(
            TAG,
            "recognizer candidates: default=$systemAvailable, explicit=" +
                out.filterNotNull().joinToString { it.flattenToShortString() },
        )
        return out
    }

    private fun startAttempt(gen: Int) {
        if (gen != generation) return
        destroyRecognizer()
        if (candidateIndex >= candidates.size) {
            fallbackToOfflineOrFail(gen, lastAttemptError)
            return
        }
        val component = candidates[candidateIndex]
        val attempt = ++attemptId
        attemptAlive = false
        val r = try {
            val created = if (component == null) {
                SpeechRecognizer.createSpeechRecognizer(appContext)
            } else {
                check(Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
                    "显式绑定语音识别服务需要 Android 12 及以上"
                }
                SpeechRecognizer.createSpeechRecognizer(appContext, component)
            }
            created.setRecognitionListener(SessionListener(gen, attempt))
            recognizer = created
            created
        } catch (t: Throwable) {
            Log.w(TAG, "create recognizer failed for $component", t)
            lastAttemptError = "无法创建语音识别：${t.message ?: "未知错误"}"
            return nextCandidateOrFallback(gen)
        }
        val intent = Intent(RecognizerIntent.ACTION_RECOGNIZE_SPEECH).apply {
            putExtra(RecognizerIntent.EXTRA_LANGUAGE_MODEL, RecognizerIntent.LANGUAGE_MODEL_FREE_FORM)
            putExtra(RecognizerIntent.EXTRA_LANGUAGE, "zh-CN")
            putExtra(RecognizerIntent.EXTRA_LANGUAGE_PREFERENCE, "zh-CN")
            putExtra(RecognizerIntent.EXTRA_PARTIAL_RESULTS, true)
            putExtra(RecognizerIntent.EXTRA_MAX_RESULTS, 1)
            putExtra(RecognizerIntent.EXTRA_CALLING_PACKAGE, appContext.packageName)
        }
        Log.i(TAG, "startListening attempt=$attempt component=${component?.flattenToShortString() ?: "system-default"}")
        try {
            r.startListening(intent)
        } catch (t: Throwable) {
            Log.w(TAG, "startListening threw for $component", t)
            lastAttemptError = if (t is SecurityException) "缺少麦克风权限" else "启动语音识别失败：${t.message ?: "未知错误"}"
            return nextCandidateOrFallback(gen)
        }
        scheduleReadyTimeout(gen, attempt)
    }

    private fun nextCandidateOrFallback(gen: Int) {
        if (gen != generation) return
        candidateIndex++
        if (candidateIndex < candidates.size) {
            startAttempt(gen)
        } else {
            fallbackToOfflineOrFail(gen, lastAttemptError)
        }
    }

    private fun fallbackToOfflineOrFail(gen: Int, message: String) {
        if (gen != generation) return
        if (message.contains("麦克风权限")) {
            finishError(gen, message)
            return
        }
        Log.i(TAG, "system recognizer failed before speech ($message); trying offline engine")
        _state.value = VoiceUiState.Listening("")
        startOffline(gen)
    }

    private fun scheduleReadyTimeout(gen: Int, attempt: Int) {
        readyTimeoutRunnable?.let { mainHandler.removeCallbacks(it) }
        val runnable = Runnable {
            if (gen == generation && attempt == attemptId && !attemptAlive) {
                Log.w(TAG, "recognizer did not become ready: ${candidates.getOrNull(candidateIndex)}")
                lastAttemptError = "语音识别服务无响应"
                nextCandidateOrFallback(gen)
            }
        }
        readyTimeoutRunnable = runnable
        mainHandler.postDelayed(runnable, READY_TIMEOUT_MS)
    }

    // ---------------- Offline Vosk engine ----------------

    private fun startOffline(gen: Int) {
        if (gen != generation) return
        if (!hasRecordPermission()) {
            finishError(gen, "缺少麦克风权限")
            return
        }
        val loaded = offlineModel
        if (loaded != null) {
            startVoskSession(gen, loaded)
            return
        }
        if (offlinePreparing) {
            pendingOfflineGen = gen
            return
        }
        pendingOfflineGen = gen
        _state.value = VoiceUiState.Listening("正在准备离线语音模型…")
        Log.i(TAG, "offline: unpacking model from assets/$OFFLINE_ASSET_DIR")
        loadOfflineModel()
    }

    private fun loadOfflineModel() {
        if (offlinePreparing) return
        offlinePreparing = true
        StorageService.unpack(
            appContext,
            OFFLINE_ASSET_DIR,
            OFFLINE_TARGET_DIR,
            StorageService.Callback<Model> { model ->
                offlinePreparing = false
                offlineModel = model
                val pcmGen = pendingPcmGen
                val pcm = pendingPcmBytes
                pendingPcmGen = -1
                pendingPcmBytes = null
                if (pcm != null && pcmGen == generation) {
                    Log.i(TAG, "offline: model ready for cloud fallback pcm (${pcm.size} bytes)")
                    startVoskPcm(pcmGen, model, pcm)
                    return@Callback
                }
                val pending = pendingOfflineGen
                pendingOfflineGen = null
                Log.i(TAG, "offline: model ready (pendingGen=$pending currentGen=$generation)")
                if (pending != null && pending == generation) {
                    _state.value = VoiceUiState.Listening("")
                    startVoskSession(pending, model)
                }
            },
            StorageService.Callback<IOException> { e ->
                offlinePreparing = false
                Log.e(TAG, "offline: model unpack failed", e)
                val pcmGen = pendingPcmGen
                pendingPcmGen = -1
                pendingPcmBytes = null
                val pending = pendingOfflineGen
                pendingOfflineGen = null
                if (pcmGen == generation) {
                    finishError(pcmGen, "云端识别失败，离线模型也不可用：${e.message ?: "未知错误"}")
                } else if (pending != null && pending == generation) {
                    finishError(pending, "离线语音模型准备失败：${e.message ?: "未知错误"}")
                }
            },
        )
    }

    private fun startVoskSession(gen: Int, model: Model) {
        if (gen != generation) return
        cleanupOffline()
        offlineCommitted = StringBuilder()
        val rec = try {
            Recognizer(model, SAMPLE_RATE)
        } catch (t: Throwable) {
            Log.e(TAG, "offline: Recognizer create failed", t)
            finishError(gen, "离线识别初始化失败：${t.message ?: "未知错误"}")
            return
        }
        val svc = try {
            SpeechService(rec, SAMPLE_RATE)
        } catch (t: Throwable) {
            Log.e(TAG, "offline: AudioRecord/SpeechService create failed", t)
            try {
                rec.close()
            } catch (_: Throwable) {
            }
            finishError(gen, "无法启动麦克风：${t.message ?: "未知错误"}")
            return
        }
        offlineRecognizer = rec
        offlineService = svc
        Log.i(TAG, "offline: startListening")
        val ok = try {
            svc.startListening(OfflineListener(gen))
        } catch (t: Throwable) {
            Log.e(TAG, "offline: startListening threw", t)
            finishError(gen, "离线识别启动失败：${t.message ?: "未知错误"}")
            return
        }
        if (!ok) {
            finishError(gen, "离线识别启动失败")
        }
    }

    private fun cleanupOffline() {
        val svc = offlineService
        offlineService = null
        if (svc != null) {
            try {
                svc.cancel()
            } catch (_: Throwable) {
            }
            try {
                svc.shutdown()
            } catch (_: Throwable) {
            }
        }
        val rec = offlineRecognizer
        offlineRecognizer = null
        if (rec != null) {
            try {
                rec.close()
            } catch (_: Throwable) {
            }
        }
    }

    private fun applyOfflinePartial(currentPartial: String) {
        val text = offlineCommitted.toString() + currentPartial
        when (val s = _state.value) {
            is VoiceUiState.Listening -> _state.value = s.copy(partial = text)
            is VoiceUiState.Processing -> _state.value = s.copy(partial = text)
            else -> Unit
        }
    }

    private inner class OfflineListener(private val gen: Int) : org.vosk.android.RecognitionListener {
        private fun current(): Boolean = gen == generation

        override fun onPartialResult(hypothesis: String?) {
            if (!current()) return
            val partial = OfflineTranscript.clean(OfflineTranscript.extract(hypothesis.orEmpty(), "partial"))
            applyOfflinePartial(partial)
        }

        override fun onResult(hypothesis: String?) {
            if (!current()) return
            val text = OfflineTranscript.clean(OfflineTranscript.extract(hypothesis.orEmpty(), "text"))
            if (text.isNotEmpty()) {
                offlineCommitted.append(text)
                applyOfflinePartial("")
            }
        }

        override fun onFinalResult(hypothesis: String?) {
            if (!current()) return
            val tail = OfflineTranscript.clean(OfflineTranscript.extract(hypothesis.orEmpty(), "text"))
            Log.i(TAG, "offline: final committed=${offlineCommitted.length} tail=${tail.length}")
            finishResult(gen, offlineCommitted.toString() + tail)
        }

        override fun onError(e: Exception?) {
            if (!current()) return
            Log.e(TAG, "offline: recognizer error", e)
            finishError(gen, "离线识别出错：${e?.message ?: "未知错误"}")
        }

        override fun onTimeout() {
            if (!current()) return
            finishError(gen, "未检测到语音")
        }
    }

    // ---------------- Shared session helpers ----------------

    private fun finishError(gen: Int, message: String) {
        if (gen != generation) return
        generation++
        pendingOfflineGen = null
        destroyRecognizer()
        _state.value = VoiceUiState.Error(message)
    }

    private fun finishResult(gen: Int, text: String) {
        if (gen != generation) return
        generation++
        pendingOfflineGen = null
        destroyRecognizer()
        val cleaned = text.trim()
        if (cleaned.isEmpty()) {
            _state.value = VoiceUiState.Error("未识别到内容")
            return
        }
        _lastResult.value = cleaned
        _state.value = VoiceUiState.Result(cleaned)
    }

    /** Debug-only hook (DebugReceiver): deliver a final result without microphone input. */
    internal fun debugDeliverResult(text: String) {
        val cleaned = text.trim()
        if (cleaned.isEmpty()) return
        generation++
        pendingOfflineGen = null
        destroyRecognizer()
        _lastResult.value = cleaned
        _state.value = VoiceUiState.Result(cleaned)
    }

    private fun scheduleTimeout(gen: Int, delayMs: Long) {
        timeoutRunnable?.let { mainHandler.removeCallbacks(it) }
        val r = Runnable {
            if (gen == generation && _state.value is VoiceUiState.Processing) {
                finishError(gen, "识别超时，请重试")
            }
        }
        timeoutRunnable = r
        mainHandler.postDelayed(r, delayMs)
    }

    private fun destroyRecognizer() {
        attemptId++
        timeoutRunnable?.let {
            mainHandler.removeCallbacks(it)
            timeoutRunnable = null
        }
        readyTimeoutRunnable?.let {
            mainHandler.removeCallbacks(it)
            readyTimeoutRunnable = null
        }
        val r = recognizer
        recognizer = null
        if (r != null) {
            try {
                r.cancel()
            } catch (_: Throwable) {
            }
            try {
                r.destroy()
            } catch (_: Throwable) {
            }
        }
        cleanupCloud()
        pendingPcmGen = -1
        pendingPcmBytes = null
        cleanupOffline()
    }

    private fun onMain(block: () -> Unit) {
        if (Looper.myLooper() == Looper.getMainLooper()) block() else mainHandler.post(block)
    }

    private fun errorText(code: Int): String = when (code) {
        SpeechRecognizer.ERROR_AUDIO -> "录音出错"
        SpeechRecognizer.ERROR_CLIENT -> "识别客户端错误，请重试"
        SpeechRecognizer.ERROR_INSUFFICIENT_PERMISSIONS -> "缺少麦克风权限"
        SpeechRecognizer.ERROR_NETWORK,
        SpeechRecognizer.ERROR_NETWORK_TIMEOUT -> "网络异常，无法完成识别"
        SpeechRecognizer.ERROR_NO_MATCH -> "没有识别到内容"
        SpeechRecognizer.ERROR_RECOGNIZER_BUSY -> "系统识别服务忙，请稍后再试"
        SpeechRecognizer.ERROR_SERVER -> "识别服务暂时不可用"
        SpeechRecognizer.ERROR_SPEECH_TIMEOUT -> "未检测到语音"
        else -> "识别失败（错误码 $code）"
    }

    private inner class SessionListener(private val gen: Int, private val attempt: Int) : RecognitionListener {
        private fun current(): Boolean = gen == generation && attempt == attemptId

        override fun onReadyForSpeech(params: Bundle?) {
            if (!current()) return
            attemptAlive = true
        }

        override fun onBeginningOfSpeech() {
            if (!current()) return
            attemptAlive = true
        }

        override fun onRmsChanged(rmsdB: Float) = Unit
        override fun onBufferReceived(buffer: ByteArray?) = Unit
        override fun onEvent(eventType: Int, params: Bundle?) = Unit

        override fun onEndOfSpeech() {
            if (!current()) return
            attemptAlive = true
            val s = _state.value
            if (s is VoiceUiState.Listening) {
                _state.value = VoiceUiState.Processing(s.partial)
                scheduleTimeout(gen, 6000L)
            }
        }

        override fun onError(error: Int) {
            if (!current()) return
            Log.w(TAG, "recognizer error=$error alive=$attemptAlive component=${candidates.getOrNull(candidateIndex)}")
            val retryable = error == SpeechRecognizer.ERROR_CLIENT ||
                error == SpeechRecognizer.ERROR_SERVER ||
                error == SpeechRecognizer.ERROR_NETWORK ||
                error == SpeechRecognizer.ERROR_NETWORK_TIMEOUT
            if (!attemptAlive && retryable) {
                lastAttemptError = errorText(error)
                nextCandidateOrFallback(gen)
                return
            }
            finishError(gen, errorText(error))
        }

        override fun onPartialResults(partialResults: Bundle?) {
            if (!current()) return
            attemptAlive = true
            val text = partialResults
                ?.getStringArrayList(SpeechRecognizer.RESULTS_RECOGNITION)
                ?.firstOrNull()
                ?.trim()
                .orEmpty()
            if (text.isEmpty()) return
            when (_state.value) {
                is VoiceUiState.Listening -> _state.value = VoiceUiState.Listening(text)
                is VoiceUiState.Processing -> _state.value = VoiceUiState.Processing(text)
                else -> Unit
            }
        }

        override fun onResults(results: Bundle?) {
            if (!current()) return
            val text = results
                ?.getStringArrayList(SpeechRecognizer.RESULTS_RECOGNITION)
                ?.firstOrNull()
                .orEmpty()
            finishResult(gen, text)
        }
    }

    companion object {
        private const val TAG = "VibeKeyVoice"
        private const val READY_TIMEOUT_MS = 5000L
        private const val SAMPLE_RATE = 16000f
        private const val OFFLINE_ASSET_DIR = "model-cn"
        private const val OFFLINE_TARGET_DIR = "model-cn"

        // Doubao cloud capture / fallback parameters
        private const val CLOUD_SAMPLE_RATE = 16000
        private const val CLOUD_TIMEOUT_MS = 20000L
        private const val OFFLINE_PCM_TIMEOUT_MS = 15000L
        private const val MIN_CLOUD_PCM_BYTES = 8000 // 0.25s of 16 kHz 16-bit mono
    }
}