package com.vibekey.f3.core.ota

import com.vibekey.f3.core.protocol.ConfProtocol
import java.util.zip.CRC32

/** BLE OTA over GATT 0xFF10 (control 0xFF11 / data 0xFF12), mirroring web js/22-ota-ble.js. */
object OtaProtocol {
    const val CMD_START = 0x01
    const val CMD_ABORT = 0x02
    const val CMD_GET_STATE = 0x03

    const val EVT_ACK = 0x81
    const val EVT_CREDIT = 0x82
    const val EVT_RESYNC = 0x83
    const val EVT_DONE = 0x84
    const val EVT_ERROR = 0x8F

    /** DFU region limit used by the web/desktop tools (body + 8-byte header + 4-byte CRC). */
    const val REGION_LIMIT = 0x580000
    const val MODEL_TAG = "VIBEKEYF3-FWIMG-7F3A9C21"

    sealed interface Event {
        data class Ack(val status: Int, val offset: Int, val windowEnd: Int, val chunkMax: Int) : Event
        data class Credit(val acked: Int, val windowEnd: Int, val state: Int) : Event
        data class Resync(val expected: Int) : Event
        data class Done(val status: Int) : Event
        data class Error(val code: Int) : Event
    }

    fun buildStart(bodySize: Int, bodyCrc32: Int): ByteArray {
        val out = ByteArray(9)
        out[0] = CMD_START.toByte()
        ConfProtocol.putU32LE(out, 1, bodySize)
        ConfProtocol.putU32LE(out, 5, bodyCrc32)
        return out
    }

    fun buildDataFrame(stream: ByteArray, offset: Int, length: Int): ByteArray {
        val out = ByteArray(4 + length)
        ConfProtocol.putU32LE(out, 0, offset)
        stream.copyInto(out, 4, offset, offset + length)
        return out
    }

    /** Firmware stream = body + trailing CRC32(body) little-endian (4 bytes). */
    fun buildStream(body: ByteArray): Pair<ByteArray, Int> {
        val crc = CRC32().apply { update(body) }.value.toInt()
        val out = ByteArray(body.size + 4)
        body.copyInto(out, 0, 0, body.size)
        ConfProtocol.putU32LE(out, body.size, crc)
        return out to crc
    }

    fun parseEvent(ev: ByteArray): Event? {
        if (ev.isEmpty()) return null
        return when (ev[0].toInt() and 0xFF) {
            EVT_ACK -> if (ev.size >= 12) {
                Event.Ack(
                    status = ev[1].toInt() and 0xFF,
                    offset = ConfProtocol.readU32LE(ev, 2),
                    windowEnd = ConfProtocol.readU32LE(ev, 6),
                    chunkMax = ConfProtocol.readU16LE(ev, 10),
                )
            } else null
            EVT_CREDIT -> if (ev.size >= 10) {
                Event.Credit(
                    acked = ConfProtocol.readU32LE(ev, 1),
                    windowEnd = ConfProtocol.readU32LE(ev, 5),
                    state = ev[9].toInt() and 0xFF,
                )
            } else null
            EVT_RESYNC -> if (ev.size >= 5) {
                Event.Resync(ConfProtocol.readU32LE(ev, 1))
            } else null
            EVT_DONE -> if (ev.size >= 2) Event.Done(ev[1].toInt() and 0xFF) else null
            EVT_ERROR -> if (ev.size >= 2) Event.Error(ev[1].toInt() and 0xFF) else null
            else -> null
        }
    }

    fun errorName(code: Int): String = when (code) {
        0x00 -> "成功"
        0x01 -> "设备忙（USB 升级进行中或 flash 正忙）"
        0x02 -> "固件大小非法"
        0x03 -> "设备电量低于 20%"
        0x04 -> "蓝牙链路未加密，请先配对设备"
        0x05 -> "flash 擦写失败"
        0x06 -> "固件 CRC 校验失败"
        0x07 -> "固件型号不匹配"
        0x08 -> "升级会话空闲超时"
        0x09 -> "蓝牙 MTU 过小"
        0x0A -> "数据流协议错误"
        else -> "未知错误（0x%02X）".format(code)
    }

    /** Mirrors web isFwValidImage + containsModelTag + OTA_REGION_LIMIT preflight. */
    fun validateFirmware(body: ByteArray): String? {
        if (body.isEmpty()) return "固件文件为空"
        if (body.size + 12 > REGION_LIMIT) return "固件过大，超过 OTA 分区上限"
        if (body.size < 8) return "固件文件过小，不是有效固件"
        val sp = ConfProtocol.readU32LE(body, 0)
        if (sp < 0x20000000 || sp >= 0x30000000) {
            return "所选文件不是有效的固件镜像（向量表校验失败），请选择正确的 .bin 固件"
        }
        val reset = ConfProtocol.readU32LE(body, 4) and 0xFFFFFFFE.toInt()
        if (reset < 0x12000000 || reset > 0x13FFFFFF) {
            return "所选文件不是有效的固件镜像（向量表校验失败），请选择正确的 .bin 固件"
        }
        if (!containsModelTag(body)) {
            return "固件文件不含 VibeKey-F3 型号标识，可能不是本设备固件"
        }
        return null
    }

    private fun containsModelTag(data: ByteArray): Boolean {
        val tag = MODEL_TAG.toByteArray(Charsets.US_ASCII)
        if (tag.isEmpty() || data.size < tag.size) return false
        val limit = data.size - tag.size
        outer@ for (i in 0..limit) {
            for (j in tag.indices) {
                if (data[i + j] != tag[j]) continue@outer
            }
            return true
        }
        return false
    }
}