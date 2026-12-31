package com.vibekey.f3

import android.Manifest
import android.content.ClipData
import android.content.ClipboardManager
import android.content.Context
import android.content.pm.PackageManager
import android.content.res.ColorStateList
import android.graphics.Color
import android.graphics.Typeface
import android.graphics.drawable.GradientDrawable
import android.net.Uri
import android.os.Build
import android.os.Bundle
import android.provider.OpenableColumns
import android.text.TextUtils
import android.view.Gravity
import android.view.KeyEvent
import android.view.View
import android.view.ViewGroup
import android.widget.FrameLayout
import android.widget.LinearLayout
import android.widget.TextView
import android.widget.Toast
import androidx.activity.result.contract.ActivityResultContracts
import androidx.appcompat.app.AlertDialog
import androidx.appcompat.app.AppCompatActivity
import androidx.core.content.ContextCompat
import androidx.lifecycle.Lifecycle
import androidx.lifecycle.lifecycleScope
import androidx.lifecycle.repeatOnLifecycle
import com.google.android.material.dialog.MaterialAlertDialogBuilder
import com.vibekey.f3.accessibility.VibeKeyAccessibilityService
import com.vibekey.f3.core.ble.BleConnectionState
import com.vibekey.f3.core.ble.ScannedDevice
import com.vibekey.f3.core.device.ConfigValidationException
import com.vibekey.f3.core.device.ConfigVerificationException
import com.vibekey.f3.core.mapping.KeyBinding
import com.vibekey.f3.core.mapping.KeyGroupEditSession
import com.vibekey.f3.core.mapping.AirMouseStore
import com.vibekey.f3.core.mapping.LocalModeStore
import com.vibekey.f3.core.mapping.RgbSetting
import com.vibekey.f3.core.mapping.RgbStore
import com.vibekey.f3.core.model.EditTargetSpec
import com.vibekey.f3.core.model.KeyAction
import com.vibekey.f3.core.model.KeyActionCatalog
import com.vibekey.f3.core.model.KeyBlock
import com.vibekey.f3.core.model.KeyConfig
import com.vibekey.f3.core.model.KeyGroupCatalog
import com.vibekey.f3.core.model.KeyGroupKind
import com.vibekey.f3.core.model.KeyGroupSpec
import com.vibekey.f3.core.model.SlotToolbar
import com.vibekey.f3.core.model.modeOf
import com.vibekey.f3.core.ota.OtaOnline
import com.vibekey.f3.core.ota.OtaOnlineClient
import com.vibekey.f3.core.ota.OtaProtocol
import com.vibekey.f3.core.ota.OtaRelease
import com.vibekey.f3.core.ota.OtaReleaseCache
import com.vibekey.f3.core.protocol.DeviceInfo
import com.vibekey.f3.core.protocol.KeyConfigCodec
import com.vibekey.f3.core.voice.DoubaoCredentials
import com.vibekey.f3.core.voice.VoiceSettings
import com.vibekey.f3.core.voice.VoiceUiState
import com.vibekey.f3.databinding.ActivityMainBinding
import com.vibekey.f3.databinding.DialogVoiceEngineBinding
import com.vibekey.f3.databinding.ItemEcGestureRowBinding
import com.vibekey.f3.databinding.ItemEcRowBinding
import com.vibekey.f3.databinding.ItemGestureCellBinding
import com.vibekey.f3.databinding.ItemGestureRowBinding
import com.vibekey.f3.databinding.ItemKeyCardBinding
import com.vibekey.f3.databinding.ItemKeyValueBinding
import com.vibekey.f3.trigger.AppAction
import com.vibekey.f3.trigger.KeyInput
import com.vibekey.f3.ui.KeyBoardGeometry
import com.vibekey.f3.ui.KeyBoardLayout
import com.vibekey.f3.ui.KeyGroupEditSheet
import com.vibekey.f3.ui.KeycapOverlayView
import com.vibekey.f3.ui.OptionPicker
import com.vibekey.f3.voice.VoiceForegroundService
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.flow.combine
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext

class MainActivity : AppCompatActivity() {
    private lateinit var binding: ActivityMainBinding
    private val app: VibeKeyApp get() = application as VibeKeyApp
    private val cardBindings = LinkedHashMap<String, ItemKeyCardBinding>()

    private var currentSlot: Int = 0
    private var operationLabel: String? = null
    private var hadConnection = false
    private var pendingVoiceStart = false
    private var askedNotificationOnce = false

    // ---- BLE OTA UI state ----
    private var otaBytes: ByteArray? = null
    private var otaFileName: String = ""
    private var otaRunning = false
    private var otaJob: Job? = null
    private var otaSrcMode = 1 // 0=本地文件 1=网络获取（对齐网页端默认网络获取）
    private val otaOnline = OtaOnlineClient()
    private val otaCache by lazy { OtaReleaseCache(this) }
    private var otaLastForceFetchAt = 0L
    private var otaReleases: List<OtaRelease> = emptyList()
    private var otaListLoading = false
    private var otaListError: String? = null
    private var otaListJob: Job? = null
    private var otaDownloadingKey: String? = null
    @Volatile
    private var otaDownloadPct = -1
    private var otaDownloadJob: Job? = null
    private var otaPickedKey: String? = null
    private val otaNotesOpen = mutableSetOf<String>()
    private val otaRowActions = mutableMapOf<String, TextView>()
    private val hideOtaProgressRunnable = Runnable {
        if (!otaRunning && otaDownloadingKey == null) {
            binding.progressOta.visibility = View.GONE
        }
    }

    private val otaPickLauncher = registerForActivityResult(
        ActivityResultContracts.OpenDocument()
    ) { uri -> if (uri != null) loadOtaFile(uri) }

    private val notificationPermissionLauncher = registerForActivityResult(
        ActivityResultContracts.RequestPermission()
    ) { refreshPermissionsUi() }

    private val btPermissionLauncher = registerForActivityResult(
        ActivityResultContracts.RequestMultiplePermissions()
    ) { refreshPermissionsUi() }

    private val micPermissionLauncher = registerForActivityResult(
        ActivityResultContracts.RequestPermission()
    ) { granted ->
        refreshPermissionsUi()
        if (granted && pendingVoiceStart) {
            pendingVoiceStart = false
            app.voice.startListening()
        } else if (!granted) {
            pendingVoiceStart = false
            toast("需要麦克风权限才能语音转文字")
        }
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        binding = ActivityMainBinding.inflate(layoutInflater)
        setContentView(binding.root)

        setupSlotPicker()
        buildKeyCards()
        setupListeners()
        refreshPermissionsUi()
        refreshVoiceEngineUi()
        refreshConfigSection()
        updateOtaUi()
        setOtaSource(otaSrcMode)

        lifecycleScope.launch {
            repeatOnLifecycle(Lifecycle.State.STARTED) {
                launch { app.ble.connectionState().collect { renderConnection(it) } }
                launch { app.repository.info.collect { renderInfo(it) } }
                launch {
                    combine(
                        app.repository.config,
                        app.repository.dirty,
                        app.repository.loadedSlot,
                        app.bindings,
                    ) { _, _, _, _ -> Unit }.collect { refreshConfigSection() }
                }
                launch { app.voice.state.collect { renderVoice(it) } }
                launch { app.voice.cloudError.collect { refreshVoiceEngineUi() } }
            }
        }
    }

    override fun onResume() {
        super.onResume()
        app.setAppForeground(true)
        // Started from visible UI so the microphone stays usable while other apps are in front.
        VoiceForegroundService.start(this)
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU &&
            !askedNotificationOnce &&
            !hasPermission(Manifest.permission.POST_NOTIFICATIONS)
        ) {
            askedNotificationOnce = true
            notificationPermissionLauncher.launch(Manifest.permission.POST_NOTIFICATIONS)
        }
        refreshPermissionsUi()
        refreshVoiceEngineUi()
        refreshConfigSection()
    }

    override fun onPause() {
        app.setAppForeground(false)
        super.onPause()
    }

    override fun dispatchKeyEvent(event: KeyEvent): Boolean {
        // Accessibility mode receives and consumes mapped keys before they reach the window.
        // Only use the in-Activity path when that service is not connected, to avoid double firing.
        if (!VibeKeyAccessibilityService.isRunning) {
            if (app.triggerRouter.handle(KeyInput.fromKeyEvent(event))) return true
        }
        return super.dispatchKeyEvent(event)
    }

    private fun setupSlotPicker() {
        binding.tvSlotPicker.setOnClickListener {
            if (operationLabel != null) return@setOnClickListener
            val options = SlotToolbar.slotIndices.map {
                OptionPicker.Option(it, SlotToolbar.slotName(it), selected = it == currentSlot)
            }
            OptionPicker.showAnchored(this, binding.tvSlotPicker, options) { picked ->
                requestSlotChange(picked)
            }
        }
    }

    private fun requestSlotChange(position: Int) {
        if (position == currentSlot || operationLabel != null) return
        if (app.repository.dirty.value) {
            MaterialAlertDialogBuilder(this)
                .setTitle("切换到 ${SlotToolbar.slotName(position)}")
                .setMessage("当前有未写入的修改，切换槽位会丢弃这些修改。继续？")
                .setNegativeButton("取消", null)
                .setPositiveButton("切换") { _, _ -> switchToSlot(position) }
                .show()
        } else {
            switchToSlot(position)
        }
    }

    private fun switchToSlot(position: Int) {
        currentSlot = position
        app.repository.unloadConfig()
        refreshConfigSection()
        val connected = app.ble.connectionState().value is BleConnectionState.Connected
        if (connected && operationLabel == null) {
            loadConfigForCurrentSlot(confirmDirty = false, silent = true)
        }
    }

    // ---------------- Studio-style device toolbar (sleep / mode / copy / reset) ----------------

    private fun showSleepPicker() {
        val cfg = currentLoadedConfig() ?: return
        if (operationLabel != null) return
        val options = SlotToolbar.sleepOptions.mapIndexed { index, option ->
            OptionPicker.Option(index, option.label, selected = option.minutes == cfg.sleepMin)
        }
        OptionPicker.showAnchored(this, binding.tvSleepPicker, options) { picked ->
            val minutes = SlotToolbar.sleepOptions[picked].minutes
            if (minutes == cfg.sleepMin) return@showAnchored
            app.repository.editConfig(currentSlot) { it.sleepMin = minutes }
            refreshConfigSection()
            toast("休眠时间：${SlotToolbar.sleepLabel(minutes)}（写入后生效）")
        }
    }

    /** Web-matching two-step picker: Bluetooth stack first, then the HID options allowed on it. */
    private fun showModePicker() {
        if (currentSlot == 3) {
            toast("USB 槽固定为 USB 键鼠 + 麦克风")
            return
        }
        val cfg = currentLoadedConfig() ?: return
        if (operationLabel != null) return
        val btOptions = SlotToolbar.btModeOptions
        val currentBt = SlotToolbar.currentBtMode(cfg)
        val options = btOptions.map {
            OptionPicker.Option(
                id = it.btEnFlags,
                title = it.label,
                subtitle = it.description,
                selected = it.btEnFlags == currentBt,
            )
        }
        OptionPicker.showAnchored(this, binding.tvModePicker, options) { picked ->
            showHidModePicker(picked)
        }
    }

    private fun showHidModePicker(btEnFlags: Int) {
        val cfg = currentLoadedConfig() ?: return
        val opts = SlotToolbar.hidOptionsFor(btEnFlags)
        val current = SlotToolbar.normalizedOption(cfg, btEnFlags)
        val options = opts.map {
            OptionPicker.Option(
                id = it.btEnFlags * 100 + it.hidTransport * 10 + it.hidMode,
                title = it.hidLabel,
                selected = it == current,
            )
        }
        OptionPicker.showAnchored(this, binding.tvModePicker, options) { pickedId ->
            val opt = opts.firstOrNull {
                it.btEnFlags * 100 + it.hidTransport * 10 + it.hidMode == pickedId
            } ?: return@showAnchored
            if (cfg.btEnFlags == opt.btEnFlags && cfg.hidTransport == opt.hidTransport && cfg.hidMode == opt.hidMode) {
                return@showAnchored
            }
            app.repository.editConfig(currentSlot) {
                it.btEnFlags = opt.btEnFlags
                it.hidTransport = opt.hidTransport
                it.hidMode = opt.hidMode
            }
            refreshConfigSection()
            toast("已切换为 ${opt.label}，写入后生效（部分项需重启设备）")
        }
    }

    private fun showCopySlotMenu() {
        if (operationLabel != null) return
        if (app.ble.connectionState().value !is BleConnectionState.Connected) {
            toast("设备未连接，无法读取其他槽位")
            return
        }
        val others = SlotToolbar.slotIndices.filter { it != currentSlot }
        val options = others.map {
            OptionPicker.Option(it, "从 ${SlotToolbar.slotName(it)} 复制")
        }
        OptionPicker.showAnchored(this, binding.btnCopySlot, options) { picked ->
            requestCopyFromSlot(picked)
        }
    }

    private fun requestCopyFromSlot(srcSlot: Int) {
        if (srcSlot == currentSlot || operationLabel != null) return
        if (app.repository.dirty.value) {
            MaterialAlertDialogBuilder(this)
                .setTitle("从 ${SlotToolbar.slotName(srcSlot)} 复制")
                .setMessage("当前编辑区有未写入的修改，复制会覆盖这些修改。\n\n复制后不会自动写入设备，仍需点“写入”。继续？")
                .setNegativeButton("取消", null)
                .setPositiveButton("复制") { _, _ -> performCopyFromSlot(srcSlot) }
                .show()
        } else {
            performCopyFromSlot(srcSlot)
        }
    }

    private fun performCopyFromSlot(srcSlot: Int) {
        if (operationLabel != null) return
        operationLabel = "copy"
        refreshActionButtons()
        lifecycleScope.launch {
            val srcRes = app.repository.snapshotConfig(srcSlot)
            val source = srcRes.getOrNull()
            if (source == null) {
                operationLabel = null
                refreshActionButtons()
                toast("读取${SlotToolbar.slotName(srcSlot)}失败：${srcRes.exceptionOrNull()?.message ?: "未知错误"}")
                return@launch
            }
            try {
                val dstBase = currentLoadedConfig() ?: KeyConfig.default()
                val merged = SlotToolbar.mergeCopy(dstBase, source)
                // Keep remembered C-key RGB in sync with the copied RGB fields so the editor does not
                // treat older local colours as pending overrides.
                for (i in 0..2) {
                    val block = merged.keys.getOrNull(i) ?: continue
                    RgbStore.save(
                        this@MainActivity,
                        currentSlot,
                        "c${i + 1}",
                        RgbSetting(block.rgbEnabled, block.rgbColor and 0xFFFFFF, block.rgbBrightness),
                    )
                }
                for (group in KeyGroupCatalog.groups) {
                    val modeGroup = group.modeGroup ?: continue
                    LocalModeStore.save(this@MainActivity, currentSlot, group.id, merged.modeOf(modeGroup))
                }
                AirMouseStore.save(this@MainActivity, currentSlot, merged.airMouseMode, merged.airMouseSpeed)
                app.repository.replaceDraft(currentSlot, merged)
                operationLabel = null
                refreshConfigSection()
                toast("已从 ${SlotToolbar.slotName(srcSlot)} 载入，点“写入”生效")
            } catch (t: Throwable) {
                operationLabel = null
                refreshActionButtons()
                toast("复制失败：${t.message ?: "未知错误"}")
            }
        }
    }

    private fun confirmResetSlot() {
        if (operationLabel != null) return
        if (app.ble.connectionState().value !is BleConnectionState.Connected) {
            toast("设备未连接")
            return
        }
        val name = SlotToolbar.slotName(currentSlot)
        MaterialAlertDialogBuilder(this)
            .setTitle("恢复默认配置")
            .setMessage("确定要恢复 ${name} 槽位的默认配置吗？\n\n当前所有改键与底光设置将被清除并立即写入设备，其他槽位不受影响。")
            .setNegativeButton("取消", null)
            .setPositiveButton("恢复") { _, _ -> performResetSlot() }
            .show()
    }

    private fun performResetSlot() {
        if (operationLabel != null) return
        operationLabel = "reset"
        refreshActionButtons()
        lifecycleScope.launch {
            val res = app.ble.resetSlot(currentSlot)
            val status = res.getOrNull()
            if (res.isFailure || status != 0) {
                operationLabel = null
                refreshActionButtons()
                val msg = res.exceptionOrNull()?.message ?: "设备拒绝重置（status=0x%02X）".format(status ?: -1)
                toast("恢复失败：$msg")
                return@launch
            }
            RgbStore.clearSlot(this@MainActivity, currentSlot)
            LocalModeStore.clearSlot(this@MainActivity, currentSlot)
            AirMouseStore.clearSlot(this@MainActivity, currentSlot)
            toast("已恢复默认，正在重新读取…")
            val reload = app.repository.loadConfig(currentSlot)
            operationLabel = null
            reload.onFailure { toast("已恢复默认，但重新读取失败：${it.message ?: "未知错误"}") }
            refreshConfigSection()
        }
    }

    private fun buildKeyCards() {
        binding.leftColumn.removeAllViews()
        binding.rightColumn.removeAllViews()
        cardBindings.clear()

        // Studio / web board order: left L1..L3 + shake, right C1 / EC / C2 / C3.
        val leftGroups = listOfNotNull(
            KeyGroupCatalog.find("l1"),
            KeyGroupCatalog.find("l2"),
            KeyGroupCatalog.find("l3"),
            KeyGroupCatalog.find("shake"),
        )
        val rightGroups = listOfNotNull(
            KeyGroupCatalog.find("c1"),
            KeyGroupCatalog.find("ec"),
            KeyGroupCatalog.find("c2"),
            KeyGroupCatalog.find("c3"),
        )
        addColumnCards(binding.leftColumn, leftGroups, pinLastToBottom = true)
        addColumnCards(binding.rightColumn, rightGroups)
        setupBoardConnections()

        binding.keycapOverlay.setOnCapClick { groupId ->
            KeyGroupCatalog.find(groupId)?.let { showGroupEditor(it) }
        }
    }

    private fun addColumnCards(
        column: ViewGroup,
        groups: List<KeyGroupSpec>,
        pinLastToBottom: Boolean = false,
    ) {
        if (pinLastToBottom && column is FrameLayout && groups.size > 1) {
            // Like the web board: L1..L3 are a compact group vertically centred with the device,
            // and the last card (摇一摇) is pinned to the bottom-left corner of the canvas.
            val stack = LinearLayout(this).apply { orientation = LinearLayout.VERTICAL }
            groups.dropLast(1).forEachIndexed { index, group ->
                val card = inflateKeyCard(group)
                val lp = LinearLayout.LayoutParams(
                    ViewGroup.LayoutParams.MATCH_PARENT,
                    ViewGroup.LayoutParams.WRAP_CONTENT,
                )
                if (index < groups.size - 2) lp.bottomMargin = dp(2)
                stack.addView(card.root, lp)
            }
            column.addView(
                stack,
                FrameLayout.LayoutParams(
                    ViewGroup.LayoutParams.MATCH_PARENT,
                    ViewGroup.LayoutParams.WRAP_CONTENT,
                    Gravity.CENTER_VERTICAL,
                ),
            )
            // Slightly above centre per feedback, so L1..L3 sit nearer the key rows they map to.
            // Root card padding (3dp top/bottom) + 2dp bottom margin supplies the 8dp visual gap;
            // keep a small extra lift so the stack clears the bottom-pinned shake card.
            stack.translationY = -dp(21).toFloat()
            val last = inflateKeyCard(groups.last())
            column.addView(
                last.root,
                FrameLayout.LayoutParams(
                    ViewGroup.LayoutParams.MATCH_PARENT,
                    ViewGroup.LayoutParams.WRAP_CONTENT,
                    Gravity.BOTTOM,
                ),
            )
            return
        }
        groups.forEachIndexed { index, group ->
            val card = inflateKeyCard(group)
            val lp = LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.WRAP_CONTENT,
            )
            if (index != groups.lastIndex) lp.bottomMargin = dp(2)
            column.addView(card.root, lp)
        }
    }

    private fun inflateKeyCard(group: KeyGroupSpec): ItemKeyCardBinding {
        val card = ItemKeyCardBinding.inflate(layoutInflater, null, false)
        card.cardContainer.setOnClickListener { showGroupEditor(group) }
        cardBindings[group.id] = card
        return card
    }

    private fun setupBoardConnections() {
        val links = ArrayList<KeyBoardLayout.Link>()
        fun add(groupId: String, fromLeftColumn: Boolean, anchorXFrac: Float, anchorYFrac: Float) {
            val card = cardBindings[groupId]?.cardContainer ?: return
            links.add(KeyBoardLayout.Link(card, fromLeftColumn, anchorXFrac, anchorYFrac))
        }
        // Left column → nubs on the left edge of the device render.
        add("l1", true, 0f, KeyBoardGeometry.LEFT_NUB_Y[0])
        add("l2", true, 0f, KeyBoardGeometry.LEFT_NUB_Y[1])
        add("l3", true, 0f, KeyBoardGeometry.LEFT_NUB_Y[2])
        // Right column → C1/C2/C3 keycap right edge and the EC knob on the right edge.
        add("c1", false, KeyBoardGeometry.KEYCAP_RIGHT, KeyBoardGeometry.keycapAnchorY(0))
        add("ec", false, KeyBoardGeometry.EC_RIGHT, KeyBoardGeometry.EC_Y)
        add("c2", false, KeyBoardGeometry.KEYCAP_RIGHT, KeyBoardGeometry.keycapAnchorY(1))
        add("c3", false, KeyBoardGeometry.KEYCAP_RIGHT, KeyBoardGeometry.keycapAnchorY(2))
        binding.keyBoardFrame.setConnections(binding.deviceFrame, links)
    }

    private fun setupListeners() {
        binding.btnBtPermission.setOnClickListener { requestBtPermissions() }
        binding.btnMicPermission.setOnClickListener { requestMicPermission() }
        binding.btnAccessibility.setOnClickListener {
            VibeKeyAccessibilityService.openSettings(this)
        }

        binding.btnScan.setOnClickListener {
            if (operationLabel != null) return@setOnClickListener
            when (app.ble.connectionState().value) {
                is BleConnectionState.Connected -> confirmDisconnect()
                else -> onConnectClick()
            }
        }
        binding.btnRead.setOnClickListener {
            if (operationLabel != null) return@setOnClickListener
            loadConfigForCurrentSlot(confirmDirty = true, silent = false)
        }
        binding.btnWrite.setOnClickListener {
            if (operationLabel != null) return@setOnClickListener
            val working = currentLoadedConfig()
            if (working == null) {
                toast("请先读取当前槽位配置")
                return@setOnClickListener
            }
            if (app.ble.connectionState().value !is BleConnectionState.Connected) {
                toast("设备未连接")
                return@setOnClickListener
            }
            val name = SlotToolbar.slotName(currentSlot)
            MaterialAlertDialogBuilder(this)
                .setTitle("写入 ${name}")
                .setMessage("将把整份配置写入设备 ${name}，写入后自动回读校验。\n\n语音识别进行中请勿写入；其他槽位不会被改动。\n\n继续？")
                .setNegativeButton("取消", null)
                .setPositiveButton("写入") { _, _ -> performWrite(working.deepCopy()) }
                .show()
        }
        binding.tvSleepPicker.setOnClickListener { showSleepPicker() }
        binding.tvModePicker.setOnClickListener { showModePicker() }
        binding.btnCopySlot.setOnClickListener { showCopySlotMenu() }
        binding.btnResetSlot.setOnClickListener { confirmResetSlot() }

        binding.btnVoiceEngine.setOnClickListener { showVoiceEngineDialog() }

        binding.btnVoice.setOnClickListener {
            when (app.voice.state.value) {
                is VoiceUiState.Listening -> app.voice.stopListening()
                is VoiceUiState.Processing -> Unit
                else -> {
                    if (hasMicPermission()) {
                        app.voice.startListening()
                    } else {
                        pendingVoiceStart = true
                        requestMicPermission()
                    }
                }
            }
        }
        binding.btnCopy.setOnClickListener { copyLastResultToClipboard(showToast = true) }
        binding.btnClear.setOnClickListener { app.voice.clear() }

        binding.btnOtaPick.setOnClickListener { pickOtaFile() }
        binding.tvOtaSrcLocal.setOnClickListener { setOtaSource(0) }
        binding.tvOtaSrcNet.setOnClickListener { setOtaSource(1) }
        binding.tvOtaNetRefresh.setOnClickListener { loadOtaReleases(force = true) }
        binding.btnOtaStart.setOnClickListener {
            if (otaRunning) cancelOtaUpgrade() else confirmOtaUpgrade()
        }
    }

    // ---------------- Firmware upgrade (BLE OTA over GATT 0xFF10) ----------------

    private fun setOtaSource(mode: Int) {
        val busy = otaRunning || otaDownloadingKey != null || operationLabel != null
        if (busy && mode != otaSrcMode) return
        otaSrcMode = mode
        if (!busy) hideOtaProgressNow()
        updateOtaUi()
        if (mode == 1 && otaReleases.isEmpty() && !otaListLoading) {
            val fresh = otaCache.read(OtaReleaseCache.TTL_SEC)
            if (fresh != null) {
                otaReleases = OtaOnline.sortedByVersion(fresh.list)
                otaListError = null
                val mins = ((System.currentTimeMillis() - fresh.ts) / 60_000L).coerceAtLeast(1L)
                showOtaStatus("已使用 ${mins} 分钟前的缓存列表，点「刷新」获取最新")
                updateOtaUi()
            } else {
                loadOtaReleases(force = false)
            }
        }
    }

    private fun ageText(ageMs: Long): String {
        val mins = (ageMs / 60_000L).coerceAtLeast(1L)
        return if (mins >= 120L) "${mins / 60L} 小时" else "${mins} 分钟"
    }

    private fun hideOtaProgressNow() {
        binding.progressOta.removeCallbacks(hideOtaProgressRunnable)
        binding.progressOta.visibility = View.GONE
    }

    private fun scheduleHideOtaProgress() {
        binding.progressOta.removeCallbacks(hideOtaProgressRunnable)
        binding.progressOta.postDelayed(hideOtaProgressRunnable, 800)
    }

    private fun loadOtaReleases(force: Boolean = false) {
        if (otaListLoading || otaRunning || otaDownloadingKey != null || operationLabel != null) return
        if (!force) {
            // Within TTL: serve the disk cache and do not touch the network (protect Gitee quota).
            val fresh = otaCache.read(OtaReleaseCache.TTL_SEC)
            if (fresh != null) {
                otaReleases = OtaOnline.sortedByVersion(fresh.list)
                otaListError = null
                val mins = ((System.currentTimeMillis() - fresh.ts) / 60_000L).coerceAtLeast(1L)
                showOtaStatus("已使用 ${mins} 分钟前的缓存列表，点「刷新」获取最新")
                updateOtaUi()
                return
            }
        } else {
            // Manual refresh: throttle repeated taps so one button spree cannot burn the quota.
            val since = System.currentTimeMillis() - otaLastForceFetchAt
            if (since in 0 until OtaReleaseCache.FORCE_COOLDOWN_MS) {
                toast("刚刚已刷新，请稍后再试")
                return
            }
            otaLastForceFetchAt = System.currentTimeMillis()
        }
        otaListLoading = true
        otaListError = null
        hideOtaProgressNow()
        showOtaStatus("正在获取在线版本…")
        updateOtaUi()
        otaListJob = lifecycleScope.launch {
            val res = withContext(Dispatchers.IO) {
                runCatching { otaOnline.fetchReleases() }
            }
            otaListLoading = false
            otaListJob = null
            res.onSuccess { list ->
                val sorted = OtaOnline.sortedByVersion(list)
                otaReleases = sorted
                otaListError = null
                otaCache.write(sorted)
                showOtaStatus(
                    if (sorted.isEmpty()) "仓库暂无可用固件发布"
                    else "获取到 ${sorted.size} 个可用版本，点击版本行下载"
                )
            }.onFailure { e ->
                val msg = e.message ?: "网络错误"
                val stale = otaCache.read(OtaReleaseCache.STALE_MAX_SEC)
                if (stale != null) {
                    // Fall back to old cache (max 7 days) instead of an empty error screen.
                    otaReleases = OtaOnline.sortedByVersion(stale.list)
                    otaListError = null
                    val age = ageText(System.currentTimeMillis() - stale.ts)
                    showOtaStatus("网络获取失败，已使用 ${age}前的缓存列表（$msg）")
                } else if (otaReleases.isEmpty()) {
                    otaListError = "获取失败，点「刷新」重试"
                    showOtaStatus("获取在线版本失败：$msg。可点「刷新」重试，或切到「本地文件」")
                } else {
                    showOtaStatus("获取在线版本失败：$msg。当前仍显示已有列表")
                }
            }
            updateOtaUi()
        }
    }

    private fun startOtaDownload(rel: OtaRelease) {
        if (otaRunning || otaListLoading || otaDownloadingKey != null || operationLabel != null) return
        val key = rel.key
        otaDownloadingKey = key
        otaDownloadPct = -1
        binding.progressOta.removeCallbacks(hideOtaProgressRunnable)
        binding.progressOta.visibility = View.VISIBLE
        binding.progressOta.progress = 0
        showOtaStatus("正在下载 ${rel.tag} ${rel.file}…")
        updateOtaUi()
        otaDownloadJob = lifecycleScope.launch {
            val res = withContext(Dispatchers.IO) {
                runCatching {
                    otaOnline.download(rel) { done, total ->
                        val pct = if (total > 0L) (done * 100L / total).toInt().coerceIn(0, 100) else 0
                        if (pct != otaDownloadPct) {
                            otaDownloadPct = pct
                            runOnUiThread {
                                if (otaDownloadingKey == key) {
                                    binding.progressOta.visibility = View.VISIBLE
                                    binding.progressOta.progress = pct
                                    otaRowActions[key]?.text = "下载中 $pct%"
                                    showOtaStatus("正在下载 ${rel.file}… $pct%")
                                }
                            }
                        }
                    }
                }
            }
            otaDownloadJob = null
            otaDownloadingKey = null
            res.onSuccess { bytes ->
                val err = OtaProtocol.validateFirmware(bytes)
                if (err != null) {
                    otaBytes = null
                    otaFileName = ""
                    otaPickedKey = null
                    binding.tvOtaFile.text = "未选择固件"
                    hideOtaProgressNow()
                    showOtaStatus("下载的固件预检失败：$err")
                    toast("固件预检失败：$err")
                } else {
                    otaBytes = bytes
                    otaFileName = rel.file
                    otaPickedKey = key
                    binding.tvOtaFile.text = "${rel.file} (${bytes.size} 字节)"
                    binding.progressOta.visibility = View.VISIBLE
                    binding.progressOta.progress = 100
                    scheduleHideOtaProgress()
                    showOtaStatus("已下载固件：${rel.tag} ${rel.file}")
                    toast("固件已下载并通过预检")
                }
            }.onFailure { e ->
                hideOtaProgressNow()
                val msg = e.message ?: "网络错误"
                showOtaStatus("下载失败：$msg")
                toast("下载失败：$msg")
            }
            updateOtaUi()
        }
    }

    private fun renderOtaReleases() {
        val container = binding.layoutOtaReleaseList
        container.removeAllViews()
        otaRowActions.clear()
        val busy = otaListLoading || otaDownloadingKey != null || otaRunning || operationLabel != null
        val brand = ContextCompat.getColor(this, R.color.vk_brand)
        val green = ContextCompat.getColor(this, R.color.vk_green)
        val textColor = ContextCompat.getColor(this, R.color.vk_text)
        val secondary = ContextCompat.getColor(this, R.color.vk_text_secondary)
        val dim = ContextCompat.getColor(this, R.color.vk_text_dim)
        otaReleases.forEachIndexed { idx, rel ->
            val key = rel.key
            val downloading = otaDownloadingKey == key
            val picked = otaPickedKey == key && otaBytes != null
            val row = LinearLayout(this).apply {
                orientation = LinearLayout.VERTICAL
                setPadding(dp(10), dp(9), dp(10), dp(9))
                setBackgroundResource(R.drawable.bg_ota_item)
                isClickable = true
                isFocusable = true
                layoutParams = LinearLayout.LayoutParams(
                    LinearLayout.LayoutParams.MATCH_PARENT,
                    LinearLayout.LayoutParams.WRAP_CONTENT,
                ).apply { topMargin = dp(6) }
            }
            val top = LinearLayout(this).apply {
                orientation = LinearLayout.HORIZONTAL
                gravity = Gravity.CENTER_VERTICAL
            }
            if (idx == 0) {
                top.addView(TextView(this).apply {
                    text = "最新"
                    textSize = 9.5f
                    setTextColor(brand)
                    background = ContextCompat.getDrawable(this@MainActivity, R.drawable.bg_pill)
                    setPadding(dp(6), dp(1), dp(6), dp(1))
                })
            }
            top.addView(TextView(this).apply {
                text = rel.tag
                textSize = 13f
                setTextColor(textColor)
                setTypeface(Typeface.DEFAULT, Typeface.BOLD)
                if (idx == 0) setPadding(dp(6), 0, 0, 0)
            })
            top.addView(View(this), LinearLayout.LayoutParams(0, 1, 1f))
            val date = OtaOnline.formatDate(rel.date)
            if (date.isNotEmpty()) {
                top.addView(TextView(this).apply {
                    text = date
                    textSize = 11f
                    setTextColor(secondary)
                })
            }
            row.addView(top)

            val second = LinearLayout(this).apply {
                orientation = LinearLayout.HORIZONTAL
                gravity = Gravity.CENTER_VERTICAL
            }
            second.addView(TextView(this).apply {
                text = rel.file
                textSize = 11.5f
                setTextColor(secondary)
                maxLines = 1
                ellipsize = TextUtils.TruncateAt.MIDDLE
            }, LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f).apply {
                topMargin = dp(2)
            })
            val sizeText = OtaOnline.formatSize(rel.size)
            if (sizeText.isNotEmpty()) {
                second.addView(TextView(this).apply {
                    text = sizeText
                    textSize = 11f
                    setTextColor(dim)
                }, LinearLayout.LayoutParams(
                    LinearLayout.LayoutParams.WRAP_CONTENT,
                    LinearLayout.LayoutParams.WRAP_CONTENT,
                ).apply {
                    marginStart = dp(6)
                    topMargin = dp(2)
                })
            }
            val action = TextView(this).apply {
                text = when {
                    downloading -> if (otaDownloadPct >= 0) "下载中 $otaDownloadPct%" else "下载中…"
                    picked -> "已下载"
                    else -> "下载"
                }
                textSize = 12f
                setTextColor(if (picked) green else brand)
                setTypeface(Typeface.DEFAULT, Typeface.BOLD)
            }
            second.addView(action, LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.WRAP_CONTENT,
                LinearLayout.LayoutParams.WRAP_CONTENT,
            ).apply {
                marginStart = dp(10)
                topMargin = dp(2)
            })
            row.addView(second)
            otaRowActions[key] = action

            if (rel.notes.isNotBlank()) {
                val open = otaNotesOpen.contains(key)
                val toggle = TextView(this).apply {
                    text = if (open) "更新说明 ▴" else "更新说明 ▾"
                    textSize = 11f
                    setTextColor(brand)
                    setPadding(0, dp(5), 0, 0)
                    isClickable = true
                    isEnabled = !busy
                    setOnClickListener {
                        if (open) otaNotesOpen.remove(key) else otaNotesOpen.add(key)
                        renderOtaReleases()
                    }
                }
                row.addView(toggle)
                if (open) {
                    row.addView(TextView(this).apply {
                        text = OtaOnline.cleanNotes(rel.notes)
                        textSize = 11f
                        setTextColor(secondary)
                        setLineSpacing(dp(2).toFloat(), 1f)
                        setPadding(0, dp(4), 0, 0)
                    })
                }
            }
            row.alpha = if (!busy || downloading) 1f else 0.55f
            row.isEnabled = !busy
            row.setOnClickListener { startOtaDownload(rel) }
            container.addView(row)
        }
    }

    private fun pickOtaFile() {
        if (otaRunning || otaDownloadingKey != null || operationLabel != null) return
        otaPickLauncher.launch(arrayOf("*/*"))
    }

    private fun loadOtaFile(uri: Uri) {
        lifecycleScope.launch {
            val read = withContext(Dispatchers.IO) {
                runCatching {
                    val name = queryDisplayName(uri) ?: uri.lastPathSegment ?: "firmware.bin"
                    val bytes = contentResolver.openInputStream(uri)?.use { it.readBytes() }
                        ?: throw IllegalStateException("无法打开文件")
                    name to bytes
                }
            }
            read.onSuccess { (name, bytes) ->
                val err = OtaProtocol.validateFirmware(bytes)
                if (err != null) {
                    otaBytes = null
                    otaFileName = ""
                    otaPickedKey = null
                    binding.tvOtaFile.text = "未选择固件"
                    showOtaStatus(err)
                    updateOtaUi()
                    toast(err)
                } else {
                    otaBytes = bytes
                    otaFileName = name
                    otaPickedKey = null
                    binding.tvOtaFile.text = "$name (${bytes.size} 字节)"
                    binding.tvOtaStatus.visibility = View.GONE
                    hideOtaProgressNow()
                    updateOtaUi()
                }
            }.onFailure { e ->
                val msg = "读取固件失败：${e.message ?: "未知错误"}"
                showOtaStatus(msg)
                updateOtaUi()
                toast(msg)
            }
        }
    }

    private fun queryDisplayName(uri: Uri): String? = try {
        contentResolver.query(uri, arrayOf(OpenableColumns.DISPLAY_NAME), null, null, null)?.use { c ->
            if (c.moveToFirst()) c.getString(0) else null
        }
    } catch (_: Throwable) {
        null
    }

    private fun showOtaStatus(text: String) {
        binding.tvOtaStatus.visibility = View.VISIBLE
        binding.tvOtaStatus.text = text
    }

    private fun updateOtaUi() {
        val connected = app.ble.connectionState().value is BleConnectionState.Connected
        val downloading = otaDownloadingKey != null
        val busy = otaRunning || downloading
        val canSwitch = !busy && operationLabel == null
        val localMode = otaSrcMode == 0
        binding.tvOtaSrcLocal.isSelected = localMode
        binding.tvOtaSrcNet.isSelected = !localMode
        val brandDark = ContextCompat.getColor(this, R.color.vk_brand_dark)
        val secondary = ContextCompat.getColor(this, R.color.vk_text_secondary)
        binding.tvOtaSrcLocal.setTextColor(if (localMode) brandDark else secondary)
        binding.tvOtaSrcNet.setTextColor(if (!localMode) brandDark else secondary)
        binding.tvOtaSrcLocal.isEnabled = canSwitch
        binding.tvOtaSrcNet.isEnabled = canSwitch
        binding.tvOtaSrcLocal.alpha = if (canSwitch) 1f else 0.5f
        binding.tvOtaSrcNet.alpha = if (canSwitch) 1f else 0.5f
        binding.layoutOtaLocalPane.visibility = if (localMode) View.VISIBLE else View.GONE
        binding.layoutOtaNetPane.visibility = if (localMode) View.GONE else View.VISIBLE

        binding.tvOtaNetRefresh.text = if (otaListLoading) "获取中…" else "刷新"
        val refreshEnabled = !otaListLoading && !busy && operationLabel == null
        binding.tvOtaNetRefresh.isEnabled = refreshEnabled
        binding.tvOtaNetRefresh.alpha = if (refreshEnabled) 1f else 0.4f
        binding.tvOtaNetEmpty.visibility = if (otaReleases.isEmpty()) View.VISIBLE else View.GONE
        binding.tvOtaNetEmpty.text = when {
            otaListLoading -> "正在获取在线版本…"
            otaListError != null -> otaListError!!
            else -> "暂无可用版本"
        }
        binding.btnOtaPick.isEnabled = !busy && operationLabel == null
        binding.btnOtaPick.alpha = if (binding.btnOtaPick.isEnabled) 1f else 0.5f
        binding.btnOtaStart.isEnabled =
            otaRunning || (connected && otaBytes != null && operationLabel == null && !downloading)
        binding.btnOtaStart.text = if (otaRunning) "取消升级" else "开始升级"
        renderOtaReleases()
    }

    private fun confirmOtaUpgrade() {
        if (otaRunning || otaDownloadingKey != null || operationLabel != null) return
        val fw = otaBytes
        if (fw == null) {
            toast("请先选择或下载固件")
            return
        }
        if (app.ble.connectionState().value !is BleConnectionState.Connected) {
            toast("请先连接设备")
            return
        }
        if (!hasBtPermissions()) {
            requestBtPermissions()
            return
        }
        MaterialAlertDialogBuilder(this)
            .setTitle("开始固件升级")
            .setMessage("将通过蓝牙写入 ${otaFileName}（${fw.size} 字节）。\n\n升级过程中请勿断开蓝牙或退出 App，完成后设备会自动重启。\n\n继续？")
            .setNegativeButton("取消", null)
            .setPositiveButton("升级") { _, _ -> startOtaUpgrade(fw) }
            .show()
    }

    private fun startOtaUpgrade(fw: ByteArray) {
        if (otaRunning) return
        otaRunning = true
        operationLabel = "ota"
        binding.progressOta.removeCallbacks(hideOtaProgressRunnable)
        binding.progressOta.visibility = View.VISIBLE
        binding.progressOta.progress = 0
        showOtaStatus("准备升级…")
        updateOtaUi()
        refreshActionButtons()
        otaJob = lifecycleScope.launch {
            val res = app.ble.otaUpgrade(fw) { sent, total, stage ->
                runOnUiThread {
                    if (otaRunning) {
                        binding.progressOta.visibility = View.VISIBLE
                        binding.progressOta.progress =
                            if (total > 0) (sent * 100L / total).toInt().coerceIn(0, 100) else 0
                        showOtaStatus(stage)
                    }
                }
            }
            if (res.isSuccess) {
                val info = res.getOrThrow()
                runCatching { app.repository.refreshInfo() }
                otaRunning = false
                operationLabel = null
                otaJob = null
                binding.progressOta.visibility = View.VISIBLE
                binding.progressOta.progress = 100
                scheduleHideOtaProgress()
                showOtaStatus("升级完成 · 固件 v${info.firmware.removePrefix("v")}")
                binding.tvOtaVersion.text = "当前固件 v${info.firmware.removePrefix("v")}"
                updateOtaUi()
                refreshConfigSection()
                toast("固件升级完成 v${info.firmware.removePrefix("v")}")
            } else {
                val msg = res.exceptionOrNull()?.message ?: "未知错误"
                otaRunning = false
                operationLabel = null
                otaJob = null
                hideOtaProgressNow()
                showOtaStatus("升级失败：$msg")
                updateOtaUi()
                refreshConfigSection()
                toast("升级失败：$msg")
            }
        }
    }

    private fun cancelOtaUpgrade() {
        if (!otaRunning) return
        app.ble.cancelOta()
        showOtaStatus("正在取消升级…")
        binding.btnOtaStart.isEnabled = false
    }

    override fun onDestroy() {
        otaListJob?.cancel()
        otaDownloadJob?.cancel()
        if (isFinishing) otaOnline.cancelDownload()
        super.onDestroy()
    }

    // ---------------- Permissions ----------------

    private fun hasBtPermissions(): Boolean {
        return if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
            hasPermission(Manifest.permission.BLUETOOTH_SCAN) &&
                hasPermission(Manifest.permission.BLUETOOTH_CONNECT)
        } else {
            hasPermission(Manifest.permission.ACCESS_FINE_LOCATION)
        }
    }

    private fun hasMicPermission(): Boolean = hasPermission(Manifest.permission.RECORD_AUDIO)

    private fun hasPermission(name: String): Boolean =
        ContextCompat.checkSelfPermission(this, name) == PackageManager.PERMISSION_GRANTED

    private fun requestBtPermissions() {
        val perms = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
            arrayOf(Manifest.permission.BLUETOOTH_SCAN, Manifest.permission.BLUETOOTH_CONNECT)
        } else {
            arrayOf(Manifest.permission.ACCESS_FINE_LOCATION)
        }
        btPermissionLauncher.launch(perms)
    }

    private fun requestMicPermission() {
        micPermissionLauncher.launch(Manifest.permission.RECORD_AUDIO)
    }

    private fun refreshPermissionsUi() {
        val bt = hasBtPermissions()
        val mic = hasMicPermission()
        val accEnabled = VibeKeyAccessibilityService.isEnabled(this)
        val accRunning = VibeKeyAccessibilityService.isRunning
        val accText = when {
            accRunning -> "已开启（运行中）"
            accEnabled -> "已开启（等待系统连接）"
            else -> "未开启"
        }
        val hidConnected = isVibeKeyHidConnected()
        val modeLine = if (accRunning) {
            "当前为无障碍模式：抖音等应用前台时也可接收映射键并写入当前输入框。"
        } else {
            "当前为前台模式：标准 HID 按键只在 VibeKey 打开时触发。"
        }
        val hidLine = if (hidConnected) {
            "键盘输入：已检测到 VibeKey-F3 键盘。"
        } else {
            "键盘输入：未检测到 VibeKey-F3 键盘。请在系统蓝牙设置中点按 VibeKey-F3 完成连接（连接后此处会显示“已检测到”）。"
        }
        binding.tvPermissionStatus.text =
            "附近设备：${if (bt) "已授权" else "未授权"} · 麦克风：${if (mic) "已授权" else "未授权"} · 无障碍：$accText\n" +
                modeLine + "\n" + hidLine
        binding.btnBtPermission.text = if (bt) "附近设备 ✓" else "附近设备"
        binding.btnMicPermission.text = if (mic) "麦克风 ✓" else "麦克风"
        binding.btnAccessibility.text = if (accEnabled) "无障碍 ✓" else "无障碍"
    }

    /** True once Android's HID Host has registered the VibeKey keyboard input device. */
    private fun isVibeKeyHidConnected(): Boolean {
        return try {
            val im = getSystemService(Context.INPUT_SERVICE) as? android.hardware.input.InputManager
                ?: return false
            im.inputDeviceIds.any { id ->
                im.getInputDevice(id)?.name?.contains("VibeKey", ignoreCase = true) == true
            }
        } catch (_: Throwable) {
            false
        }
    }

    // ---------------- Connection ----------------

    /**
     * "连接设备" entry: prefer what the phone already knows (last used / connected / bonded
     * VibeKey) so no BLE scan is needed. Scanning is only the fallback when nothing is known
     * or the user explicitly asks to search nearby devices.
     */
    private fun onConnectClick() {
        if (!hasBtPermissions()) {
            requestBtPermissions()
            toast("请先授权附近设备")
            return
        }
        val known = try {
            app.ble.knownDevices()
        } catch (_: Throwable) {
            emptyList()
        }
        if (known.isEmpty()) {
            startScan()
            return
        }
        val preferred = known.firstOrNull { it.connected || it.lastUsed }
        when {
            preferred != null -> connectTo(preferred, fallbackToPicker = known.size > 1)
            known.size == 1 -> connectTo(known[0])
            else -> showDevicePicker(known, allowScan = true)
        }
    }

    private fun startScan() {
        if (!hasBtPermissions()) {
            requestBtPermissions()
            toast("请先授权附近设备")
            return
        }
        operationLabel = "scan"
        refreshActionButtons()
        lifecycleScope.launch {
            val result = app.ble.scan(5000L)
            operationLabel = null
            refreshActionButtons()
            result.onSuccess { scanned ->
                val known = try {
                    app.ble.knownDevices()
                } catch (_: Throwable) {
                    emptyList()
                }
                val devices = mergeDevices(known, scanned)
                if (devices.isEmpty()) {
                    toast("未发现 VibeKey-F3。若设备已和手机连接（如蓝牙键盘），不会再广播，请到系统蓝牙设置点按 VibeKey-F3 后再返回点“连接设备”")
                } else {
                    showDevicePicker(devices, allowScan = true)
                }
            }.onFailure { e ->
                val known = try {
                    app.ble.knownDevices()
                } catch (_: Throwable) {
                    emptyList()
                }
                if (known.isNotEmpty()) {
                    toast("扫描失败：${e.message ?: "未知错误"}，可从已配对设备中选择")
                    showDevicePicker(known, allowScan = true)
                } else {
                    toast("扫描失败：${e.message ?: "未知错误"}")
                }
            }
        }
    }

    private fun mergeDevices(known: List<ScannedDevice>, scanned: List<ScannedDevice>): List<ScannedDevice> {
        val map = LinkedHashMap<String, ScannedDevice>()
        for (d in known) map[d.address] = d
        for (d in scanned) {
            val prev = map[d.address]
            map[d.address] = if (prev == null) {
                d
            } else {
                d.copy(
                    bonded = prev.bonded || d.bonded,
                    connected = prev.connected || d.connected,
                    lastUsed = prev.lastUsed,
                )
            }
        }
        return map.values.sortedWith(
            compareByDescending<ScannedDevice> { it.lastUsed }
                .thenByDescending { it.connected }
                .thenByDescending { it.bonded }
                .thenByDescending { it.rssi }
        )
    }

    private fun deviceLabel(d: ScannedDevice): String = buildString {
        append(d.name)
        append("\n").append(d.address)
        val tags = buildList {
            if (d.connected) add("已连接")
            if (d.lastUsed) add("上次使用")
            if (d.bonded) add("已配对")
        }
        if (tags.isNotEmpty()) append(" · ").append(tags.joinToString("/"))
        if (d.rssi != 0) append(" · ${d.rssi} dBm")
    }

    private fun showDevicePicker(devices: List<ScannedDevice>, allowScan: Boolean = true) {
        val labels = devices.map { deviceLabel(it) }.toTypedArray()
        val builder = MaterialAlertDialogBuilder(this)
            .setTitle("选择 VibeKey 设备")
            .setItems(labels) { _, which -> connectTo(devices[which]) }
            .setNegativeButton("取消", null)
        if (allowScan) {
            builder.setPositiveButton("扫描附近设备") { _, _ -> startScan() }
        }
        builder.show()
    }

    private fun connectTo(device: ScannedDevice, fallbackToPicker: Boolean = false) {
        if (operationLabel != null) return
        operationLabel = "connect"
        refreshActionButtons()
        lifecycleScope.launch {
            val connected = app.ble.connect(device.address, device.name)
            if (connected.isSuccess) {
                val infoRes = app.repository.refreshInfo()
                if (infoRes.isFailure) {
                    toast("已连接，但读取设备信息失败：${infoRes.exceptionOrNull()?.message ?: "未知错误"}")
                } else {
                    // Match web onPortOpened: follow the slot the device reports (1~3 = 蓝牙, 4 = USB).
                    val reported = app.repository.info.value?.activeSlot
                    if (reported != null && reported in 1..4) {
                        val target = reported - 1
                        if (target != currentSlot) {
                            currentSlot = target
                            app.repository.unloadConfig()
                        }
                    }
                }
                val cfgRes = app.repository.loadConfig(currentSlot)
                if (cfgRes.isFailure) {
                    toast("读取配置失败：${cfgRes.exceptionOrNull()?.message ?: "未知错误"}")
                }
            } else {
                val msg = connected.exceptionOrNull()?.message ?: "未知错误"
                toast("连接失败：$msg")
                if (fallbackToPicker) {
                    val known = try {
                        app.ble.knownDevices()
                    } catch (_: Throwable) {
                        emptyList()
                    }
                    if (known.size > 1) {
                        showDevicePicker(known.filter { it.address != device.address }, allowScan = true)
                    }
                }
            }
            operationLabel = null
            refreshActionButtons()
            refreshConfigSection()
        }
    }

    private fun confirmDisconnect() {
        if (app.repository.dirty.value) {
            MaterialAlertDialogBuilder(this)
                .setTitle("断开连接")
                .setMessage("当前有未写入设备的修改，断开后会丢失。继续？")
                .setNegativeButton("取消", null)
                .setPositiveButton("断开") { _, _ -> disconnectNow() }
                .show()
        } else {
            disconnectNow()
        }
    }

    private fun disconnectNow() {
        if (operationLabel != null) return
        operationLabel = "disconnect"
        refreshActionButtons()
        lifecycleScope.launch {
            app.ble.disconnect()
            app.repository.clear()
            hadConnection = false
            operationLabel = null
            binding.tvDeviceInfo.text = ""
            binding.tvDeviceInfo.visibility = View.GONE
            binding.tvDeviceBadge.visibility = View.GONE
            setDeviceDot(R.color.vk_red)
            refreshPermissionsUi()
            refreshConfigSection()
        }
    }

    private fun renderConnection(state: BleConnectionState) {
        when (state) {
            BleConnectionState.Disconnected -> {
                setDeviceDot(R.color.vk_red)
                binding.tvDeviceBadge.visibility = View.GONE
                binding.tvDeviceStatus.text = "未连接"
                binding.btnScan.text = "连接设备"
                if (hadConnection) {
                    hadConnection = false
                    app.repository.clear()
                }
                // Idle disconnected state shows only titlebar + badge/toolbar (no description copy).
                binding.tvDeviceInfo.text = ""
                binding.tvDeviceInfo.visibility = View.GONE
                binding.tvOtaVersion.text = "当前固件 —"
            }
            BleConnectionState.Scanning -> {
                setDeviceDot(R.color.vk_action_amber)
                binding.tvDeviceBadge.visibility = View.GONE
                binding.tvDeviceStatus.text = "扫描中…"
                binding.btnScan.text = "扫描中…"
                showDeviceInfo("正在搜索附近设备，约 5 秒…")
            }
            is BleConnectionState.Connecting -> {
                setDeviceDot(R.color.vk_action_amber)
                binding.tvDeviceBadge.visibility = View.GONE
                binding.tvDeviceStatus.text = "连接中…"
                binding.btnScan.text = "连接中…"
                showDeviceInfo("正在连接 ${state.name}…")
            }
            is BleConnectionState.Connected -> {
                hadConnection = true
                setDeviceDot(R.color.vk_brand)
                binding.tvDeviceStatus.text = "已连接"
                binding.btnScan.text = "断开连接"
                val info = app.repository.info.value
                if (info == null) {
                    binding.tvDeviceBadge.visibility = View.GONE
                    showDeviceInfo("已连接 ${state.name}，正在读取设备信息…")
                } else {
                    renderInfo(info)
                }
            }
            is BleConnectionState.Error -> {
                setDeviceDot(R.color.vk_red)
                binding.tvDeviceBadge.visibility = View.GONE
                binding.tvDeviceStatus.text = "连接失败"
                binding.btnScan.text = "重新连接"
                showDeviceInfo("${state.message}\n请确认设备已开机、在手机附近，且未被其他主机占用。")
            }
        }
        refreshActionButtons()
    }

    private fun showDeviceInfo(text: String) {
        binding.tvDeviceInfo.text = text
        binding.tvDeviceInfo.visibility = View.VISIBLE
    }

    /** Mirrors web .status-dot: red idle/error, amber busy, green connected. */
    private fun setDeviceDot(colorRes: Int) {
        binding.viewDeviceDot.backgroundTintList =
            ColorStateList.valueOf(ContextCompat.getColor(this, colorRes))
    }

    private fun renderInfo(info: DeviceInfo?) {
        if (info == null) return
        // Web titlebar .device-info green chip: 型号 v固件 · 电量 99%
        val badge = buildString {
            append(info.model)
            if (info.firmware.isNotBlank()) append(" v").append(info.firmware)
            info.batteryPercent?.let { append(" · 电量 ").append(it).append('%') }
        }
        binding.tvDeviceBadge.text = badge
        binding.tvDeviceBadge.visibility = View.VISIBLE
        if (info.firmware.isNotBlank()) {
            binding.tvOtaVersion.text = "当前固件 v${info.firmware.removePrefix("v")}"
        }
        val sb = StringBuilder()
        sb.append("设备槽位：").append(SlotToolbar.activeSlotName(info.activeSlot))
        val state = app.ble.connectionState().value
        if (state is BleConnectionState.Connected) {
            sb.append(" · 连接：BLE · MTU ").append(state.mtu)
        }
        if (!info.model.contains("VibeKey", ignoreCase = true)) {
            sb.append('\n').append("提示：非预期设备型号，已按兼容模式读取。")
        }
        showDeviceInfo(sb.toString())
    }

    
    private fun refreshActionButtons() {
        val busy = operationLabel != null
        val connected = app.ble.connectionState().value is BleConnectionState.Connected
        val cfg = currentLoadedConfig()
        val loaded = cfg != null
        val usbSlot = currentSlot == 3
        binding.btnScan.isEnabled = !busy
        binding.btnRead.isEnabled = connected && !busy
        binding.btnRead.text = if (busy && operationLabel == "read") "读取中…" else "读取"
        binding.btnWrite.isEnabled = connected && !busy && loaded && app.repository.dirty.value
        binding.btnWrite.text = if (busy && operationLabel == "write") "写入中…" else "写入"
        binding.btnCopySlot.isEnabled = connected && !busy
        binding.btnCopySlot.text = if (busy && operationLabel == "copy") "复制中…" else "复制"
        binding.btnResetSlot.isEnabled = connected && !busy
        binding.btnResetSlot.text = if (busy && operationLabel == "reset") "恢复中…" else "恢复"

        binding.tvSlotPicker.isEnabled = !busy
        binding.tvSlotPicker.alpha = if (busy) 0.5f else 1f
        binding.tvSlotPicker.text = SlotToolbar.slotName(currentSlot)
        val editable = loaded && !busy
        binding.tvSleepPicker.isEnabled = editable
        binding.tvSleepPicker.alpha = if (editable) 1f else 0.45f
        binding.tvSleepPicker.text = SlotToolbar.sleepLabel(cfg?.sleepMin ?: 45)
        val modeEditable = editable && !usbSlot
        binding.tvModePicker.isEnabled = modeEditable
        binding.tvModePicker.alpha = if (modeEditable) 1f else 0.45f
        binding.tvModePicker.text = SlotToolbar.modePickerLabel(cfg, usbSlot)
        binding.tvModePicker.setCompoundDrawablesRelativeWithIntrinsicBounds(
            0,
            0,
            if (usbSlot) 0 else R.drawable.ic_dropdown_arrow,
            0,
        )
        updateOtaUi()
    }

    // ---------------- Config read / write ----------------

    private fun currentLoadedConfig(): KeyConfig? =
        app.repository.config.value?.takeIf { app.repository.loadedSlot.value == currentSlot }

    private fun loadConfigForCurrentSlot(confirmDirty: Boolean, silent: Boolean) {
        if (operationLabel != null) return
        if (!hasBtPermissions()) {
            requestBtPermissions()
            return
        }
        if (app.ble.connectionState().value !is BleConnectionState.Connected) {
            toast("设备未连接")
            return
        }
        if (confirmDirty && app.repository.dirty.value) {
            MaterialAlertDialogBuilder(this)
                .setTitle("重新读取 ${SlotToolbar.slotName(currentSlot)}")
                .setMessage("当前有未写入的修改，重新读取会丢弃这些修改。继续？")
                .setNegativeButton("取消", null)
                .setPositiveButton("读取") { _, _ -> loadConfigForCurrentSlot(confirmDirty = false, silent = false) }
                .show()
            return
        }
        operationLabel = "read"
        refreshActionButtons()
        lifecycleScope.launch {
            val res = app.repository.loadConfig(currentSlot)
            operationLabel = null
            res.onSuccess {
                if (!silent) toast("已读取 ${SlotToolbar.slotName(currentSlot)} 配置（${it.rawLen}B）")
            }.onFailure {
                toast("读取失败：${it.message ?: "未知错误"}")
            }
            refreshConfigSection()
        }
    }

    private fun performWrite(config: KeyConfig) {
        if (operationLabel != null) return
        operationLabel = "write"
        refreshActionButtons()
        lifecycleScope.launch {
            val res = app.repository.saveConfig(currentSlot, config)
            operationLabel = null
            res.onSuccess {
                toast("写入成功，回读校验通过")
                refreshConfigSection()
            }.onFailure { e ->
                refreshConfigSection()
                showWriteFailure(e)
            }
        }
    }

    private fun showWriteFailure(e: Throwable) {
        val message = when (e) {
            is ConfigValidationException -> e.message ?: "配置校验失败"
            is ConfigVerificationException -> "${e.message}\n\n设备内容与待写入值不一致，当前不能视为已保存。请重新读取确认。"
            else -> "写入结果未确认：${e.message ?: "未知错误"}\n\n可能是超时或连接中断；不要重复盲写，请先重新读取设备配置。"
        }
        MaterialAlertDialogBuilder(this)
            .setTitle("写入未完成")
            .setMessage(message)
            .setNegativeButton("知道了", null)
            .setPositiveButton("重新读取") { _, _ ->
                loadConfigForCurrentSlot(confirmDirty = false, silent = false)
            }
            .show()
    }

    private fun refreshConfigSection() {
        renderKeyCards()
        refreshActionButtons()
    }

    // ---------------- Key mapping board (Studio / web style) ----------------

    private fun renderKeyCards() {
        val cfg = currentLoadedConfig()
        val bindings = app.bindings.value
        for (group in KeyGroupCatalog.groups) {
            val card = cardBindings[group.id] ?: continue
            renderSummaryCard(card, group, cfg, bindings)
        }
        updateKeycapOverlay(cfg)
    }

    private fun updateKeycapOverlay(cfg: KeyConfig?) {
        val caps = listOf("c1", "c2", "c3").mapIndexed { index, groupId ->
            val group = KeyGroupCatalog.find(groupId)
            val mainSpec = group?.mainSpec
            // Not connected / not read yet: no device data, so keep the keycap neutral (no fake RGB).
            val tint = if (cfg != null) {
                val block = mainSpec?.block?.invoke(cfg)
                if (block != null && block.rgbEnabled) {
                    val rgb = block.rgbColor and 0xFFFFFF
                    Color.argb(0x73, (rgb shr 16) and 0xFF, (rgb shr 8) and 0xFF, rgb and 0xFF)
                } else {
                    null
                }
            } else {
                null
            }
            KeycapOverlayView.Cap(groupId, KeyBoardGeometry.KEYCAP_TOPS[index], tint)
        }
        binding.keycapOverlay.setCaps(caps)
    }

    private fun renderSummaryCard(
        card: ItemKeyCardBinding,
        group: KeyGroupSpec,
        cfg: KeyConfig?,
        bindings: Map<String, KeyBinding>,
    ) {
        val loaded = cfg != null
        val mode = effectiveMode(cfg, group)

        val mainSpec = group.mainSpec
        val mainBinding = mainSpec?.let { bindings[it.id] }
        val customLabel = mainBinding?.label?.trim()?.takeIf { it.isNotEmpty() && it != mainSpec?.title }
        card.tvKeyTitle.text = if (customLabel != null) customLabel else "${group.title}:"

        if (!loaded) {
            // Device not connected / config not read: cards must not show stale local drafts or defaults.
            if (group.kind == KeyGroupKind.C) {
                card.viewColor.visibility = View.VISIBLE
                card.viewColor.background = GradientDrawable().apply {
                    shape = GradientDrawable.RECTANGLE
                    cornerRadius = dp(4).toFloat()
                    setColor(0xFFCCCCCC.toInt())
                    setStroke(dp(1), 0xFFDDDDDD.toInt())
                }
            } else {
                card.viewColor.visibility = View.GONE
            }
            styleBadge(card.tvBadge, "未读取", false)
            card.bodyContainer.removeAllViews()
            val placeholder = ItemKeyValueBinding.inflate(layoutInflater, card.bodyContainer, false)
            placeholder.tvValueHid.text = ""
            placeholder.tvValueHid.minimumHeight = dp(22)
            placeholder.tvValueHid.setTextColor(ContextCompat.getColor(this, R.color.vk_text_secondary))
            placeholder.tvValueAction.visibility = View.GONE
            val targetKey = group.mainTarget?.key ?: group.targets.firstOrNull()?.key
            placeholder.root.setOnClickListener { showGroupEditor(group, targetKey) }
            card.bodyContainer.addView(placeholder.root)
            card.tvFooter.visibility = View.GONE
            return
        }

        if (group.kind == KeyGroupKind.C) {
            // Studio card header always carries an RGB swatch for C1–C3: enabled = colour at 35%
            // opacity, disabled / unavailable = #CCCCCC.
            card.viewColor.visibility = View.VISIBLE
            val block = mainSpec?.block?.invoke(cfg!!)
            val rgbSetting = if (block != null && block.rgbEnabled) {
                RgbSetting(true, block.rgbColor and 0xFFFFFF, block.rgbBrightness)
            } else {
                RgbSetting(false, 0xCCCCCC, 0)
            }
            card.viewColor.background = GradientDrawable().apply {
                shape = GradientDrawable.RECTANGLE
                cornerRadius = dp(4).toFloat()
                if (rgbSetting.enabled) {
                    // RGB stored as 0xRRGGBB; Studio paints the swatch at 0.35 alpha over white.
                    setColor(0x59000000 or (rgbSetting.color and 0xFFFFFF))
                } else {
                    setColor(0xFFCCCCCC.toInt())
                }
                setStroke(dp(1), 0xFFDDDDDD.toInt())
            }
        } else {
            card.viewColor.visibility = View.GONE
        }

        when {
            group.kind == KeyGroupKind.SHAKE -> when {
                !loaded -> styleBadge(card.tvBadge, "未读取", false)
                cfg!!.shakeEnabled -> styleBadge(card.tvBadge, "已开启", true)
                else -> styleBadge(card.tvBadge, "已关闭", false)
            }
            mode == 1 -> styleBadge(card.tvBadge, "手势模式", true)
            else -> styleBadge(card.tvBadge, "常规模式", true)
        }

        card.bodyContainer.removeAllViews()
        val warnings = LinkedHashSet<String>()
        when (group.kind) {
            KeyGroupKind.C, KeyGroupKind.L -> {
                if (mode == 1) {
                    val targets = listOfNotNull(group.target("tap"), group.target("dbl"), group.target("lng"))
                    addGestureRows(card.bodyContainer, group, targets, cfg, bindings, warnings)
                } else {
                    val target = group.target("main") ?: group.targets.first()
                    addValueBlock(card.bodyContainer, group, target, cfg, bindings, warnings)
                }
            }
            KeyGroupKind.EC -> renderEcBody(card.bodyContainer, group, mode, cfg, bindings, warnings)
            KeyGroupKind.SHAKE -> {
                val dim = loaded && cfg?.shakeEnabled == false
                addValueBlock(card.bodyContainer, group, group.targets.first(), cfg, bindings, warnings, dim)
            }
        }

        if (warnings.isNotEmpty()) {
            card.tvFooter.text = warnings.joinToString("\n")
            card.tvFooter.setTextColor(ContextCompat.getColor(this, R.color.vk_amber))
            card.tvFooter.visibility = View.VISIBLE
        } else {
            card.tvFooter.visibility = View.GONE
        }
    }

    private fun styleBadge(badge: TextView, text: String, active: Boolean) {
        badge.text = text
        badge.setBackgroundResource(if (active) R.drawable.bg_badge_green else R.drawable.bg_badge_gray)
        badge.setTextColor(
            ContextCompat.getColor(
                this,
                if (active) R.color.vk_surface else R.color.vk_text_secondary,
            )
        )
    }

    /** Device mode when a config is loaded, otherwise the locally remembered mode (or firmware default). */
    private fun effectiveMode(cfg: KeyConfig?, group: KeyGroupSpec): Int {
        val modeGroup = group.modeGroup ?: return 0
        val mode = cfg?.modeOf(modeGroup)
            ?: LocalModeStore.load(this, currentSlot, group.id)
            ?: KeyConfig.default().modeOf(modeGroup)
        return if (mode == 1) 1 else 0
    }

    private fun addValueBlock(
        parent: ViewGroup,
        group: KeyGroupSpec,
        target: EditTargetSpec,
        cfg: KeyConfig?,
        bindings: Map<String, KeyBinding>,
        warnings: MutableSet<String>,
        dim: Boolean = false,
        compactRow: Boolean = false,
    ): ItemKeyValueBinding {
        val vb = ItemKeyValueBinding.inflate(layoutInflater, parent, false)
        bindValueBlock(vb, group, target, cfg, bindings, warnings, dim, compactRow)
        vb.root.setOnClickListener { showGroupEditor(group, target.key) }
        parent.addView(vb.root)
        return vb
    }

    private fun bindValueBlock(
        vb: ItemKeyValueBinding,
        group: KeyGroupSpec,
        target: EditTargetSpec,
        cfg: KeyConfig?,
        bindings: Map<String, KeyBinding>,
        warnings: MutableSet<String>,
        dim: Boolean = false,
        compactRow: Boolean = false,
    ) {
        val loaded = cfg != null
        val spec = group.specOf(target)
        val binding = bindings[spec.id] ?: KeyBinding(spec.id, spec.title, "", AppAction.NONE)
        val block = cfg?.let { spec.block(it) }
        val hidText = deviceHidText(if (loaded) block else binding.localBlock())
        val action = binding.action

        if (compactRow) {
            vb.root.minimumHeight = dp(26)
            vb.tvValueHid.textSize = 10.5f
        }
        vb.tvValueHid.text = hidText
        vb.tvValueHid.setTextColor(
            ContextCompat.getColor(this, if (hidText == "未设置") R.color.vk_text_secondary else R.color.vk_title)
        )

        // App action tags (点按说话/发送…) are intentionally not shown in summary value rows.
        vb.tvValueAction.visibility = View.GONE
        vb.root.alpha = if (dim) 0.55f else 1f
    }

    private fun addGestureCells(
        parent: ViewGroup,
        group: KeyGroupSpec,
        targets: List<EditTargetSpec>,
        cfg: KeyConfig?,
        bindings: Map<String, KeyBinding>,
        warnings: MutableSet<String>,
        bottomMarginDp: Int = 0,
    ) {
        val row = LinearLayout(this).apply { orientation = LinearLayout.HORIZONTAL }
        targets.forEachIndexed { index, target ->
            val cell = ItemGestureCellBinding.inflate(layoutInflater)
            bindGestureCell(cell, group, target, cfg, bindings, warnings)
            cell.root.setOnClickListener { showGroupEditor(group, target.key) }
            val lp = LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f)
            if (index > 0) lp.marginStart = dp(6)
            row.addView(cell.root, lp)
        }
        parent.addView(
            row,
            LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT).apply {
                bottomMargin = dp(bottomMarginDp)
            }
        )
    }

    private fun bindGestureCell(
        cell: ItemGestureCellBinding,
        group: KeyGroupSpec,
        target: EditTargetSpec,
        cfg: KeyConfig?,
        bindings: Map<String, KeyBinding>,
        warnings: MutableSet<String>,
    ) {
        val loaded = cfg != null
        val spec = group.specOf(target)
        val binding = bindings[spec.id] ?: KeyBinding(spec.id, spec.title, "", AppAction.NONE)
        val block = cfg?.let { spec.block(it) }
        val hidText = deviceHidText(if (loaded) block else binding.localBlock())
        val action = binding.action
        val mismatch = loaded && block != null &&
            action != AppAction.NONE && !KeyActionCatalog.sameAction(block, binding.localBlock())

        cell.tvGestureName.text = target.title
        cell.tvGestureHid.text = hidText
        cell.tvGestureHid.setTextColor(
            ContextCompat.getColor(this, if (hidText == "未设置") R.color.vk_text_secondary else R.color.vk_title)
        )
        if (action == AppAction.NONE) {
            cell.tvGestureAction.visibility = View.GONE
        } else {
            cell.tvGestureAction.visibility = View.VISIBLE
            cell.tvGestureAction.text = action.shortLabel
            cell.tvGestureAction.setTextColor(
                ContextCompat.getColor(this, if (mismatch) R.color.vk_amber else R.color.vk_brand_dark)
            )
        }
    }

    /** Narrow two-column C/L cards: stack the three gestures as full-width rows so labels stay readable. */
    private fun addGestureRows(
        parent: ViewGroup,
        group: KeyGroupSpec,
        targets: List<EditTargetSpec>,
        cfg: KeyConfig?,
        bindings: Map<String, KeyBinding>,
        warnings: MutableSet<String>,
    ) {
        targets.forEachIndexed { index, target ->
            val row = ItemGestureRowBinding.inflate(layoutInflater, parent, false)
            bindGestureRow(row, group, target, cfg, bindings, warnings)
            row.root.setOnClickListener { showGroupEditor(group, target.key) }
            val lp = LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.WRAP_CONTENT,
            )
            if (index != targets.lastIndex) lp.bottomMargin = dp(3)
            parent.addView(row.root, lp)
        }
    }

    private fun bindGestureRow(
        row: ItemGestureRowBinding,
        group: KeyGroupSpec,
        target: EditTargetSpec,
        cfg: KeyConfig?,
        bindings: Map<String, KeyBinding>,
        warnings: MutableSet<String>,
    ) {
        val loaded = cfg != null
        val spec = group.specOf(target)
        val binding = bindings[spec.id] ?: KeyBinding(spec.id, spec.title, "", AppAction.NONE)
        val block = cfg?.let { spec.block(it) }
        val hidText = deviceHidText(if (loaded) block else binding.localBlock())
        val action = binding.action
        val mismatch = loaded && block != null &&
            action != AppAction.NONE && !KeyActionCatalog.sameAction(block, binding.localBlock())

        row.tvGestureRowName.text = target.title
        row.tvGestureRowHid.text = hidText
        row.tvGestureRowHid.setTextColor(
            ContextCompat.getColor(this, if (hidText == "未设置") R.color.vk_text_secondary else R.color.vk_title)
        )
        if (action == AppAction.NONE) {
            row.tvGestureRowAction.visibility = View.GONE
        } else {
            row.tvGestureRowAction.visibility = View.VISIBLE
            row.tvGestureRowAction.text = action.shortLabel
            row.tvGestureRowAction.setTextColor(
                ContextCompat.getColor(this, if (mismatch) R.color.vk_amber else R.color.vk_brand_dark)
            )
        }
    }

    private fun renderEcBody(
        container: ViewGroup,
        group: KeyGroupSpec,
        mode: Int,
        cfg: KeyConfig?,
        bindings: Map<String, KeyBinding>,
        warnings: MutableSet<String>,
    ) {
        // Web parity (js/11-cards.js + css/08-ec-icons.css): icon + grey value bar per rotation row,
        // and the press row is three small grey cells (单击 / 双击 / 长按) in gesture mode.
        fun valueRow(targetKey: String, iconRes: Int, flipped: Boolean) {
            val target = group.target(targetKey) ?: return
            val row = ItemEcRowBinding.inflate(layoutInflater, container, false)
            row.ivEcIcon.setImageResource(iconRes)
            row.ivEcIcon.scaleX = if (flipped) -1f else 1f
            val loaded = cfg != null
            val spec = group.specOf(target)
            val binding = bindings[spec.id]
            val block = cfg?.let { spec.block(it) }
            val hidText = deviceHidText(if (loaded) block else binding?.localBlock())
            row.tvEcValue.text = hidText
            row.tvEcValue.setTextColor(
                ContextCompat.getColor(this, if (hidText == "未设置") R.color.vk_text_secondary else R.color.vk_title)
            )
            row.root.setOnClickListener { showGroupEditor(group, target.key) }
            container.addView(
                row.root,
                LinearLayout.LayoutParams(
                    ViewGroup.LayoutParams.MATCH_PARENT,
                    ViewGroup.LayoutParams.WRAP_CONTENT,
                ).apply { bottomMargin = dp(4) }
            )
        }
        fun gestureRow() {
            val targets = listOfNotNull(group.target("tap"), group.target("dbl"), group.target("lng"))
            val row = ItemEcGestureRowBinding.inflate(layoutInflater, container, false)
            row.ivEcIcon.setImageResource(R.drawable.ec_ic_press)
            targets.forEachIndexed { index, target ->
                val cell = ItemGestureCellBinding.inflate(layoutInflater, row.ecCellsRow, false)
                bindGestureCell(cell, group, target, cfg, bindings, warnings)
                cell.tvGestureAction.visibility = View.GONE
                cell.root.setOnClickListener { showGroupEditor(group, target.key) }
                val lp = LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f)
                if (index > 0) lp.marginStart = dp(3)
                row.ecCellsRow.addView(cell.root, lp)
            }
            container.addView(
                row.root,
                LinearLayout.LayoutParams(
                    ViewGroup.LayoutParams.MATCH_PARENT,
                    ViewGroup.LayoutParams.WRAP_CONTENT,
                ).apply { bottomMargin = dp(4) }
            )
        }
        valueRow("cw", R.drawable.ec_ic_rot, flipped = true)
        if (mode == 1) valueRow("cwPress", R.drawable.ec_ic_prot, flipped = true)
        if (mode == 1) gestureRow() else valueRow("press", R.drawable.ec_ic_press, flipped = false)
        if (mode == 1) valueRow("ccwPress", R.drawable.ec_ic_prot, flipped = false)
        valueRow("ccw", R.drawable.ec_ic_rot, flipped = false)
    }

    private fun deviceHidText(block: KeyBlock?): String = block?.summaryLabel() ?: "未设置"

    // ---------------- Group editor sheet ----------------

    private fun showGroupEditor(group: KeyGroupSpec, targetKey: String? = null) {
        // C1–C3 remember their RGB preference locally, so the backlight section works even before
        // the device config is read; once loaded, a different remembered value becomes a draft change.
        val localRgb = if (group.kind == KeyGroupKind.C) RgbStore.load(this, currentSlot, group.id) else null
        val localMode = LocalModeStore.load(this, currentSlot, group.id)
        val localAirMouse = AirMouseStore.load(this, currentSlot)
        val session = KeyGroupEditSession(
            group,
            currentLoadedConfig(),
            app.bindings.value,
            localRgb,
            localMode,
            localAirMouse,
        )
        KeyGroupEditSheet(this, group, session, targetKey) { result ->
            applyGroupEdit(result)
        }.show()
    }

    private fun applyGroupEdit(session: KeyGroupEditSession) {
        val canWriteConfig = session.loaded &&
            currentLoadedConfig() != null &&
            app.repository.loadedSlot.value == currentSlot
        var deviceChanged = false
        if (canWriteConfig && session.hasDeviceChanges) {
            app.repository.editConfig(currentSlot) { cfg -> session.applyDeviceChanges(cfg) }
            deviceChanged = true
        }
        val changed = session.changedBindings()
        if (changed.isNotEmpty()) app.updateBindings(changed)
        val rgbSupported = session.supportsRgb
        val rgbChanged = rgbSupported && session.rgbChanged
        if (rgbSupported) RgbStore.save(this, currentSlot, session.group.id, session.rgbValues)
        val modeChangedLocally = !session.loaded && session.modeChanged
        if (modeChangedLocally) LocalModeStore.save(this, currentSlot, session.group.id, session.mode)
        val airMouseChangedLocally = !session.loaded && session.airMouseChanged
        if (airMouseChangedLocally) {
            AirMouseStore.save(this, currentSlot, session.airMouseMode, session.airMouseSpeed)
        }
        refreshConfigSection()
        toast(
            when {
                deviceChanged -> "已保存草稿，点击“写入”后生效"
                changed.isNotEmpty() || rgbChanged || modeChangedLocally || airMouseChangedLocally -> if (session.loaded) {
                    "已保存本机映射"
                } else {
                    "已保存本机键值、模式或底光；读取设备配置后可写入"
                }
                else -> "未做修改"
            }
        )
    }

    // ---------------- Voice UI ----------------

    private fun refreshVoiceEngineUi() {
        val creds = VoiceSettings.load(this)
        val err = app.voice.cloudError.value
        val base = if (creds.valid) {
            "识别引擎：豆包云端（流式识别 2.0 · ${creds.modeLabel}）\n边说边出字；失败或无网络时自动回退离线识别"
        } else {
            "识别引擎：离线识别（本地 Vosk）\n配置豆包 API Key 后使用豆包流式识别"
        }
        binding.tvVoiceEngine.text = if (!err.isNullOrBlank()) {
            "$base\n上次云端识别失败：$err"
        } else {
            base
        }
        binding.btnVoiceEngine.text = if (creds.valid) "修改设置" else "设置豆包"
    }

    private fun showVoiceEngineDialog() {
        val db = DialogVoiceEngineBinding.inflate(layoutInflater)
        val creds = VoiceSettings.load(this)
        db.etDoubaoApiKey.setText(creds.apiKey)
        db.etDoubaoAppId.setText(creds.appId)
        db.etDoubaoAccessToken.setText(creds.accessToken)
        val err = app.voice.cloudError.value
        db.tvDoubaoStatus.text = buildString {
            append(
                if (creds.valid) {
                    "当前状态：已配置（${creds.modeLabel}）"
                } else {
                    "当前状态：未配置，使用离线识别（本地 Vosk）"
                }
            )
            if (!err.isNullOrBlank()) append("\n上次云端识别失败：").append(err)
            append("\n保存后下次识别即使用豆包流式云端识别；未配置或调用失败时自动回退离线识别。")
        }

        val dialog: AlertDialog = MaterialAlertDialogBuilder(this)
            .setTitle("豆包语音识别设置")
            .setView(db.root)
            .setNegativeButton("取消", null)
            .setNeutralButton("清除", null)
            .setPositiveButton("保存", null)
            .create()
        dialog.setOnShowListener {
            dialog.getButton(AlertDialog.BUTTON_NEUTRAL).setOnClickListener {
                VoiceSettings.clear(this)
                app.voice.clearCloudError()
                refreshVoiceEngineUi()
                toast("已清除豆包语音配置，使用离线识别")
                dialog.dismiss()
            }
            dialog.getButton(AlertDialog.BUTTON_POSITIVE).setOnClickListener {
                val apiKey = db.etDoubaoApiKey.text?.toString()?.trim().orEmpty()
                val appId = db.etDoubaoAppId.text?.toString()?.trim().orEmpty()
                val accessToken = db.etDoubaoAccessToken.text?.toString()?.trim().orEmpty()
                if (apiKey.isEmpty() && appId.isEmpty() && accessToken.isEmpty()) {
                    toast("请填写 API Key，或同时填写 App ID 和 Access Token")
                    return@setOnClickListener
                }
                if (apiKey.isEmpty() && (appId.isEmpty() || accessToken.isEmpty())) {
                    toast("旧版控制台需同时填写 App ID 和 Access Token")
                    return@setOnClickListener
                }
                VoiceSettings.save(
                    this,
                    DoubaoCredentials(apiKey = apiKey, appId = appId, accessToken = accessToken),
                )
                app.voice.clearCloudError()
                refreshVoiceEngineUi()
                toast("已保存豆包语音配置")
                dialog.dismiss()
            }
        }
        dialog.show()
    }

    private fun renderVoice(state: VoiceUiState) {
        val placeholder = "识别结果会显示在这里。使用手机麦克风，不保存原始音频；豆包云端识别会上传本次音频。"
        when (state) {
            VoiceUiState.Idle -> {
                binding.tvVoiceStatus.text = "空闲"
                binding.btnVoice.text = "开始识别"
                binding.btnVoice.isEnabled = true
                binding.tvVoiceResult.setTextColor(ContextCompat.getColor(this, R.color.vk_text))
                binding.tvVoiceResult.text = app.voice.lastResult.value.takeIf { it.isNotBlank() } ?: placeholder
            }
            is VoiceUiState.Listening -> {
                binding.tvVoiceStatus.text = "正在听…"
                binding.btnVoice.text = "结束识别"
                binding.btnVoice.isEnabled = true
                binding.tvVoiceResult.setTextColor(ContextCompat.getColor(this, R.color.vk_text))
                binding.tvVoiceResult.text = state.partial.takeIf { it.isNotBlank() } ?: "正在听，请对着手机说话…"
            }
            is VoiceUiState.Processing -> {
                binding.tvVoiceStatus.text = "识别中…"
                binding.btnVoice.text = "识别中…"
                binding.btnVoice.isEnabled = false
                binding.tvVoiceResult.setTextColor(ContextCompat.getColor(this, R.color.vk_text))
                binding.tvVoiceResult.text = state.partial.takeIf { it.isNotBlank() } ?: "正在整理识别结果…"
            }
            is VoiceUiState.Result -> {
                binding.tvVoiceStatus.text = "完成"
                binding.btnVoice.text = "开始识别"
                binding.btnVoice.isEnabled = true
                binding.tvVoiceResult.setTextColor(ContextCompat.getColor(this, R.color.vk_text))
                binding.tvVoiceResult.text = state.text
            }
            is VoiceUiState.Error -> {
                binding.tvVoiceStatus.text = "识别失败"
                binding.btnVoice.text = "开始识别"
                binding.btnVoice.isEnabled = true
                binding.tvVoiceResult.setTextColor(ContextCompat.getColor(this, R.color.vk_red))
                binding.tvVoiceResult.text = "识别失败：${state.message}"
            }
        }
    }

    private fun copyLastResultToClipboard(showToast: Boolean) {
        val text = app.voice.lastResult.value
        if (text.isBlank()) {
            toast("还没有可复制的识别结果")
            return
        }
        val cm = getSystemService(Context.CLIPBOARD_SERVICE) as? ClipboardManager
        if (cm == null) {
            toast("系统剪贴板不可用")
            return
        }
        cm.setPrimaryClip(ClipData.newPlainText("VibeKey 识别结果", text))
        if (showToast) toast("已复制识别结果")
    }

    private fun toast(message: String) {
        Toast.makeText(this, message, Toast.LENGTH_SHORT).show()
    }

    private fun dp(value: Int): Int = (value * resources.displayMetrics.density).toInt()
}