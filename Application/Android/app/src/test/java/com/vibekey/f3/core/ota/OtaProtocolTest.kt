package com.vibekey.f3.core.ota

import com.vibekey.f3.core.protocol.ConfProtocol
import org.junit.Assert.assertEquals
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test
import java.util.zip.CRC32

class OtaProtocolTest {
    private fun fwBody(size: Int = 128): ByteArray {
        val b = ByteArray(size)
        ConfProtocol.putU32LE(b, 0, 0x20001000)
        ConfProtocol.putU32LE(b, 4, 0x12000101)
        val tag = OtaProtocol.MODEL_TAG.toByteArray(Charsets.US_ASCII)
        tag.copyInto(b, 16)
        return b
    }

    @Test
    fun validateFirmware_acceptsVibeKeyImage() {
        assertNull(OtaProtocol.validateFirmware(fwBody()))
    }

    @Test
    fun validateFirmware_rejectsBadVectorOrMissingTag() {
        assertTrue(OtaProtocol.validateFirmware(ByteArray(0))!!.contains("为空"))
        val badSp = fwBody().also { ConfProtocol.putU32LE(it, 0, 0x10000000) }
        assertTrue(OtaProtocol.validateFirmware(badSp)!!.contains("向量表"))
        val badReset = fwBody().also { ConfProtocol.putU32LE(it, 4, 0x14000000) }
        assertTrue(OtaProtocol.validateFirmware(badReset)!!.contains("向量表"))
        val noTag = ByteArray(128).also {
            ConfProtocol.putU32LE(it, 0, 0x20001000)
            ConfProtocol.putU32LE(it, 4, 0x12000101)
        }
        assertTrue(OtaProtocol.validateFirmware(noTag)!!.contains("型号标识"))
    }

    @Test
    fun buildStream_appendsCrc32LittleEndian() {
        val body = fwBody()
        val (stream, crc) = OtaProtocol.buildStream(body)
        assertEquals(body.size + 4, stream.size)
        assertEquals(body.toList(), stream.copyOfRange(0, body.size).toList())
        assertEquals(crc, ConfProtocol.readU32LE(stream, body.size))
        val expect = CRC32().apply { update(body) }.value.toInt()
        assertEquals(expect, crc)
    }

    @Test
    fun buildStartAndDataFrame_matchWebLayout() {
        val start = OtaProtocol.buildStart(0x123456, 0x89ABCDEF.toInt())
        assertEquals(9, start.size)
        assertEquals(OtaProtocol.CMD_START, start[0].toInt())
        assertEquals(0x123456, ConfProtocol.readU32LE(start, 1))
        assertEquals(0x89ABCDEF.toInt(), ConfProtocol.readU32LE(start, 5))

        val stream = byteArrayOf(1, 2, 3, 4, 5, 6)
        val frame = OtaProtocol.buildDataFrame(stream, 2, 3)
        assertEquals(7, frame.size)
        assertEquals(2, ConfProtocol.readU32LE(frame, 0))
        assertEquals(listOf<Byte>(3, 4, 5), frame.copyOfRange(4, 7).toList())
    }

    @Test
    fun parseEvent_decodesAckCreditResyncDoneError() {
        val ack = ByteArray(12)
        ack[0] = OtaProtocol.EVT_ACK.toByte()
        ack[1] = 0
        ConfProtocol.putU32LE(ack, 2, 0)
        ConfProtocol.putU32LE(ack, 6, 65536)
        ConfProtocol.putU16LE(ack, 10, 480)
        val e1 = OtaProtocol.parseEvent(ack) as OtaProtocol.Event.Ack
        assertEquals(0, e1.status)
        assertEquals(65536, e1.windowEnd)
        assertEquals(480, e1.chunkMax)

        val credit = ByteArray(10)
        credit[0] = OtaProtocol.EVT_CREDIT.toByte()
        ConfProtocol.putU32LE(credit, 1, 2048)
        ConfProtocol.putU32LE(credit, 5, 67584)
        credit[9] = 1
        val e2 = OtaProtocol.parseEvent(credit) as OtaProtocol.Event.Credit
        assertEquals(2048, e2.acked)
        assertEquals(67584, e2.windowEnd)
        assertEquals(1, e2.state)

        val resync = byteArrayOf(OtaProtocol.EVT_RESYNC.toByte(), 0, 0x10, 0, 0)
        assertEquals(0x1000, (OtaProtocol.parseEvent(resync) as OtaProtocol.Event.Resync).expected)

        val done = byteArrayOf(OtaProtocol.EVT_DONE.toByte(), 0)
        assertEquals(0, (OtaProtocol.parseEvent(done) as OtaProtocol.Event.Done).status)

        val err = byteArrayOf(OtaProtocol.EVT_ERROR.toByte(), 0x06)
        assertEquals(0x06, (OtaProtocol.parseEvent(err) as OtaProtocol.Event.Error).code)
        assertNotNull(OtaProtocol.parseEvent(err))
        assertNull(OtaProtocol.parseEvent(byteArrayOf(0x7F)))
    }

    @Test
    fun errorName_isHumanReadable() {
        assertTrue(OtaProtocol.errorName(0x01).contains("设备忙"))
        assertTrue(OtaProtocol.errorName(0x03).contains("电量"))
        assertTrue(OtaProtocol.errorName(0x07).contains("型号"))
        assertTrue(OtaProtocol.errorName(0x09).contains("MTU"))
    }
}