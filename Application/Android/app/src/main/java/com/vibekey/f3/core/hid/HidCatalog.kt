package com.vibekey.f3.core.hid

/**
 * Standard HID keyboard values exposed by the app.
 *
 * The catalog mirrors the web editor's HID_KEYS / MODIFIERS tables: full standard keyboard keys
 * (letters, digits, punctuation, navigation, arrows, F1-F12) plus modifier-only keys. It is also
 * the single source of truth for the on-screen virtual keyboard and `formatShortcut()` labels.
 */
data class HidKey(
    val id: String,
    val label: String,
    val shortLabel: String,
    val modifier: Int,
    val keycode: Int,
    val androidKeyCode: Int,
) {
    val isModifierOnly: Boolean get() = keycode == 0
}

/** One HID keyboard modifier bit (report byte 0), matching the web VKBD_MODS_L/R tables. */
data class HidModifier(
    val bit: Int,
    val label: String,
    val title: String,
    val rightHand: Boolean,
)

/** One keycap on the virtual keyboard. Either [modifierBit] (modifier keycap) or [hid] is set. */
data class VkbdKey(
    val label: String,
    val modifierBit: Int? = null,
    val hid: Int? = null,
) {
    val isModifier: Boolean get() = modifierBit != null
}

object HidKeyCatalog {
    // Android KeyEvent key codes used by the local accessibility trigger matcher.
    private const val KEYCODE_A = 29
    private const val KEYCODE_Z = 45
    private const val KEYCODE_0 = 7
    private const val KEYCODE_9 = 16
    private const val KEYCODE_COMMA = 55
    private const val KEYCODE_PERIOD = 56
    private const val KEYCODE_ALT_LEFT = 57
    private const val KEYCODE_ALT_RIGHT = 58
    private const val KEYCODE_SHIFT_LEFT = 59
    private const val KEYCODE_SHIFT_RIGHT = 60
    private const val KEYCODE_TAB = 61
    private const val KEYCODE_SPACE = 62
    private const val KEYCODE_ENTER = 66
    private const val KEYCODE_DEL = 67
    private const val KEYCODE_GRAVE = 68
    private const val KEYCODE_MINUS = 69
    private const val KEYCODE_EQUALS = 70
    private const val KEYCODE_LEFT_BRACKET = 71
    private const val KEYCODE_RIGHT_BRACKET = 72
    private const val KEYCODE_BACKSLASH = 73
    private const val KEYCODE_SEMICOLON = 74
    private const val KEYCODE_APOSTROPHE = 75
    private const val KEYCODE_SLASH = 76
    private const val KEYCODE_PAGE_UP = 92
    private const val KEYCODE_PAGE_DOWN = 93
    private const val KEYCODE_ESCAPE = 111
    private const val KEYCODE_FORWARD_DEL = 112
    private const val KEYCODE_CTRL_LEFT = 113
    private const val KEYCODE_CTRL_RIGHT = 114
    private const val KEYCODE_CAPS_LOCK = 115
    private const val KEYCODE_SCROLL_LOCK = 116
    private const val KEYCODE_META_LEFT = 117
    private const val KEYCODE_META_RIGHT = 118
    private const val KEYCODE_SYSRQ = 120
    private const val KEYCODE_BREAK = 121
    private const val KEYCODE_MOVE_HOME = 122
    private const val KEYCODE_MOVE_END = 123
    private const val KEYCODE_INSERT = 124
    private const val KEYCODE_F1 = 131
    private const val KEYCODE_DPAD_UP = 19
    private const val KEYCODE_DPAD_DOWN = 20
    private const val KEYCODE_DPAD_LEFT = 21
    private const val KEYCODE_DPAD_RIGHT = 22

    /** Left/right modifier bits, in the web MODIFIERS order. */
    val modifiers: List<HidModifier> = listOf(
        HidModifier(0x01, "LCtrl", "左 Ctrl (LCtrl)", rightHand = false),
        HidModifier(0x02, "LShift", "左 Shift (LShift)", rightHand = false),
        HidModifier(0x04, "LAlt", "左 Alt (LAlt)", rightHand = false),
        HidModifier(0x08, "LWin", "左 Win (LWin)", rightHand = false),
        HidModifier(0x10, "RCtrl", "右 Ctrl (RCtrl)", rightHand = true),
        HidModifier(0x20, "RShift", "右 Shift (RShift)", rightHand = true),
        HidModifier(0x40, "RAlt", "右 Alt (RAlt)", rightHand = true),
        HidModifier(0x80, "RWin", "右 Win (RWin)", rightHand = true),
    )

    val modifiersLeft: List<HidModifier> get() = modifiers.filter { !it.rightHand }
    val modifiersRight: List<HidModifier> get() = modifiers.filter { it.rightHand }

    /**
     * Virtual keyboard rows, copied from web/js/17-vkbd.js (VKBD_ROWS).
     * Modifier keycaps carry their own bit so left/right Shift/Ctrl/Alt stay unambiguous.
     */
    val vkbdRows: List<List<VkbdKey>> = listOf(
        listOf(
            VkbdKey("Esc", hid = 41),
            VkbdKey("F1", hid = 58), VkbdKey("F2", hid = 59), VkbdKey("F3", hid = 60),
            VkbdKey("F4", hid = 61), VkbdKey("F5", hid = 62), VkbdKey("F6", hid = 63),
            VkbdKey("F7", hid = 64), VkbdKey("F8", hid = 65), VkbdKey("F9", hid = 66),
            VkbdKey("F10", hid = 67), VkbdKey("F11", hid = 68), VkbdKey("F12", hid = 69),
        ),
        listOf(
            VkbdKey("`", hid = 53), VkbdKey("1", hid = 30), VkbdKey("2", hid = 31),
            VkbdKey("3", hid = 32), VkbdKey("4", hid = 33), VkbdKey("5", hid = 34),
            VkbdKey("6", hid = 35), VkbdKey("7", hid = 36), VkbdKey("8", hid = 37),
            VkbdKey("9", hid = 38), VkbdKey("0", hid = 39), VkbdKey("-", hid = 45),
            VkbdKey("=", hid = 46), VkbdKey("Bksp", hid = 42),
        ),
        listOf(
            VkbdKey("Tab", hid = 43), VkbdKey("Q", hid = 20), VkbdKey("W", hid = 26),
            VkbdKey("E", hid = 8), VkbdKey("R", hid = 21), VkbdKey("T", hid = 23),
            VkbdKey("Y", hid = 28), VkbdKey("U", hid = 24), VkbdKey("I", hid = 12),
            VkbdKey("O", hid = 18), VkbdKey("P", hid = 19), VkbdKey("[", hid = 47),
            VkbdKey("]", hid = 48), VkbdKey("\\", hid = 49),
        ),
        listOf(
            VkbdKey("Caps", hid = 57), VkbdKey("A", hid = 4), VkbdKey("S", hid = 22),
            VkbdKey("D", hid = 7), VkbdKey("F", hid = 9), VkbdKey("G", hid = 10),
            VkbdKey("H", hid = 11), VkbdKey("J", hid = 13), VkbdKey("K", hid = 14),
            VkbdKey("L", hid = 15), VkbdKey(";", hid = 51), VkbdKey("'", hid = 52),
            VkbdKey("Enter", hid = 40),
        ),
        listOf(
            VkbdKey("Shift", modifierBit = 0x02), VkbdKey("Z", hid = 29), VkbdKey("X", hid = 27),
            VkbdKey("C", hid = 6), VkbdKey("V", hid = 25), VkbdKey("B", hid = 5),
            VkbdKey("N", hid = 17), VkbdKey("M", hid = 16), VkbdKey(",", hid = 54),
            VkbdKey(".", hid = 55), VkbdKey("/", hid = 56),
            VkbdKey("Shift", modifierBit = 0x20),
        ),
        listOf(
            VkbdKey("Ctrl", modifierBit = 0x01), VkbdKey("Alt", modifierBit = 0x04),
            VkbdKey("Win", modifierBit = 0x08), VkbdKey("Space", hid = 44),
            VkbdKey("Alt", modifierBit = 0x40), VkbdKey("Ctrl", modifierBit = 0x10),
            VkbdKey("←", hid = 80), VkbdKey("↑", hid = 82),
            VkbdKey("↓", hid = 81), VkbdKey("→", hid = 79),
        ),
        listOf(
            VkbdKey("Ins", hid = 73), VkbdKey("Home", hid = 74), VkbdKey("PgUp", hid = 75),
            VkbdKey("Del", hid = 76), VkbdKey("End", hid = 77), VkbdKey("PgDn", hid = 78),
        ),
    )

    private data class KeyDef(val id: String, val label: String, val keycode: Int, val androidKeyCode: Int)

    private val standardKeys: List<KeyDef> = buildList {
        for (i in 0 until 26) {
            add(KeyDef(('a' + i).toString(), ('A' + i).toString(), 4 + i, KEYCODE_A + i))
        }
        for (n in 1..9) add(KeyDef(n.toString(), n.toString(), 29 + n, KEYCODE_0 + n))
        add(KeyDef("0", "0", 39, KEYCODE_0))
        add(KeyDef("enter", "Enter", 40, KEYCODE_ENTER))
        add(KeyDef("esc", "Esc", 41, KEYCODE_ESCAPE))
        add(KeyDef("backspace", "Backspace", 42, KEYCODE_DEL))
        add(KeyDef("tab", "Tab", 43, KEYCODE_TAB))
        add(KeyDef("space", "Space", 44, KEYCODE_SPACE))
        add(KeyDef("minus", "-", 45, KEYCODE_MINUS))
        add(KeyDef("equals", "=", 46, KEYCODE_EQUALS))
        add(KeyDef("left_bracket", "[", 47, KEYCODE_LEFT_BRACKET))
        add(KeyDef("right_bracket", "]", 48, KEYCODE_RIGHT_BRACKET))
        add(KeyDef("backslash", "\\", 49, KEYCODE_BACKSLASH))
        add(KeyDef("semicolon", ";", 51, KEYCODE_SEMICOLON))
        add(KeyDef("quote", "'", 52, KEYCODE_APOSTROPHE))
        add(KeyDef("grave", "`", 53, KEYCODE_GRAVE))
        add(KeyDef("comma", ",", 54, KEYCODE_COMMA))
        add(KeyDef("period", ".", 55, KEYCODE_PERIOD))
        add(KeyDef("slash", "/", 56, KEYCODE_SLASH))
        add(KeyDef("caps_lock", "CapsLock", 57, KEYCODE_CAPS_LOCK))
        for (i in 1..12) add(KeyDef("f$i", "F$i", 0x3A + (i - 1), KEYCODE_F1 + (i - 1)))
        add(KeyDef("print_screen", "PrintScreen", 70, KEYCODE_SYSRQ))
        add(KeyDef("scroll_lock", "ScrollLock", 71, KEYCODE_SCROLL_LOCK))
        add(KeyDef("pause", "Pause", 72, KEYCODE_BREAK))
        add(KeyDef("insert", "Insert", 73, KEYCODE_INSERT))
        add(KeyDef("home", "Home", 74, KEYCODE_MOVE_HOME))
        add(KeyDef("page_up", "PageUp", 75, KEYCODE_PAGE_UP))
        add(KeyDef("delete", "Delete", 76, KEYCODE_FORWARD_DEL))
        add(KeyDef("end", "End", 77, KEYCODE_MOVE_END))
        add(KeyDef("page_down", "PageDown", 78, KEYCODE_PAGE_DOWN))
        add(KeyDef("arrow_right", "→", 79, KEYCODE_DPAD_RIGHT))
        add(KeyDef("arrow_left", "←", 80, KEYCODE_DPAD_LEFT))
        add(KeyDef("arrow_down", "↓", 81, KEYCODE_DPAD_DOWN))
        add(KeyDef("arrow_up", "↑", 82, KEYCODE_DPAD_UP))
    }

    val all: List<HidKey> = buildList {
        // Keep the four original legacy IDs first for old bindings/tests.
        add(HidKey("alt_right", "RAlt", "RAlt", 0x40, 0x00, KEYCODE_ALT_RIGHT))
        add(HidKey("alt_left", "LAlt", "LAlt", 0x04, 0x00, KEYCODE_ALT_LEFT))
        add(HidKey("ctrl_right", "RCtrl", "RCtrl", 0x10, 0x00, KEYCODE_CTRL_RIGHT))
        add(HidKey("ctrl_left", "LCtrl", "LCtrl", 0x01, 0x00, KEYCODE_CTRL_LEFT))
        add(HidKey("shift_left", "LShift", "LShift", 0x02, 0x00, KEYCODE_SHIFT_LEFT))
        add(HidKey("shift_right", "RShift", "RShift", 0x20, 0x00, KEYCODE_SHIFT_RIGHT))
        add(HidKey("win_left", "LWin", "LWin", 0x08, 0x00, KEYCODE_META_LEFT))
        add(HidKey("win_right", "RWin", "RWin", 0x80, 0x00, KEYCODE_META_RIGHT))
        for (k in standardKeys) {
            add(HidKey(k.id, k.label, k.label, 0x00, k.keycode, k.androidKeyCode))
        }
    }

    private val byId: Map<String, HidKey> = all.associateBy { it.id }
    private val byHid: Map<Pair<Int, Int>, HidKey> = all.associateBy { it.modifier to it.keycode }
    private val byKeycode: Map<Int, HidKey> = all
        .filter { it.modifier == 0 && it.keycode > 0 }
        .associateBy { it.keycode }

    fun find(id: String): HidKey? = byId[id]

    fun findByHid(modifier: Int, keycode: Int): HidKey? =
        byHid[(modifier and 0xFF) to (keycode and 0xFF)]

    /** Human-readable web-compatible shortcut text: LCtrl+LShift+[ / LCtrl / A / 未设置(""). */
    fun formatShortcut(modifier: Int, keycode: Int): String {
        val mods = modifiers.filter { (modifier and it.bit) != 0 }.map { it.label }
        val kc = keycode and 0xFF
        val keyStr = when {
            kc == 0 -> ""
            byKeycode.containsKey(kc) -> byKeycode.getValue(kc).label
            else -> "HID 0x%02X".format(kc)
        }
        return when {
            mods.isNotEmpty() && keyStr.isNotEmpty() -> (mods + keyStr).joinToString("+")
            mods.isNotEmpty() -> mods.joinToString("+")
            else -> keyStr
        }
    }
}