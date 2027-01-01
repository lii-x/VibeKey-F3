package com.vibekey.f3.core.protocol

import com.vibekey.f3.core.model.KeyAction
import com.vibekey.f3.core.model.KeyBlock
import com.vibekey.f3.core.model.KeyConfig
import com.vibekey.f3.core.model.TpProfile
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertThrows
import org.junit.Assert.assertTrue
import org.junit.Test

class KeyConfigCodecTest {
    @Test
    fun parseRead_mapsCurrentStorageLayoutFields() {
        val cfg = KeyConfigCodec.parseRead(TestConfigFixtures.sampleReadBuffer())
        assertEquals(348, cfg.rawLen)
        assertEquals(2, cfg.airMouseMode)
        assertEquals(2, cfg.airMouseSpeed)
        assertEquals(60, cfg.sleepMin)
        assertEquals(2, cfg.airMouseDir)
        assertTrue(cfg.shakeEnabled)
        assertEquals(2, cfg.shakeSens)
        assertEquals(KeyAction.KEYBOARD, cfg.shakeKey.action)
        assertEquals(0x41, cfg.shakeKey.keycode)

        assertEquals(KeyAction.KEYBOARD, cfg.keys[0].action)
        assertEquals(0x40, cfg.keys[0].modifier)
        assertEquals(0, cfg.keys[0].keycode)
        assertEquals(0x112233, cfg.keys[0].rgbColor)
        assertEquals(20, cfg.keys[0].rgbBrightness)
        assertTrue(cfg.keys[0].rgbEnabled)
        assertEquals(0x28, cfg.keys[1].keycode)
        assertEquals(0x2A, cfg.keys[2].keycode)

        assertEquals(KeyAction.AIRMOUSE, cfg.lKey[0].action)
        assertEquals(KeyAction.MOUSE, cfg.lKey[1].action)
        assertEquals(1, cfg.lKey[1].keycode)
        assertEquals(2, cfg.lKey[2].keycode)

        assertEquals(5, cfg.ecCw.keycode)
        assertEquals(4, cfg.ecPress.keycode)
        assertEquals(6, cfg.ecCcw.keycode)
        assertEquals(1, cfg.ecPressMode)
        assertEquals(4, cfg.ecPressTap.keycode)
        assertEquals(0x50, cfg.ecCwPress.keycode)
        assertEquals(0x4F, cfg.ecCcwPress.keycode)

        assertEquals(listOf(0, 1, 1), cfg.cMode)
        assertEquals(listOf(1, 0, 0), cfg.lMode)
        assertEquals(0x04, cfg.cDbl[1].modifier)
        assertEquals(0x3A, cfg.cTap[2].keycode)
        assertEquals(0x3B, cfg.lDbl[0].keycode)
        assertEquals(0x3C, cfg.lTap[2].keycode)

        assertEquals(0, cfg.hidTransport)
        assertEquals(3, cfg.btEnFlags)
        assertEquals(1, cfg.tpEnabled)
        assertEquals(50, cfg.tpTravelPct)
        assertEquals(80, cfg.tpStartPct)
        assertEquals(12, cfg.tpStepMs)
        assertEquals(300, cfg.tpDurationMs)
        assertEquals(70, cfg.tpTapMs)
        assertEquals(150, cfg.tpCooldownMs)
        assertEquals(30, cfg.tpHoldMs)
        assertEquals(1, cfg.hidMode)
    }

    @Test
    fun parseRead_shortPacketKeepsUnsupportedTailDefaults() {
        val full = TestConfigFixtures.sampleReadBuffer()
        val short = full.copyOf(50)
        val cfg = KeyConfigCodec.parseRead(short)
        assertEquals(50, cfg.rawLen)
        assertEquals(60, cfg.sleepMin)
        assertEquals(2, cfg.airMouseDir)
        assertTrue(cfg.shakeEnabled)
        // L1 block lives at offset 68 and is absent from a 50-byte reply.
        assertEquals(KeyAction.AIRMOUSE, cfg.lKey[0].action)
        assertEquals(0, cfg.hidMode)
        assertEquals(45, cfg.tpTravelPct)
    }

    @Test
    fun parseRead_rejectsBadMagicAndShortBuffer() {
        val bad = TestConfigFixtures.sampleReadBuffer().also { it[0] = 0 }
        assertThrows(ProtocolException::class.java) { KeyConfigCodec.parseRead(bad) }
        assertThrows(ProtocolException::class.java) { KeyConfigCodec.parseRead(ByteArray(4)) }
    }

    @Test
    fun buildWritePayload_placesBlocksAtCompactOffsets() {
        val cfg = KeyConfig.default()
        cfg.keys[1] = KeyBlock(KeyAction.KEYBOARD, 0x40, 0x00, rgbEnabled = true, rgbColor = 0x112233, rgbBrightness = 20)
        cfg.cMode[1] = 1
        cfg.cTap[0] = KeyBlock(KeyAction.KEYBOARD, 0x00, 0x3B)
        cfg.lMode[2] = 1
        cfg.lTap[1] = KeyBlock(KeyAction.KEYBOARD, 0x00, 0x3C)
        cfg.ecPressDbl = KeyBlock(KeyAction.MOUSE, 0x00, 0x04)
        cfg.ecCwPress = KeyBlock(KeyAction.KEYBOARD, 0x01, 0x2F)
        cfg.hidTransport = 0
        cfg.btEnFlags = 1
        cfg.tpTravelPct = 50
        cfg.tpStartPct = 80
        cfg.tpStepMs = 12
        cfg.tpDurationMs = 300
        cfg.tpTapMs = 70
        cfg.tpCooldownMs = 150
        cfg.tpHoldMs = 30
        cfg.hidMode = 1

        val p = KeyConfigCodec.buildWritePayload(cfg)
        assertEquals(494, p.size)

        // C2 compact offset = 2 + 1*9 = 11
        assertEquals(KeyAction.KEYBOARD.wire, p[11].toInt())
        assertEquals(0x40, p[12].toInt())
        assertEquals(0x00, p[13].toInt())
        assertEquals(1, p[15].toInt())
        assertEquals(0x11, p[16].toInt())
        assertEquals(0x22, p[17].toInt())
        assertEquals(0x33, p[18].toInt())
        assertEquals(20, p[19].toInt())

        // L2 / L3 / L1 order in the compact payload is L2 @43, L3 @52, L1 @61
        assertEquals(KeyAction.MOUSE.wire, p[43].toInt())
        assertEquals(1, p[45].toInt())
        assertEquals(2, p[54].toInt())
        assertEquals(KeyAction.AIRMOUSE.wire, p[61].toInt())

        // EC rotation / press / reverse @70/79/88
        assertEquals(5, p[72].toInt())
        assertEquals(4, p[81].toInt())
        assertEquals(6, p[90].toInt())

        assertEquals(1, p[154].toInt()) // c_mode[1]
        assertEquals(KeyAction.KEYBOARD.wire, p[157].toInt()) // c_tap[0]
        assertEquals(0x3B, p[159].toInt())
        assertEquals(1, p[187].toInt()) // l_mode[2]
        assertEquals(0x3C, p[253].toInt()) // l_tap[1] @251+2
        assertEquals(1, p[269].toInt()) // ec_press_mode
        assertEquals(KeyAction.MOUSE.wire, p[270].toInt()) // ec_press_dbl
        assertEquals(4, p[272].toInt())
        assertEquals(KeyAction.KEYBOARD.wire, p[297].toInt()) // ec_cw_press
        assertEquals(0x01, p[298].toInt())
        assertEquals(0x2F, p[299].toInt())

        assertEquals(0, p[315].toInt())
        assertEquals(1, p[316].toInt())
        assertEquals(1, p[317].toInt())
        assertEquals(50, p[318].toInt())
        assertEquals(80, p[319].toInt())
        assertEquals(12, p[320].toInt())
        assertEquals(300, ConfProtocol.readU16LE(p, 321))
        assertEquals(70, ConfProtocol.readU16LE(p, 323))
        assertEquals(150, ConfProtocol.readU16LE(p, 325))
        assertEquals(30, ConfProtocol.readU16LE(p, 327))
        assertEquals(1, p[329].toInt())
    }

    @Test
    fun buildWritePayload_clampsSleepAndTouchpadFieldsLikeWebTool() {
        val cfg = KeyConfig.default().apply {
            sleepMin = 20
            tpTravelPct = 5
            tpStartPct = 95
            tpStepMs = 99
            tpDurationMs = 20
            tpTapMs = 999
            tpCooldownMs = 5000
            tpHoldMs = 500
        }
        val p = KeyConfigCodec.buildWritePayload(cfg)
        assertEquals(45, ConfProtocol.readU16LE(p, 29))
        assertEquals(45, p[318].toInt())
        assertEquals(75, p[319].toInt())
        assertEquals(10, p[320].toInt())
        assertEquals(200, ConfProtocol.readU16LE(p, 321))
        assertEquals(60, ConfProtocol.readU16LE(p, 323))
        assertEquals(120, ConfProtocol.readU16LE(p, 325))
        assertEquals(20, ConfProtocol.readU16LE(p, 327))
    }

    @Test
    fun parseRead_normalizesErasedAirMouseAndShakeFields() {
        val raw = TestConfigFixtures.sampleReadBuffer().also {
            it[6] = 0xFF.toByte()
            it[7] = 0xFF.toByte()
            it[38] = 0xFF.toByte()
            it[39] = 0xFF.toByte()
            it[40] = 0xFF.toByte()
        }
        val cfg = KeyConfigCodec.parseRead(raw)
        assertEquals(1, cfg.airMouseMode)
        assertEquals(1, cfg.airMouseSpeed)
        assertEquals(0, cfg.airMouseDir)
        assertFalse(cfg.shakeEnabled)
        assertEquals(1, cfg.shakeSens)
        assertTrue(KeyConfigValidator.validate(cfg).isEmpty())
    }

    @Test
    fun buildWritePayload_roundTripsAirMouseTriggerAndSpeed() {
        val cfg = KeyConfig.default().apply {
            airMouseMode = 0
            airMouseSpeed = 2
        }
        val p = KeyConfigCodec.buildWritePayload(cfg)
        assertEquals(0, p[0].toInt())
        assertEquals(2, p[1].toInt())
    }

    @Test
    fun semanticDiff_reportsChangedFieldsAndIgnoresRawLength() {
        val base = KeyConfigCodec.parseRead(TestConfigFixtures.sampleReadBuffer())
        val same = base.deepCopy().apply { rawLen = 123 }
        assertTrue(KeyConfigCodec.semanticDiff(base, same).isEmpty())

        val changed = base.deepCopy().apply {
            keys[0].keycode = 0x3A
            cMode[1] = 0
            hidMode = 0
        }
        val diffs = KeyConfigCodec.semanticDiff(base, changed)
        assertFalse(diffs.isEmpty())
        assertTrue(diffs.any { it.contains("C1 主键") })
        assertTrue(diffs.any { it.contains("C2 模式") })
        assertTrue(diffs.any { it.contains("hid_mode") })
    }

    @Test
    fun buildTpSetPayload_packsProfileAtWebOffsets() {
        val p = TpProfile(
            enabled = false,
            travelPct = 55,
            startPct = 82,
            stepMs = 14,
            durationMs = 320,
            tapMs = 75,
            cooldownMs = 140,
            holdMs = 28,
            customCount = 2,
            customIntervalMs = 18,
            customPts = mutableListOf(100, 200, 32767, 0),
        )
        val payload = KeyConfigCodec.buildTpSetPayload(4, p)
        assertEquals(177, payload.size)
        assertEquals(4, payload[0].toInt())
        assertEquals(1, payload[1].toInt()) // enabled always written as 1
        assertEquals(55, payload[2].toInt())
        assertEquals(82, payload[3].toInt())
        assertEquals(14, payload[4].toInt())
        assertEquals(320, ConfProtocol.readU16LE(payload, 5))
        assertEquals(75, ConfProtocol.readU16LE(payload, 7))
        assertEquals(140, ConfProtocol.readU16LE(payload, 9))
        assertEquals(28, ConfProtocol.readU16LE(payload, 11))
        assertEquals(2, payload[13].toInt())
        assertEquals(18, payload[14].toInt())
        assertEquals(0xA5, payload[15].toInt() and 0xFF)
        assertEquals(0, payload[16].toInt())
        assertEquals(100, ConfProtocol.readU16LE(payload, 17))
        assertEquals(200, ConfProtocol.readU16LE(payload, 19))
        assertEquals(32767, ConfProtocol.readU16LE(payload, 21))
        assertEquals(0, ConfProtocol.readU16LE(payload, 23))

        val parsed = KeyConfigCodec.parseTpProfile(payload.copyOfRange(1, payload.size))
        assertEquals(p.copy(enabled = true), parsed)
    }

    @Test
    fun buildWritePayload_appendsCustomTrajectoryTail() {
        val cfg = KeyConfig.default().apply {
            tpCustomCount = 2
            tpCustomIntervalMs = 16
            tpCustomPts.addAll(listOf(1000, 2000, 32767, 5))
        }
        val p = KeyConfigCodec.buildWritePayload(cfg)
        assertEquals(494, p.size)
        assertEquals(2, p[330].toInt())
        assertEquals(16, p[331].toInt())
        assertEquals(0, p[332].toInt())
        assertEquals(0, p[333].toInt())
        assertEquals(1000, ConfProtocol.readU16LE(p, 334))
        assertEquals(2000, ConfProtocol.readU16LE(p, 336))
        assertEquals(32767, ConfProtocol.readU16LE(p, 338))
        assertEquals(5, ConfProtocol.readU16LE(p, 340))
    }

    @Test
    fun parseRead_512ByteUsbReplyReadsLegacyCustomTrajectory() {
        val raw = ByteArray(512)
        TestConfigFixtures.sampleReadBuffer().copyInto(raw, 0)
        raw[348] = 2
        raw[349] = 14
        ConfProtocol.putU16LE(raw, 352, 500)
        ConfProtocol.putU16LE(raw, 354, 600)
        ConfProtocol.putU16LE(raw, 356, 32767)
        ConfProtocol.putU16LE(raw, 358, 7)
        val cfg = KeyConfigCodec.parseRead(raw)
        assertEquals(2, cfg.tpCustomCount)
        assertEquals(14, cfg.tpCustomIntervalMs)
        assertEquals(listOf(500, 600, 32767, 7), cfg.tpCustomPts)
    }

    @Test
    fun semanticDiff_reportsPerCardTouchpadMismatch() {
        val base = KeyConfig.default()
        val changed = base.deepCopy().apply { tpProfiles[3].durationMs = 500 }
        val diffs = KeyConfigCodec.semanticDiff(base, changed)
        assertTrue(diffs.any { it.contains("L1 触摸板参数不一致") })
    }
}