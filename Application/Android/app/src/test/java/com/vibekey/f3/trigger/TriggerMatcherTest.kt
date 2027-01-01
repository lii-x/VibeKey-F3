package com.vibekey.f3.trigger

import com.vibekey.f3.core.mapping.BindingJson
import com.vibekey.f3.core.mapping.KeyBinding
import com.vibekey.f3.core.model.KeyAction
import org.junit.Assert.assertEquals
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

class TriggerMatcherTest {
    private val bindings = listOf(
        KeyBinding("c2.key", "语音键", "alt_right", AppAction.VOICE_HOLD),
        KeyBinding("c3.key", "复制键", "alt_left", AppAction.COPY_LAST),
        KeyBinding("l1.key", "未绑定", "f1", AppAction.NONE),
        KeyBinding("l2.key", "打开语音", "f2", AppAction.OPEN_VOICE),
        KeyBinding("l3.key", "发送", "enter", AppAction.SEND_ENTER),
    )

    @Test
    fun rightAltDown_matchesVoiceBinding() {
        val m = TriggerMatcher.match(KeyInput(58, KeyInput.ACTION_DOWN, deviceId = 7, isFromVibeKey = true), bindings)
        assertNotNull(m)
        assertEquals("c2.key", m!!.binding.specId)
        assertEquals(AppAction.VOICE_HOLD, m.binding.action)
        assertTrue(m.isModifierOnly)
    }

    @Test
    fun enterKey_matchesSendBinding() {
        val m = TriggerMatcher.match(KeyInput(66, KeyInput.ACTION_DOWN, deviceId = 7, isFromVibeKey = true), bindings)
        assertNotNull(m)
        assertEquals("l3.key", m!!.binding.specId)
        assertEquals(AppAction.SEND_ENTER, m.binding.action)
    }

    @Test
    fun eventsFromOtherSources_areIgnored() {
        val m = TriggerMatcher.match(KeyInput(58, KeyInput.ACTION_DOWN, isFromVibeKey = false), bindings)
        assertNull(m)
    }

    @Test
    fun bindingWithNoneAction_doesNotConsumeKey() {
        val m = TriggerMatcher.match(KeyInput(131, KeyInput.ACTION_DOWN, isFromVibeKey = true), bindings)
        assertNull(m)
    }

    @Test
    fun plainFunctionKey_matchesButModifiedComboDoesNot() {
        val plain = TriggerMatcher.match(KeyInput(132, KeyInput.ACTION_DOWN, isFromVibeKey = true), bindings)
        assertNotNull(plain)
        assertEquals(AppAction.OPEN_VOICE, plain!!.binding.action)

        val altF2 = TriggerMatcher.match(
            KeyInput(132, KeyInput.ACTION_DOWN, metaState = 0x02, isFromVibeKey = true),
            bindings,
        )
        assertNull(altF2)
    }

    @Test
    fun bindingJson_roundTripKeepsEmptyHidAndAction() {
        val original = mapOf(
            "c2.key" to KeyBinding("c2.key", "语音键", "alt_right", AppAction.VOICE_HOLD),
            "x.custom" to KeyBinding("x.custom", "仅设备", "", AppAction.NONE),
            "l3.key" to KeyBinding("l3.key", "发送", "enter", AppAction.SEND_ENTER),
        )
        val decoded = BindingJson.decode(BindingJson.encode(original))
        assertEquals(original, decoded)
        assertEquals("", decoded.getValue("x.custom").hidId)
        assertNull(decoded.getValue("x.custom").hid)
        assertTrue(BindingJson.decode("not-json").isEmpty())
        assertTrue(BindingJson.decode("broken").isEmpty())
    }

    @Test
    fun bindingJson_roundTripKeepsLocalKeyBlock() {
        val original = mapOf(
            "l2.key" to KeyBinding("l2.key", "侧键", "", AppAction.NONE, KeyAction.MOUSE, 0, 2),
            "c1.key" to KeyBinding("c1.key", "语音键", "alt_left", AppAction.VOICE_HOLD, KeyAction.KEYBOARD, 0x04, 0),
            "ec.cw" to KeyBinding("ec.cw", "EC 正转", "", AppAction.NONE, KeyAction.MULTIMEDIA, 0, 0xE9),
        )
        val decoded = BindingJson.decode(BindingJson.encode(original))
        assertEquals(original, decoded)
        val l2 = decoded.getValue("l2.key")
        assertEquals(KeyAction.MOUSE, l2.localBlock().action)
        assertEquals(2, l2.localBlock().keycode)
        val c1 = decoded.getValue("c1.key")
        assertEquals(KeyAction.KEYBOARD, c1.localBlock().action)
        assertEquals(0x04, c1.localBlock().modifier)
        // Legacy records without key_* fields decode to localAction = null and derive from hid.
        val legacy = BindingJson.decode("""[{"id":"c2.key","label":"语音键","hid":"enter","action":"voice_hold"}]""")
        assertNull(legacy.getValue("c2.key").localAction)
        assertEquals(KeyAction.KEYBOARD, legacy.getValue("c2.key").localBlock().action)
        assertEquals(0x28, legacy.getValue("c2.key").localBlock().keycode)
    }
}