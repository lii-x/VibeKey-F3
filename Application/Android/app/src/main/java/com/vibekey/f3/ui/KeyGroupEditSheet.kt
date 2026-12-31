package com.vibekey.f3.ui

import android.app.Dialog
import android.graphics.Color
import android.graphics.Typeface
import android.graphics.drawable.ColorDrawable
import android.graphics.drawable.GradientDrawable
import android.text.TextUtils
import android.view.Gravity
import android.view.View
import android.view.ViewGroup
import android.view.Window
import android.view.WindowManager
import android.widget.FrameLayout
import android.widget.HorizontalScrollView
import android.widget.LinearLayout
import android.widget.TextView
import androidx.appcompat.app.AppCompatActivity
import androidx.core.content.ContextCompat
import com.vibekey.f3.R
import com.vibekey.f3.core.hid.HidKeyCatalog
import com.vibekey.f3.core.hid.VkbdKey
import com.vibekey.f3.core.mapping.KeyEditDraft
import com.vibekey.f3.core.mapping.KeyGroupEditSession
import com.vibekey.f3.core.mapping.VirtualKeyboardActions
import com.vibekey.f3.core.model.ActionCategory
import com.vibekey.f3.core.model.EditTargetSpec
import com.vibekey.f3.core.model.KeyActionCatalog
import com.vibekey.f3.core.model.KeyConfig
import com.vibekey.f3.core.model.KeyGroupKind
import com.vibekey.f3.core.model.KeyGroupSpec
import com.vibekey.f3.core.model.TP_CARD_LABELS
import com.vibekey.f3.core.model.TpProfile
import com.vibekey.f3.databinding.DialogEditBinding
import com.vibekey.f3.databinding.DialogVkbdBinding
import com.vibekey.f3.databinding.ItemEcActionRowBinding
import com.vibekey.f3.databinding.ItemGesturePickBinding
import java.util.Locale

/**
 * Web / Studio 风格「键位」编辑弹窗（居中弹出，四周圆角卡片）。
 *
 * - EC 编码器：与网页端 `#editorModal` 的 EC 弹窗保持一致——标题行右侧「模式」下拉、
 *   分组卡片（常规滚动上 / 按压滚动上 / 按下三手势卡 / 常规滚动下 / 按压滚动下）。
 * - 其他按键：沿用通用布局（模式行 + 手势/对象选择 + 动作行 + RGB 底光）。
 * - 所有弹窗底部都有「虚拟键盘」入口；键盘组合框/「手动」也会直接打开虚拟键盘并预选当前块。
 *   虚拟键盘对齐网页端 `js/17-vkbd.js`：目标选择、左右手修饰条、完整键帽、清除、再点主键取消。
 */
class KeyGroupEditSheet(
    private val activity: AppCompatActivity,
    private val group: KeyGroupSpec,
    private val session: KeyGroupEditSession,
    initialTargetKey: String?,
    private val onSave: (KeyGroupEditSession) -> Unit,
) {
    private val binding = DialogEditBinding.inflate(activity.layoutInflater)
    private val dialog = Dialog(activity).apply { requestWindowFeature(Window.FEATURE_NO_TITLE) }
    private val density = activity.resources.displayMetrics.density
    private val swatchViews = ArrayList<View>()
    // Studio preset swatches as opaque ARGB values (RGB-only constants would have alpha 0).
    private val swatchColors = intArrayOf(
        0xFFFF3B30.toInt(), 0xFFFF9500.toInt(), 0xFFFFCC00.toInt(), 0xFF34C759.toInt(),
        0xFF00C7BE.toInt(), 0xFF007AFF.toInt(), 0xFF5856D6.toInt(), 0xFFFFFFFF.toInt(),
    )
    private val swatchWhite = 0xFFFFFFFF.toInt()

    private var selectedKey: String = resolveInitialTarget(initialTargetKey)
    private var updatingRgbUi = false
    private var updatingTpUi = false
    private var primaryTpSlot: Int? = null
    private data class ExtraTpBlock(
        val root: LinearLayout,
        val title: TextView,
        val pad: TouchpadPadView,
        val info: TextView,
        val slot: Int,
    )
    private val extraTpBlocks = mutableMapOf<Int, ExtraTpBlock>()

    // Virtual keyboard state (mirrors web _vkbdPath/_vkbdMods/_vkbdKey/_vkbdRight).
    private var vkbdDialog: Dialog? = null
    private var vkbdBinding: DialogVkbdBinding? = null
    private var vkbdTargetKey: String = ""
    private var vkbdMods: Int = 0
    private var vkbdKey: Int = 0
    private var vkbdRight: Boolean = false
    private val vkbdModViews = ArrayList<Pair<TextView, Int>>()
    private val vkbdKeyViews = ArrayList<Pair<TextView, VkbdKey>>()

    fun show() {
        binding.tvSheetTitle.text = group.title
        buildRgbSwatches()
        setupListeners()
        refreshUi()

        dialog.setContentView(binding.root)
        dialog.setCanceledOnTouchOutside(true)
        dialog.setOnDismissListener { closeVkbd() }
        dialog.show()
        // Centred card instead of a bottom sheet: transparent window, card margins come from the
        // root padding, and a 50% scrim like the web modal (--q-scrim).
        dialog.window?.apply {
            setBackgroundDrawable(ColorDrawable(Color.TRANSPARENT))
            setLayout(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT)
            setGravity(Gravity.CENTER)
            setDimAmount(0.5f)
            setSoftInputMode(WindowManager.LayoutParams.SOFT_INPUT_ADJUST_RESIZE)
        }
    }

    /** Targets shown in this sheet: follows 常规 / 手势 mode both online and offline. */
    private fun displayTargets(): List<EditTargetSpec> = session.visibleTargets()

    private fun resolveInitialTarget(requested: String?): String {
        val visible = displayTargets()
        if (requested != null && visible.any { it.key == requested }) return requested
        val preferred = when (group.kind) {
            KeyGroupKind.EC -> listOf("press", "tap", "cw")
            KeyGroupKind.SHAKE -> listOf("main")
            else -> listOf("main", "tap")
        }
        return preferred.firstNotNullOfOrNull { key -> visible.firstOrNull { it.key == key }?.key }
            ?: visible.firstOrNull()?.key
            ?: group.targets.first().key
    }

    private fun buildRgbSwatches() {
        binding.rgbSwatches.removeAllViews()
        swatchViews.clear()
        swatchColors.forEachIndexed { index, color ->
            val dot = View(activity)
            val lp = LinearLayout.LayoutParams(dp(28), dp(28))
            if (index > 0) lp.marginStart = dp(8)
            dot.setOnClickListener { onSwatchClick(color) }
            binding.rgbSwatches.addView(dot, lp)
            swatchViews.add(dot)
        }
    }

    private fun setupListeners() {
        binding.btnSheetClose.setOnClickListener { dialog.dismiss() }
        binding.btnCancel.setOnClickListener { dialog.dismiss() }
        binding.btnSave.setOnClickListener { save() }
        binding.tvMode.setOnClickListener { showModeMenu(binding.tvMode) }
        binding.tvHeaderMode.setOnClickListener { showModeMenu(binding.tvHeaderMode) }
        binding.tvActionCategory.setOnClickListener {
            currentDraft()?.let { showCategoryMenu(binding.tvActionCategory, it) }
        }
        binding.tvActionSub.setOnClickListener {
            currentDraft()?.let { showSubMenu(binding.tvActionSub, it) }
        }
        binding.tvKeyBox.setOnClickListener { openVirtualKeyboard(selectedKey) }
        binding.btnAirMode0.setOnClickListener { setAirMouseMode(0) }
        binding.btnAirMode1.setOnClickListener { setAirMouseMode(1) }
        binding.btnAirMode2.setOnClickListener { setAirMouseMode(2) }
        binding.btnAirSpeed0.setOnClickListener { setAirMouseSpeed(0) }
        binding.btnAirSpeed1.setOnClickListener { setAirMouseSpeed(1) }
        binding.btnAirSpeed2.setOnClickListener { setAirMouseSpeed(2) }
        binding.btnPickKey.setOnClickListener { openVirtualKeyboard(selectedKey) }
        binding.btnVkbd.setOnClickListener { openVirtualKeyboard(null) }
        binding.btnTpReset.setOnClickListener { resetTouchpadDefaults() }
        binding.btnTpClear.setOnClickListener { clearTpRecord() }
        binding.btnTpPlay.setOnClickListener { binding.tpPadView.play() }
        binding.tpPadView.onRecorded = { flat, count, interval ->
            val slot = primaryTpSlot ?: session.tpCard ?: 0
            val p = session.tpProfileForSlot(slot)
            p.customPts.clear()
            p.customPts.addAll(flat)
            p.customCount = count
            p.customIntervalMs = interval
            refreshTouchpadUi()
        }
        binding.sbTpTravel.setOnSeekBarChangeListener(simpleSeekListener { value ->
            if (!updatingTpUi) {
                session.tpProfile.travelPct = (10 + value).coerceIn(10, 80)
                refreshTouchpadUi()
            }
        })
        binding.sbTpDuration.setOnSeekBarChangeListener(simpleSeekListener { value ->
            if (!updatingTpUi) {
                session.tpProfile.durationMs = (60 + value).coerceIn(60, 1000)
                refreshTouchpadUi()
            }
        })
        binding.sbTpTap.setOnSeekBarChangeListener(simpleSeekListener { value ->
            if (!updatingTpUi) {
                session.tpProfile.tapMs = (20 + value).coerceIn(20, 400)
                refreshTouchpadUi()
            }
        })
        binding.btnRgbToggle.setOnClickListener {
            if (!session.supportsRgb) return@setOnClickListener
            session.rgbEnabled = !session.rgbEnabled
            refreshRgbUi(updatePicker = false)
        }
        binding.rgbPicker.onColorChanged = { rgb ->
            if (!updatingRgbUi && session.supportsRgb) {
                val color = rgb and 0xFFFFFF
                if (session.rgbColor != color) {
                    session.rgbColor = color
                    refreshRgbUi(updatePicker = false)
                }
            }
        }
        binding.sliderRgbBrightness.onValueChanged = { value ->
            if (!updatingRgbUi && session.supportsRgb) {
                val brightness = value.coerceIn(0, KeyGroupEditSession.RGB_MAX_BRIGHTNESS)
                if (session.rgbBrightness != brightness) {
                    session.rgbBrightness = brightness
                    refreshRgbUi(updatePicker = false)
                }
            }
        }
    }

    private fun currentDraft(): KeyEditDraft? =
        session.drafts[selectedKey] ?: session.drafts.values.firstOrNull()

    private fun showModeMenu(anchor: View) {
        if (group.modeGroup == null) return
        val options = listOf(
            OptionPicker.Option(0, "常规模式", selected = session.mode == 0),
            OptionPicker.Option(1, "手势模式", selected = session.mode == 1),
        )
        OptionPicker.showAnchored(activity, anchor, options) { picked ->
            setMode(if (picked == 1) 1 else 0)
        }
    }

    private fun setMode(newMode: Int) {
        if (group.modeGroup == null || session.mode == newMode) return
        session.mode = newMode
        val visible = displayTargets()
        if (visible.none { it.key == selectedKey }) {
            val preferred = when {
                group.kind == KeyGroupKind.EC -> if (newMode == 0) {
                    listOf("press", "cw", "ccw")
                } else {
                    listOf("tap", "dbl", "lng")
                }
                newMode == 0 -> listOf("main")
                else -> listOf("tap")
            }
            selectedKey = preferred.firstNotNullOfOrNull { key -> visible.firstOrNull { it.key == key }?.key }
                ?: visible.firstOrNull()?.key
                ?: selectedKey
        }
        refreshUi()
    }

    private fun selectTarget(key: String) {
        if (key == selectedKey) return
        selectedKey = key
        refreshUi()
    }

    // ---------------- Action category / sub-type (web ed-act-row) ----------------

    private fun sessionHidMode(): Int = session.loadedConfig?.hidMode ?: KeyConfig.default().hidMode

    private fun showCategoryMenu(anchor: View, draft: KeyEditDraft) {
        val allowed = KeyActionCatalog.categoriesFor(draft.spec, sessionHidMode())
        val options = allowed.map { cat ->
            OptionPicker.Option(cat.ordinal, cat.label, selected = cat == draft.category)
        }.toMutableList()
        if (draft.category == ActionCategory.TOUCHPAD && ActionCategory.TOUCHPAD !in allowed) {
            options += OptionPicker.Option(
                ActionCategory.TOUCHPAD.ordinal,
                "触摸板手势（需触摸板模式）",
                selected = true,
                enabled = false,
            )
        }
        OptionPicker.showAnchored(activity, anchor, options) { picked ->
            val cat = ActionCategory.entries.getOrNull(picked) ?: return@showAnchored
            if (cat in allowed) selectCategory(draft, cat)
        }
    }

    private fun selectCategory(draft: KeyEditDraft, cat: ActionCategory) {
        if (draft.category == cat) return
        when (cat) {
            ActionCategory.KEYBOARD -> {
                draft.category = ActionCategory.KEYBOARD
                if (draft.keyboardModifier == 0 && draft.keyboardKeycode == 0) {
                    draft.hidId = draft.preferredKeyboardHidId
                }
            }
            ActionCategory.MOUSE -> {
                draft.airMouse = false
                if (KeyActionCatalog.mouseLabel(draft.subKey) == null) {
                    draft.subKey = KeyActionCatalog.mouseKeys.first().code
                }
                draft.category = ActionCategory.MOUSE
            }
            ActionCategory.MULTIMEDIA -> {
                draft.airMouse = false
                if (KeyActionCatalog.mediaLabel(draft.subKey) == null) {
                    draft.subKey = KeyActionCatalog.mediaKeys.first().code
                }
                draft.category = ActionCategory.MULTIMEDIA
            }
            ActionCategory.TOUCHPAD -> {
                draft.airMouse = false
                if (KeyActionCatalog.touchpadLabel(draft.subKey) == null) {
                    draft.subKey = KeyActionCatalog.touchpadGestures.first().code
                }
                draft.category = ActionCategory.TOUCHPAD
            }
            ActionCategory.NONE -> {
                draft.airMouse = false
                draft.category = ActionCategory.NONE
            }
        }
        refreshUi()
    }

    private fun showSubMenu(anchor: View, draft: KeyEditDraft) {
        val options = mutableListOf<OptionPicker.Option>()
        when (draft.category) {
            ActionCategory.MOUSE -> {
                if (!draft.airMouse && KeyActionCatalog.mouseLabel(draft.subKey) == null) {
                    val label = if (draft.subKey == 0) "未设置" else "未知键值 ${draft.subKey}"
                    options += OptionPicker.Option(UNKNOWN_SUB_ID, label, enabled = false)
                }
                KeyActionCatalog.mouseKeys.forEach { opt ->
                    options += OptionPicker.Option(
                        id = opt.code,
                        title = opt.label,
                        selected = !draft.airMouse && draft.subKey == opt.code,
                    )
                }
                if (draft.spec.allowAirMouse) {
                    options += OptionPicker.Option(
                        id = KeyActionCatalog.AIRMOUSE_SUBTYPE,
                        title = "空中鼠标",
                        selected = draft.airMouse,
                    )
                }
                OptionPicker.showAnchored(activity, anchor, options) { picked ->
                    when {
                        picked == KeyActionCatalog.AIRMOUSE_SUBTYPE -> draft.airMouse = true
                        KeyActionCatalog.mouseLabel(picked) != null -> {
                            draft.airMouse = false
                            draft.subKey = picked
                        }
                        else -> return@showAnchored
                    }
                    refreshUi()
                }
            }
            ActionCategory.MULTIMEDIA -> {
                if (KeyActionCatalog.mediaLabel(draft.subKey) == null) {
                    options += OptionPicker.Option(
                        UNKNOWN_SUB_ID,
                        "未知键值 0x%02X".format(draft.subKey),
                        enabled = false,
                    )
                }
                KeyActionCatalog.mediaKeys.forEach { opt ->
                    options += OptionPicker.Option(opt.code, opt.label, selected = draft.subKey == opt.code)
                }
                OptionPicker.showAnchored(activity, anchor, options) { picked ->
                    if (KeyActionCatalog.mediaLabel(picked) != null) {
                        draft.subKey = picked
                        refreshUi()
                    }
                }
            }
            ActionCategory.TOUCHPAD -> {
                if (KeyActionCatalog.touchpadLabel(draft.subKey) == null) {
                    options += OptionPicker.Option(
                        UNKNOWN_SUB_ID,
                        "未知手势 ${draft.subKey}",
                        enabled = false,
                    )
                }
                KeyActionCatalog.touchpadGestures.forEach { opt ->
                    options += OptionPicker.Option(opt.code, opt.label, selected = draft.subKey == opt.code)
                }
                OptionPicker.showAnchored(activity, anchor, options) { picked ->
                    if (KeyActionCatalog.touchpadLabel(picked) != null) {
                        draft.subKey = picked
                        refreshUi()
                    }
                }
            }
            else -> return
        }
    }

    private fun onSwatchClick(color: Int) {
        if (!session.supportsRgb) return
        session.rgbColor = color and 0xFFFFFF
        binding.rgbPicker.setColor(session.rgbColor)
        refreshRgbUi(updatePicker = false)
    }

    private fun refreshUi() {
        val targets = displayTargets()
        if (targets.isNotEmpty() && targets.none { it.key == selectedKey }) {
            selectedKey = targets.first().key
        }
        val isEc = group.kind == KeyGroupKind.EC
        binding.tvSheetSubtitle.visibility = if (isEc) View.GONE else View.VISIBLE
        if (!isEc) {
            binding.tvSheetSubtitle.text = when {
                session.loaded -> "保存后进入草稿，点击“写入”后生效"
                session.supportsRgb -> "未读取设备配置 · 键值与底光仅保存本机"
                else -> "未读取设备配置 · 键值仅保存本机"
            }
        }
        refreshModeUi()

        if (isEc) {
            binding.targetSection.visibility = View.GONE
            binding.actionRow.visibility = View.GONE
            binding.ecContainer.visibility = View.VISIBLE
            binding.tvEcNote.visibility = View.VISIBLE
            binding.tvEcNote.text = if (session.loaded) {
                "设置完成后请点击上方“写入”按钮保存到当前蓝牙槽位"
            } else {
                "未读取设备配置 · 键值仅保存本机，读取后可写入设备"
            }
            renderEcEditor()
        } else {
            binding.ecContainer.visibility = View.GONE
            binding.tvEcNote.visibility = View.GONE
            val draft = currentDraft() ?: return
            val showTargets = targets.size > 1
            binding.targetSection.visibility = if (showTargets) View.VISIBLE else View.GONE
            if (showTargets) renderTargetPicker(targets)
            binding.actionRow.visibility = View.VISIBLE
            refreshActionUi(draft)
        }

        refreshRgbUi(updatePicker = true)
        refreshAirMouseUi()
        refreshTouchpadUi()
        if (vkbdBinding != null) syncVkbdFromTarget()
    }

    private fun setAirMouseMode(mode: Int) {
        session.airMouseMode = mode.coerceIn(0, 2)
        refreshAirMouseUi()
    }

    private fun setAirMouseSpeed(speed: Int) {
        session.airMouseSpeed = speed.coerceIn(0, 2)
        refreshAirMouseUi()
    }

    private fun styleSegButton(tv: TextView, selected: Boolean) {
        tv.setBackgroundResource(if (selected) R.drawable.bg_seg_selected else R.drawable.bg_seg_normal)
        tv.setTextColor(
            ContextCompat.getColor(
                activity,
                if (selected) R.color.vk_brand else R.color.vk_text_secondary,
            )
        )
    }

    /** Air-mouse trigger/sensitivity section, shown when any block in this group is 空中鼠标. */
    private fun refreshAirMouseUi() {
        val active = session.drafts.values.any { it.category == ActionCategory.MOUSE && it.airMouse }
        binding.airMouseSection.visibility = if (active) View.VISIBLE else View.GONE
        if (!active) return

        val activeGesture = if (group.kind == KeyGroupKind.EC) currentEcGestureKey() else selectedKey
        val lngDraft = session.drafts["lng"]
        val fixedHold = session.mode == 1 && activeGesture == "lng" &&
            lngDraft != null && lngDraft.category == ActionCategory.MOUSE && lngDraft.airMouse
        binding.tvAirFixedHold.visibility = if (fixedHold) View.VISIBLE else View.GONE
        binding.airModeRow.visibility = if (fixedHold) View.GONE else View.VISIBLE

        val mode = session.airMouseMode.coerceIn(0, 2)
        styleSegButton(binding.btnAirMode0, mode == 0)
        styleSegButton(binding.btnAirMode1, mode == 1)
        styleSegButton(binding.btnAirMode2, mode == 2)

        val speed = session.airMouseSpeed.coerceIn(0, 2)
        styleSegButton(binding.btnAirSpeed0, speed == 0)
        styleSegButton(binding.btnAirSpeed1, speed == 1)
        styleSegButton(binding.btnAirSpeed2, speed == 2)
    }

    // ---------------- Touchpad params / custom trajectory (web js/20-touchpad.js) ----------------

    private fun simpleSeekListener(onChanged: (Int) -> Unit) =
        object : android.widget.SeekBar.OnSeekBarChangeListener {
            override fun onProgressChanged(seekBar: android.widget.SeekBar?, progress: Int, fromUser: Boolean) {
                onChanged(progress)
            }
            override fun onStartTrackingTouch(seekBar: android.widget.SeekBar?) = Unit
            override fun onStopTrackingTouch(seekBar: android.widget.SeekBar?) = Unit
        }

    private fun resetTouchpadDefaults() {
        val p = session.tpProfile
        p.enabled = true
        p.travelPct = 45
        p.startPct = 75
        p.stepMs = 10
        p.durationMs = 200
        p.tapMs = 60
        p.cooldownMs = 120
        p.holdMs = 20
        refreshTouchpadUi()
    }

    private fun clearTpRecord() {
        val slot = primaryTpSlot ?: session.tpCard ?: return
        val p = session.tpProfileForSlot(slot)
        p.customPts.clear()
        p.customCount = 0
        refreshTouchpadUi()
    }

    private fun tpPadInfoText(p: TpProfile): String {
        val cnt = p.customCount.coerceIn(0, 40).coerceAtMost(p.customPts.size / 2)
        val iv = if (p.customIntervalMs in 4..100) p.customIntervalMs else 10
        return if (cnt > 0) "$cnt 点 · $iv" + "ms/点 · ${(cnt - 1) * iv}ms" else "未录制"
    }

    private fun makeExtraTpBlock(slot: Int): ExtraTpBlock {
        val root = LinearLayout(activity).apply {
            orientation = LinearLayout.VERTICAL
            layoutParams = LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.WRAP_CONTENT,
            ).apply { topMargin = dp(10) }
        }
        val title = TextView(activity).apply {
            textSize = 12.5f
            setTextColor(ContextCompat.getColor(activity, R.color.vk_title))
            setTypeface(typeface, Typeface.BOLD)
            text = "自定义轨迹（${TP_CARD_LABELS[slot]}）"
        }
        val pad = TouchpadPadView(activity).apply {
            layoutParams = LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, dp(200),
            ).apply { topMargin = dp(6) }
        }
        val row = LinearLayout(activity).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            layoutParams = LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT,
            ).apply { topMargin = dp(8) }
        }
        val info = TextView(activity).apply {
            layoutParams = LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f)
            textSize = 11f
            setTextColor(ContextCompat.getColor(activity, R.color.vk_text_secondary))
            text = "未录制"
        }
        fun smallButton(label: String, onClick: () -> Unit) = TextView(activity).apply {
            layoutParams = LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT, dp(30),
            ).apply { marginStart = dp(8) }
            background = ContextCompat.getDrawable(activity, R.drawable.bg_dropdown)
            gravity = Gravity.CENTER
            minWidth = dp(52)
            setPadding(dp(10), 0, dp(10), 0)
            textSize = 11f
            setTextColor(ContextCompat.getColor(activity, R.color.vk_text_secondary))
            text = label
            isClickable = true
            setOnClickListener { onClick() }
        }
        val clearBtn = smallButton("清除") {
            val p = session.tpProfileForSlot(slot)
            p.customPts.clear()
            p.customCount = 0
            refreshTouchpadUi()
        }
        val playBtn = smallButton("回放") { pad.play() }
        row.addView(info)
        row.addView(clearBtn)
        row.addView(playBtn)
        root.addView(title)
        root.addView(pad)
        root.addView(row)
        pad.onRecorded = { flat, count, interval ->
            val p = session.tpProfileForSlot(slot)
            p.customPts.clear()
            p.customPts.addAll(flat)
            p.customCount = count
            p.customIntervalMs = interval
            refreshTouchpadUi()
        }
        return ExtraTpBlock(root, title, pad, info, slot)
    }

    private fun refreshTouchpadUi() {
        val card = session.tpCard
        val hasTouchpad = session.drafts.values.any { it.category == ActionCategory.TOUCHPAD }
        val active = session.loaded && card != null && hasTouchpad
        binding.touchpadSection.visibility = if (active) View.VISIBLE else View.GONE
        if (!active || card == null) {
            primaryTpSlot = null
            binding.tpRecordSection.visibility = View.GONE
            binding.tpPadView.visibility = View.GONE
            extraTpBlocks.values.forEach { it.root.visibility = View.GONE }
            return
        }
        val p = session.tpProfile
        binding.tvTpTitle.text = "触摸板参数（${TP_CARD_LABELS[card]} 独立）"
        updatingTpUi = true
        binding.sbTpTravel.progress = (p.travelPct.coerceIn(10, 80) - 10)
        binding.tvTpTravelVal.text = "${p.travelPct.coerceIn(10, 80)}%"
        binding.sbTpDuration.progress = (p.durationMs.coerceIn(60, 1000) - 60)
        binding.tvTpDurationVal.text = "${p.durationMs.coerceIn(60, 1000)}ms"
        binding.sbTpTap.progress = (p.tapMs.coerceIn(20, 400) - 20)
        binding.tvTpTapVal.text = "${p.tapMs.coerceIn(20, 400)}ms"
        updatingTpUi = false

        val slots = session.customTpSlots
        extraTpBlocks.values.forEach { it.root.visibility = View.GONE }
        if (slots.isEmpty()) {
            primaryTpSlot = null
            binding.tpRecordSection.visibility = View.GONE
            binding.tpPadView.visibility = View.GONE
            return
        }
        /* 第一块用布局里现有的录制区，EC 其余自定义块各动态加一个独立录制区 */
        primaryTpSlot = slots[0]
        binding.tpRecordSection.visibility = View.VISIBLE
        binding.tpPadView.visibility = View.VISIBLE
        binding.tvTpRecordTitle.text =
            if (slots[0] <= 6) "自定义轨迹（按住下方区域绘制）"
            else "自定义轨迹（${TP_CARD_LABELS[slots[0]]}）"
        val p0 = session.tpProfileForSlot(slots[0])
        binding.tvTpPadInfo.text = tpPadInfoText(p0)
        binding.tpPadView.setProfilePoints(p0.customPts, p0.customCount, p0.customIntervalMs)
        for (slot in slots.drop(1)) {
            val block = extraTpBlocks.getOrPut(slot) {
                val b = makeExtraTpBlock(slot)
                binding.tpExtraRecords.addView(b.root)
                b
            }
            block.root.visibility = View.VISIBLE
            block.title.text = "自定义轨迹（${TP_CARD_LABELS[slot]}）"
            val p = session.tpProfileForSlot(slot)
            block.info.text = tpPadInfoText(p)
            block.pad.setProfilePoints(p.customPts, p.customCount, p.customIntervalMs)
        }
    }

    private fun refreshActionUi(draft: KeyEditDraft) {
        val category = draft.category
        binding.tvActionCategory.text = "${category.label} ▾"
        val keyboard = category == ActionCategory.KEYBOARD
        binding.tvKeyBox.visibility = if (keyboard) View.VISIBLE else View.GONE
        binding.btnPickKey.visibility = if (keyboard) View.VISIBLE else View.GONE
        if (keyboard) {
            binding.tvKeyBox.text = draft.keyText
        }
        binding.tvActionSub.visibility = if (draft.hasSubChoice) View.VISIBLE else View.GONE
        if (draft.hasSubChoice) {
            binding.tvActionSub.text = "${draft.subText} ▾"
        }
    }

    private fun refreshModeUi() {
        val showMode = group.modeGroup != null
        val isEc = group.kind == KeyGroupKind.EC
        binding.modeSection.visibility = if (showMode && !isEc) View.VISIBLE else View.GONE
        val showHeaderMode = showMode && isEc
        binding.tvHeaderModeLabel.visibility = if (showHeaderMode) View.VISIBLE else View.GONE
        binding.tvHeaderMode.visibility = if (showHeaderMode) View.VISIBLE else View.GONE
        if (!showMode) return
        val modeText = if (session.mode == 1) "手势模式 ▾" else "常规模式 ▾"
        binding.tvMode.text = modeText
        binding.tvHeaderMode.text = modeText
        binding.tvModeHint.text = when {
            isEc && session.mode == 1 -> "按压区分 单击/双击/长按"
            isEc -> "旋转与按下直通输出"
            session.mode == 1 -> "区分 单击 / 双击 / 长按"
            else -> "按下即发 / 松开即发"
        }
    }

    private fun refreshRgbUi(updatePicker: Boolean) {
        val supported = session.supportsRgb
        binding.rgbSection.visibility = if (supported) View.VISIBLE else View.GONE
        if (!supported) return

        val color = session.rgbColor and 0xFFFFFF
        updatingRgbUi = true
        if (updatePicker) binding.rgbPicker.setColor(color)
        binding.btnRgbToggle.text = if (session.rgbEnabled) "开" else "关"
        binding.btnRgbToggle.setBackgroundResource(
            if (session.rgbEnabled) R.drawable.bg_toggle_on else R.drawable.bg_toggle_off
        )
        val brightness = session.rgbBrightness.coerceIn(0, KeyGroupEditSession.RGB_MAX_BRIGHTNESS)
        binding.sliderRgbBrightness.max = KeyGroupEditSession.RGB_MAX_BRIGHTNESS
        binding.sliderRgbBrightness.setValue(brightness)
        binding.sliderRgbBrightness.setColor(color)
        updatingRgbUi = false

        val previewColor = if (session.rgbEnabled) color else 0x222222
        binding.viewRgbPreview.background = GradientDrawable().apply {
            shape = GradientDrawable.RECTANGLE
            cornerRadius = dp(4).toFloat()
            setColor(0xFF000000.toInt() or previewColor)
            if (!session.rgbEnabled) setStroke(dp(1), 0xFF444444.toInt())
        }
        binding.viewRgbHexDot.background = GradientDrawable().apply {
            shape = GradientDrawable.RECTANGLE
            cornerRadius = dp(4).toFloat()
            setColor(0xFF000000.toInt() or color)
        }
        binding.tvRgbHex.text = String.format(Locale.US, "#%06X", color)
        binding.tvRgbBrightness.text = "$brightness%"
        for (i in swatchViews.indices) {
            val swatchColor = swatchColors[i]
            val selected = swatchColor == color
            swatchViews[i].background = GradientDrawable().apply {
                shape = GradientDrawable.OVAL
                setColor(swatchColor)
                when {
                    selected -> setStroke(dp(2), 0xFF333333.toInt())
                    swatchColor == swatchWhite -> setStroke(dp(1), 0xFFC9D1DB.toInt())
                    else -> setStroke(dp(1), 0x22000000)
                }
            }
        }
    }

    // ---------------- EC editor (web 15-capture-edit.js buildModalBody) ----------------

    private fun currentEcGestureKey(): String =
        if (selectedKey in EC_GESTURE_KEYS) selectedKey else EC_GESTURE_KEYS.first()

    private fun gestureLabel(key: String): String = when (key) {
        "tap" -> "单击"
        "dbl" -> "双击"
        "lng" -> "长按"
        else -> "单击"
    }

    private fun ecCard(): LinearLayout = LinearLayout(activity).apply {
        orientation = LinearLayout.VERTICAL
        setPadding(dp(10), dp(10), dp(10), dp(10))
        background = ContextCompat.getDrawable(activity, R.drawable.bg_ec_group)
        layoutParams = LinearLayout.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT,
            ViewGroup.LayoutParams.WRAP_CONTENT,
        ).apply { bottomMargin = dp(10) }
    }

    private fun ecGroupTitle(text: String): TextView = TextView(activity).apply {
        this.text = text
        textSize = 15f
        setTypeface(typeface, Typeface.BOLD)
        setTextColor(ContextCompat.getColor(activity, R.color.vk_title))
        gravity = Gravity.CENTER_VERTICAL
        isSingleLine = true
    }

    private fun renderEcEditor() {
        val container = binding.ecContainer
        container.removeAllViews()
        if (session.mode == 1) {
            addEcInlineGroup(container, "常规滚动上", "cw")
            addEcInlineGroup(container, "按压滚动上", "cwPress")
            container.addView(buildEcGestureGroup())
            addEcInlineGroup(container, "常规滚动下", "ccw")
            addEcInlineGroup(container, "按压滚动下", "ccwPress")
        } else {
            addEcInlineGroup(container, "旋转 上", "cw")
            container.addView(buildEcPressRegularGroup())
            addEcInlineGroup(container, "旋转 下", "ccw")
        }
    }

    private fun addEcInlineGroup(container: LinearLayout, label: String, targetKey: String) {
        val card = ecCard()
        card.addView(
            bindEcActionRow(label, session.draft(targetKey)),
            LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.WRAP_CONTENT,
            )
        )
        container.addView(card)
    }

    private fun buildEcPressRegularGroup(): LinearLayout {
        val card = ecCard()
        card.addView(ecGroupTitle("按下"))
        card.addView(
            bindEcActionRow("动作", session.draft("press")),
            LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.WRAP_CONTENT,
            ).apply { topMargin = dp(8) }
        )
        return card
    }

    private fun buildEcGestureGroup(): LinearLayout {
        val card = ecCard()
        card.addView(ecGroupTitle("按下"))

        val activeKey = currentEcGestureKey()
        val box = LinearLayout(activity).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(dp(8), dp(8), dp(8), dp(8))
            background = ContextCompat.getDrawable(activity, R.drawable.bg_ges_box)
        }
        val row = LinearLayout(activity).apply { orientation = LinearLayout.HORIZONTAL }
        EC_GESTURE_KEYS.forEachIndexed { index, key ->
            val target = group.target(key) ?: return@forEachIndexed
            val pick = ItemGesturePickBinding.inflate(activity.layoutInflater, row, false)
            pick.tvPickTitle.text = gestureLabel(key).ifEmpty { target.title }
            pick.tvPickSub.text = pickSubtitle(session.drafts[key])
            pick.root.isSelected = key == activeKey
            pick.root.setOnClickListener { selectTarget(key) }
            val lp = LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f)
            if (index > 0) lp.marginStart = dp(6)
            row.addView(pick.root, lp)
        }
        box.addView(
            row,
            LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT)
        )
        val hint = TextView(activity).apply {
            text = "点卡片选手势 · 单击/双击(窗 300ms)/长按(800ms)"
            textSize = 11f
            setTextColor(ContextCompat.getColor(activity, R.color.vk_text_dim))
        }
        box.addView(
            hint,
            LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT)
                .apply { topMargin = dp(6) }
        )
        card.addView(
            box,
            LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT)
                .apply { topMargin = dp(8) }
        )
        card.addView(
            bindEcActionRow(gestureLabel(activeKey), session.drafts[activeKey]),
            LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT)
                .apply { topMargin = dp(8) }
        )
        return card
    }

    private fun bindEcActionRow(labelText: String, draft: KeyEditDraft?): View {
        val row = ItemEcActionRowBinding.inflate(activity.layoutInflater)
        row.tvEcRowLabel.text = labelText
        if (draft == null) {
            row.tvEcCategory.visibility = View.GONE
            row.tvEcKeyBox.visibility = View.GONE
            row.tvEcSub.visibility = View.GONE
            return row.root
        }
        row.tvEcCategory.text = "${draft.category.label} ▾"
        row.tvEcCategory.setOnClickListener { showCategoryMenu(row.tvEcCategory, draft) }
        if (draft.category == ActionCategory.KEYBOARD) {
            row.tvEcKeyBox.visibility = View.VISIBLE
            row.tvEcKeyBox.text = draft.keyText
            row.tvEcKeyBox.setOnClickListener { openVirtualKeyboard(draft.target.key) }
        } else {
            row.tvEcKeyBox.visibility = View.GONE
        }
        if (draft.hasSubChoice) {
            row.tvEcSub.visibility = View.VISIBLE
            row.tvEcSub.text = "${draft.subText} ▾"
            row.tvEcSub.setOnClickListener { showSubMenu(row.tvEcSub, draft) }
        } else {
            row.tvEcSub.visibility = View.GONE
        }
        return row.root
    }

    // ---------------- Generic target picker (non-EC) ----------------

    private fun renderTargetPicker(targets: List<EditTargetSpec>) {
        val picker = binding.targetPicker
        picker.removeAllViews()

        if (session.mode == 1 && (group.kind == KeyGroupKind.C || group.kind == KeyGroupKind.L)) {
            val row = LinearLayout(activity).apply { orientation = LinearLayout.HORIZONTAL }
            targets.forEachIndexed { index, target ->
                val pick = ItemGesturePickBinding.inflate(activity.layoutInflater, picker, false)
                pick.tvPickTitle.text = target.title
                pick.tvPickSub.text = pickSubtitle(session.drafts[target.key])
                pick.root.isSelected = target.key == selectedKey
                pick.root.setOnClickListener { selectTarget(target.key) }
                val lp = LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f)
                if (index > 0) lp.marginStart = dp(6)
                row.addView(pick.root, lp)
            }
            picker.addView(
                row,
                LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT)
            )
        } else {
            picker.addView(
                buildChipRow(targets),
                LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT)
            )
        }
    }

    private fun buildChipRow(targets: List<EditTargetSpec>): LinearLayout {
        val row = LinearLayout(activity).apply { orientation = LinearLayout.HORIZONTAL }
        targets.forEachIndexed { index, target ->
            val chip = activity.layoutInflater.inflate(R.layout.item_target_chip, row, false) as TextView
            chip.text = target.title
            chip.isSelected = target.key == selectedKey
            chip.setOnClickListener { selectTarget(target.key) }
            val lp = LinearLayout.LayoutParams(0, dp(36), 1f)
            if (index > 0) lp.marginStart = dp(6)
            row.addView(chip, lp)
        }
        return row
    }

    private fun pickSubtitle(draft: KeyEditDraft?): String {
        if (draft == null) return "未设置"
        return if (draft.category == ActionCategory.NONE) "未设置" else draft.summaryText
    }

    // ---------------- Virtual keyboard (web js/17-vkbd.js) ----------------

    /** Target blocks currently visible in the editor, with the same labels the user sees. */
    private fun vkbdTargets(): List<Pair<String, String>> {
        return when (group.kind) {
            KeyGroupKind.EC -> {
                val keys = if (session.mode == 1) {
                    val ges = currentEcGestureKey()
                    listOf(
                        "cw" to "常规滚动上",
                        "cwPress" to "按压滚动上",
                        ges to gestureLabel(ges),
                        "ccw" to "常规滚动下",
                        "ccwPress" to "按压滚动下",
                    )
                } else {
                    listOf("cw" to "旋转 上", "press" to "按下", "ccw" to "旋转 下")
                }
                keys.filter { group.target(it.first) != null && session.drafts.containsKey(it.first) }
            }
            KeyGroupKind.SHAKE -> listOf("main" to "摇一摇触发键")
            else -> {
                val t = displayTargets().firstOrNull { it.key == selectedKey }
                    ?: displayTargets().firstOrNull()
                if (t != null) listOf(t.key to "${group.title} · ${t.title}") else emptyList()
            }
        }
    }

    private fun currentVkbdDraft(): KeyEditDraft? = session.drafts[vkbdTargetKey]

    private fun openVirtualKeyboard(preferredKey: String?) {
        val targets = vkbdTargets()
        if (targets.isEmpty()) return
        val want = preferredKey?.takeIf { k -> targets.any { it.first == k } }
            ?: vkbdTargetKey.takeIf { k -> targets.any { it.first == k } }
            ?: targets.first().first

        val existing = vkbdDialog
        val existingBinding = vkbdBinding
        if (existing != null && existing.isShowing && existingBinding != null) {
            vkbdTargetKey = want
            syncVkbdFromTarget()
            return
        }

        val vb = DialogVkbdBinding.inflate(activity.layoutInflater)
        vkbdBinding = vb
        vkbdTargetKey = want
        vkbdMods = 0
        vkbdKey = 0
        vkbdRight = false
        buildVkbdMods(vb)
        buildVkbdKeys(vb)
        setupVkbdListeners(vb)

        val vkbd = Dialog(activity).apply {
            requestWindowFeature(Window.FEATURE_NO_TITLE)
            setContentView(vb.root)
            setCanceledOnTouchOutside(true)
        }
        vkbd.window?.apply {
            setBackgroundDrawable(ColorDrawable(Color.TRANSPARENT))
            setGravity(Gravity.BOTTOM)
            setDimAmount(0.25f)
        }
        vkbd.setOnDismissListener {
            if (vkbdDialog === vkbd) {
                vkbdDialog = null
                vkbdBinding = null
                vkbdMods = 0
                vkbdKey = 0
                vkbdRight = false
                vkbdTargetKey = ""
                vkbdModViews.clear()
                vkbdKeyViews.clear()
            }
        }
        vkbdDialog = vkbd
        syncVkbdFromTarget()
        vkbd.show()
        vkbd.window?.setLayout(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT)
    }

    private fun setupVkbdListeners(vb: DialogVkbdBinding) {
        vb.tvVkbdTarget.setOnClickListener { showVkbdTargetMenu(vb) }
        vb.btnVkbdHand.setOnClickListener {
            vkbdRight = !vkbdRight
            buildVkbdMods(vb)
            paintVkbd(vb)
        }
        vb.btnVkbdClose.setOnClickListener { closeVkbd() }
        vb.btnVkbdClear.setOnClickListener {
            val draft = currentVkbdDraft() ?: return@setOnClickListener
            VirtualKeyboardActions.clear(draft)
            refreshUi()
            syncVkbdFromTarget()
        }
    }

    private fun showVkbdTargetMenu(vb: DialogVkbdBinding) {
        val targets = vkbdTargets()
        if (targets.isEmpty()) return
        val options = targets.mapIndexed { index, (key, label) ->
            OptionPicker.Option(index, label, selected = key == vkbdTargetKey)
        }
        OptionPicker.showAnchored(activity, vb.tvVkbdTarget, options) { picked ->
            val target = targets.getOrNull(picked) ?: return@showAnchored
            vkbdTargetKey = target.first
            syncVkbdFromTarget()
        }
    }

    private fun syncVkbdTargets() {
        val vb = vkbdBinding ?: return
        val targets = vkbdTargets()
        if (targets.none { it.first == vkbdTargetKey }) {
            vkbdTargetKey = targets.firstOrNull()?.first.orEmpty()
        }
        val label = targets.firstOrNull { it.first == vkbdTargetKey }?.second
        vb.tvVkbdTarget.text = if (label != null) "$label ▾" else "（无快捷键）"
    }

    private fun syncVkbdFromTarget() {
        val vb = vkbdBinding ?: return
        syncVkbdTargets()
        val draft = currentVkbdDraft()
        val keyboard = draft != null && draft.category == ActionCategory.KEYBOARD
        vkbdMods = if (keyboard) draft!!.keyboardModifier and 0xFF else 0
        vkbdKey = if (keyboard) draft!!.keyboardKeycode and 0xFF else 0
        paintVkbd(vb)
    }

    private fun buildVkbdMods(vb: DialogVkbdBinding) {
        vb.vkbdMods.removeAllViews()
        vkbdModViews.clear()
        val list = if (vkbdRight) HidKeyCatalog.modifiersRight else HidKeyCatalog.modifiersLeft
        list.forEachIndexed { index, modifier ->
            val tv = makeVkbdKeycap(modifier.label, 11.5f, bold = true)
            tv.contentDescription = modifier.title
            val lp = LinearLayout.LayoutParams(0, dp(36), 1f)
            if (index < list.lastIndex) lp.marginEnd = dp(6)
            vb.vkbdMods.addView(tv, lp)
            vkbdModViews.add(tv to modifier.bit)
            tv.setOnClickListener { onVkbdModifierClick(modifier.bit) }
        }
    }

    private fun buildVkbdKeys(vb: DialogVkbdBinding) {
        vb.vkbdKeys.removeAllViews()
        vkbdKeyViews.clear()
        val gap = dp(4)
        val available = activity.resources.displayMetrics.widthPixels - dp(24)
        HidKeyCatalog.vkbdRows.forEachIndexed { rowIndex, row ->
            val hScroll = HorizontalScrollView(activity).apply {
                isHorizontalScrollBarEnabled = false
                overScrollMode = View.OVER_SCROLL_IF_CONTENT_SCROLLS
            }
            val rowView = LinearLayout(activity).apply { orientation = LinearLayout.HORIZONTAL }
            val baseWidths = row.map { key ->
                when {
                    key.label == "Space" -> dp(150)
                    key.isModifier -> dp(58)
                    key.label.length >= 5 -> dp(52)
                    key.label.length >= 4 -> dp(46)
                    else -> dp(40)
                }
            }
            val total = baseWidths.sum() + gap * (row.size - 1).coerceAtLeast(0)
            val extra = if (total < available) (available - total) / row.size else 0
            row.forEachIndexed { index, key ->
                val tv = makeVkbdKeycap(key.label, 11f, bold = key.isModifier)
                val lp = LinearLayout.LayoutParams(baseWidths[index] + extra, dp(38))
                if (index > 0) lp.marginStart = gap
                rowView.addView(tv, lp)
                vkbdKeyViews.add(tv to key)
                tv.setOnClickListener {
                    if (key.modifierBit != null) {
                        onVkbdModifierClick(key.modifierBit)
                    } else {
                        key.hid?.let { onVkbdKeyClick(it) }
                    }
                }
            }
            hScroll.addView(
                rowView,
                FrameLayout.LayoutParams(
                    ViewGroup.LayoutParams.WRAP_CONTENT,
                    ViewGroup.LayoutParams.WRAP_CONTENT,
                )
            )
            val rowLp = LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.WRAP_CONTENT,
            ).apply { if (rowIndex > 0) topMargin = dp(5) }
            vb.vkbdKeys.addView(hScroll, rowLp)
        }
    }

    private fun makeVkbdKeycap(label: String, sizeSp: Float, bold: Boolean): TextView =
        TextView(activity).apply {
            text = label
            gravity = Gravity.CENTER
            textSize = sizeSp
            if (bold) setTypeface(typeface, Typeface.BOLD)
            setTextColor(ContextCompat.getColorStateList(activity, R.color.vk_keycap_text))
            background = ContextCompat.getDrawable(activity, R.drawable.bg_keycap)
            isClickable = true
            isFocusable = true
            isSingleLine = true
            ellipsize = TextUtils.TruncateAt.END
            includeFontPadding = false
            setPadding(dp(2), 0, dp(2), 0)
        }

    private fun onVkbdModifierClick(bit: Int) {
        val draft = currentVkbdDraft() ?: return
        vkbdMods = VirtualKeyboardActions.toggleModifier(draft, vkbdMods, bit)
        refreshUi()
        syncVkbdFromTarget()
    }

    private fun onVkbdKeyClick(hid: Int) {
        val draft = currentVkbdDraft() ?: return
        VirtualKeyboardActions.pressKey(draft, vkbdMods, hid)
        refreshUi()
        syncVkbdFromTarget()
    }

    private fun paintVkbd(vb: DialogVkbdBinding) {
        vb.btnVkbdHand.text = if (vkbdRight) "右手" else "左手"
        vb.btnVkbdHand.isSelected = vkbdRight
        for ((tv, bit) in vkbdModViews) {
            tv.isSelected = (vkbdMods and bit) != 0
        }
        for ((tv, key) in vkbdKeyViews) {
            tv.isSelected = if (key.modifierBit != null) {
                (vkbdMods and key.modifierBit) != 0
            } else {
                vkbdKey > 0 && key.hid == vkbdKey
            }
        }
    }

    private fun closeVkbd() {
        val vkbd = vkbdDialog
        vkbdDialog = null
        vkbdBinding = null
        vkbdMods = 0
        vkbdKey = 0
        vkbdRight = false
        vkbdTargetKey = ""
        vkbdModViews.clear()
        vkbdKeyViews.clear()
        if (vkbd != null && vkbd.isShowing) vkbd.dismiss()
    }

    private fun save() {
        closeVkbd()
        onSave(session)
        dialog.dismiss()
    }

    private fun dp(value: Int): Int = (value * density).toInt()

    companion object {
        private const val UNKNOWN_SUB_ID = -99
        private val EC_GESTURE_KEYS = listOf("tap", "dbl", "lng")
    }
}