package com.vibekey.f3.core.protocol

class ProtocolException(message: String) : Exception(message)

data class DeviceInfo(
    val model: String,
    val firmware: String,
    val batteryPercent: Int?,
    val activeSlot: Int?,
    val raw: String,
)

object ConfProtocol {
    const val CONF_MAGIC: Int = 0x434F4E46 // "CONF" little-endian on the wire
    const val KEYC_MAGIC: Int = 0x4B455943 // "KEYC"
    const val CMD_READ: Int = 0x01
    const val CMD_WRITE: Int = 0x02
    const val CMD_RESET: Int = 0x03
    const val CMD_LED: Int = 0x04
    const val CMD_INFO: Int = 0x05
    const val CMD_RGB: Int = 0x06
    const val CMD_RGB_CLEAR_ALL: Int = 0x07
    const val CMD_TP_GET: Int = 0x09
    const val CMD_TP_SET: Int = 0x0A
    const val HEADER_SIZE: Int = 8

    /** BLE READ returns the 348-byte storage struct; USB returns 512. */
    const val READ_LEN_CURRENT: Int = 348
    /** Per-card touchpad profile payload blob (key_tp_profile_t). */
    const val TP_PROFILE_LEN: Int = 176
    /** Legacy compact WRITE payload (no custom trajectory tail). */
    const val WRITE_PAYLOAD_LEN_LEGACY: Int = 330
    /** Full WRITE payload including payload[330..493] custom trajectory tail. */
    const val WRITE_PAYLOAD_LEN_CURRENT: Int = 494
    const val WRITE_FRAME_LEN_CURRENT: Int = HEADER_SIZE + WRITE_PAYLOAD_LEN_CURRENT // 502
    const val MIN_ATT_MTU: Int = 351
    /* 12-28: 0..6=C1/C2/C3/L1/L2/L3/EC 参数卡; 7..14=EC 各动作块独立自定义轨迹卡 */
    const val TP_CARD_COUNT: Int = 15

    fun buildFrame(cmd: Int, slot: Int, payload: ByteArray = ByteArray(0)): ByteArray {
        val out = ByteArray(HEADER_SIZE + payload.size)
        putU32LE(out, 0, CONF_MAGIC)
        out[4] = (cmd and 0xFF).toByte()
        out[5] = (slot and 0xFF).toByte()
        putU16LE(out, 6, payload.size)
        payload.copyInto(out, HEADER_SIZE)
        return out
    }

    fun buildReadFrame(slot: Int): ByteArray = buildFrame(CMD_READ, slot)
    fun buildWriteFrame(slot: Int, payload: ByteArray): ByteArray = buildFrame(CMD_WRITE, slot, payload)
    fun buildResetFrame(slot: Int): ByteArray = buildFrame(CMD_RESET, slot)
    fun buildInfoFrame(): ByteArray = buildFrame(CMD_INFO, 0)
    fun buildTpGetFrame(slot: Int, card: Int): ByteArray =
        buildFrame(CMD_TP_GET, slot, byteArrayOf((card and 0xFF).toByte()))

    /** payload = [card][176-byte key_tp_profile_t]. */
    fun buildTpSetFrame(slot: Int, payload: ByteArray): ByteArray = buildFrame(CMD_TP_SET, slot, payload)

    fun parseStatus(response: ByteArray): Int =
        if (response.isEmpty()) -1 else response[0].toInt() and 0xFF

    fun parseInfo(response: ByteArray): DeviceInfo {
        val text = response.decodeToString()
            .substringBefore('\u0000')
            .trim()
        if (text.isEmpty()) throw ProtocolException("设备信息为空")
        val parts = text.split('|')
        if (parts.size < 3 || parts[0].isBlank()) {
            throw ProtocolException("设备信息格式异常：$text")
        }
        val battery = parts.getOrNull(2)?.trim()?.toIntOrNull()
            ?.takeIf { it in 0..100 }
        // Firmware INFO reports 1~3 for Bluetooth slots and 4 for the independent USB slot.
        val slot = parts.getOrNull(3)?.trim()?.toIntOrNull()
            ?.takeIf { it in 1..4 }
        return DeviceInfo(
            model = parts[0].trim(),
            firmware = parts[1].trim(),
            batteryPercent = battery,
            activeSlot = slot,
            raw = text,
        )
    }

    fun readU16LE(buf: ByteArray, offset: Int): Int {
        require(offset >= 0 && offset + 2 <= buf.size) { "u16 out of bounds" }
        return (buf[offset].toInt() and 0xFF) or ((buf[offset + 1].toInt() and 0xFF) shl 8)
    }

    fun readU32LE(buf: ByteArray, offset: Int): Int {
        require(offset >= 0 && offset + 4 <= buf.size) { "u32 out of bounds" }
        return (buf[offset].toInt() and 0xFF) or
            ((buf[offset + 1].toInt() and 0xFF) shl 8) or
            ((buf[offset + 2].toInt() and 0xFF) shl 16) or
            ((buf[offset + 3].toInt() and 0xFF) shl 24)
    }

    fun putU16LE(buf: ByteArray, offset: Int, value: Int) {
        buf[offset] = (value and 0xFF).toByte()
        buf[offset + 1] = ((value ushr 8) and 0xFF).toByte()
    }

    fun putU32LE(buf: ByteArray, offset: Int, value: Int) {
        buf[offset] = (value and 0xFF).toByte()
        buf[offset + 1] = ((value ushr 8) and 0xFF).toByte()
        buf[offset + 2] = ((value ushr 16) and 0xFF).toByte()
        buf[offset + 3] = ((value ushr 24) and 0xFF).toByte()
    }
}