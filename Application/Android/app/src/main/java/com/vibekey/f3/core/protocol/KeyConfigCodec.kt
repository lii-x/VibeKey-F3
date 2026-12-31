package com.vibekey.f3.core.protocol

import com.vibekey.f3.core.model.KeyAction
import com.vibekey.f3.core.model.KeyBlock
import com.vibekey.f3.core.model.KeyConfig
import com.vibekey.f3.core.model.TpProfile

/**
 * Codec for the current VibeKey-F3 key configuration.
 *
 * READ returns the in-memory key_config_storage_t layout (348 bytes, with padding).
 * WRITE expects the compact payload layout (330 bytes, no padding). The two layouts are
 * intentionally kept separate here; do not "round-trip" READ bytes straight into WRITE.
 */
object KeyConfigCodec {
    private const val READ_MIN_LEN = 8
    private const val WRITE_PAYLOAD_LEN = ConfProtocol.WRITE_PAYLOAD_LEN_CURRENT

    fun parseRead(resp: ByteArray): KeyConfig {
        val len = resp.size
        if (len < READ_MIN_LEN) throw ProtocolException("配置回包过短（$len 字节）")
        val magic = ConfProtocol.readU32LE(resp, 0)
        if (magic != ConfProtocol.KEYC_MAGIC) {
            throw ProtocolException("配置回包魔数错误：0x%08X".format(magic))
        }

        val cfg = KeyConfig.default()
        cfg.rawLen = len
        val has = { n: Int -> len >= n }
        val u8 = { off: Int -> resp[off].toInt() and 0xFF }
        val u16 = { off: Int -> ConfProtocol.readU16LE(resp, off) }

        val numKeys = (u8(5).takeIf { it != 0 } ?: 3).coerceAtMost(3)
        // Firmware / desktop getters clamp erased (0xFF) or out-of-range values to defaults;
        // normalize on parse so a stale flash value never trips validation or gets written back.
        if (has(7)) cfg.airMouseMode = u8(6).takeIf { it in 0..2 } ?: 1
        if (has(8)) cfg.airMouseSpeed = u8(7).takeIf { it in 0..2 } ?: 1

        for (i in 0 until numKeys) {
            val off = 8 + i * 9
            if (off + 9 <= len) cfg.keys[i] = readBlock(resp, off)
        }

        if (has(38)) {
            val sm = u16(36)
            cfg.sleepMin = if (sm == 0xFFFF) 45 else sm
        }
        if (has(39)) cfg.airMouseDir = u8(38).takeIf { it in 0..3 } ?: 0
        if (has(41)) {
            cfg.shakeEnabled = u8(39) == 1
            cfg.shakeSens = u8(40).takeIf { it in 0..2 } ?: 1
        }
        if (has(50)) cfg.shakeKey = readBlock(resp, 41)

        // Storage layout order is L2, L3, L1; model order is L1, L2, L3.
        if (has(59)) cfg.lKey[1] = readBlock(resp, 50)
        if (has(68)) cfg.lKey[2] = readBlock(resp, 59)
        if (has(77)) cfg.lKey[0] = readBlock(resp, 68)

        if (has(86)) cfg.ecCw = readBlock(resp, 77)
        if (has(95)) cfg.ecPress = readBlock(resp, 86)
        if (has(104)) cfg.ecCcw = readBlock(resp, 95)

        if (has(113)) cfg.cDbl[0] = readBlock(resp, 104)
        if (has(122)) cfg.cLng[0] = readBlock(resp, 113)
        if (has(131)) cfg.cDbl[1] = readBlock(resp, 122)
        if (has(140)) cfg.cLng[1] = readBlock(resp, 131)
        if (has(149)) cfg.cDbl[2] = readBlock(resp, 140)
        if (has(158)) cfg.cLng[2] = readBlock(resp, 149)

        if (has(161)) cfg.cMode[0] = u8(160)
        if (has(162)) cfg.cMode[1] = u8(161)
        if (has(163)) cfg.cMode[2] = u8(162)

        if (has(173)) cfg.cTap[0] = readBlock(resp, 164)
        if (has(182)) cfg.cTap[1] = readBlock(resp, 173)
        if (has(191)) cfg.cTap[2] = readBlock(resp, 182)

        if (has(193)) cfg.lMode[0] = u8(192)
        if (has(194)) cfg.lMode[1] = u8(193)
        if (has(195)) cfg.lMode[2] = u8(194)

        if (has(204)) cfg.lDbl[0] = readBlock(resp, 195)
        if (has(213)) cfg.lLng[0] = readBlock(resp, 204)
        if (has(222)) cfg.lDbl[1] = readBlock(resp, 213)
        if (has(231)) cfg.lLng[1] = readBlock(resp, 222)
        if (has(240)) cfg.lDbl[2] = readBlock(resp, 231)
        if (has(249)) cfg.lLng[2] = readBlock(resp, 240)

        if (has(258)) cfg.lTap[0] = readBlock(resp, 249)
        if (has(267)) cfg.lTap[1] = readBlock(resp, 258)
        if (has(276)) cfg.lTap[2] = readBlock(resp, 267)

        if (has(277)) cfg.ecPressMode = u8(276)
        if (has(286)) cfg.ecPressDbl = readBlock(resp, 277)
        if (has(295)) cfg.ecPressLng = readBlock(resp, 286)
        if (has(304)) cfg.ecPressTap = readBlock(resp, 295)

        if (has(313)) cfg.ecCwPress = readBlock(resp, 304)
        if (has(322)) cfg.ecCcwPress = readBlock(resp, 313)

        if (has(325)) cfg.hidTransport = if (u8(324) == 0) 0 else 1
        if (has(329)) {
            val f = u8(328)
            cfg.btEnFlags = if (f <= 3) f else 3
        }

        if (has(333)) cfg.tpEnabled = if (u8(332) == 0) 0 else 1
        if (has(334)) cfg.tpTravelPct = inRangeOr(u8(333), 10, 80, 45)
        if (has(335)) cfg.tpStartPct = inRangeOr(u8(334), 50, 90, 75)
        if (has(336)) cfg.tpStepMs = inRangeOr(u8(335), 4, 50, 10)
        if (has(338)) cfg.tpDurationMs = inRangeOr(u16(336), 60, 1000, 200)
        if (has(340)) cfg.tpTapMs = inRangeOr(u16(338), 20, 400, 60)
        if (has(342)) cfg.tpCooldownMs = inRangeOr(u16(340), 0, 2000, 120)
        if (has(344)) cfg.tpHoldMs = inRangeOr(u16(342), 0, 200, 20)
        if (has(345)) cfg.hidMode = if (u8(344) == 1) 1 else 0

        // Legacy whole-slot custom trajectory @348..511 — only present on 512-byte USB reads.
        if (has(349)) {
            val cnt = u8(348)
            cfg.tpCustomCount = if (cnt <= 40) cnt else 0
        }
        if (has(350)) cfg.tpCustomIntervalMs = inRangeOr(u8(349), 4, 100, 10)
        if (has(512) && cfg.tpCustomCount > 0) {
            val pts = ArrayList<Int>(cfg.tpCustomCount * 2)
            for (i in 0 until cfg.tpCustomCount * 2) pts.add(u16(352 + i * 2))
            cfg.tpCustomPts.clear()
            cfg.tpCustomPts.addAll(pts)
        }
        return cfg
    }

    /** Parses one 176-byte key_tp_profile_t returned by CMD_TP_GET (0x09). */
    fun parseTpProfile(resp: ByteArray): TpProfile {
        if (resp.size < ConfProtocol.TP_PROFILE_LEN) {
            throw ProtocolException("触摸板参数回包过短（${resp.size} 字节）")
        }
        val u8 = { off: Int -> resp[off].toInt() and 0xFF }
        val u16 = { off: Int -> ConfProtocol.readU16LE(resp, off) }
        val cntRaw = u8(12)
        val cnt = if (cntRaw <= 40) cntRaw else 0
        val pts = ArrayList<Int>(cnt * 2)
        for (i in 0 until cnt * 2) pts.add(u16(16 + i * 2))
        return TpProfile(
            enabled = u8(0) != 0,
            travelPct = inRangeOr(u8(1), 10, 80, 45),
            startPct = inRangeOr(u8(2), 50, 90, 75),
            stepMs = inRangeOr(u8(3), 4, 50, 10),
            durationMs = inRangeOr(u16(4), 60, 1000, 200),
            tapMs = inRangeOr(u16(6), 20, 400, 60),
            cooldownMs = inRangeOr(u16(8), 0, 2000, 120),
            holdMs = inRangeOr(u16(10), 0, 200, 20),
            customCount = cnt,
            customIntervalMs = inRangeOr(u8(13), 4, 100, 10),
            customPts = pts,
        )
    }

    /** Builds the 177-byte CMD_TP_SET payload: [card][176-byte profile] (web writeTpProfiles). */
    fun buildTpSetPayload(card: Int, p: TpProfile): ByteArray {
        val payload = ByteArray(1 + ConfProtocol.TP_PROFILE_LEN)
        payload[0] = (card.coerceIn(0, 6) and 0xFF).toByte()
        payload[1] = 1 // enabled is always written as 1, matching the web tool
        payload[2] = clamp(p.travelPct, 10, 80, 45).toByte()
        payload[3] = clamp(p.startPct, 50, 90, 75).toByte()
        payload[4] = clamp(p.stepMs, 4, 50, 10).toByte()
        ConfProtocol.putU16LE(payload, 5, clamp(p.durationMs, 60, 1000, 200))
        ConfProtocol.putU16LE(payload, 7, clamp(p.tapMs, 20, 400, 60))
        ConfProtocol.putU16LE(payload, 9, clamp(p.cooldownMs, 0, 2000, 120))
        ConfProtocol.putU16LE(payload, 11, clamp(p.holdMs, 0, 200, 20))
        val pts = p.customPts
        val cnt = p.customCount.coerceIn(0, 40).coerceAtMost(pts.size / 2)
        val iv = if (p.customIntervalMs in 4..100) p.customIntervalMs else 10
        payload[13] = cnt.toByte()
        payload[14] = iv.toByte()
        payload[15] = 0xA5.toByte()
        payload[16] = 0
        for (i in 0 until cnt) {
            val x = pts[i * 2].coerceIn(0, 32767)
            val y = pts[i * 2 + 1].coerceIn(0, 32767)
            ConfProtocol.putU16LE(payload, 17 + i * 4, x)
            ConfProtocol.putU16LE(payload, 19 + i * 4, y)
        }
        return payload
    }

    /**
     * Builds the compact WRITE payload. Emits the full 494-byte layout: 330 bytes of bindings
     * and shared touchpad params plus payload[330..493] for the legacy custom trajectory.
     * Older firmware ignores bytes past its own length checks; Android's BLE client trims back
     * to 330 bytes when the negotiated MTU cannot carry the 502-byte frame.
     */
    fun buildWritePayload(cfg: KeyConfig): ByteArray {
        val p = ByteArray(WRITE_PAYLOAD_LEN)
        p[0] = (cfg.airMouseMode and 0xFF).toByte()
        p[1] = (cfg.airMouseSpeed and 0xFF).toByte()

        for (i in 0..2) putKeyBlock(p, 2 + i * 9, cfg.keys[i])

        val sm = when {
            cfg.sleepMin < 0 -> 0
            cfg.sleepMin > 240 -> 240
            cfg.sleepMin in 1..44 -> 45
            else -> cfg.sleepMin
        }
        ConfProtocol.putU16LE(p, 29, sm)

        p[31] = (cfg.airMouseDir and 0xFF).toByte()
        p[32] = if (cfg.shakeEnabled) 1 else 0
        p[33] = (cfg.shakeSens and 0xFF).toByte()
        putKeyBlock(p, 34, cfg.shakeKey)

        putKeyBlock(p, 43, cfg.lKey[1])
        putKeyBlock(p, 52, cfg.lKey[2])
        putKeyBlock(p, 61, cfg.lKey[0])
        putKeyBlock(p, 70, cfg.ecCw)
        putKeyBlock(p, 79, cfg.ecPress)
        putKeyBlock(p, 88, cfg.ecCcw)

        putKeyBlock(p, 97, cfg.cDbl[0])
        putKeyBlock(p, 106, cfg.cLng[0])
        putKeyBlock(p, 115, cfg.cDbl[1])
        putKeyBlock(p, 124, cfg.cLng[1])
        putKeyBlock(p, 133, cfg.cDbl[2])
        putKeyBlock(p, 142, cfg.cLng[2])

        p[153] = (cfg.cMode[0] and 0xFF).toByte()
        p[154] = (cfg.cMode[1] and 0xFF).toByte()
        p[155] = (cfg.cMode[2] and 0xFF).toByte()

        putKeyBlock(p, 157, cfg.cTap[0])
        putKeyBlock(p, 166, cfg.cTap[1])
        putKeyBlock(p, 175, cfg.cTap[2])

        p[185] = (cfg.lMode[0] and 0xFF).toByte()
        p[186] = (cfg.lMode[1] and 0xFF).toByte()
        p[187] = (cfg.lMode[2] and 0xFF).toByte()

        putKeyBlock(p, 188, cfg.lDbl[0])
        putKeyBlock(p, 197, cfg.lLng[0])
        putKeyBlock(p, 206, cfg.lDbl[1])
        putKeyBlock(p, 215, cfg.lLng[1])
        putKeyBlock(p, 224, cfg.lDbl[2])
        putKeyBlock(p, 233, cfg.lLng[2])

        putKeyBlock(p, 242, cfg.lTap[0])
        putKeyBlock(p, 251, cfg.lTap[1])
        putKeyBlock(p, 260, cfg.lTap[2])

        p[269] = (cfg.ecPressMode and 0xFF).toByte()
        putKeyBlock(p, 270, cfg.ecPressDbl)
        putKeyBlock(p, 279, cfg.ecPressLng)
        putKeyBlock(p, 288, cfg.ecPressTap)

        putKeyBlock(p, 297, cfg.ecCwPress)
        putKeyBlock(p, 306, cfg.ecCcwPress)

        p[315] = (cfg.hidTransport and 0xFF).toByte()
        p[316] = (cfg.btEnFlags and 0xFF).toByte()

        p[317] = if (cfg.tpEnabled != 0) 1 else 0
        p[318] = clamp(cfg.tpTravelPct, 10, 80, 45).toByte()
        p[319] = clamp(cfg.tpStartPct, 50, 90, 75).toByte()
        p[320] = clamp(cfg.tpStepMs, 4, 50, 10).toByte()
        ConfProtocol.putU16LE(p, 321, clamp(cfg.tpDurationMs, 60, 1000, 200))
        ConfProtocol.putU16LE(p, 323, clamp(cfg.tpTapMs, 20, 400, 60))
        ConfProtocol.putU16LE(p, 325, clamp(cfg.tpCooldownMs, 0, 2000, 120))
        ConfProtocol.putU16LE(p, 327, clamp(cfg.tpHoldMs, 0, 200, 20))
        p[329] = if (cfg.hidMode == 1) 1 else 0

        // 330..493: legacy whole-slot custom trajectory (firmware parses this when data_len >= 494).
        val pts = cfg.tpCustomPts
        val cnt = cfg.tpCustomCount.coerceIn(0, 40).coerceAtMost(pts.size / 2)
        val iv = if (cfg.tpCustomIntervalMs in 4..100) cfg.tpCustomIntervalMs else 10
        p[330] = cnt.toByte()
        p[331] = iv.toByte()
        p[332] = 0
        p[333] = 0
        for (i in 0 until cnt) {
            val x = pts[i * 2].coerceIn(0, 32767)
            val y = pts[i * 2 + 1].coerceIn(0, 32767)
            ConfProtocol.putU16LE(p, 334 + i * 4, x)
            ConfProtocol.putU16LE(p, 336 + i * 4, y)
        }
        return p
    }

    fun semanticDiff(expected: KeyConfig, actual: KeyConfig): List<String> {
        val diffs = ArrayList<String>()
        fun scalar(label: String, a: Any?, b: Any?) {
            if (a != b) diffs.add("$label 不一致")
        }
        scalar("air_mouse_mode", expected.airMouseMode, actual.airMouseMode)
        scalar("air_mouse_speed", expected.airMouseSpeed, actual.airMouseSpeed)
        scalar("air_mouse_dir", expected.airMouseDir, actual.airMouseDir)
        scalar("sleep_min", expected.sleepMin, actual.sleepMin)
        scalar("shake_enabled", expected.shakeEnabled, actual.shakeEnabled)
        scalar("shake_sens", expected.shakeSens, actual.shakeSens)

        fun block(label: String, a: KeyBlock, b: KeyBlock) {
            if (a != b) diffs.add("$label 键值不一致")
        }
        block("摇一摇", expected.shakeKey, actual.shakeKey)
        for (i in 0..2) {
            block("C${i + 1} 主键", expected.keys[i], actual.keys[i])
            block("C${i + 1} 手势单击", expected.cTap[i], actual.cTap[i])
            block("C${i + 1} 手势双击", expected.cDbl[i], actual.cDbl[i])
            block("C${i + 1} 手势长按", expected.cLng[i], actual.cLng[i])
            scalar("C${i + 1} 模式", expected.cMode[i], actual.cMode[i])
            block("L${i + 1} 主键", expected.lKey[i], actual.lKey[i])
            block("L${i + 1} 手势单击", expected.lTap[i], actual.lTap[i])
            block("L${i + 1} 手势双击", expected.lDbl[i], actual.lDbl[i])
            block("L${i + 1} 手势长按", expected.lLng[i], actual.lLng[i])
            scalar("L${i + 1} 模式", expected.lMode[i], actual.lMode[i])
        }
        block("EC 正转", expected.ecCw, actual.ecCw)
        block("EC 反转", expected.ecCcw, actual.ecCcw)
        block("EC 按下", expected.ecPress, actual.ecPress)
        block("EC 按下单击", expected.ecPressTap, actual.ecPressTap)
        block("EC 按下双击", expected.ecPressDbl, actual.ecPressDbl)
        block("EC 按下长按", expected.ecPressLng, actual.ecPressLng)
        block("EC 按压滚动上", expected.ecCwPress, actual.ecCwPress)
        block("EC 按压滚动下", expected.ecCcwPress, actual.ecCcwPress)
        scalar("EC 按下模式", expected.ecPressMode, actual.ecPressMode)

        scalar("hid_transport", expected.hidTransport, actual.hidTransport)
        scalar("bt_en_flags", expected.btEnFlags, actual.btEnFlags)
        scalar("tp_enabled", expected.tpEnabled, actual.tpEnabled)
        scalar("tp_travel_pct", expected.tpTravelPct, actual.tpTravelPct)
        scalar("tp_start_pct", expected.tpStartPct, actual.tpStartPct)
        scalar("tp_step_ms", expected.tpStepMs, actual.tpStepMs)
        scalar("tp_duration_ms", expected.tpDurationMs, actual.tpDurationMs)
        scalar("tp_tap_ms", expected.tpTapMs, actual.tpTapMs)
        scalar("tp_cooldown_ms", expected.tpCooldownMs, actual.tpCooldownMs)
        scalar("tp_hold_ms", expected.tpHoldMs, actual.tpHoldMs)
        scalar("hid_mode", expected.hidMode, actual.hidMode)
        for (i in 0 until ConfProtocol.TP_CARD_COUNT) {
            if (expected.tpProfiles[i] != actual.tpProfiles[i]) {
                diffs.add("${com.vibekey.f3.core.model.TP_CARD_LABELS[i]} 触摸板参数不一致")
            }
        }
        return diffs
    }

    private fun readBlock(buf: ByteArray, off: Int): KeyBlock {
        val rgb = ((buf[off + 5].toInt() and 0xFF) shl 16) or
            ((buf[off + 6].toInt() and 0xFF) shl 8) or
            (buf[off + 7].toInt() and 0xFF)
        return KeyBlock(
            action = KeyAction.fromWire(buf[off].toInt() and 0xFF),
            modifier = buf[off + 1].toInt() and 0xFF,
            keycode = buf[off + 2].toInt() and 0xFF,
            rgbEnabled = (buf[off + 4].toInt() and 0xFF) != 0,
            rgbColor = rgb,
            rgbBrightness = buf[off + 8].toInt() and 0xFF,
        )
    }

    private fun putKeyBlock(buf: ByteArray, off: Int, k: KeyBlock) {
        buf[off] = k.action.wire.toByte()
        buf[off + 1] = (k.modifier and 0xFF).toByte()
        buf[off + 2] = (k.keycode and 0xFF).toByte()
        buf[off + 3] = 0
        buf[off + 4] = if (k.rgbEnabled) 1 else 0
        buf[off + 5] = ((k.rgbColor ushr 16) and 0xFF).toByte()
        buf[off + 6] = ((k.rgbColor ushr 8) and 0xFF).toByte()
        buf[off + 7] = (k.rgbColor and 0xFF).toByte()
        buf[off + 8] = (k.rgbBrightness and 0xFF).toByte()
    }

    private fun inRangeOr(value: Int, lo: Int, hi: Int, def: Int): Int =
        if (value in lo..hi) value else def

    private fun clamp(value: Int, lo: Int, hi: Int, def: Int): Int =
        if (value in lo..hi) value else def
}