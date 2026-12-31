package com.vibekey.f3

import android.content.BroadcastReceiver
import android.content.Context
import android.content.Intent
import android.os.Handler
import android.os.Looper
import android.util.Log
import com.vibekey.f3.accessibility.VibeKeyAccessibilityService
import com.vibekey.f3.core.model.KeyAction
import com.vibekey.f3.core.model.KeyBlock
import com.vibekey.f3.core.model.KeyConfig
import com.vibekey.f3.core.protocol.KeyConfigCodec
import com.vibekey.f3.trigger.KeyInput
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.launch

/**
 * Debug-build only helper so a connected test phone can be driven over adb without touch injection:
 * adb shell am broadcast -n com.vibekey.f3/.DebugReceiver -a com.vibekey.f3.DEBUG_SCAN
 */
class DebugReceiver : BroadcastReceiver() {
    override fun onReceive(context: Context, intent: Intent) {
        val app = context.applicationContext as VibeKeyApp
        val action = intent.action ?: return
        Log.i(TAG, "action=$action extras=${intent.extras?.keySet()?.joinToString()}")
        when (action) {
            ACTION_SCAN -> runAsync {
                val r = app.ble.scan(intent.getLongExtra("timeoutMs", 5000L))
                val list = r.getOrNull()
                if (list != null) {
                    Log.i(TAG, "scan ok count=${list.size}")
                    list.forEach { Log.i(TAG, "scan device: name=${it.name} address=${it.address} rssi=${it.rssi}") }
                } else {
                    Log.e(TAG, "scan failed", r.exceptionOrNull())
                }
            }
            ACTION_CONNECT -> runAsync {
                val address = intent.getStringExtra("address") ?: run {
                    Log.e(TAG, "connect: missing address")
                    return@runAsync
                }
                val name = intent.getStringExtra("name") ?: "VibeKey-F3"
                val c = app.ble.connect(address, name)
                Log.i(TAG, "connect result=${c.isSuccess} err=${c.exceptionOrNull()?.message}")
                if (c.isSuccess) {
                    Log.i(TAG, "state=${app.ble.connectionState().value}")
                    val info = app.repository.refreshInfo()
                    Log.i(TAG, "info result=${info.getOrNull()} err=${info.exceptionOrNull()?.message}")
                    for (slot in 0..2) {
                        val rr = app.ble.readConfig(slot)
                        val raw = rr.getOrNull()
                        if (raw == null) {
                            Log.e(TAG, "read slot=$slot failed: ${rr.exceptionOrNull()?.message}")
                            continue
                        }
                        Log.i(TAG, "read slot=$slot rawLen=${raw.size} head=${raw.take(12).joinToString(" ") { "%02X".format(it) }}")
                        try {
                            val cfg = KeyConfigCodec.parseRead(raw)
                            Log.i(
                                TAG,
                                "slot=$slot parsed: c1=${cfg.keys[0]} c2=${cfg.keys[1]} c3=${cfg.keys[2]} " +
                                    "l1=${cfg.lKey[0]} l2=${cfg.lKey[1]} l3=${cfg.lKey[2]} hidMode=${cfg.hidMode} sleep=${cfg.sleepMin}",
                            )
                        } catch (t: Throwable) {
                            Log.e(TAG, "slot=$slot parse failed", t)
                        }
                    }
                }
            }
            ACTION_DISCONNECT -> runAsync {
                app.ble.disconnect()
                Log.i(TAG, "disconnected state=${app.ble.connectionState().value}")
            }
            ACTION_VOICE_START -> {
                collectVoiceState(app)
                app.voice.startListening()
            }
            ACTION_VOICE_STOP -> app.voice.stopListening()
            ACTION_RESULT -> {
                val text = intent.getStringExtra("text").orEmpty()
                app.voice.debugDeliverResult(text)
                Log.i(TAG, "debug result delivered textLength=${text.length} state=${app.voice.state.value}")
            }
            ACTION_VOICE_STATE -> Log.i(
                TAG,
                "voice state=${app.voice.state.value} last=${app.voice.lastResult.value}",
            )
            ACTION_SEND_ENTER -> {
                val ok = VibeKeyAccessibilityService.performSendEnter()
                Log.i(TAG, "sendEnter result=$ok a11yRunning=${VibeKeyAccessibilityService.isRunning}")
            }
            ACTION_WRITE_TEST -> runAsync {
                val slot = intent.getIntExtra("slot", 1)
                val deltaSleep = intent.getIntExtra("deltaSleep", 0)
                val loaded = app.repository.loadConfig(slot)
                val cfg = loaded.getOrNull()
                if (cfg == null) {
                    Log.e(TAG, "writeTest load slot=$slot failed: ${loaded.exceptionOrNull()?.message}")
                    return@runAsync
                }
                val original = cfg.deepCopy()
                if (deltaSleep != 0) {
                    cfg.sleepMin = cfg.sleepMin + deltaSleep
                    Log.i(TAG, "writeTest slot=$slot changing sleep ${original.sleepMin} -> ${cfg.sleepMin}")
                    val changed = app.repository.saveConfig(slot, cfg)
                    Log.i(TAG, "writeTest changed save ok=${changed.isSuccess} err=${changed.exceptionOrNull()?.message} dirty=${app.repository.dirty.value}")
                    val restored = app.repository.saveConfig(slot, original)
                    Log.i(TAG, "writeTest restore save ok=${restored.isSuccess} err=${restored.exceptionOrNull()?.message} dirty=${app.repository.dirty.value}")
                } else {
                    val same = app.repository.saveConfig(slot, original)
                    Log.i(TAG, "writeTest noop save slot=$slot ok=${same.isSuccess} err=${same.exceptionOrNull()?.message} dirty=${app.repository.dirty.value}")
                }
                app.ble.disconnect()
                Log.i(TAG, "writeTest disconnected")
            }
            ACTION_WAKE -> {
                val pm = context.getSystemService(Context.POWER_SERVICE) as android.os.PowerManager
                @Suppress("DEPRECATION")
                val wl = pm.newWakeLock(
                    android.os.PowerManager.FULL_WAKE_LOCK or
                        android.os.PowerManager.ACQUIRE_CAUSES_WAKEUP or
                        android.os.PowerManager.ON_AFTER_RELEASE,
                    "VibeKeyDebug:wake",
                )
                wl.acquire(20000L)
                Log.i(TAG, "wake lock acquired 20s")
            }
            ACTION_VOICE_COMPONENT -> testExplicitRecognizer(context, intent.getStringExtra("component"))
            ACTION_KEY -> {
                // Feed the same KeyInput the accessibility service builds for a hardware key so
                // routing / voice / overlay / injection can be tested without physical presses.
                collectVoiceState(app)
                val input = KeyInput(
                    keyCode = intent.getIntExtra("keyCode", 0),
                    action = intent.getIntExtra("action", KeyInput.ACTION_DOWN),
                    repeatCount = intent.getIntExtra("repeatCount", 0),
                    metaState = intent.getIntExtra("metaState", 0),
                    deviceId = intent.getIntExtra("deviceId", 10),
                    isFromVibeKey = true,
                )
                val handled = app.triggerRouter.handle(input)
                Log.i(TAG, "key dispatch input=$input handled=$handled state=${app.voice.state.value}")
            }
            ACTION_FAKE_CONFIG -> injectFakeConfig(
                app,
                intent.getIntExtra("slot", 0),
                intent.getBooleanExtra("clear", false),
            )
            else -> Log.w(TAG, "unknown action $action")
        }
    }

    private fun testExplicitRecognizer(context: Context, component: String?) {
        val pkg = context.packageName
        val handler = Handler(Looper.getMainLooper())
        handler.post {
            try {
                val pm = context.packageManager
                val intent = Intent(android.speech.RecognitionService.SERVICE_INTERFACE)
                val all = pm.queryIntentServices(intent, 0)
                Log.i(TAG, "queryIntentServices(all flags=0) count=${all.size} " + all.map { it.serviceInfo?.let { si -> "${si.packageName}/${si.name}" } })
                val cn = component?.let { android.content.ComponentName.unflattenFromString(it) }
                if (cn == null) {
                    Log.e(TAG, "missing component")
                    return@post
                }
                try {
                    val si = pm.getServiceInfo(cn, 0)
                    Log.i(TAG, "getServiceInfo ok: exported=${si.exported} enabled=${si.enabled} perm=${si.permission}")
                } catch (t: Throwable) {
                    Log.w(TAG, "getServiceInfo failed", t)
                }
                val r = if (android.os.Build.VERSION.SDK_INT >= android.os.Build.VERSION_CODES.S) {
                    android.speech.SpeechRecognizer.createSpeechRecognizer(context.applicationContext, cn)
                } else {
                    Log.e(TAG, "explicit recognizer needs API 31+")
                    return@post
                }
                r.setRecognitionListener(object : android.speech.RecognitionListener {
                    override fun onReadyForSpeech(params: android.os.Bundle?) { Log.i(TAG, "rec onReadyForSpeech") }
                    override fun onBeginningOfSpeech() { Log.i(TAG, "rec onBeginningOfSpeech") }
                    override fun onRmsChanged(rmsdB: Float) {}
                    override fun onBufferReceived(buffer: ByteArray?) {}
                    override fun onEndOfSpeech() { Log.i(TAG, "rec onEndOfSpeech") }
                    override fun onError(error: Int) { Log.w(TAG, "rec onError $error") }
                    override fun onResults(results: android.os.Bundle?) {
                        Log.i(TAG, "rec onResults " + results?.getStringArrayList(android.speech.SpeechRecognizer.RESULTS_RECOGNITION))
                    }
                    override fun onPartialResults(partialResults: android.os.Bundle?) {
                        Log.i(TAG, "rec onPartial " + partialResults?.getStringArrayList(android.speech.SpeechRecognizer.RESULTS_RECOGNITION))
                    }
                    override fun onEvent(eventType: Int, params: android.os.Bundle?) {}
                })
                val start = Intent(android.speech.RecognizerIntent.ACTION_RECOGNIZE_SPEECH).apply {
                    putExtra(android.speech.RecognizerIntent.EXTRA_LANGUAGE_MODEL, android.speech.RecognizerIntent.LANGUAGE_MODEL_FREE_FORM)
                    putExtra(android.speech.RecognizerIntent.EXTRA_LANGUAGE, "zh-CN")
                    putExtra(android.speech.RecognizerIntent.EXTRA_PARTIAL_RESULTS, true)
                }
                Log.i(TAG, "calling startListening on $cn")
                r.startListening(start)
                handler.postDelayed({ r.cancel(); r.destroy(); Log.i(TAG, "rec destroyed") }, 8000L)
            } catch (t: Throwable) {
                Log.e(TAG, "explicit recognizer test failed", t)
            }
        }
    }

    /**
     * Debug-only UI fixture: injects a parsed-looking KeyConfig into DeviceRepository so the
     * loaded key mapping board / editor sheet can be inspected without real BLE hardware.
     * Pass --ez clear true to go back to the "未读取" state.
     */
    private fun injectFakeConfig(app: VibeKeyApp, slot: Int, clear: Boolean) {
        try {
            fun field(name: String): MutableStateFlow<Any?> {
                val f = app.repository.javaClass.getDeclaredField(name)
                f.isAccessible = true
                @Suppress("UNCHECKED_CAST")
                return f.get(app.repository) as MutableStateFlow<Any?>
            }
            if (clear) {
                field("_config").value = null
                field("_loadedSlot").value = null
                field("_dirty").value = false
                Log.i(TAG, "fake config cleared")
                return
            }
            val cfg = buildFakeConfig()
            field("_config").value = cfg
            field("_loadedSlot").value = slot
            field("_dirty").value = false
            Log.i(TAG, "fake config injected slot=$slot rawLen=${cfg.rawLen}")
        } catch (t: Throwable) {
            Log.e(TAG, "inject fake config failed", t)
        }
    }

    private fun buildFakeConfig(): KeyConfig = KeyConfig.default().deepCopy().apply {
        rawLen = 348
        // KEY C1: regular, left alt, RGB blue
        keys[0] = KeyBlock(KeyAction.KEYBOARD, 0x04, 0x00, rgbEnabled = true, rgbColor = 0x2F80ED)
        // KEY C2: gesture mode, tap / dbl / lng, RGB green
        cMode[1] = 1
        keys[1].rgbEnabled = true
        keys[1].rgbColor = 0x07C160
        cTap[1] = KeyBlock(KeyAction.KEYBOARD, 0x00, 0x28)
        cDbl[1] = KeyBlock(KeyAction.KEYBOARD, 0x00, 0x2A)
        cLng[1] = KeyBlock(KeyAction.KEYBOARD, 0x00, 0x29)
        // KEY C3: regular, backspace, RGB amber
        keys[2].rgbEnabled = true
        keys[2].rgbColor = 0xF5A623
        // KEY L1: gesture mode, F1 / F2 / F3
        lMode[0] = 1
        lTap[0] = KeyBlock(KeyAction.KEYBOARD, 0x00, 0x3A)
        lDbl[0] = KeyBlock(KeyAction.KEYBOARD, 0x00, 0x3B)
        lLng[0] = KeyBlock(KeyAction.KEYBOARD, 0x00, 0x3C)
        // KEY L2 / L3: mouse blocks
        lKey[1] = KeyBlock(KeyAction.MOUSE, keycode = 1)
        lKey[2] = KeyBlock(KeyAction.MOUSE, keycode = 2)
        // EC: gesture mode, wheel + press gestures + press-rotate
        ecPressMode = 1
        ecCw = KeyBlock(KeyAction.MOUSE, keycode = 5)
        ecCcw = KeyBlock(KeyAction.MOUSE, keycode = 6)
        ecPress = KeyBlock(KeyAction.MOUSE, keycode = 4)
        ecPressTap = KeyBlock(KeyAction.KEYBOARD, 0x00, 0x28)
        ecPressDbl = KeyBlock(KeyAction.KEYBOARD, 0x00, 0x29)
        ecCwPress = KeyBlock(KeyAction.KEYBOARD, 0x00, 0x50)
        ecCcwPress = KeyBlock(KeyAction.KEYBOARD, 0x00, 0x4F)
        // Shake enabled, F8
        shakeEnabled = true
        shakeKey = KeyBlock(KeyAction.KEYBOARD, 0x00, 0x41)
    }

    private fun collectVoiceState(app: VibeKeyApp) {
        if (voiceJob != null) return
        val scope = CoroutineScope(SupervisorJob() + Dispatchers.Main.immediate)
        voiceJob = scope.launch {
            app.voice.state.collect { Log.i(TAG, "voiceState=$it") }
        }
    }

    private fun runAsync(block: suspend () -> Unit) {
        val pending = goAsync()
        CoroutineScope(SupervisorJob() + Dispatchers.IO).launch {
            try {
                block()
            } catch (t: Throwable) {
                Log.e(TAG, "debug action crashed", t)
            } finally {
                pending.finish()
            }
        }
    }

    companion object {
        private const val TAG = "VibeKeyDebug"
        const val ACTION_SCAN = "com.vibekey.f3.DEBUG_SCAN"
        const val ACTION_CONNECT = "com.vibekey.f3.DEBUG_CONNECT"
        const val ACTION_DISCONNECT = "com.vibekey.f3.DEBUG_DISCONNECT"
        const val ACTION_VOICE_START = "com.vibekey.f3.DEBUG_VOICE_START"
        const val ACTION_VOICE_STOP = "com.vibekey.f3.DEBUG_VOICE_STOP"
        const val ACTION_VOICE_STATE = "com.vibekey.f3.DEBUG_VOICE_STATE"
        const val ACTION_VOICE_COMPONENT = "com.vibekey.f3.DEBUG_VOICE_COMPONENT"
        const val ACTION_WAKE = "com.vibekey.f3.DEBUG_WAKE"
        const val ACTION_WRITE_TEST = "com.vibekey.f3.DEBUG_WRITE_TEST"
        const val ACTION_KEY = "com.vibekey.f3.DEBUG_KEY"
        const val ACTION_RESULT = "com.vibekey.f3.DEBUG_RESULT"
        const val ACTION_SEND_ENTER = "com.vibekey.f3.DEBUG_SEND_ENTER"
        const val ACTION_FAKE_CONFIG = "com.vibekey.f3.DEBUG_FAKE_CONFIG"
        @Volatile private var voiceJob: kotlinx.coroutines.Job? = null
    }
}