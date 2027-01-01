package com.vibekey.f3.core.protocol

import org.junit.Assert.assertEquals
import org.junit.Assert.assertNull
import org.junit.Assert.assertThrows
import org.junit.Test

class ConfProtocolTest {
    @Test
    fun readFrame_headerMatchesConfMagicCmdSlotAndZeroLength() {
        val frame = ConfProtocol.buildReadFrame(2)
        assertEquals(8, frame.size)
        assertEquals(ConfProtocol.CONF_MAGIC, ConfProtocol.readU32LE(frame, 0))
        assertEquals(ConfProtocol.CMD_READ, frame[4].toInt())
        assertEquals(2, frame[5].toInt())
        assertEquals(0, ConfProtocol.readU16LE(frame, 6))
    }

    @Test
    fun writeFrame_embedsPayloadAndLength() {
        val payload = ByteArray(ConfProtocol.WRITE_PAYLOAD_LEN_CURRENT) { 0x5A }
        val frame = ConfProtocol.buildWriteFrame(1, payload)
        assertEquals(502, frame.size)
        assertEquals(ConfProtocol.WRITE_FRAME_LEN_CURRENT, frame.size)
        assertEquals(ConfProtocol.CMD_WRITE, frame[4].toInt())
        assertEquals(1, frame[5].toInt())
        assertEquals(494, ConfProtocol.readU16LE(frame, 6))
        assertEquals(0x5A, frame[8].toInt() and 0xFF)
        assertEquals(0x5A, frame.last().toInt() and 0xFF)
    }

    @Test
    fun tpFrames_useCardByteAndSetPayloadLength() {
        val get = ConfProtocol.buildTpGetFrame(2, 6)
        assertEquals(ConfProtocol.CMD_TP_GET, get[4].toInt())
        assertEquals(2, get[5].toInt())
        assertEquals(1, ConfProtocol.readU16LE(get, 6))
        assertEquals(6, get[8].toInt())

        val payload = ByteArray(177)
        val set = ConfProtocol.buildTpSetFrame(1, payload)
        assertEquals(ConfProtocol.CMD_TP_SET, set[4].toInt())
        assertEquals(177, ConfProtocol.readU16LE(set, 6))
        assertEquals(185, set.size)
    }

    @Test
    fun infoFrame_usesSlotZeroAndInfoCommand() {
        val frame = ConfProtocol.buildInfoFrame()
        assertEquals(ConfProtocol.CMD_INFO, frame[4].toInt())
        assertEquals(0, frame[5].toInt())
        assertEquals(0, ConfProtocol.readU16LE(frame, 6))
    }

    @Test
    fun parseInfo_parsesCurrentFirmwareReply() {
        val info = ConfProtocol.parseInfo("VibeKey-F3|1.3.41|85|2\n".encodeToByteArray())
        assertEquals("VibeKey-F3", info.model)
        assertEquals("1.3.41", info.firmware)
        assertEquals(85, info.batteryPercent)
        assertEquals(2, info.activeSlot)
    }

    @Test
    fun parseInfo_acceptsUsbFourthSlot() {
        val info = ConfProtocol.parseInfo("VibeKey-F3|1.4.10|88|4\n".encodeToByteArray())
        assertEquals(4, info.activeSlot)
    }

    @Test
    fun parseInfo_unknownBatteryAndInvalidSlotBecomeNull() {
        val info = ConfProtocol.parseInfo("VibeKey-F3|1.3.41|255|9\n".encodeToByteArray())
        assertEquals("VibeKey-F3", info.model)
        assertNull(info.batteryPercent)
        assertNull(info.activeSlot)
    }

    @Test
    fun parseInfo_rejectsMalformedReply() {
        assertThrows(ProtocolException::class.java) {
            ConfProtocol.parseInfo("broken\n".encodeToByteArray())
        }
        assertThrows(ProtocolException::class.java) {
            ConfProtocol.parseInfo(ByteArray(0))
        }
    }

    @Test
    fun parseStatus_returnsFirstByteOrMinusOne() {
        assertEquals(0, ConfProtocol.parseStatus(byteArrayOf(0x00)))
        assertEquals(2, ConfProtocol.parseStatus(byteArrayOf(0x02, 0x7F)))
        assertEquals(-1, ConfProtocol.parseStatus(ByteArray(0)))
    }
}