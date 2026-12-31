package com.vibekey.f3.core.protocol

import com.vibekey.f3.core.model.KeyAction
import com.vibekey.f3.core.model.KeyBlock
import com.vibekey.f3.core.model.KeyConfig
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class KeyConfigValidatorTest {
    @Test
    fun defaultConfig_isValid() {
        assertTrue(KeyConfigValidator.validate(KeyConfig.default()).isEmpty())
    }

    @Test
    fun sampleReadConfig_isValid() {
        val cfg = KeyConfigCodec.parseRead(TestConfigFixtures.sampleReadBuffer())
        val errors = KeyConfigValidator.validate(cfg)
        assertTrue("unexpected errors: $errors", errors.isEmpty())
    }

    @Test
    fun airMouse_allowedOnCKeysAndAllLKeys_rejectedOnShake() {
        val onC1 = KeyConfig.default().apply { keys[0] = KeyBlock(KeyAction.AIRMOUSE) }
        assertFalse(KeyConfigValidator.validate(onC1).any { it.contains("C1 主键") })

        val onL2 = KeyConfig.default().apply { lKey[1] = KeyBlock(KeyAction.AIRMOUSE) }
        assertFalse(KeyConfigValidator.validate(onL2).any { it.contains("L2 主键") })

        val onGesture = KeyConfig.default().apply { cTap[2] = KeyBlock(KeyAction.AIRMOUSE) }
        assertFalse(KeyConfigValidator.validate(onGesture).any { it.contains("C3 手势单击") })

        val onL1 = KeyConfig.default().apply { lKey[0] = KeyBlock(KeyAction.AIRMOUSE) }
        assertFalse(KeyConfigValidator.validate(onL1).any { it.contains("L1 主键") })

        val onEc = KeyConfig.default().apply { ecPressDbl = KeyBlock(KeyAction.AIRMOUSE) }
        assertFalse(KeyConfigValidator.validate(onEc).any { it.contains("EC 按下双击") })

        val onShake = KeyConfig.default().apply { shakeKey = KeyBlock(KeyAction.AIRMOUSE) }
        assertTrue(KeyConfigValidator.validate(onShake).any { it.contains("摇一摇") })
    }

    @Test
    fun mouseCodes_mustBeOneToSix() {
        val ok = KeyConfig.default().apply { ecPress = KeyBlock(KeyAction.MOUSE, keycode = 6) }
        assertTrue(KeyConfigValidator.validate(ok).isEmpty())
        val bad = KeyConfig.default().apply { keys[0] = KeyBlock(KeyAction.MOUSE, keycode = 7) }
        assertTrue(KeyConfigValidator.validate(bad).any { it.contains("C1 主键") })
    }

    @Test
    fun touchpadGesture_mustBeOneToSix() {
        val bad = KeyConfig.default().apply { keys[0] = KeyBlock(KeyAction.TOUCHPAD, keycode = 7) }
        assertTrue(KeyConfigValidator.validate(bad).any { it.contains("C1 主键") })
        val tap = KeyConfig.default().apply { keys[0] = KeyBlock(KeyAction.TOUCHPAD, keycode = 5) }
        assertTrue(KeyConfigValidator.validate(tap).isEmpty())
        val custom = KeyConfig.default().apply { keys[0] = KeyBlock(KeyAction.TOUCHPAD, keycode = 6) }
        assertTrue(KeyConfigValidator.validate(custom).isEmpty())
    }

    @Test
    fun airMouseScalars_areChecked() {
        val bad = KeyConfig.default().apply {
            airMouseMode = 3
            airMouseSpeed = -1
            airMouseDir = 4
            shakeSens = 9
        }
        val errors = KeyConfigValidator.validate(bad)
        assertTrue(errors.any { it.contains("空中鼠标触发方式") })
        assertTrue(errors.any { it.contains("空中鼠标灵敏度") })
        assertTrue(errors.any { it.contains("空中鼠标方向") })
        assertTrue(errors.any { it.contains("摇一摇灵敏度") })
    }

    @Test
    fun shakeKey_requiresNonZeroKeyboardOrMultimedia() {
        val zeroKeyboard = KeyConfig.default().apply {
            shakeKey = KeyBlock(KeyAction.KEYBOARD, 0, 0)
        }
        assertTrue(KeyConfigValidator.validate(zeroKeyboard).any { it.contains("摇一摇") })

        val mouse = KeyConfig.default().apply { shakeKey = KeyBlock(KeyAction.MOUSE, keycode = 1) }
        assertTrue(KeyConfigValidator.validate(mouse).any { it.contains("摇一摇") })

        val ok = KeyConfig.default().apply { shakeKey = KeyBlock(KeyAction.KEYBOARD, 0, 0x41) }
        assertTrue(KeyConfigValidator.validate(ok).isEmpty())
        val none = KeyConfig.default().apply { shakeKey = KeyBlock(KeyAction.NONE) }
        assertTrue(KeyConfigValidator.validate(none).isEmpty())
    }

    @Test
    fun keyboardKeycode_mustStayInSupportedRange() {
        val ok = KeyConfig.default().apply { keys[0] = KeyBlock(KeyAction.KEYBOARD, 0, 0x65) }
        assertTrue(KeyConfigValidator.validate(ok).isEmpty())
        val bad = KeyConfig.default().apply { keys[0] = KeyBlock(KeyAction.KEYBOARD, 0, 0x66) }
        assertTrue(KeyConfigValidator.validate(bad).any { it.contains("C1 主键") })
    }

    @Test
    fun scalarRanges_areChecked() {
        val bad = KeyConfig.default().apply {
            sleepMin = 30
            hidMode = 2
            btEnFlags = 4
            tpCooldownMs = 2001
        }
        val errors = KeyConfigValidator.validate(bad)
        assertTrue(errors.any { it.contains("休眠时间") })
        assertTrue(errors.any { it.contains("HID 模式") })
        assertTrue(errors.any { it.contains("蓝牙开关位") })
        assertTrue(errors.any { it.contains("冷却时间") })
    }
}