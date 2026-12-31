package com.vibekey.f3.core.model

/** 动作大类，对应网页端 / Studio 弹窗的「动作类型」下拉。 */
enum class ActionCategory(val label: String) {
    KEYBOARD("键盘组合"),
    MOUSE("鼠标"),
    MULTIMEDIA("多媒体"),
    TOUCHPAD("触摸板手势"),
    NONE("无动作"),
}

/** A selectable sub-action label + device wire keycode. */
data class ActionOption(val code: Int, val label: String)

/**
 * Web / Studio key-action catalog: mouse buttons, multimedia keys and touchpad gestures, plus the
 * category list each logical key is allowed to use. Mirrors `MOUSE_KEYS`, `MEDIA_KEYS`,
 * `TP_GESTURES` and `actCatsOf()` in web/vibekey-F3_web_config/js.
 */
object KeyActionCatalog {
    /** Sub-menu entry that switches the block to AIRMOUSE instead of a mouse keycode. */
    const val AIRMOUSE_SUBTYPE = -1

    val mouseKeys: List<ActionOption> = listOf(
        ActionOption(1, "左键"),
        ActionOption(2, "右键"),
        ActionOption(4, "中键"),
        ActionOption(5, "滚轮上"),
        ActionOption(6, "滚轮下"),
    )

    val mediaKeys: List<ActionOption> = listOf(
        ActionOption(0xE9, "音量+"),
        ActionOption(0xEA, "音量-"),
        ActionOption(0xE2, "静音"),
        ActionOption(0xCD, "播放/暂停"),
        ActionOption(0xB5, "下一曲"),
        ActionOption(0xB6, "上一曲"),
        ActionOption(0xB7, "停止"),
    )

    val touchpadGestures: List<ActionOption> = listOf(
        ActionOption(1, "上滑"),
        ActionOption(2, "下滑"),
        ActionOption(3, "左滑"),
        ActionOption(4, "右滑"),
        ActionOption(5, "点击"),
        ActionOption(6, "自定义轨迹"),
    )

    fun mouseLabel(code: Int): String? = mouseKeys.firstOrNull { it.code == code }?.label
    fun mediaLabel(code: Int): String? = mediaKeys.firstOrNull { it.code == code }?.label
    fun touchpadLabel(code: Int): String? = touchpadGestures.firstOrNull { it.code == code }?.label

    /**
     * Categories offered for [spec] under [hidMode] (0 = keyboard/mouse, 1 = touchpad).
     * Touchpad gestures only exist when the slot is in touchpad HID mode, as on the web tool.
     */
    fun categoriesFor(spec: LogicalKeySpec, hidMode: Int): List<ActionCategory> = buildList {
        add(ActionCategory.KEYBOARD)
        if (spec.allowMouse) add(ActionCategory.MOUSE)
        if (spec.allowMultimedia) add(ActionCategory.MULTIMEDIA)
        if (spec.allowTouchpad && hidMode == 1) add(ActionCategory.TOUCHPAD)
        add(ActionCategory.NONE)
    }

    /** True when [block] and [other] describe the same key action (RGB fields ignored). */
    fun sameAction(block: KeyBlock, other: KeyBlock): Boolean {
        if (block.action != other.action) return false
        return when (block.action) {
            KeyAction.NONE, KeyAction.AIRMOUSE -> true
            else -> block.modifier == other.modifier && block.keycode == other.keycode
        }
    }
}
