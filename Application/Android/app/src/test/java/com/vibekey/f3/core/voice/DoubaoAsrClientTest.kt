package com.vibekey.f3.core.voice

import org.json.JSONObject
import org.junit.Assert.assertArrayEquals
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test
import java.nio.ByteBuffer
import java.nio.ByteOrder

class DoubaoAsrClientTest {
    @Test
    fun buildWav_writesPcmHeader() {
        val pcm = byteArrayOf(1, 2, 3, 4, 5, 6)
        val wav = DoubaoAsrClient.buildWav(pcm, 16000)
        assertEquals(44 + pcm.size, wav.size)
        assertEquals("RIFF", String(wav, 0, 4, Charsets.US_ASCII))
        assertEquals("WAVE", String(wav, 8, 4, Charsets.US_ASCII))
        assertEquals("fmt ", String(wav, 12, 4, Charsets.US_ASCII))
        assertEquals("data", String(wav, 36, 4, Charsets.US_ASCII))
        val bb = ByteBuffer.wrap(wav).order(ByteOrder.LITTLE_ENDIAN)
        assertEquals(pcm.size + 36, bb.getInt(4))
        assertEquals(1, bb.getShort(20).toInt()) // PCM
        assertEquals(1, bb.getShort(22).toInt()) // mono
        assertEquals(16000, bb.getInt(24))
        assertEquals(32000, bb.getInt(28))
        assertEquals(2, bb.getShort(32).toInt())
        assertEquals(16, bb.getShort(34).toInt())
        assertEquals(pcm.size, bb.getInt(40))
        assertArrayEquals(pcm, wav.copyOfRange(44, wav.size))
    }

    @Test
    fun buildRequestJson_usesApiKeyAsUidAndLegacyFallback() {
        val newCreds = DoubaoCredentials(apiKey = "key-123")
        val j1 = JSONObject(DoubaoAsrClient.buildRequestJson(newCreds, "QUJD"))
        assertEquals("key-123", j1.getJSONObject("user").getString("uid"))
        assertEquals("QUJD", j1.getJSONObject("audio").getString("data"))
        assertEquals("bigmodel", j1.getJSONObject("request").getString("model_name"))

        val oldCreds = DoubaoCredentials(appId = "app-9", accessToken = "tok")
        val j2 = JSONObject(DoubaoAsrClient.buildRequestJson(oldCreds, "QUJD"))
        assertEquals("app-9", j2.getJSONObject("user").getString("uid"))
    }

    @Test
    fun credentialsValidity() {
        assertFalse(DoubaoCredentials().valid)
        assertFalse(DoubaoCredentials(appId = "a").valid)
        assertFalse(DoubaoCredentials(accessToken = "t").valid)
        assertTrue(DoubaoCredentials(apiKey = "k").valid)
        assertTrue(DoubaoCredentials(appId = "a", accessToken = "t").valid)
        assertEquals("API Key", DoubaoCredentials(apiKey = "k").modeLabel)
        assertEquals("AppID + Access Token", DoubaoCredentials(appId = "a", accessToken = "t").modeLabel)
    }

    @Test
    fun interpretResponse_successReadsResultText() {
        val body = """{"audio_info":{"duration":1200},"result":{"text":" 你好，世界。\n","utterances":[{"text":"你好，世界。"}]}}"""
        val r = DoubaoAsrClient.interpretResponse(200, "20000000", body)
        assertTrue(r is DoubaoResult.Success)
        assertEquals("你好，世界。", (r as DoubaoResult.Success).text)
    }

    @Test
    fun interpretResponse_fallsBackToUtterancesText() {
        val body = """{"result":{"utterances":[{"text":"第一句。"},{"text":"第二句。"}]}}"""
        val r = DoubaoAsrClient.interpretResponse(200, "20000000", body)
        assertTrue(r is DoubaoResult.Success)
        assertEquals("第一句。第二句。", (r as DoubaoResult.Success).text)
    }

    @Test
    fun interpretResponse_mapsAuthAndApiErrors() {
        val e401 = DoubaoAsrClient.interpretResponse(401, null, "")
        assertTrue(e401 is DoubaoResult.Error)
        assertTrue((e401 as DoubaoResult.Error).message.contains("401"))

        val eInvalidKey = DoubaoAsrClient.interpretResponse(401, "45000010", "")
        assertTrue(eInvalidKey is DoubaoResult.Error)
        assertTrue((eInvalidKey as DoubaoResult.Error).message.contains("API Key 无效"))

        val eNotGranted = DoubaoAsrClient.interpretResponse(403, "45000030", "")
        assertTrue(eNotGranted is DoubaoResult.Error)
        assertTrue((eNotGranted as DoubaoResult.Error).message.contains("大模型录音文件极速版识别"))
        assertTrue(eNotGranted.message.contains("45000030"))

        val eStatus = DoubaoAsrClient.interpretResponse(200, "45000001", "")
        assertTrue(eStatus is DoubaoResult.Error)
        assertTrue((eStatus as DoubaoResult.Error).message.contains("请求参数无效"))

        val eSilent = DoubaoAsrClient.interpretResponse(200, "20000003", "")
        assertTrue(eSilent is DoubaoResult.Error)
        assertTrue((eSilent as DoubaoResult.Error).message.contains("静音音频"))

        val eEmpty = DoubaoAsrClient.interpretResponse(200, "20000000", """{"result":{"text":""}}""")
        assertTrue(eEmpty is DoubaoResult.Error)
        assertTrue((eEmpty as DoubaoResult.Error).message.contains("没有识别到内容"))

        val eBad = DoubaoAsrClient.interpretResponse(200, "20000000", "not json")
        assertTrue(eBad is DoubaoResult.Error)
    }
}
