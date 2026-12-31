package com.vibekey.f3.core.model

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

class KeyActionCatalogTest {
    @Test
    fun categories_followWebMetadataAndHidMode() {
        val c1 = LogicalKeyCatalog.find("c1.key")!!
        val l2 = LogicalKeyCatalog.find("l2.key")!!
        val shake = LogicalKeyCatalog.find("shake.key")!!

        // hid_mode = 0 (键鼠): no touchpad gestures, matching web actCatsOf().
        assertEquals(
            listOf(ActionCategory.KEYBOARD, ActionCategory.MOUSE, ActionCategory.MULTIMEDIA, ActionCategory.NONE),
            KeyActionCatalog.categoriesFor(c1, hidMode = 0),
        )
        // hid_mode = 1 (触摸板): touchpad gestures become available.
        assertEquals(
            listOf(
                ActionCategory.KEYBOARD, ActionCategory.MOUSE, ActionCategory.MULTIMEDIA,
                ActionCategory.TOUCHPAD, ActionCategory.NONE,
            ),
            KeyActionCatalog.categoriesFor(l2, hidMode = 1),
        )
        // 摇一摇 only supports keyboard / multimedia / none.
        assertEquals(
            listOf(ActionCategory.KEYBOARD, ActionCategory.MULTIMEDIA, ActionCategory.NONE),
            KeyActionCatalog.categoriesFor(shake, hidMode = 1),
        )
    }

    @Test
    fun airMouse_allowedForEveryKeyExceptShake() {
        for (spec in LogicalKeyCatalog.specs) {
            if (spec.id == "shake.key") {
                assertFalse(spec.allowAirMouse)
            } else {
                assertTrue("${spec.id} should allow airmouse", spec.allowAirMouse)
            }
        }
    }

    @Test
    fun optionCatalogs_matchWebValues() {
        assertEquals(listOf(1, 2, 4, 5, 6), KeyActionCatalog.mouseKeys.map { it.code })
        assertEquals(listOf("左键", "右键", "中键", "滚轮上", "滚轮下"), KeyActionCatalog.mouseKeys.map { it.label })
        assertEquals(listOf(0xE9, 0xEA, 0xE2, 0xCD, 0xB5, 0xB6, 0xB7), KeyActionCatalog.mediaKeys.map { it.code })
        assertEquals(listOf(1, 2, 3, 4, 5, 6), KeyActionCatalog.touchpadGestures.map { it.code })
        assertEquals(
            listOf("上滑", "下滑", "左滑", "右滑", "点击", "自定义轨迹"),
            KeyActionCatalog.touchpadGestures.map { it.label },
        )
        assertNull(KeyActionCatalog.mouseLabel(3))
        assertEquals("中键", KeyActionCatalog.mouseLabel(4))
        assertEquals("音量+", KeyActionCatalog.mediaLabel(0xE9))
        assertEquals("点击", KeyActionCatalog.touchpadLabel(5))
    }

    @Test
    fun keyBlockSummaryLabels_matchWebWording() {
        assertEquals("鼠标 左键", KeyBlock(KeyAction.MOUSE, 0, 1).summaryLabel())
        assertEquals("鼠标 中键", KeyBlock(KeyAction.MOUSE, 0, 4).summaryLabel())
        assertEquals("鼠标 滚轮上", KeyBlock(KeyAction.MOUSE, 0, 5).summaryLabel())
        assertEquals("音量+", KeyBlock(KeyAction.MULTIMEDIA, 0, 0xE9).summaryLabel())
        assertEquals("空中鼠标", KeyBlock(KeyAction.AIRMOUSE).summaryLabel())
        assertEquals("触摸板 · 上滑", KeyBlock(KeyAction.TOUCHPAD, 0, 1).summaryLabel())
        assertEquals("未设置", KeyBlock(KeyAction.NONE).summaryLabel())
        assertEquals("未设置", KeyBlock(KeyAction.KEYBOARD, 0, 0).summaryLabel())
        assertEquals("LAlt", KeyBlock(KeyAction.KEYBOARD, 0x04, 0).summaryLabel())
        assertEquals("←", KeyBlock(KeyAction.KEYBOARD, 0, 0x50).summaryLabel())
        assertEquals("LCtrl+[", KeyBlock(KeyAction.KEYBOARD, 0x01, 0x2F).summaryLabel())
        assertEquals("RShift+A", KeyBlock(KeyAction.KEYBOARD, 0x20, 0x04).summaryLabel())
    }

    @Test
    fun sameAction_comparesWireActionAndIgnoresRgb() {
        val a = KeyBlock(KeyAction.KEYBOARD, 0x04, 0x00, rgbEnabled = true, rgbColor = 0x112233, rgbBrightness = 10)
        val b = KeyBlock(KeyAction.KEYBOARD, 0x04, 0x00, rgbEnabled = false, rgbColor = 0x445566, rgbBrightness = 20)
        assertTrue(KeyActionCatalog.sameAction(a, b))
        assertFalse(KeyActionCatalog.sameAction(a, a.copy(modifier = 0x40)))
        assertTrue(KeyActionCatalog.sameAction(KeyBlock(KeyAction.AIRMOUSE, 0, 0), KeyBlock(KeyAction.AIRMOUSE, 0, 0)))
        assertFalse(KeyActionCatalog.sameAction(KeyBlock(KeyAction.NONE), KeyBlock(KeyAction.KEYBOARD, 0, 0)))
        assertFalse(KeyActionCatalog.sameAction(KeyBlock(KeyAction.MOUSE, 0, 1), KeyBlock(KeyAction.MOUSE, 0, 2)))
    }
}
