package com.vibekey.f3.core.model

import com.vibekey.f3.core.model.KeyAction
import com.vibekey.f3.core.model.KeyBlock
import com.vibekey.f3.core.model.KeyConfig
import org.junit.Assert.assertEquals
import org.junit.Assert.assertNotEquals
import org.junit.Assert.assertTrue
import org.junit.Test

class SlotToolbarTest {
    @Test
    fun slotNames_includeUsbFourthSlot_andActiveSlotMapping() {
        assertEquals(listOf(0, 1, 2, 3), SlotToolbar.slotIndices)
        assertEquals("蓝牙1", SlotToolbar.slotName(0))
        assertEquals("蓝牙2", SlotToolbar.slotName(1))
        assertEquals("蓝牙3", SlotToolbar.slotName(2))
        assertEquals("USB", SlotToolbar.slotName(3))
        assertEquals("蓝牙1", SlotToolbar.activeSlotName(1))
        assertEquals("蓝牙3", SlotToolbar.activeSlotName(3))
        assertEquals("USB", SlotToolbar.activeSlotName(4))
        assertEquals("未知", SlotToolbar.activeSlotName(null))
        assertEquals("未知", SlotToolbar.activeSlotName(5))
    }

    @Test
    fun sleepOptionsAndLabels_matchStudio() {
        assertEquals(listOf(45, 60, 90, 120, 180, 0), SlotToolbar.sleepOptions.map { it.minutes })
        assertEquals(listOf("45 分钟", "1 小时", "1.5 小时", "2 小时", "3 小时", "永不"), SlotToolbar.sleepOptions.map { it.label })
        assertEquals("45 分钟", SlotToolbar.sleepLabel(45))
        assertEquals("1 小时", SlotToolbar.sleepLabel(60))
        assertEquals("1.5 小时", SlotToolbar.sleepLabel(90))
        assertEquals("3 小时", SlotToolbar.sleepLabel(180))
        assertEquals("永不", SlotToolbar.sleepLabel(0))
        assertEquals("30 分钟", SlotToolbar.sleepLabel(30))
    }

    @Test
    fun modeLabelsAndOptions_matchWeb12_22() {
        assertEquals(3, SlotToolbar.btModeOptions.size)
        assertEquals(listOf(3, 1, 2), SlotToolbar.btModeOptions.map { it.btEnFlags })
        assertEquals(8, SlotToolbar.modeOptions.size)
        assertEquals(SlotToolbar.modeOptions.size, SlotToolbar.modeOptions.map { it.label }.toSet().size)

        val cfg = KeyConfig.default() // bt=3, hidTransport=1, hidMode=0
        assertEquals("双模 · BR/EDR 键鼠 · 麦克风", SlotToolbar.modeLabel(cfg))
        assertEquals("双模 · BR/EDR 键鼠 · 麦克风", SlotToolbar.modeLabel(null))
        assertEquals(
            SlotToolbar.ModeOption(3, 1, 0, "双模 · BR/EDR 键鼠 · 麦克风", "BR/EDR · 键鼠"),
            SlotToolbar.matchingModeOption(cfg),
        )
        assertEquals("USB 键鼠 + 麦克风", SlotToolbar.modeLabel(cfg, usbSlot = true))
        assertEquals("双模 · BR/EDR 键鼠", SlotToolbar.modePickerLabel(cfg))
        assertEquals("USB 键鼠 + 麦克风", SlotToolbar.modePickerLabel(cfg, usbSlot = true))
        cfg.btEnFlags = 3; cfg.hidTransport = 0; cfg.hidMode = 1
        assertEquals("双模 · BLE 触摸板", SlotToolbar.modePickerLabel(cfg))
        cfg.btEnFlags = 1; cfg.hidTransport = 1; cfg.hidMode = 1
        assertEquals("仅 BR/EDR · 触摸板", SlotToolbar.modePickerLabel(cfg))
        cfg.btEnFlags = 2; cfg.hidTransport = 0; cfg.hidMode = 0
        assertEquals("仅 BLE · 键鼠", SlotToolbar.modePickerLabel(cfg))
        cfg.btEnFlags = 3; cfg.hidTransport = 1; cfg.hidMode = 0

        cfg.btEnFlags = 3
        cfg.hidTransport = 0
        cfg.hidMode = 1
        assertEquals("双模 · BLE 触摸板 · 麦克风", SlotToolbar.modeLabel(cfg))
        assertEquals(0, SlotToolbar.matchingModeOption(cfg).hidTransport)

        cfg.btEnFlags = 1
        cfg.hidMode = 1
        cfg.hidTransport = 0 // legacy/invalid transport is normalized to BR/EDR
        assertEquals("仅 BR/EDR · 触摸板 · 麦克风", SlotToolbar.modeLabel(cfg))
        assertEquals(SlotToolbar.ModeOption(1, 1, 1, "仅 BR/EDR · 触摸板 · 麦克风", "BR/EDR · 触摸板"), SlotToolbar.matchingModeOption(cfg))

        cfg.btEnFlags = 2
        cfg.hidMode = 0
        cfg.hidTransport = 1 // normalized to BLE
        assertEquals("仅 BLE · 键鼠", SlotToolbar.modeLabel(cfg))
        assertEquals(SlotToolbar.ModeOption(2, 0, 0, "仅 BLE · 键鼠", "BLE · 键鼠"), SlotToolbar.matchingModeOption(cfg))

        cfg.btEnFlags = 0 // treated as both stacks enabled
        cfg.hidTransport = 1
        cfg.hidMode = 0
        assertEquals("双模 · BR/EDR 键鼠 · 麦克风", SlotToolbar.modeLabel(cfg))
        assertEquals(3, SlotToolbar.currentBtMode(cfg))
    }

    @Test
    fun hidOptions_areFilteredByEnabledBluetoothStacks() {
        assertEquals(listOf("BLE · 键鼠", "BLE · 触摸板", "BR/EDR · 键鼠", "BR/EDR · 触摸板"), SlotToolbar.hidOptionsFor(3).map { it.hidLabel })
        assertEquals(listOf("BR/EDR · 键鼠", "BR/EDR · 触摸板"), SlotToolbar.hidOptionsFor(1).map { it.hidLabel })
        assertEquals(listOf("BLE · 键鼠", "BLE · 触摸板"), SlotToolbar.hidOptionsFor(2).map { it.hidLabel })
        assertEquals("仅 BR/EDR", SlotToolbar.btModeLabel(1))
        assertEquals("仅 BLE", SlotToolbar.btModeLabel(2))
        assertEquals("双模（BR/EDR + BLE）", SlotToolbar.btModeLabel(3))

        // Keep the current HID combo when still supported; otherwise fall back to a legal one.
        val cfg = KeyConfig.default().deepCopy().apply { btEnFlags = 3; hidTransport = 0; hidMode = 1 }
        assertEquals(0, SlotToolbar.normalizedOption(cfg, 3).hidTransport)
        assertEquals(1, SlotToolbar.normalizedOption(cfg, 3).hidMode)
        assertEquals(1, SlotToolbar.normalizedOption(cfg, 1).hidTransport)
        assertEquals(0, SlotToolbar.normalizedOption(cfg, 2).hidTransport)
    }

    @Test
    fun mergeCopy_keepsDestinationConnectionFields_andCopiesKeysAndRgb() {
        val dst = KeyConfig.default().deepCopy().apply {
            sleepMin = 120
            btEnFlags = 1
            hidTransport = 1
            hidMode = 1
            rawLen = 348
            keys[0] = KeyBlock(KeyAction.KEYBOARD, 0x40, 0x00, rgbEnabled = true, rgbColor = 0x112233, rgbBrightness = 20)
        }
        val src = KeyConfig.default().deepCopy().apply {
            sleepMin = 45
            btEnFlags = 2
            hidTransport = 0
            hidMode = 0
            rawLen = 324
            shakeEnabled = true
            keys[0] = KeyBlock(KeyAction.KEYBOARD, 0x04, 0x00, rgbEnabled = true, rgbColor = 0xFF9500, rgbBrightness = 25)
            keys[1] = KeyBlock(KeyAction.KEYBOARD, 0, 0x28)
            cMode[1] = 1
            cTap[1] = KeyBlock(KeyAction.KEYBOARD, 0, 0x2B)
            lKey[0] = KeyBlock(KeyAction.KEYBOARD, 0, 0x3A)
            ecPress = KeyBlock(KeyAction.KEYBOARD, 0, 0x4C)
        }

        val merged = SlotToolbar.mergeCopy(dst, src)

        // Destination's own connection / power fields survive.
        assertEquals(120, merged.sleepMin)
        assertEquals(1, merged.btEnFlags)
        assertEquals(1, merged.hidTransport)
        assertEquals(1, merged.hidMode)
        assertEquals(348, merged.rawLen)
        // Source key behaviour + RGB are carried over.
        assertTrue(merged.shakeEnabled)
        assertEquals(0x28, merged.keys[1].keycode)
        assertEquals(1, merged.cMode[1])
        assertEquals(0x2B, merged.cTap[1].keycode)
        assertEquals(0x3A, merged.lKey[0].keycode)
        assertEquals(0x4C, merged.ecPress.keycode)
        assertEquals(0xFF9500, merged.keys[0].rgbColor)
        assertEquals(25, merged.keys[0].rgbBrightness)
        // Deep copy: mutating the merged config must not touch src.
        merged.keys[1].keycode = 0x2A
        assertEquals(0x28, src.keys[1].keycode)
        assertNotEquals(src.keys[0].rgbColor, dst.keys[0].rgbColor)

        // Unloaded destination (rawLen == 0) adopts the source length for the summary.
        val freshDst = KeyConfig.default().deepCopy()
        assertEquals(324, SlotToolbar.mergeCopy(freshDst, src).rawLen)
    }
}
