package com.vibekey.f3.core.mapping

import com.vibekey.f3.core.model.ActionCategory
import com.vibekey.f3.core.model.KeyAction
import com.vibekey.f3.core.model.KeyBlock
import com.vibekey.f3.core.model.KeyConfig
import com.vibekey.f3.core.model.KeyGroupCatalog
import com.vibekey.f3.trigger.AppAction
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

class KeyGroupEditSessionTest {
    private val c1 = KeyGroupCatalog.find("c1")!!
    private val l1 = KeyGroupCatalog.find("l1")!!
    private val l2 = KeyGroupCatalog.find("l2")!!
    private val ec = KeyGroupCatalog.find("ec")!!

    private fun binding(
        id: String,
        hid: String,
        action: AppAction = AppAction.NONE,
        label: String? = null,
    ) = KeyBinding(id, label ?: id, hid, action)

    @Test
    fun visibleTargets_followMode() {
        assertEquals(listOf("main"), c1.visibleTargets(0).map { it.key })
        assertEquals(listOf("tap", "dbl", "lng"), c1.visibleTargets(1).map { it.key })
        assertEquals(listOf("cw", "ccw", "press"), ec.visibleTargets(0).map { it.key })
        assertEquals(
            setOf("cw", "ccw", "cwPress", "ccwPress", "tap", "dbl", "lng"),
            ec.visibleTargets(1).map { it.key }.toSet(),
        )
    }

    @Test
    fun notLoaded_onlyUpdatesLocalBindings_neverDevice() {
        val session = KeyGroupEditSession(c1, null, emptyMap())
        val draft = session.draft("main")!!
        draft.hidId = "enter"

        assertFalse(session.hasDeviceChanges)
        val changed = session.changedBindings().single()
        assertEquals("enter", changed.hidId)
        assertEquals(AppAction.NONE, changed.action)
        assertEquals(KeyAction.KEYBOARD, changed.localAction)
        assertEquals(0, changed.localModifier)
        assertEquals(0x28, changed.localKeycode)
        assertFalse(session.applyDeviceChanges(KeyConfig.default()))
    }

    @Test
    fun notLoaded_defaultL2_isMouseLeftLikeWeb() {
        val session = KeyGroupEditSession(l2, null, emptyMap())
        val draft = session.draft("main")!!
        assertEquals(ActionCategory.MOUSE, draft.category)
        assertEquals(1, draft.subKey)
        assertEquals("左键", draft.subText)
        assertEquals("鼠标 左键", draft.summaryText)
        assertFalse(draft.blockChanged)
        assertFalse(session.hasDeviceChanges)
    }

    @Test
    fun notLoaded_mouseEdit_isStoredInLocalBlockOnly() {
        val session = KeyGroupEditSession(l2, null, emptyMap())
        val draft = session.draft("main")!!
        draft.subKey = 2
        assertTrue(draft.bindingChanged)
        assertFalse(session.hasDeviceChanges)

        val changed = session.changedBindings().single()
        assertEquals("l2.key", changed.specId)
        assertEquals("", changed.hidId)
        assertEquals(KeyAction.MOUSE, changed.localAction)
        assertEquals(0, changed.localModifier)
        assertEquals(2, changed.localKeycode)
        assertFalse(session.applyDeviceChanges(KeyConfig.default()))
    }

    @Test
    fun notLoaded_preservesLabelAndAppAction_ofExistingBinding() {
        val bindings = mapOf("c1.key" to binding("c1.key", "alt_left", AppAction.VOICE_HOLD, "语音键"))
        val session = KeyGroupEditSession(c1, null, bindings)
        val draft = session.draft("main")!!
        draft.hidId = "enter"

        val changed = session.changedBindings().single()
        assertEquals("语音键", changed.label)
        assertEquals(AppAction.VOICE_HOLD, changed.action)
        assertEquals("enter", changed.hidId)
        assertEquals(KeyAction.KEYBOARD, changed.localAction)
        assertEquals(0x28, changed.localKeycode)
    }

    @Test
    fun loaded_untouchedDraft_hasNoDeviceOrBindingChanges() {
        val cfg = KeyConfig.default()
        val bindings = mapOf(
            "c1.key" to binding("c1.key", "alt_left", AppAction.VOICE_HOLD, "C1 主键"),
        )
        val session = KeyGroupEditSession(c1, cfg, bindings)

        assertFalse(session.hasDeviceChanges)
        assertTrue(session.changedBindings().isEmpty())
        val target = cfg.deepCopy()
        assertFalse(session.applyDeviceChanges(target))
        assertEquals(0x40, target.keys[0].modifier)
    }

    @Test
    fun loaded_hidChange_writesStandardBlockAndKeepsOtherBlocks() {
        val cfg = KeyConfig.default().deepCopy()
        val session = KeyGroupEditSession(c1, cfg, emptyMap())
        session.draft("main")!!.hidId = "enter"

        assertTrue(session.hasDeviceChanges)
        val target = cfg.deepCopy()
        assertTrue(session.applyDeviceChanges(target))
        assertEquals(KeyAction.KEYBOARD, target.keys[0].action)
        assertEquals(0x28, target.keys[0].keycode)
        assertEquals(0, target.keys[0].modifier)
        // Gesture blocks must not be rewritten when only the main key was edited.
        assertEquals(KeyAction.NONE, target.cTap[0].action)
    }

    @Test
    fun loaded_unknownKeyboardBlock_opensUntouchedWithoutPendingWrite() {
        val cfg = KeyConfig.default().deepCopy()
        cfg.keys[0] = KeyBlock(KeyAction.KEYBOARD, 0, 0x77) // unknown HID usage
        val session = KeyGroupEditSession(c1, cfg, emptyMap())
        val draft = session.draft("main")!!

        assertEquals(ActionCategory.KEYBOARD, draft.category)
        assertNull(draft.hidId)
        assertEquals("HID 0x77", draft.keyText)
        assertFalse(draft.needsDeviceWrite)
        assertFalse(session.hasDeviceChanges)
        assertFalse(session.applyDeviceChanges(cfg.deepCopy()))
    }

    @Test
    fun loaded_comboBlock_opensWithWebShortcutText_andWritesCombo() {
        val cfg = KeyConfig.default().deepCopy()
        cfg.keys[0] = KeyBlock(KeyAction.KEYBOARD, 0x01 or 0x02, 0x04) // LCtrl+LShift+A
        val session = KeyGroupEditSession(c1, cfg, emptyMap())
        val draft = session.draft("main")!!

        assertEquals(ActionCategory.KEYBOARD, draft.category)
        assertNull(draft.hidId)
        assertEquals("LCtrl+LShift+A", draft.keyText)
        assertEquals("LCtrl+LShift+A", draft.summaryText)
        assertFalse(draft.needsDeviceWrite)
        assertFalse(session.hasDeviceChanges)

        VirtualKeyboardActions.pressKey(draft, 0x04, 0x28) // LAlt + Enter (single key replacement)
        assertEquals("LAlt+Enter", draft.keyText)
        assertTrue(draft.needsDeviceWrite)
        val target = cfg.deepCopy()
        assertTrue(session.applyDeviceChanges(target))
        assertEquals(KeyAction.KEYBOARD, target.keys[0].action)
        assertEquals(0x04, target.keys[0].modifier)
        assertEquals(0x28, target.keys[0].keycode)
        // Local mirror keeps the combination; no single-key hid id is claimed.
        val changed = session.changedBindings().single()
        assertEquals("", changed.hidId)
        assertEquals(KeyAction.KEYBOARD, changed.localAction)
        assertEquals(0x04, changed.localModifier)
        assertEquals(0x28, changed.localKeycode)
    }

    @Test
    fun loaded_airMouseBlock_opensAsMouseWithoutPendingWrite() {
        val cfg = KeyConfig.default().deepCopy()
        val bindings = mapOf("l1.key" to binding("l1.key", "f1", AppAction.VOICE_HOLD))
        val session = KeyGroupEditSession(l1, cfg, bindings)

        val draft = session.draft("main")!!
        assertEquals(ActionCategory.MOUSE, draft.category)
        assertTrue(draft.airMouse)
        assertEquals("空中鼠标", draft.subText)
        assertFalse(draft.needsDeviceWrite)
        assertFalse(session.hasDeviceChanges)
        assertFalse(session.changedBindings().any { it.specId == "l1.key" })
        assertFalse(session.applyDeviceChanges(cfg.deepCopy()))
    }

    @Test
    fun loaded_mouseBlock_initializesSubtype_andEditsWriteMouseAction() {
        val cfg = KeyConfig.default().deepCopy()
        val session = KeyGroupEditSession(l2, cfg, emptyMap())
        val draft = session.draft("main")!!

        assertEquals(ActionCategory.MOUSE, draft.category)
        assertEquals(1, draft.subKey)
        assertEquals("左键", draft.subText)
        assertFalse(session.hasDeviceChanges)

        draft.subKey = 2
        assertEquals("右键", draft.subText)
        assertTrue(draft.needsDeviceWrite)
        assertTrue(session.hasDeviceChanges)
        val target = cfg.deepCopy()
        assertTrue(session.applyDeviceChanges(target))
        assertEquals(KeyAction.MOUSE, target.lKey[1].action)
        assertEquals(2, target.lKey[1].keycode)
        assertEquals(0, target.lKey[1].modifier)
        assertEquals(cfg.lKey[0], target.lKey[0])
        // Local mirror follows the edited block; label / app action stay untouched.
        val changed = session.changedBindings().single()
        assertEquals(KeyAction.MOUSE, changed.localAction)
        assertEquals(2, changed.localKeycode)
    }

    @Test
    fun loaded_categoryChanges_writeMultimediaAirMouseAndNone() {
        val cfg = KeyConfig.default().deepCopy()
        val session = KeyGroupEditSession(l2, cfg, emptyMap())
        val draft = session.draft("main")!!

        draft.category = ActionCategory.MULTIMEDIA
        draft.subKey = 0xE9
        val target = cfg.deepCopy()
        assertTrue(session.applyDeviceChanges(target))
        assertEquals(KeyAction.MULTIMEDIA, target.lKey[1].action)
        assertEquals(0xE9, target.lKey[1].keycode)

        draft.category = ActionCategory.MOUSE
        draft.airMouse = true
        assertTrue(session.applyDeviceChanges(target))
        assertEquals(KeyAction.AIRMOUSE, target.lKey[1].action)

        draft.category = ActionCategory.NONE
        assertTrue(session.applyDeviceChanges(target))
        assertEquals(KeyAction.NONE, target.lKey[1].action)
        assertEquals(0, target.lKey[1].keycode)
    }

    @Test
    fun loaded_keyboardCategory_usesCatalogHidAndWritesBlock() {
        val cfg = KeyConfig.default().deepCopy()
        val session = KeyGroupEditSession(l2, cfg, emptyMap())
        val draft = session.draft("main")!!

        draft.category = ActionCategory.KEYBOARD
        assertEquals("未设置", draft.keyText)
        assertTrue(draft.needsDeviceWrite) // switching from mouse-left to an unset keyboard block

        draft.hidId = "enter"
        assertEquals("Enter", draft.keyText)
        val target = cfg.deepCopy()
        assertTrue(session.applyDeviceChanges(target))
        assertEquals(KeyAction.KEYBOARD, target.lKey[1].action)
        assertEquals(0x28, target.lKey[1].keycode)
        assertEquals(0, target.lKey[1].modifier)
    }

    @Test
    fun loaded_touchpadBlock_allowedOnlyWithTouchpadHidMode() {
        val cfg = KeyConfig.default().deepCopy()
        cfg.hidMode = 1
        cfg.keys[0] = KeyBlock(KeyAction.TOUCHPAD, 0, 1)
        val session = KeyGroupEditSession(c1, cfg, emptyMap())
        val draft = session.draft("main")!!
        assertEquals(ActionCategory.TOUCHPAD, draft.category)
        assertEquals("上滑", draft.subText)
        assertFalse(draft.needsDeviceWrite)

        draft.subKey = 5
        val target = cfg.deepCopy()
        assertTrue(session.applyDeviceChanges(target))
        assertEquals(KeyAction.TOUCHPAD, target.keys[0].action)
        assertEquals(5, target.keys[0].keycode)
    }

    @Test
    fun modeSwitch_marksConfigChangedWithoutBlockRewrites() {
        val cfg = KeyConfig.default().deepCopy()
        val session = KeyGroupEditSession(c1, cfg, emptyMap())
        session.mode = 1

        assertTrue(session.modeChanged)
        assertTrue(session.hasDeviceChanges)
        val target = cfg.deepCopy()
        assertTrue(session.applyDeviceChanges(target))
        assertEquals(1, target.cMode[0])
        // main block keeps its original right-alt value; gesture blocks stay empty.
        assertEquals(KeyAction.KEYBOARD, target.keys[0].action)
        assertEquals(0x40, target.keys[0].modifier)
        assertEquals(KeyAction.NONE, target.cTap[0].action)
    }

    @Test
    fun modeSwitch_worksBeforeConfigIsRead_asLocalOnlyDraft() {
        val session = KeyGroupEditSession(c1, null, emptyMap())
        assertEquals(0, session.mode)
        assertFalse(session.modeChanged)
        session.mode = 1
        assertTrue(session.modeChanged)
        assertFalse(session.hasDeviceChanges)
        assertFalse(session.applyDeviceChanges(KeyConfig.default()))
        assertEquals(listOf("tap", "dbl", "lng"), session.visibleTargets().map { it.key })

        val remembered = KeyGroupEditSession(c1, null, emptyMap(), localMode = 1)
        assertEquals(1, remembered.mode)
        assertFalse(remembered.modeChanged)

        // EC firmware default is gesture mode, even before a config is read.
        val unreadEc = KeyGroupEditSession(ec, null, emptyMap())
        assertEquals(1, unreadEc.mode)
    }

    @Test
    fun loaded_cKeyRgbChanges_areWrittenToMainBlockOnly() {
        val cfg = KeyConfig.default().deepCopy()
        val session = KeyGroupEditSession(c1, cfg, emptyMap())
        assertTrue(session.supportsRgb)
        assertFalse(session.rgbChanged)

        session.rgbEnabled = true
        session.rgbColor = 0xFF3B30
        session.rgbBrightness = 40
        assertTrue(session.rgbChanged)
        assertTrue(session.hasDeviceChanges)

        val target = cfg.deepCopy()
        assertTrue(session.applyDeviceChanges(target))
        assertTrue(target.keys[0].rgbEnabled)
        assertEquals(0xFF3B30, target.keys[0].rgbColor)
        assertEquals(KeyGroupEditSession.RGB_MAX_BRIGHTNESS, target.keys[0].rgbBrightness)
        // Key value/action untouched, other C keys untouched.
        assertEquals(0x40, target.keys[0].modifier)
        assertEquals(cfg.keys[1], target.keys[1])
        // Applying the same values again is a no-op.
        assertFalse(session.applyDeviceChanges(target))
    }

    @Test
    fun rgbEditing_availableForAllCKeys_evenWhenUnread() {
        val unread = KeyGroupEditSession(c1, null, emptyMap())
        assertTrue(unread.supportsRgb)
        assertTrue(unread.rgbEnabled)
        assertEquals(KeyGroupEditSession.RGB_DEFAULT_COLOR, unread.rgbColor and 0xFFFFFF)
        assertEquals(KeyGroupEditSession.RGB_DEFAULT_BRIGHTNESS, unread.rgbBrightness)
        assertFalse(unread.rgbChanged)
        assertFalse(unread.hasDeviceChanges)

        unread.rgbEnabled = false
        unread.rgbColor = 0xFFFF9500.toInt()
        unread.rgbBrightness = 25
        assertTrue(unread.rgbChanged)
        // Unread edits are local only and never touch a device config.
        assertFalse(unread.hasDeviceChanges)
        assertFalse(unread.applyDeviceChanges(KeyConfig.default()))

        val lKeySession = KeyGroupEditSession(l1, KeyConfig.default().deepCopy(), emptyMap())
        assertFalse(lKeySession.supportsRgb)
        assertFalse(lKeySession.rgbChanged)
    }

    @Test
    fun virtualKeyboard_modifierClickAppliesImmediately_andKeepsMainKey() {
        val cfg = KeyConfig.default().deepCopy()
        cfg.keys[0] = KeyBlock(KeyAction.KEYBOARD, 0x01, 0x04) // LCtrl+A
        val session = KeyGroupEditSession(c1, cfg, emptyMap())
        val draft = session.draft("main")!!

        var mods = draft.keyboardModifier
        mods = VirtualKeyboardActions.toggleModifier(draft, mods, 0x02) // add LShift
        assertEquals(0x01 or 0x02, mods)
        assertEquals("LCtrl+LShift+A", draft.keyText)
        assertEquals("LCtrl+LShift+A", draft.currentBlock.summaryLabel())

        // Clicking the already-selected main key leaves modifier-only (web vkbdToggleKeyOff).
        VirtualKeyboardActions.pressKey(draft, mods, 0x04)
        assertEquals("LCtrl+LShift", draft.keyText)
        assertEquals(KeyAction.KEYBOARD, draft.currentBlock.action)
        assertEquals(0x01 or 0x02, draft.currentBlock.modifier)
        assertEquals(0, draft.currentBlock.keycode)

        // Clicking a main key with modifiers writes the combination.
        VirtualKeyboardActions.pressKey(draft, mods, 0x28) // Enter
        assertEquals("LCtrl+LShift+Enter", draft.keyText)

        // With no modifiers, clicking the same main key clears to NONE.
        VirtualKeyboardActions.pressKey(draft, 0, 0x28)
        assertEquals(ActionCategory.NONE, draft.category)
        assertEquals(KeyAction.NONE, draft.currentBlock.action)
    }

    @Test
    fun virtualKeyboard_clearResetsShortcut() {
        val cfg = KeyConfig.default().deepCopy()
        cfg.keys[0] = KeyBlock(KeyAction.KEYBOARD, 0x40, 0x04) // RAlt+A
        val session = KeyGroupEditSession(c1, cfg, emptyMap())
        val draft = session.draft("main")!!

        VirtualKeyboardActions.clear(draft)
        assertEquals(ActionCategory.NONE, draft.category)
        assertEquals(KeyBlock(KeyAction.NONE), draft.currentBlock)
        assertTrue(session.hasDeviceChanges)
    }

    @Test
    fun localRgbPref_isUsedWhenUnread_andStagedWhenConfigLoaded() {
        val local = RgbSetting(enabled = true, color = 0xFF9500, brightness = 25)
        val unread = KeyGroupEditSession(c1, null, emptyMap(), localRgb = local)
        assertEquals(local, unread.rgbValues)
        assertFalse(unread.rgbChanged)

        // Device default is blue (#20A0FF, 15%); the remembered orange value becomes a pending draft.
        val cfg = KeyConfig.default().deepCopy()
        val loaded = KeyGroupEditSession(c1, cfg, emptyMap(), localRgb = local)
        assertEquals(local, loaded.rgbValues)
        assertFalse(loaded.rgbChanged)
        assertTrue(loaded.hasDeviceChanges)

        val target = cfg.deepCopy()
        assertTrue(loaded.applyDeviceChanges(target))
        assertTrue(target.keys[0].rgbEnabled)
        assertEquals(0xFF9500, target.keys[0].rgbColor)
        assertEquals(25, target.keys[0].rgbBrightness)
        assertFalse(loaded.applyDeviceChanges(target))
    }
}
