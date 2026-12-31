package com.vibekey.f3.core.mapping

import com.vibekey.f3.core.hid.HidKey
import com.vibekey.f3.core.hid.HidKeyCatalog
import com.vibekey.f3.core.model.ActionCategory
import com.vibekey.f3.core.model.EditTargetSpec
import com.vibekey.f3.core.model.KeyAction
import com.vibekey.f3.core.model.KeyActionCatalog
import com.vibekey.f3.core.model.KeyBlock
import com.vibekey.f3.core.model.KeyConfig
import com.vibekey.f3.core.model.KeyGroupKind
import com.vibekey.f3.core.model.KeyGroupSpec
import com.vibekey.f3.core.model.LogicalKeyCatalog
import com.vibekey.f3.core.model.LogicalKeySpec
import com.vibekey.f3.core.model.modeOf
import com.vibekey.f3.core.model.TpProfile
import com.vibekey.f3.core.model.setMode
import com.vibekey.f3.core.model.tpProfileForCard
import com.vibekey.f3.trigger.AppAction

/**
 * Editable state of one target (main key / gesture / EC sub-action) inside a key group sheet.
 *
 * Mirrors the web/Studio modal: a key action is a category (键盘组合 / 鼠标 / 多媒体 / 触摸板手势 /
 * 无动作) plus a sub-choice (standard HID key, mouse button, air-mouse toggle, media key or
 * touchpad gesture). [initialBlock] is the device block when a config is loaded, otherwise the
 * locally remembered block, so an untouched sheet never produces a change.
 */
class KeyEditDraft(
    val target: EditTargetSpec,
    val spec: LogicalKeySpec,
    val initialLabel: String,
    val initialHidId: String,
    val initialAction: AppAction,
    val deviceBlock: KeyBlock?,
    val loaded: Boolean,
    val initialBlock: KeyBlock,
    private val originalBinding: KeyBinding?,
) {
    var category: ActionCategory = ActionCategory.NONE

    /** HID keyboard report byte 0 (modifier bitmap). Valid when [category] == KEYBOARD. */
    var keyboardModifier: Int =
        if (initialBlock.action == KeyAction.KEYBOARD) initialBlock.modifier and 0xFF else 0

    /** HID keyboard usage id (0 = modifier-only). Valid when [category] == KEYBOARD. */
    var keyboardKeycode: Int =
        if (initialBlock.action == KeyAction.KEYBOARD) initialBlock.keycode and 0xFF else 0

    /**
     * Convenience single-key view over [keyboardModifier] / [keyboardKeycode].
     * Combinations (and unknown HID usages) return null; use [setKeyboard] for those.
     */
    var hidId: String?
        get() = HidKeyCatalog.findByHid(keyboardModifier, keyboardKeycode)?.id
        set(value) {
            val key = value?.let { HidKeyCatalog.find(it) } ?: return
            keyboardModifier = key.modifier and 0xFF
            keyboardKeycode = key.keycode and 0xFF
            category = ActionCategory.KEYBOARD
        }

    var airMouse: Boolean = false
    var subKey: Int = 0

    init {
        when (initialBlock.action) {
            KeyAction.KEYBOARD -> category = ActionCategory.KEYBOARD
            KeyAction.MOUSE -> {
                category = ActionCategory.MOUSE
                subKey = initialBlock.keycode
            }
            KeyAction.AIRMOUSE -> {
                category = ActionCategory.MOUSE
                airMouse = true
            }
            KeyAction.MULTIMEDIA -> {
                category = ActionCategory.MULTIMEDIA
                subKey = initialBlock.keycode
            }
            KeyAction.TOUCHPAD -> {
                category = ActionCategory.TOUCHPAD
                subKey = initialBlock.keycode
            }
            KeyAction.NONE -> category = ActionCategory.NONE
        }
    }

    val hid: HidKey? get() = HidKeyCatalog.findByHid(keyboardModifier, keyboardKeycode)

    /** Writes a full keyboard shortcut (modifier bitmap + main HID usage; usage 0 = modifier-only). */
    fun setKeyboard(modifier: Int, keycode: Int) {
        category = ActionCategory.KEYBOARD
        keyboardModifier = modifier and 0xFF
        keyboardKeycode = keycode and 0xFF
    }

    /** Clears the action to NONE and zeroes the keyboard shortcut fields. */
    fun clearAction() {
        category = ActionCategory.NONE
        keyboardModifier = 0
        keyboardKeycode = 0
    }

    /** HID used when switching from a non-keyboard action back to 键盘组合 without picking a new key. */
    val preferredKeyboardHidId: String?
        get() = originalBinding?.hidId?.takeIf { HidKeyCatalog.find(it) != null }

    /** Payload for local label/action preservation when building the updated [KeyBinding]. */
    val original: KeyBinding? get() = originalBinding

    /** Device wire block described by the current editor selection. */
    val currentBlock: KeyBlock
        get() = when (category) {
            ActionCategory.KEYBOARD ->
                KeyBlock(KeyAction.KEYBOARD, keyboardModifier and 0xFF, keyboardKeycode and 0xFF)
            ActionCategory.MOUSE -> if (airMouse) {
                KeyBlock(KeyAction.AIRMOUSE)
            } else {
                KeyBlock(KeyAction.MOUSE, 0, subKey)
            }
            ActionCategory.MULTIMEDIA -> KeyBlock(KeyAction.MULTIMEDIA, 0, subKey)
            ActionCategory.TOUCHPAD -> KeyBlock(KeyAction.TOUCHPAD, 0, subKey)
            ActionCategory.NONE -> KeyBlock(KeyAction.NONE)
        }

    /** Text shown in the keyboard value box / compact action name. */
    val keyText: String
        get() = when (category) {
            ActionCategory.KEYBOARD ->
                HidKeyCatalog.formatShortcut(keyboardModifier, keyboardKeycode).ifEmpty { "未设置" }
            ActionCategory.MOUSE -> if (airMouse) "空中鼠标" else mouseSubLabel(subKey)
            ActionCategory.MULTIMEDIA -> KeyActionCatalog.mediaLabel(subKey) ?: "未知键值 0x%02X".format(subKey)
            ActionCategory.TOUCHPAD -> KeyActionCatalog.touchpadLabel(subKey) ?: "未知手势 $subKey"
            ActionCategory.NONE -> "无动作"
        }

    /** Text shown in the right-hand (sub-type) dropdown for mouse / multimedia / touchpad. */
    val subText: String
        get() = when (category) {
            ActionCategory.MOUSE -> if (airMouse) "空中鼠标" else mouseSubLabel(subKey)
            ActionCategory.MULTIMEDIA -> KeyActionCatalog.mediaLabel(subKey) ?: "未知键值 0x%02X".format(subKey)
            ActionCategory.TOUCHPAD -> KeyActionCatalog.touchpadLabel(subKey) ?: "未知手势 $subKey"
            else -> ""
        }

    /** Short summary for gesture chips (未设置 when there is no action). */
    val summaryText: String get() = currentBlock.summaryLabel()

    val hasSubChoice: Boolean
        get() = category == ActionCategory.MOUSE ||
            category == ActionCategory.MULTIMEDIA ||
            category == ActionCategory.TOUCHPAD

    val blockChanged: Boolean get() = !KeyActionCatalog.sameAction(currentBlock, initialBlock)

    /** Local binding changed (keyboard shortcut or local key block edited). */
    val bindingChanged: Boolean
        get() = blockChanged

    val needsDeviceWrite: Boolean
        get() = loaded && deviceBlock != null && !KeyActionCatalog.sameAction(deviceBlock, currentBlock)

    private fun mouseSubLabel(code: Int): String =
        KeyActionCatalog.mouseLabel(code) ?: if (code == 0) "未设置" else "未知键值 $code"

    companion object {
        fun hidMatches(block: KeyBlock, hid: HidKey): Boolean =
            block.action == KeyAction.KEYBOARD && block.modifier == hid.modifier && block.keycode == hid.keycode
    }
}

/** Per-key RGB backlight values (C1–C3): enabled switch, opaque-free 0xRRGGBB colour, brightness 0–30. */
data class RgbSetting(
    val enabled: Boolean,
    val color: Int,
    val brightness: Int,
)

/**
 * Holds the draft for every target of one physical key group while the edit sheet is open.
 * Applying the result touches the device config only when something really changed, so simply
 * opening and closing the sheet never marks the config dirty.
 *
 * [localRgb] is the locally remembered RGB preference for this C key / slot. It lets C-key RGB
 * be edited before the device config is read and, once a config is loaded, shows up as a pending
 * device change until it is written. [localMode] is the locally remembered 常规/手势 mode used
 * while no device config is loaded.
 */
class KeyGroupEditSession(
    val group: KeyGroupSpec,
    val loadedConfig: KeyConfig?,
    bindings: Map<String, KeyBinding>,
    localRgb: RgbSetting? = null,
    localMode: Int? = null,
    localAirMouse: AirMouseStore.Setting? = null,
) {
    val loaded: Boolean = loadedConfig != null
    val originalMode: Int = originalMode(group, loadedConfig, localMode)
    var mode: Int = originalMode

    private val initialAirMouseMode: Int =
        loadedConfig?.airMouseMode ?: localAirMouse?.mode ?: KeyConfig.default().airMouseMode
    private val initialAirMouseSpeed: Int =
        loadedConfig?.airMouseSpeed ?: localAirMouse?.speed ?: KeyConfig.default().airMouseSpeed
    var airMouseMode: Int = initialAirMouseMode.coerceIn(0, 2)
    var airMouseSpeed: Int = initialAirMouseSpeed.coerceIn(0, 2)

    /** Per-card touchpad profile index: 0=C1 1=C2 2=C3 3=L1 4=L2 5=L3 6=EC. */
    val tpCard: Int? = when (group.kind) {
        KeyGroupKind.C -> group.id.removePrefix("c").toIntOrNull()?.minus(1)?.takeIf { it in 0..2 }
        KeyGroupKind.L -> group.id.removePrefix("l").toIntOrNull()?.let { it + 2 }?.takeIf { it in 3..5 }
        KeyGroupKind.EC -> 6
        else -> null
    }

    private val initialTpProfile: TpProfile =
        if (loadedConfig != null && tpCard != null) {
            loadedConfig.tpProfileForCard(tpCard).copyProfile()
        } else {
            TpProfile()
        }

    /** Editable copy of this card's touchpad profile while the sheet is open. */
    var tpProfile: TpProfile = initialTpProfile.copyProfile()

    /* 12-28: EC 各动作块独立自定义轨迹卡(7..14)，参数仍共用 6=EC 的 tpProfile */
    private val initialTpCustomProfiles: Map<Int, TpProfile> =
        (7..14).associateWith { slot ->
            if (loadedConfig != null) loadedConfig.tpProfileForCard(slot).copyProfile() else TpProfile()
        }
    val tpCustomProfiles: MutableMap<Int, TpProfile> =
        initialTpCustomProfiles.mapValues { it.value.copyProfile() }.toMutableMap()

    fun tpProfileForSlot(slot: Int): TpProfile {
        if (slot <= 6) return tpProfile
        return tpCustomProfiles.getOrPut(slot) {
            initialTpCustomProfiles[slot]?.copyProfile() ?: TpProfile()
        }
    }

    /** EC 当前模式生效且选了「触摸板+自定义轨迹(6)」的动作块对应槽位(按显示顺序)。 */
    val ecCustomSlots: List<Int>
        get() {
            if (group.kind != KeyGroupKind.EC) return emptyList()
            val slotBySpec = mapOf(
                "ec.cw" to 7, "ec.cw.press" to 8, "ec.press" to 9,
                "ec.ccw.press" to 10, "ec.ccw" to 11,
                "ec.press.tap" to 12, "ec.press.dbl" to 13, "ec.press.lng" to 14,
            )
            val order = if (mode == 1) listOf(
                "ec.cw", "ec.cw.press", "ec.press.tap", "ec.press.dbl", "ec.press.lng",
                "ec.ccw.press", "ec.ccw",
            ) else listOf("ec.cw", "ec.press", "ec.ccw")
            return order.mapNotNull { id ->
                val d = drafts[id]
                if (d != null && d.category == ActionCategory.TOUCHPAD && d.subKey == 6) slotBySpec[id] else null
            }
        }

    /** 当前需要显示轨迹录制框的 profile 槽位: EC 多块各一个，其余卡为当前卡片一个。 */
    val customTpSlots: List<Int>
        get() {
            if (group.kind == KeyGroupKind.EC) return ecCustomSlots
            val card = tpCard ?: return emptyList()
            val any = drafts.values.any { it.category == ActionCategory.TOUCHPAD && it.subKey == 6 }
            return if (any) listOf(card) else emptyList()
        }

    val tpChanged: Boolean
        get() = loaded && tpCard != null && (
            tpProfile != initialTpProfile ||
            initialTpCustomProfiles.any { (slot, init) -> tpCustomProfiles[slot] != init }
        )

    /** True when the trigger mode / sensitivity differs from what the sheet opened with. */
    val airMouseChanged: Boolean
        get() = airMouseMode != initialAirMouseMode || airMouseSpeed != initialAirMouseSpeed

    val drafts: LinkedHashMap<String, KeyEditDraft> = LinkedHashMap()

    /** C1..C3 index (0..2) when this group is one of the RGB backlit C keys, else null. */
    private val rgbIndex: Int? =
        if (group.kind == KeyGroupKind.C) group.id.removePrefix("c").toIntOrNull()?.minus(1) else null

    /** RGB backlight lives on the C key's main block (cfg.keys[i]), not on gesture blocks. */
    private val initialRgbBlock: KeyBlock? =
        if (loaded) rgbIndex?.let { loadedConfig?.keys?.getOrNull(it) } else null

    /** C1–C3 always support RGB editing; unread edits are kept as a local preference. */
    val supportsRgb: Boolean get() = rgbIndex != null

    private val initialRgb: RgbSetting = when {
        localRgb != null -> RgbSetting(
            enabled = localRgb.enabled,
            color = localRgb.color and 0xFFFFFF,
            brightness = localRgb.brightness.coerceIn(0, RGB_MAX_BRIGHTNESS),
        )
        initialRgbBlock != null -> RgbSetting(
            enabled = initialRgbBlock.rgbEnabled,
            color = initialRgbBlock.rgbColor and 0xFFFFFF,
            brightness = initialRgbBlock.rgbBrightness,
        )
        else -> RgbSetting(RGB_DEFAULT_ENABLED, RGB_DEFAULT_COLOR, RGB_DEFAULT_BRIGHTNESS)
    }

    var rgbEnabled: Boolean = initialRgb.enabled
    var rgbColor: Int = initialRgb.color
    var rgbBrightness: Int = initialRgb.brightness

    /** Current RGB values clamped to what can be stored / written. */
    val rgbValues: RgbSetting
        get() = RgbSetting(
            enabled = rgbEnabled,
            color = rgbColor and 0xFFFFFF,
            brightness = rgbBrightness.coerceIn(0, RGB_MAX_BRIGHTNESS),
        )

    /** True when the RGB controls differ from the values the sheet opened with. */
    val rgbChanged: Boolean get() = supportsRgb && rgbValues != initialRgb

    /** True when the current RGB values differ from the loaded device block (pending local pref included). */
    private val rgbDiffersFromDevice: Boolean
        get() {
            val base = initialRgbBlock ?: return false
            val v = rgbValues
            return base.rgbEnabled != v.enabled ||
                (base.rgbColor and 0xFFFFFF) != v.color ||
                base.rgbBrightness != v.brightness
        }

    init {
        for (target in group.targets) {
            val spec = LogicalKeyCatalog.find(target.specId) ?: continue
            val binding = bindings[target.specId]
            val block = loadedConfig?.let { spec.block(it) }
            val initialBlock = block ?: binding?.localBlock() ?: spec.block(KeyConfig.default())
            val initialHid = if (initialBlock.action == KeyAction.KEYBOARD) {
                HidKeyCatalog.findByHid(initialBlock.modifier, initialBlock.keycode)?.id.orEmpty()
            } else {
                ""
            }
            drafts[target.key] = KeyEditDraft(
                target = target,
                spec = spec,
                initialLabel = binding?.label?.takeIf { it.isNotBlank() } ?: spec.title,
                initialHidId = initialHid,
                initialAction = binding?.action ?: AppAction.NONE,
                deviceBlock = block,
                loaded = loaded,
                initialBlock = initialBlock,
                originalBinding = binding,
            )
        }
    }

    fun draft(key: String): KeyEditDraft? = drafts[key]

    fun visibleTargets(): List<EditTargetSpec> = group.visibleTargets(mode)

    /** True when 常规/手势 mode differs from what the sheet opened with (device or local mirror). */
    val modeChanged: Boolean
        get() = group.modeGroup != null && mode != originalMode

    val hasDeviceChanges: Boolean
        get() = loaded && (modeChanged || airMouseChanged || tpChanged || rgbDiffersFromDevice ||
            drafts.values.any { it.needsDeviceWrite })

    /** Applies mode and key-block changes into [cfg]. Returns true when anything changed. */
    fun applyDeviceChanges(cfg: KeyConfig): Boolean {
        if (!loaded) return false
        var changed = false
        val modeGroup = group.modeGroup
        if (modeChanged && modeGroup != null) {
            cfg.setMode(modeGroup, mode)
            changed = true
        }
        if (airMouseChanged) {
            if (cfg.airMouseMode != airMouseMode) {
                cfg.airMouseMode = airMouseMode
                changed = true
            }
            if (cfg.airMouseSpeed != airMouseSpeed) {
                cfg.airMouseSpeed = airMouseSpeed
                changed = true
            }
        }
        for (d in drafts.values) {
            if (!d.needsDeviceWrite) continue
            val cur = d.currentBlock
            val block = d.spec.block(cfg)
            block.action = cur.action
            block.modifier = cur.modifier
            block.keycode = cur.keycode
            changed = true
        }
        if (tpChanged) {
            val card = tpCard
            if (card != null) {
                while (cfg.tpProfiles.size <= card) cfg.tpProfiles.add(TpProfile())
                cfg.tpProfiles[card] = tpProfile.copyProfile()
                if (card == 6) {
                    /* 固件里 7..14 的参数统一取 6=EC 的参数，只各自保存自定义轨迹 */
                    for (slot in 7..14) {
                        val cur = cfg.tpProfiles.getOrNull(slot)?.copyProfile()
                            ?: TpProfile()
                        cur.enabled = tpProfile.enabled
                        cur.travelPct = tpProfile.travelPct
                        cur.startPct = tpProfile.startPct
                        cur.stepMs = tpProfile.stepMs
                        cur.durationMs = tpProfile.durationMs
                        cur.tapMs = tpProfile.tapMs
                        cur.cooldownMs = tpProfile.cooldownMs
                        cur.holdMs = tpProfile.holdMs
                        val custom = tpCustomProfiles[slot] ?: initialTpCustomProfiles[slot]
                        if (custom != null) {
                            cur.customCount = custom.customCount
                            cur.customIntervalMs = custom.customIntervalMs
                            cur.customPts.clear()
                            cur.customPts.addAll(custom.customPts)
                        }
                        while (cfg.tpProfiles.size <= slot) cfg.tpProfiles.add(TpProfile())
                        cfg.tpProfiles[slot] = cur
                    }
                }
                changed = true
            }
        }
        if (rgbDiffersFromDevice) {
            val index = rgbIndex
            val block = if (index != null) cfg.keys.getOrNull(index) else null
            if (block != null) {
                val v = rgbValues
                if (block.rgbEnabled != v.enabled || block.rgbColor != v.color || block.rgbBrightness != v.brightness) {
                    block.rgbEnabled = v.enabled
                    block.rgbColor = v.color
                    block.rgbBrightness = v.brightness
                    changed = true
                }
            }
        }
        return changed
    }

    fun changedBindings(): List<KeyBinding> =
        drafts.values.filter { it.bindingChanged }.map { d ->
            val cur = d.currentBlock
            val original = d.original
            KeyBinding(
                specId = d.spec.id,
                label = d.initialLabel,
                hidId = if (d.category == ActionCategory.KEYBOARD) {
                    d.hidId.orEmpty()
                } else {
                    original?.hidId ?: d.initialHidId
                },
                action = d.initialAction,
                localAction = cur.action,
                localModifier = cur.modifier,
                localKeycode = cur.keycode,
            )
        }

    companion object {
        /** Firmware caps RGB brightness at 30%; values above that are clamped on write. */
        const val RGB_MAX_BRIGHTNESS = 30
        const val RGB_DEFAULT_ENABLED = true
        const val RGB_DEFAULT_COLOR = 0x20A0FF
        const val RGB_DEFAULT_BRIGHTNESS = 15

        private fun originalMode(group: KeyGroupSpec, cfg: KeyConfig?, localMode: Int?): Int {
            val modeGroup = group.modeGroup ?: return 0
            val mode = cfg?.modeOf(modeGroup)
                ?: localMode
                ?: KeyConfig.default().modeOf(modeGroup)
            return if (mode == 1) 1 else 0
        }
    }
}

/**
 * Pure state transitions shared by the on-screen virtual keyboard and its unit tests.
 * Mirrors web/js/17-vkbd.js: modifier clicks apply immediately and keep the main key,
 * clicking the already-selected main key cancels it (modifier-only / none), and Clear resets.
 */
object VirtualKeyboardActions {
    /** Toggles [bit] in [currentMods], writes immediately to [draft] keeping its current main key. */
    fun toggleModifier(draft: KeyEditDraft, currentMods: Int, bit: Int): Int {
        val mods = (currentMods xor bit) and 0xFF
        val keycode = if (draft.category == ActionCategory.KEYBOARD) draft.keyboardKeycode else 0
        draft.setKeyboard(mods, keycode)
        return mods
    }

    /** Presses a main keycap: same key toggles off (modifier-only or none), otherwise replaces it. */
    fun pressKey(draft: KeyEditDraft, currentMods: Int, hid: Int) {
        val mods = currentMods and 0xFF
        val key = hid and 0xFF
        if (draft.category == ActionCategory.KEYBOARD && draft.keyboardKeycode == key) {
            if (mods == 0) draft.clearAction() else draft.setKeyboard(mods, 0)
        } else {
            draft.setKeyboard(mods, key)
        }
    }

    /** Clears the target shortcut (web vkbdClear). */
    fun clear(draft: KeyEditDraft) = draft.clearAction()
}
