package com.vibekey.f3.core.model

/**
 * Pure helpers for the Studio / web style device toolbar (槽位 / 休眠 / 模式 / 复制).
 * Kept free of Android types so the labels and copy-merge rules are unit tested on the JVM.
 */
object SlotToolbar {
    /** Slot index 0~3: 0~2 = 蓝牙1~3, 3 = USB independent 4th slot (aligned with web 12-21). */
    val slotIndices: List<Int> = listOf(0, 1, 2, 3)

    fun slotName(slot: Int): String = when (slot) {
        0 -> "蓝牙1"
        1 -> "蓝牙2"
        2 -> "蓝牙3"
        3 -> "USB"
        else -> "槽位${slot + 1}"
    }

    /** Device INFO reports activeSlot in 1..4 (4 = USB slot); map to the shared display name. */
    fun activeSlotName(activeSlot: Int?): String =
        activeSlot?.takeIf { it in 1..4 }?.let { slotName(it - 1) } ?: "未知"

    data class SleepOption(val minutes: Int, val label: String)

    /** Matches Studio / web sleep dropdown order and labels. */
    val sleepOptions: List<SleepOption> = listOf(
        SleepOption(45, "45 分钟"),
        SleepOption(60, "1 小时"),
        SleepOption(90, "1.5 小时"),
        SleepOption(120, "2 小时"),
        SleepOption(180, "3 小时"),
        SleepOption(0, "永不"),
    )

    /** Same text rules as the web config's sleepLabel(). */
    fun sleepLabel(minutes: Int): String = when {
        minutes <= 0 -> "永不"
        minutes == 90 -> "1.5 小时"
        minutes % 60 == 0 -> "${minutes / 60} 小时"
        else -> "$minutes 分钟"
    }

    /**
     * One valid combination of Bluetooth stacks + HID transport/mode.
     * Labels mirror the web config's closed-box text (12-22):
     * 双模 · BLE 键鼠 · 麦克风 / 仅 BR/EDR · 触摸板 · 麦克风 / 仅 BLE · 键鼠.
     */
    data class ModeOption(
        val btEnFlags: Int,
        val hidTransport: Int,
        val hidMode: Int,
        val label: String,
        val hidLabel: String,
    )

    /** Parent "模式" options shown before the HID submenu (same 3 choices as web #btModeSel). */
    data class BtModeOption(
        val btEnFlags: Int,
        val label: String,
        val description: String,
    )

    val btModeOptions: List<BtModeOption> = listOf(
        BtModeOption(3, "双模（BR/EDR + BLE）", "同时开启经典蓝牙与低功耗蓝牙"),
        BtModeOption(1, "仅 BR/EDR", "仅经典蓝牙（键鼠 / 麦克风链路）"),
        BtModeOption(2, "仅 BLE", "仅低功耗蓝牙（配置通道 / 信标）"),
    )

    /** Web parent select allows value 1/2/3; 0/invalid falls back to both stacks enabled. */
    fun currentBtMode(cfg: KeyConfig?): Int {
        val flags = (cfg ?: KeyConfig.default()).btEnFlags and 3
        return if (flags == 0) 3 else flags
    }

    fun btModeLabel(btEnFlags: Int): String =
        btModeOptions.firstOrNull { it.btEnFlags == (if (btEnFlags == 0) 3 else btEnFlags) }?.label
            ?: btModeOptions[0].label

    private fun modeOption(bt: Int, transport: Int, mode: Int): ModeOption {
        val modeText = if (mode == 1) "触摸板" else "键鼠"
        val transportText = if (transport == 1) "BR/EDR" else "BLE"
        val label = when (bt) {
            1 -> "仅 BR/EDR · $modeText · 麦克风"
            2 -> "仅 BLE · $modeText"
            else -> "双模 · $transportText $modeText · 麦克风"
        }
        return ModeOption(bt, transport, mode, label, "$transportText · $modeText")
    }

    /** All 8 legal combinations: only HID transports backed by an enabled Bluetooth stack. */
    val modeOptions: List<ModeOption> = listOf(
        modeOption(3, 0, 0),
        modeOption(3, 0, 1),
        modeOption(3, 1, 0),
        modeOption(3, 1, 1),
        modeOption(1, 1, 0),
        modeOption(1, 1, 1),
        modeOption(2, 0, 0),
        modeOption(2, 0, 1),
    )

    /** HID submenu items available under the chosen Bluetooth stack. */
    fun hidOptionsFor(btEnFlags: Int): List<ModeOption> {
        val bt = if (btEnFlags == 0) 3 else btEnFlags and 3
        return modeOptions.filter { it.btEnFlags == bt }
    }

    /** Preferred HID sub-option when the user picks [btEnFlags]: keep current when still valid. */
    fun normalizedOption(cfg: KeyConfig?, btEnFlags: Int): ModeOption {
        val options = hidOptionsFor(btEnFlags)
        val c = cfg ?: KeyConfig.default()
        val transport = if (c.hidTransport == 1) 1 else 0
        val mode = if (c.hidMode == 1) 1 else 0
        return options.firstOrNull { it.hidTransport == transport && it.hidMode == mode }
            ?: options.firstOrNull { it.hidMode == mode }
            ?: options.first()
    }

    /** Text shown in the "模式" dropdown; defaults to web closed-box wording. */
    fun modeLabel(cfg: KeyConfig?, usbSlot: Boolean = false): String {
        if (usbSlot) return "USB 键鼠 + 麦克风"
        return matchingModeOption(cfg).label
    }

    /**
     * Compact closed-box text for the one-row mobile toolbar (no 麦克风 suffix, which all
     * Bluetooth modes except BLE-only imply). The full [ModeOption.label] stays in dialogs.
     */
    fun modePickerLabel(cfg: KeyConfig?, usbSlot: Boolean = false): String {
        if (usbSlot) return "USB 键鼠 + 麦克风"
        val opt = matchingModeOption(cfg)
        val modeText = if (opt.hidMode == 1) "触摸板" else "键鼠"
        return when (opt.btEnFlags) {
            1 -> "仅 BR/EDR · $modeText"
            2 -> "仅 BLE · $modeText"
            else -> "双模 · ${if (opt.hidTransport == 1) "BR/EDR" else "BLE"} $modeText"
        }
    }

    /** Option matching the current config (invalid/disconnected transports normalize to the only valid one). */
    fun matchingModeOption(cfg: KeyConfig?): ModeOption {
        val c = cfg ?: KeyConfig.default()
        val flags = c.btEnFlags and 3
        val bt = if (flags == 0) 3 else flags
        val transport = when (bt) {
            1 -> 1
            2 -> 0
            else -> if (c.hidTransport == 1) 1 else 0
        }
        val mode = if (c.hidMode == 1) 1 else 0
        return modeOptions.firstOrNull {
            it.btEnFlags == bt && it.hidTransport == transport && it.hidMode == mode
        } ?: modeOptions[2]
    }

    /**
     * Slot copy merge (same rule as Studio / web COPY_KEEP_FIELDS): copy the whole key / function
     * configuration from [src] into the destination, but keep the destination's own connection
     * and power fields: sleep_min / bt_en_flags / hid_transport / hid_mode (and its raw length
     * when known, so the summary still reflects the destination packet).
     */
    fun mergeCopy(dst: KeyConfig, src: KeyConfig): KeyConfig {
        val out = src.deepCopy()
        out.sleepMin = dst.sleepMin
        out.btEnFlags = dst.btEnFlags
        out.hidTransport = dst.hidTransport
        out.hidMode = dst.hidMode
        out.rawLen = if (dst.rawLen > 0) dst.rawLen else src.rawLen
        return out
    }
}
