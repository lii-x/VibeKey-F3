package com.vibekey.f3.core.voice

import android.util.Base64
import org.json.JSONObject
import java.io.ByteArrayOutputStream
import java.net.HttpURLConnection
import java.net.URL
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.util.UUID

sealed interface DoubaoResult {
    data class Success(val text: String) : DoubaoResult
    data class Error(val message: String) : DoubaoResult
}

/**
 * Volcengine Doubao (豆包语音) big-model recording flash ASR client.
 *
 * POST https://openspeech.bytedance.com/api/v3/auc/bigmodel/recognize/flash
 * Resource ID: volc.bigasr.auc_turbo (大模型录音文件极速版识别, one request returns the result).
 * New console auth: X-Api-Key; old console auth: X-Api-App-Key + X-Api-Access-Key.
 * The WAV audio lives in memory only and is uploaded as base64 for this single request.
 */
object DoubaoAsrClient {
    const val ENDPOINT = "https://openspeech.bytedance.com/api/v3/auc/bigmodel/recognize/flash"
    const val RESOURCE_ID = "volc.bigasr.auc_turbo"
    private const val CONNECT_TIMEOUT_MS = 8_000
    private const val READ_TIMEOUT_MS = 20_000

    fun buildWav(pcm: ByteArray, sampleRate: Int): ByteArray {
        val dataLen = pcm.size
        val header = ByteBuffer.allocate(44).order(ByteOrder.LITTLE_ENDIAN)
        header.put("RIFF".toByteArray(Charsets.US_ASCII))
        header.putInt(dataLen + 36)
        header.put("WAVE".toByteArray(Charsets.US_ASCII))
        header.put("fmt ".toByteArray(Charsets.US_ASCII))
        header.putInt(16) // PCM fmt chunk size
        header.putShort(1) // audio format = PCM
        header.putShort(1) // mono
        header.putInt(sampleRate)
        header.putInt(sampleRate * 2) // byte rate: 16-bit mono
        header.putShort(2) // block align
        header.putShort(16) // bits per sample
        header.put("data".toByteArray(Charsets.US_ASCII))
        header.putInt(dataLen)
        val out = ByteArrayOutputStream(44 + dataLen)
        out.write(header.array())
        out.write(pcm)
        return out.toByteArray()
    }

    fun buildRequestJson(creds: DoubaoCredentials, wavBase64: String): String {
        val uid = creds.apiKey.ifBlank { creds.appId }
        return JSONObject()
            .put("user", JSONObject().put("uid", uid))
            .put("audio", JSONObject().put("data", wavBase64))
            .put("request", JSONObject().put("model_name", "bigmodel"))
            .toString()
    }

    /** Pure response interpretation so it can be unit-tested without network access. */
    fun interpretResponse(httpCode: Int, apiStatus: String?, body: String?): DoubaoResult {
        if (apiStatus == null) {
            if (httpCode !in 200..299) return DoubaoResult.Error(httpMessage(httpCode))
            return DoubaoResult.Error("豆包语音返回缺少状态码")
        }
        if (apiStatus != "20000000") {
            val extra = statusMessage(apiStatus)
            return if (extra != null) {
                DoubaoResult.Error("豆包识别失败：$extra（$apiStatus）")
            } else {
                DoubaoResult.Error("豆包识别失败（$apiStatus）")
            }
        }
        return parseText(body)
    }

    fun parseText(body: String?): DoubaoResult {
        val json = try {
            JSONObject(body.orEmpty())
        } catch (_: Throwable) {
            return DoubaoResult.Error("豆包识别返回格式异常")
        }
        val result = json.optJSONObject("result")
        var text = result?.optString("text").orEmpty().trim()
        if (text.isEmpty()) {
            val utterances = result?.optJSONArray("utterances")
            if (utterances != null) {
                val sb = StringBuilder()
                for (i in 0 until utterances.length()) {
                    sb.append(utterances.optJSONObject(i)?.optString("text").orEmpty())
                }
                text = sb.toString().trim()
            }
        }
        return if (text.isEmpty()) DoubaoResult.Error("没有识别到内容") else DoubaoResult.Success(text)
    }

    /** Blocking upload; call from a worker thread. */
    fun recognize(wav: ByteArray, creds: DoubaoCredentials): DoubaoResult {
        if (!creds.valid) return DoubaoResult.Error("未配置豆包语音凭证")
        val base64 = Base64.encodeToString(wav, Base64.NO_WRAP)
        val payload = buildRequestJson(creds, base64).toByteArray(Charsets.UTF_8)
        val conn = try {
            (URL(ENDPOINT).openConnection() as HttpURLConnection).apply {
                requestMethod = "POST"
                connectTimeout = CONNECT_TIMEOUT_MS
                readTimeout = READ_TIMEOUT_MS
                doOutput = true
                useCaches = false
                setRequestProperty("Content-Type", "application/json")
                setRequestProperty("X-Api-Resource-Id", RESOURCE_ID)
                setRequestProperty("X-Api-Request-Id", UUID.randomUUID().toString())
                setRequestProperty("X-Api-Sequence", "-1")
                if (creds.hasApiKey) {
                    setRequestProperty("X-Api-Key", creds.apiKey)
                } else {
                    setRequestProperty("X-Api-App-Key", creds.appId)
                    setRequestProperty("X-Api-Access-Key", creds.accessToken)
                }
            }
        } catch (t: Throwable) {
            return DoubaoResult.Error("网络异常：${t.message ?: "无法连接豆包语音服务"}")
        }
        try {
            conn.outputStream.use { it.write(payload) }
            val http = conn.responseCode
            val apiStatus = conn.getHeaderField("X-Api-Status-Code")
            val body = (if (http in 200..299) conn.inputStream else conn.errorStream)
                ?.bufferedReader(Charsets.UTF_8)?.use { it.readText() }.orEmpty()
            return interpretResponse(http, apiStatus, body)
        } catch (t: Throwable) {
            return DoubaoResult.Error("网络异常：${t.message ?: "请求豆包语音失败"}")
        } finally {
            conn.disconnect()
        }
    }

    private fun httpMessage(code: Int): String = when (code) {
        401 -> "豆包语音鉴权失败（401），请检查 API Key"
        403 -> "豆包语音无权限（403），请确认已开通大模型录音文件极速版识别"
        404 -> "豆包语音接口不存在（404）"
        429 -> "豆包语音请求过于频繁（429）"
        in 500..599 -> "豆包语音服务繁忙（$code）"
        else -> "豆包语音请求失败（HTTP $code）"
    }

    private fun statusMessage(code: String): String? = when (code) {
        "45000010" -> "API Key 无效或鉴权失败"
        "45000030" -> "未开通「大模型录音文件极速版识别」或 API Key 所属项目无权限"
        "20000003" -> "静音音频"
        "45000001" -> "请求参数无效"
        "45000002" -> "空音频"
        "45000151" -> "音频格式不正确"
        "55000031" -> "服务器繁忙"
        else -> null
    }
}
