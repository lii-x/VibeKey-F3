package com.vibekey.f3.core.model

import com.vibekey.f3.core.hid.HidKeyCatalog

enum class KeyAction(val wire: Int, val label: String) {
    NONE(0, "无动作"),
    KEYBOARD(1, "键盘"),
    MOUSE(2, "鼠标"),
    MULTIMEDIA(3, "多媒体"),
    AIRMOUSE(4, "空中鼠标"),
    TOUCHPAD(5, "触摸板");

    companion object {
        fun fromWire(value: Int): KeyAction = entries.firstOrNull { it.wire == value } ?: NONE
    }
}

data class KeyBlock(
    var action: KeyAction = KeyAction.NONE,
    var modifier: Int = 0,
    var keycode: Int = 0,
    var rgbEnabled: Boolean = false,
    var rgbColor: Int = 0x20A0FF,
    var rgbBrightness: Int = 15,
) {
    fun copyBlock(): KeyBlock = copy()

    fun hidLabel(): String {
        return when (action) {
            KeyAction.NONE -> "无动作"
            KeyAction.KEYBOARD -> HidKeyCatalog.formatShortcut(modifier, keycode).ifEmpty {
                "键盘（未设置）"
            }
            KeyAction.MOUSE -> KeyActionCatalog.mouseLabel(keycode)?.let { "鼠标 $it" }
                ?: "鼠标 0x%02X".format(keycode)
            KeyAction.MULTIMEDIA -> KeyActionCatalog.mediaLabel(keycode)
                ?: "多媒体 0x%02X".format(keycode)
            KeyAction.AIRMOUSE -> "空中鼠标"
            KeyAction.TOUCHPAD -> KeyActionCatalog.touchpadLabel(keycode)?.let { "触摸板 · $it" }
                ?: "触摸板手势 $keycode"
        }
    }

    /** Card / summary label: web-compatible shortcut text for keyboard blocks, otherwise hidLabel(). */
    fun summaryLabel(): String = when (action) {
        KeyAction.NONE -> "未设置"
        KeyAction.KEYBOARD -> HidKeyCatalog.formatShortcut(modifier, keycode).ifEmpty { "未设置" }
        else -> hidLabel()
    }
}

enum class ModeGroup(val label: String) {
    C1("C1 模式"),
    C2("C2 模式"),
    C3("C3 模式"),
    L1("L1 模式"),
    L2("L2 模式"),
    L3("L3 模式"),
    EC_PRESS("EC 按下模式"),
}

/** One card's touchpad simulation profile (firmware key_tp_profile_t, 176 bytes). */
data class TpProfile(
    var enabled: Boolean = true,
    var travelPct: Int = 45,
    var startPct: Int = 75,
    var stepMs: Int = 10,
    var durationMs: Int = 200,
    var tapMs: Int = 60,
    var cooldownMs: Int = 120,
    var holdMs: Int = 20,
    var customCount: Int = 0,
    var customIntervalMs: Int = 10,
    /** Flat [x0, y0, x1, y1, ...] in 0..32767, at most 40 points. */
    var customPts: MutableList<Int> = mutableListOf(),
) {
    fun copyProfile(): TpProfile = copy(customPts = customPts.toMutableList())
}

const val TP_CARD_EC_CW = 7
const val TP_CARD_EC_CW_PRESS = 8
const val TP_CARD_EC_PRESS = 9
const val TP_CARD_EC_CCW_PRESS = 10
const val TP_CARD_EC_CCW = 11
const val TP_CARD_EC_TAP = 12
const val TP_CARD_EC_DBL = 13
const val TP_CARD_EC_LNG = 14
const val TP_CARD_COUNT = 15

val TP_CARD_LABELS: List<String> = listOf(
    "C1", "C2", "C3", "L1", "L2", "L3", "EC",
    "EC-常规滚动上", "EC-按压滚动上", "EC-按下", "EC-按压滚动下", "EC-常规滚动下",
    "EC-按下·单击", "EC-按下·双击", "EC-按下·长按",
)

fun KeyConfig.tpProfileForCard(card: Int): TpProfile {
    val c = card.coerceIn(0, TP_CARD_COUNT - 1)
    while (tpProfiles.size < TP_CARD_COUNT) tpProfiles.add(TpProfile())
    return tpProfiles[c]
}

fun KeyConfig.modeOf(group: ModeGroup): Int = when (group) {
    ModeGroup.C1 -> cMode[0]
    ModeGroup.C2 -> cMode[1]
    ModeGroup.C3 -> cMode[2]
    ModeGroup.L1 -> lMode[0]
    ModeGroup.L2 -> lMode[1]
    ModeGroup.L3 -> lMode[2]
    ModeGroup.EC_PRESS -> ecPressMode
}

fun KeyConfig.setMode(group: ModeGroup, value: Int) {
    val v = if (value == 1) 1 else 0
    when (group) {
        ModeGroup.C1 -> cMode[0] = v
        ModeGroup.C2 -> cMode[1] = v
        ModeGroup.C3 -> cMode[2] = v
        ModeGroup.L1 -> lMode[0] = v
        ModeGroup.L2 -> lMode[1] = v
        ModeGroup.L3 -> lMode[2] = v
        ModeGroup.EC_PRESS -> ecPressMode = v
    }
}

data class KeyConfig(
    var airMouseMode: Int = 1,
    var airMouseSpeed: Int = 1,
    var airMouseDir: Int = 0,
    var sleepMin: Int = 45,
    var shakeEnabled: Boolean = false,
    var shakeSens: Int = 1,
    var shakeKey: KeyBlock = KeyBlock(),
    val keys: MutableList<KeyBlock> = mutableListOf(cBlock(KeyAction.KEYBOARD, 0x40, 0x00), cBlock(KeyAction.KEYBOARD, 0x00, 0x28), cBlock(KeyAction.KEYBOARD, 0x00, 0x2A)),
    val cMode: MutableList<Int> = mutableListOf(0, 0, 0),
    val cTap: MutableList<KeyBlock> = MutableList(3) { KeyBlock() },
    val cDbl: MutableList<KeyBlock> = MutableList(3) { KeyBlock() },
    val cLng: MutableList<KeyBlock> = MutableList(3) { KeyBlock() },
    val lMode: MutableList<Int> = mutableListOf(0, 0, 0),
    val lKey: MutableList<KeyBlock> = mutableListOf(
        KeyBlock(KeyAction.AIRMOUSE),
        KeyBlock(KeyAction.MOUSE, keycode = 1),
        KeyBlock(KeyAction.MOUSE, keycode = 2),
    ),
    val lTap: MutableList<KeyBlock> = MutableList(3) { KeyBlock() },
    val lDbl: MutableList<KeyBlock> = MutableList(3) { KeyBlock() },
    val lLng: MutableList<KeyBlock> = MutableList(3) { KeyBlock() },
    var ecCw: KeyBlock = KeyBlock(KeyAction.MOUSE, keycode = 5),
    var ecPress: KeyBlock = KeyBlock(KeyAction.MOUSE, keycode = 4),
    var ecCcw: KeyBlock = KeyBlock(KeyAction.MOUSE, keycode = 6),
    var ecPressMode: Int = 1,
    var ecPressDbl: KeyBlock = KeyBlock(),
    var ecPressLng: KeyBlock = KeyBlock(),
    var ecPressTap: KeyBlock = KeyBlock(KeyAction.MOUSE, keycode = 4),
    var ecCwPress: KeyBlock = KeyBlock(KeyAction.KEYBOARD, keycode = 0x50),
    var ecCcwPress: KeyBlock = KeyBlock(KeyAction.KEYBOARD, keycode = 0x4F),
    var hidTransport: Int = 1,
    var btEnFlags: Int = 3,
    var tpEnabled: Int = 1,
    var tpTravelPct: Int = 45,
    var tpStartPct: Int = 75,
    var tpStepMs: Int = 10,
    var tpDurationMs: Int = 200,
    var tpTapMs: Int = 60,
    var tpCooldownMs: Int = 120,
    var tpHoldMs: Int = 20,
    /** Legacy whole-slot custom trajectory tail (WRITE payload[330..493]). */
    var tpCustomCount: Int = 0,
    var tpCustomIntervalMs: Int = 10,
    val tpCustomPts: MutableList<Int> = mutableListOf(),
    /** Per-card profiles: 0=C1 1=C2 2=C3 3=L1 4=L2 5=L3 6=EC; 7..14=EC 各动作块独立自定义轨迹 */
    val tpProfiles: MutableList<TpProfile> = MutableList(TP_CARD_COUNT) { TpProfile() },
    var hidMode: Int = 0,
    var rawLen: Int = 0,
) {
    fun deepCopy(): KeyConfig = copy(
        shakeKey = shakeKey.copyBlock(),
        keys = keys.map { it.copyBlock() }.toMutableList(),
        cMode = cMode.toMutableList(),
        cTap = cTap.map { it.copyBlock() }.toMutableList(),
        cDbl = cDbl.map { it.copyBlock() }.toMutableList(),
        cLng = cLng.map { it.copyBlock() }.toMutableList(),
        lMode = lMode.toMutableList(),
        lKey = lKey.map { it.copyBlock() }.toMutableList(),
        lTap = lTap.map { it.copyBlock() }.toMutableList(),
        lDbl = lDbl.map { it.copyBlock() }.toMutableList(),
        lLng = lLng.map { it.copyBlock() }.toMutableList(),
        ecCw = ecCw.copyBlock(),
        ecPress = ecPress.copyBlock(),
        ecCcw = ecCcw.copyBlock(),
        ecPressDbl = ecPressDbl.copyBlock(),
        ecPressLng = ecPressLng.copyBlock(),
        ecPressTap = ecPressTap.copyBlock(),
        ecCwPress = ecCwPress.copyBlock(),
        ecCcwPress = ecCcwPress.copyBlock(),
        tpCustomPts = tpCustomPts.toMutableList(),
        tpProfiles = tpProfiles.map { it.copyProfile() }.toMutableList(),
    )

    /** Copies the legacy whole-slot touchpad params into all per-card profiles (old firmware fallback). */
    fun syncLegacyTpToProfiles() {
        val base = TpProfile(
            enabled = tpEnabled != 0,
            travelPct = tpTravelPct,
            startPct = tpStartPct,
            stepMs = tpStepMs,
            durationMs = tpDurationMs,
            tapMs = tpTapMs,
            cooldownMs = tpCooldownMs,
            holdMs = tpHoldMs,
            customCount = tpCustomCount,
            customIntervalMs = tpCustomIntervalMs,
            customPts = tpCustomPts.toMutableList(),
        )
        tpProfiles.clear()
        repeat(TP_CARD_COUNT) { tpProfiles.add(base.copyProfile()) }
    }

    companion object {
        private fun cBlock(action: KeyAction, modifier: Int = 0, keycode: Int = 0): KeyBlock =
            KeyBlock(action = action, modifier = modifier, keycode = keycode, rgbEnabled = true)

        fun default(): KeyConfig = KeyConfig()
    }
}