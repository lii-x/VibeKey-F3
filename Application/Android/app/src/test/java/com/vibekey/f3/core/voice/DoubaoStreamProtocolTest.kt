package com.vibekey.f3.core.voice

import org.json.JSONObject
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test
import java.nio.ByteBuffer
import java.nio.ByteOrder

class DoubaoStreamProtocolTest {
    private fun serverFrame(flags: Int, payload: String?): ByteArray {
        val body = payload?.toByteArray(Charsets.UTF_8)
        val out = java.io.ByteArrayOutputStream()
        out.write(byteArrayOf(0x11, ((0b1001 shl 4) or flags).toByte(), 0x10, 0x00))
        if (flags and 0b0001 != 0) {
            out.write(byteArrayOf(0, 0, 0, 7))
        }
        if (body != null) {
            out.write(byteArrayOf((body.size ushr 24).toByte(), (body.size ushr 16).toByte(), (body.size ushr 8).toByte(), body.size.toByte()))
            out.write(body)
        }
        return out.toByteArray()
    }

    @Test
    fun buildConfigJson_containsPcmConfigAndUid() {
        val json = JSONObject(DoubaoStreamProtocol.buildConfigJson(DoubaoCredentials(apiKey = "key-1")))
        assertEquals("key-1", json.getJSONObject("user").getString("uid"))
        val audio = json.getJSONObject("audio")
        assertEquals("pcm", audio.getString("format"))
        assertEquals("raw", audio.getString("codec"))
        assertEquals(16000, audio.getInt("rate"))
        assertEquals(16, audio.getInt("bits"))
        assertEquals(1, audio.getInt("channel"))
        val request = json.getJSONObject("request")
        assertEquals("bigmodel", request.getString("model_name"))
        assertTrue(request.getBoolean("enable_punc"))
        assertEquals("full", request.getString("result_type"))

        val legacy = JSONObject(DoubaoStreamProtocol.buildConfigJson(DoubaoCredentials(appId = "app-2", accessToken = "tok")))
        assertEquals("app-2", legacy.getJSONObject("user").getString("uid"))
    }

    @Test
    fun fullClientRequest_hasProtocolHeaderLengthAndJson() {
        val config = """{"a":1}"""
        val frame = DoubaoStreamProtocol.fullClientRequest(config)
        assertEquals(0x11, frame[0].toInt() and 0xFF)
        assertEquals((0b0001 shl 4) or 0b0000, frame[1].toInt() and 0xFF)
        assertEquals((0b0001 shl 4) or 0b0000, frame[2].toInt() and 0xFF)
        assertEquals(0, frame[3].toInt())
        val bb = ByteBuffer.wrap(frame).order(ByteOrder.BIG_ENDIAN)
        assertEquals(config.toByteArray().size, bb.getInt(4))
        assertEquals(config, String(frame, 8, frame.size - 8, Charsets.UTF_8))
    }

    @Test
    fun audioFrame_withSeqAndLastFrame() {
        val pcm = ByteArray(7000) { (it % 251).toByte() }
        val seqFrame = DoubaoStreamProtocol.audioFrame(pcm, 0, 6400, 2)
        assertEquals(0x11, seqFrame[0].toInt() and 0xFF)
        assertEquals((0b0010 shl 4) or 0b0001, seqFrame[1].toInt() and 0xFF)
        val bb = ByteBuffer.wrap(seqFrame).order(ByteOrder.BIG_ENDIAN)
        assertEquals(2, bb.getInt(4))
        assertEquals(6400, bb.getInt(8))
        assertEquals(4 + 4 + 4 + 6400, seqFrame.size)

        val last = DoubaoStreamProtocol.audioFrame(pcm, 6400, 600, null)
        assertEquals(0x11, last[0].toInt() and 0xFF)
        assertEquals((0b0010 shl 4) or 0b0010, last[1].toInt() and 0xFF)
        val lb = ByteBuffer.wrap(last).order(ByteOrder.BIG_ENDIAN)
        assertEquals(600, lb.getInt(4)) // no sequence number on last frame
        assertEquals(4 + 4 + 600, last.size)
    }

    @Test
    fun parseServerFrame_readsPartialAndFinalText() {
        val partial = DoubaoStreamProtocol.parseServerFrame(
            serverFrame(0b0001, """{"result":{"text":"你好"},"audio_info":{"duration":200}}""")
        )
        assertNull(partial.error)
        assertFalse(partial.isFinal)
        assertEquals("你好", partial.text)

        val final = DoubaoStreamProtocol.parseServerFrame(
            serverFrame(0b0011, """{"result":{"text":" 你好，世界。 "},"audio_info":{"duration":1200}}""")
        )
        assertNull(final.error)
        assertTrue(final.isFinal)
        assertEquals("你好，世界。", final.text)

        val listResult = DoubaoStreamProtocol.parseServerFrame(
            serverFrame(0b0010, """{"result":[{"text":"第一句。"},{"text":"第二句。"}]}""")
        )
        assertTrue(listResult.isFinal)
        assertEquals("第一句。第二句。", listResult.text)

        val silentFinal = DoubaoStreamProtocol.parseServerFrame(
            serverFrame(0b0011, """{"audio_info":{"duration":1000},"result":{"additions":{"log_id":"x"}}}""")
        )
        assertTrue(silentFinal.isFinal)
        assertEquals("", silentFinal.text)
        assertNull(silentFinal.error)
    }

    @Test
    fun parseServerFrame_readsErrorFrames() {
        // Binary error frame: header type 1111 + uint32 code + uint32 size + message
        val msg = "resource not granted".toByteArray()
        val errFrame = java.io.ByteArrayOutputStream().apply {
            write(byteArrayOf(0x11, (0b1111 shl 4).toByte(), 0x00, 0x00))
            write(byteArrayOf(0, 0, 0, 0))
            write(byteArrayOf((msg.size ushr 24).toByte(), (msg.size ushr 16).toByte(), (msg.size ushr 8).toByte(), msg.size.toByte()))
            write(msg)
        }.toByteArray()
        // Use a known code (45000030 = 0x02AEB21E)
        val code = 45000030
        errFrame[4] = (code ushr 24).toByte()
        errFrame[5] = (code ushr 16).toByte()
        errFrame[6] = (code ushr 8).toByte()
        errFrame[7] = code.toByte()
        val parsed = DoubaoStreamProtocol.parseServerFrame(errFrame)
        assertNotNull(parsed.error)
        assertTrue(parsed.error!!.contains("45000030"))
        assertTrue(parsed.error!!.contains("豆包流式语音识别模型2.0"))

        // Business error code inside JSON payload
        val biz = DoubaoStreamProtocol.parseServerFrame(
            serverFrame(0b0000, """{"header":{"code":45000010,"message":"Invalid X-Api-Key"}}""")
        )
        assertNotNull(biz.error)
        assertTrue(biz.error!!.contains("API Key 无效"))
        assertTrue(biz.isFinal)
    }
}
