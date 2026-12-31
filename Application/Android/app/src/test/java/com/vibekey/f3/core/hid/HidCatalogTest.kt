package com.vibekey.f3.core.hid

import org.junit.Assert.assertEquals
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

class HidCatalogTest {
    @Test
    fun standardKeys_mapToAndroidKeyCodes() {
        assertEquals(66, HidKeyCatalog.find("enter")!!.androidKeyCode)
        assertEquals(0x28, HidKeyCatalog.find("enter")!!.keycode)
        assertEquals(67, HidKeyCatalog.find("backspace")!!.androidKeyCode)
        assertEquals(0x2A, HidKeyCatalog.find("backspace")!!.keycode)
        assertEquals(58, HidKeyCatalog.find("alt_right")!!.androidKeyCode)
        assertEquals(0x40, HidKeyCatalog.find("alt_right")!!.modifier)
        assertEquals(0x00, HidKeyCatalog.find("alt_right")!!.keycode)
        assertEquals(0x04, HidKeyCatalog.find("a")!!.keycode)
        assertEquals(29, HidKeyCatalog.find("a")!!.androidKeyCode)
        assertEquals("←", HidKeyCatalog.findByHid(0, 80)!!.label)
    }

    @Test
    fun findByHid_matchesEnterAndRejectsUnknown() {
        val enter = HidKeyCatalog.findByHid(0x00, 0x28)
        assertNotNull(enter)
        assertEquals("enter", enter!!.id)
        assertNull(HidKeyCatalog.findByHid(0x00, 0x77))
    }

    @Test
    fun catalogContainsNoDuplicateHidPairs() {
        val pairs = HidKeyCatalog.all.map { it.modifier to it.keycode }
        assertEquals(pairs.size, pairs.toSet().size)
        assertEquals(pairs.size, HidKeyCatalog.all.map { it.id }.toSet().size)
    }

    @Test
    fun formatShortcut_matchesWebWording() {
        assertEquals("", HidKeyCatalog.formatShortcut(0, 0))
        assertEquals("LCtrl", HidKeyCatalog.formatShortcut(0x01, 0))
        assertEquals("LCtrl+[", HidKeyCatalog.formatShortcut(0x01, 0x2F))
        assertEquals("LCtrl+LShift+A", HidKeyCatalog.formatShortcut(0x01 or 0x02, 0x04))
        assertEquals("RAlt+←", HidKeyCatalog.formatShortcut(0x40, 0x50))
        assertEquals("←", HidKeyCatalog.formatShortcut(0, 0x50))
        assertEquals("HID 0x77", HidKeyCatalog.formatShortcut(0, 0x77))
    }

    @Test
    fun vkbdCatalog_coversWebRowsAndLeftRightModifiers() {
        assertEquals(7, HidKeyCatalog.vkbdRows.size)
        assertEquals(13, HidKeyCatalog.vkbdRows[0].size) // Esc + F1..F12
        assertEquals(14, HidKeyCatalog.vkbdRows[1].size) // number row
        val modifierBits = HidKeyCatalog.vkbdRows.flatten().mapNotNull { it.modifierBit }
        assertEquals(listOf(0x02, 0x20, 0x01, 0x04, 0x08, 0x40, 0x10).toSet(), modifierBits.toSet())
        assertEquals(listOf(0x01, 0x02, 0x04, 0x08), HidKeyCatalog.modifiersLeft.map { it.bit })
        assertEquals(listOf(0x10, 0x20, 0x40, 0x80), HidKeyCatalog.modifiersRight.map { it.bit })
        assertTrue(HidKeyCatalog.vkbdRows.flatten().any { it.hid == 44 && it.label == "Space" })
        assertTrue(HidKeyCatalog.vkbdRows.flatten().any { it.hid == 79 && it.label == "→" })
    }
}