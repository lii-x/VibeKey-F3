package com.vibekey.f3.core.protocol

/**
 * Synthetic 348-byte READ storage image. Offsets mirror key_config_storage_t in the firmware.
 */
object TestConfigFixtures {
    fun sampleReadBuffer(): ByteArray {
        val b = ByteArray(ConfProtocol.READ_LEN_CURRENT)
        ConfProtocol.putU32LE(b, 0, ConfProtocol.KEYC_MAGIC)
        b[5] = 3
        b[6] = 2
        b[7] = 2

        putBlock(b, 8, 1, 0x40, 0x00, rgbEn = 1, color = 0x112233, bri = 20) // C1 right alt
        putBlock(b, 17, 1, 0x00, 0x28, rgbEn = 1) // C2 enter
        putBlock(b, 26, 1, 0x00, 0x2A, rgbEn = 1) // C3 backspace

        ConfProtocol.putU16LE(b, 36, 60)
        b[38] = 2
        b[39] = 1
        b[40] = 2
        putBlock(b, 41, 1, 0x00, 0x41) // shake F8

        putBlock(b, 50, 2, 0, 1) // L2 mouse left
        putBlock(b, 59, 2, 0, 2) // L3 mouse right
        putBlock(b, 68, 4, 0, 0) // L1 air mouse

        putBlock(b, 77, 2, 0, 5) // EC cw wheel up
        putBlock(b, 86, 2, 0, 4) // EC press middle
        putBlock(b, 95, 2, 0, 6) // EC ccw wheel down

        putBlock(b, 122, 1, 0x04, 0x00) // C2 double = left alt
        putBlock(b, 182, 1, 0x00, 0x3A) // C3 tap = F1

        b[160] = 0
        b[161] = 1
        b[162] = 1

        b[192] = 1
        b[193] = 0
        b[194] = 0
        putBlock(b, 195, 1, 0, 0x3B) // L1 double = F2
        putBlock(b, 267, 1, 0, 0x3C) // L3 tap = F3

        b[276] = 1
        putBlock(b, 295, 2, 0, 4) // EC press tap = middle
        putBlock(b, 304, 1, 0, 0x50)
        putBlock(b, 313, 1, 0, 0x4F)

        b[324] = 0 // BLE HID transport
        b[328] = 3 // both radios enabled

        b[332] = 1
        b[333] = 50
        b[334] = 80
        b[335] = 12
        ConfProtocol.putU16LE(b, 336, 300)
        ConfProtocol.putU16LE(b, 338, 70)
        ConfProtocol.putU16LE(b, 340, 150)
        ConfProtocol.putU16LE(b, 342, 30)
        b[344] = 1 // touchpad HID mode
        return b
    }

    fun putBlock(
        buf: ByteArray,
        off: Int,
        actionWire: Int,
        modifier: Int,
        keycode: Int,
        rgbEn: Int = 0,
        color: Int = 0x20A0FF,
        bri: Int = 15,
    ) {
        buf[off] = actionWire.toByte()
        buf[off + 1] = (modifier and 0xFF).toByte()
        buf[off + 2] = (keycode and 0xFF).toByte()
        buf[off + 3] = 0
        buf[off + 4] = rgbEn.toByte()
        buf[off + 5] = ((color ushr 16) and 0xFF).toByte()
        buf[off + 6] = ((color ushr 8) and 0xFF).toByte()
        buf[off + 7] = (color and 0xFF).toByte()
        buf[off + 8] = (bri and 0xFF).toByte()
    }
}