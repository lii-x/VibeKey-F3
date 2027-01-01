package com.vibekey.f3.core.voice

import okhttp3.OkHttpClient
import okhttp3.Request
import okhttp3.Response
import okhttp3.WebSocket
import okhttp3.WebSocketListener
import okio.ByteString
import okio.ByteString.Companion.toByteString
import org.json.JSONObject
import java.util.UUID
import java.util.concurrent.TimeUnit

/**
 * Volcengine Doubao streaming ASR protocol (豆包流式语音识别模型2.0, resource
 * volc.seedasr.sauc.duration) — binary frames over WebSocket.
 *
 * Frame layout: 4-byte header [0x11, (type<<4)|flags, (serialization<<4)|compression, 0x00]
 * followed by a big-endian uint32 payload length and the payload. Positive-sequence audio
 * frames carry a big-endian uint32 sequence before the length; the last audio frame omits it.
 */
object DoubaoStreamProtocol {
    const val ENDPOINT = "wss://openspeech.bytedance.com/api/v3/sauc/bigmodel_async"
    const val RESOURCE_ID = "volc.seedasr.sauc.duration"
    const val FRAME_BYTES = 6400 // 200 ms of 16 kHz / 16-bit mono PCM

    const val MSG_FULL_CLIENT = 0b0001
    const val MSG_AUDIO_ONLY = 0b0010
    const val MSG_SERVER_RESPONSE = 0b1001
    const val MSG_ERROR = 0b1111

    const val FLAG_POS_SEQ = 0b0001
    const val FLAG_LAST = 0b0010
    const val SER_NONE = 0b0000
    const val SER_JSON = 0b0001

    fun buildConfigJson(creds: DoubaoCredentials): String {
        val uid = creds.apiKey.ifBlank { creds.appId }
        return JSONObject()
            .put("user", JSONObject().put("uid", uid))
            .put(
                "audio",
                JSONObject()
                    .put("format", "pcm")
                    .put("codec", "raw")
                    .put("rate", 16000)
                    .put("bits", 16)
                    .put("channel", 1),
            )
            .put(
                "request",
                JSONObject()
                    .put("model_name", "bigmodel")
                    .put("enable_itn", true)
                    .put("enable_punc", true)
                    .put("enable_ddc", false)
                    .put("show_utterances", false)
                    .put("result_type", "full"),
            )
            .toString()
    }

    fun fullClientRequest(configJson: String): ByteArray {
        val body = configJson.toByteArray(Charsets.UTF_8)
        return header(MSG_FULL_CLIENT, 0, SER_JSON) + intBE(body.size) + body
    }

    /** [seq] null => final frame (last packet, no sequence number). */
    fun audioFrame(data: ByteArray, offset: Int, length: Int, seq: Int?): ByteArray {
        val payload = data.copyOfRange(offset, offset + length)
        return if (seq == null) {
            header(MSG_AUDIO_ONLY, FLAG_LAST, SER_NONE) + intBE(length) + payload
        } else {
            header(MSG_AUDIO_ONLY, FLAG_POS_SEQ, SER_NONE) + intBE(seq) + intBE(length) + payload
        }
    }

    data class ServerFrame(
        val text: String = "",
        val isFinal: Boolean = false,
        val error: String? = null,
    )

    fun parseServerFrame(raw: ByteArray): ServerFrame {
        if (raw.size < 4) return ServerFrame()
        val flags = raw[1].toInt() and 0x0F
        val messageType = (raw[1].toInt() shr 4) and 0x0F
        if (messageType == MSG_ERROR) {
            if (raw.size < 12) return ServerFrame(isFinal = true, error = "豆包流式识别返回错误帧")
            val code = readIntBE(raw, 4)
            val size = readIntBE(raw, 8).coerceIn(0, raw.size - 12)
            val detail = String(raw, 12, size, Charsets.UTF_8)
            val friendly = errorText(code.toString())
            val msg = if (friendly != null) {
                "豆包流式识别失败：$friendly（$code）"
            } else {
                "豆包流式识别失败（$code）" + if (detail.isNotBlank()) "：$detail" else ""
            }
            return ServerFrame(isFinal = true, error = msg)
        }
        var pos = 4 + (if (flags and FLAG_POS_SEQ != 0) 4 else 0)
        if (raw.size < pos + 4) return ServerFrame(isFinal = flags and FLAG_LAST != 0)
        val size = readIntBE(raw, pos)
        pos += 4
        if (size <= 0 || pos >= raw.size) return ServerFrame(isFinal = flags and FLAG_LAST != 0)
        val end = (pos + size).coerceAtMost(raw.size)
        val payload = String(raw, pos, end - pos, Charsets.UTF_8)
        val json = try {
            JSONObject(payload)
        } catch (_: Throwable) {
            return ServerFrame(isFinal = flags and FLAG_LAST != 0)
        }
        val headerObj = json.optJSONObject("header")
        val code = headerObj?.optString("code").orEmpty().ifEmpty { json.optString("code") }
        if (code.isNotEmpty() && code != "0" && code != "20000000") {
            val friendly = errorText(code)
            val msg = if (friendly != null) {
                "豆包流式识别失败：$friendly（$code）"
            } else {
                "豆包流式识别失败（$code）"
            }
            return ServerFrame(isFinal = true, error = msg)
        }
        val resultObj = json.optJSONObject("result")
        val resultArr = json.optJSONArray("result")
        var text = resultObj?.optString("text").orEmpty()
        if (text.isEmpty() && resultArr != null) {
            val sb = StringBuilder()
            for (i in 0 until resultArr.length()) {
                sb.append(resultArr.optJSONObject(i)?.optString("text").orEmpty())
            }
            text = sb.toString()
        }
        val isLast = (flags and FLAG_LAST != 0) ||
            json.optBoolean("is_last_package", false) ||
            (resultObj?.optBoolean("is_last_package", false) ?: false)
        return ServerFrame(text = text.trim(), isFinal = isLast, error = null)
    }

    fun errorText(code: String): String? = when (code) {
        "45000010" -> "API Key 无效或鉴权失败"
        "45000030" -> "未开通「豆包流式语音识别模型2.0」或 API Key 所属项目无权限"
        "45000001" -> "请求参数无效"
        "45000002" -> "空音频或无法解码"
        "45000081" -> "等包超时"
        "45000151" -> "音频格式不正确"
        "20000003" -> "静音音频"
        "55000031" -> "服务器繁忙"
        else -> null
    }

    private fun header(messageType: Int, flags: Int, serialization: Int): ByteArray = byteArrayOf(
        ((1 shl 4) or 1).toByte(), // protocol version 1, header size 4 bytes
        ((messageType shl 4) or flags).toByte(),
        ((serialization shl 4) or 0).toByte(),
        0,
    )

    private fun intBE(value: Int): ByteArray = byteArrayOf(
        (value ushr 24).toByte(),
        (value ushr 16).toByte(),
        (value ushr 8).toByte(),
        value.toByte(),
    )

    private fun readIntBE(b: ByteArray, off: Int): Int =
        ((b[off].toInt() and 0xFF) shl 24) or
            ((b[off + 1].toInt() and 0xFF) shl 16) or
            ((b[off + 2].toInt() and 0xFF) shl 8) or
            (b[off + 3].toInt() and 0xFF)
}

/**
 * One live streaming ASR session: buffers 16 kHz PCM into 200 ms frames, uploads them while the
 * user speaks and delivers partial / final texts. All callbacks arrive on OkHttp threads; callers
 * are expected to marshal them onto the main thread.
 */
class DoubaoStreamClient(
    private val creds: DoubaoCredentials,
    private val listener: Listener,
    private val resourceId: String = DoubaoStreamProtocol.RESOURCE_ID,
) {
    interface Listener {
        fun onReady()
        fun onText(text: String, isFinal: Boolean)
        fun onError(message: String)
    }

    private val lock = Any()
    private var webSocket: WebSocket? = null
    private var closed = false
    private var ready = false
    private var finishRequested = false
    private var finalSent = false
    private var finalSeen = false
    private var seq = 2
    private var buffer = ByteArray(DoubaoStreamProtocol.FRAME_BYTES * 2)
    private var bufStart = 0
    private var bufEnd = 0
    private var lastText = ""

    fun connect() {
        val builder = Request.Builder()
            .url(DoubaoStreamProtocol.ENDPOINT)
            .header("X-Api-Resource-Id", resourceId)
            .header("X-Api-Request-Id", UUID.randomUUID().toString())
            .header("X-Api-Connect-Id", UUID.randomUUID().toString())
        if (creds.hasApiKey) {
            builder.header("X-Api-Key", creds.apiKey)
        } else {
            builder.header("X-Api-App-Key", creds.appId)
            builder.header("X-Api-Access-Key", creds.accessToken)
        }
        val ws = httpClient.newWebSocket(builder.build(), object : WebSocketListener() {
            override fun onOpen(webSocket: WebSocket, response: Response) {
                var failed = false
                synchronized(lock) {
                    if (closed) {
                        failed = true
                    } else {
                        ready = true
                        lastText = ""
                        val config = DoubaoStreamProtocol.fullClientRequest(DoubaoStreamProtocol.buildConfigJson(creds))
                        if (!webSocket.send(config.toByteString())) {
                            failed = true
                            closed = true
                        } else if (!flushLocked(webSocket)) {
                            failed = true
                            closed = true
                        }
                    }
                }
                if (failed) {
                    try {
                        webSocket.cancel()
                    } catch (_: Throwable) {
                    }
                    return
                }
                listener.onReady()
            }

            override fun onMessage(webSocket: WebSocket, bytes: ByteString) {
                handleFrame(bytes.toByteArray())
            }

            override fun onMessage(webSocket: WebSocket, text: String) = Unit

            override fun onFailure(webSocket: WebSocket, t: Throwable, response: Response?) {
                val alreadyClosed = synchronized(lock) { closed || finalSeen }
                if (alreadyClosed) return
                fail(describeFailure(t, response))
            }

            override fun onClosing(webSocket: WebSocket, code: Int, reason: String) {
                try {
                    webSocket.close(1000, null)
                } catch (_: Throwable) {
                }
            }

            override fun onClosed(webSocket: WebSocket, code: Int, reason: String) {
                val silent = synchronized(lock) { closed || finalSeen }
                if (!silent) fail("豆包流式识别连接已关闭（code=$code）")
            }
        })
        synchronized(lock) {
            if (closed) {
                try {
                    ws.cancel()
                } catch (_: Throwable) {
                }
            } else {
                webSocket = ws
            }
        }
    }

    /** Append recorded PCM; frames are sent once the socket is ready (earlier audio is queued). */
    fun feed(data: ByteArray, offset: Int, length: Int) {
        if (length <= 0) return
        var sendFailed = false
        synchronized(lock) {
            if (closed || finishRequested) return
            appendLocked(data, offset, length)
            if (ready) {
                val ws = webSocket ?: return
                if (!flushLocked(ws)) {
                    closed = true
                    sendFailed = true
                }
            }
        }
        if (sendFailed) listener.onError("发送音频失败")
    }

    /** Mark end of speech: the remaining bytes are sent as the last packet and the final result follows. */
    fun finish() {
        var sendFailed = false
        synchronized(lock) {
            if (closed || finishRequested) return
            finishRequested = true
            if (ready) {
                val ws = webSocket
                if (ws == null || !flushLocked(ws)) {
                    closed = true
                    sendFailed = true
                }
            }
        }
        if (sendFailed) listener.onError("发送结束包失败")
    }

    fun cancel() {
        val ws: WebSocket?
        synchronized(lock) {
            if (closed) return
            closed = true
            ws = webSocket
        }
        try {
            ws?.cancel()
        } catch (_: Throwable) {
        }
    }

    private fun handleFrame(raw: ByteArray) {
        val frame = DoubaoStreamProtocol.parseServerFrame(raw)
        if (frame.error != null) {
            fail(frame.error)
            return
        }
        var finalText: String? = null
        synchronized(lock) {
            if (closed) return
            if (frame.text.isNotEmpty()) lastText = frame.text
            if (frame.isFinal) {
                finalSeen = true
                finalText = lastText
            }
        }
        if (frame.isFinal) {
            val text = frame.text.ifEmpty { finalText.orEmpty() }
            listener.onText(text, true)
            try {
                webSocket?.close(1000, "done")
            } catch (_: Throwable) {
            }
        } else if (frame.text.isNotEmpty()) {
            listener.onText(frame.text, false)
        }
    }

    private fun fail(message: String) {
        val ws: WebSocket?
        synchronized(lock) {
            if (closed) return
            closed = true
            ws = webSocket
        }
        try {
            ws?.cancel()
        } catch (_: Throwable) {
        }
        listener.onError(message)
    }

    /** Must be called while holding [lock]. Returns false when the socket rejected a send. */
    private fun flushLocked(ws: WebSocket): Boolean {
        while (bufEnd - bufStart > DoubaoStreamProtocol.FRAME_BYTES) {
            val frame = DoubaoStreamProtocol.audioFrame(buffer, bufStart, DoubaoStreamProtocol.FRAME_BYTES, seq)
            seq++
            bufStart += DoubaoStreamProtocol.FRAME_BYTES
            if (!ws.send(frame.toByteString())) return false
        }
        if (finishRequested && !finalSent) {
            val rem = bufEnd - bufStart
            val frame = DoubaoStreamProtocol.audioFrame(buffer, bufStart, rem, null)
            bufStart = bufEnd
            finalSent = true
            if (!ws.send(frame.toByteString())) return false
        }
        if (bufStart == bufEnd && bufStart > 0) {
            bufStart = 0
            bufEnd = 0
        }
        return true
    }

    private fun appendLocked(data: ByteArray, offset: Int, length: Int) {
        if (bufEnd + length > buffer.size) {
            val remain = bufEnd - bufStart
            if (bufStart > 0) {
                System.arraycopy(buffer, bufStart, buffer, 0, remain)
                bufStart = 0
                bufEnd = remain
            }
            if (bufEnd + length > buffer.size) {
                buffer = buffer.copyOf(maxOf(buffer.size * 2, bufEnd + length + DoubaoStreamProtocol.FRAME_BYTES))
            }
        }
        System.arraycopy(data, offset, buffer, bufEnd, length)
        bufEnd += length
    }

    private fun describeFailure(t: Throwable, response: Response?): String {
        val http = response?.code ?: 0
        val detail = t.message.orEmpty()
        return when {
            detail.contains("45000030") ->
                "未开通「豆包流式语音识别模型2.0」或 API Key 所属项目无权限（45000030）"
            detail.contains("45000010") -> "API Key 无效或鉴权失败（45000010）"
            http == 401 -> "豆包流式识别鉴权失败（401），请检查 API Key"
            http == 403 -> "未开通「豆包流式语音识别模型2.0」或 API Key 所属项目无权限（403）"
            http == 429 -> "豆包流式识别请求过于频繁（429）"
            http in 500..599 -> "豆包流式识别服务繁忙（$http）"
            http != 0 -> "豆包流式识别请求失败（HTTP $http）"
            detail.isNotBlank() -> "豆包流式识别连接失败：$detail"
            else -> "豆包流式识别连接失败（网络异常）"
        }
    }

    companion object {
        private val httpClient: OkHttpClient by lazy {
            OkHttpClient.Builder()
                .connectTimeout(10, TimeUnit.SECONDS)
                .readTimeout(0, TimeUnit.MILLISECONDS)
                .writeTimeout(10, TimeUnit.SECONDS)
                .build()
        }
    }
}
