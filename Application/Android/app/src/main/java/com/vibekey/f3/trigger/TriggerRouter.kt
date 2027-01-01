package com.vibekey.f3.trigger

import android.content.ClipData
import android.content.ClipboardManager
import android.content.Context
import android.content.Intent
import android.view.KeyEvent
import com.vibekey.f3.MainActivity
import com.vibekey.f3.accessibility.VibeKeyAccessibilityService
import com.vibekey.f3.core.mapping.KeyBinding
import com.vibekey.f3.core.voice.VoiceSessionManager

/** Hardware-independent key event snapshot used by matchers and unit tests. */
data class KeyInput(
    val keyCode: Int,
    val action: Int,
    val repeatCount: Int = 0,
    val metaState: Int = 0,
    val deviceId: Int = 0,
    val source: Int = 0,
    val isFromVibeKey: Boolean = true,
) {
    val isDown: Boolean get() = action == ACTION_DOWN
    val isUp: Boolean get() = action == ACTION_UP

    companion object {
        const val ACTION_DOWN = 0
        const val ACTION_UP = 1

        fun fromKeyEvent(event: KeyEvent): KeyInput = KeyInput(
            keyCode = event.keyCode,
            action = event.action,
            repeatCount = event.repeatCount,
            metaState = event.metaState,
            deviceId = event.deviceId,
            source = event.source,
            // Hardware keyboards (including VibeKey over HID) have a positive device id.
            // Soft keyboards do not deliver KeyEvents through this path.
            isFromVibeKey = event.deviceId > 0,
        )
    }
}

enum class AppAction(
    val code: String,
    val label: String,
    val shortLabel: String,
    val hint: String,
    val needsRelease: Boolean,
) {
    NONE(
        code = "none",
        label = "仅设备输出",
        shortLabel = "仅设备输出",
        hint = "不执行 App 动作，按键作为普通标准 HID 输出给当前应用。",
        needsRelease = false,
    ),
    VOICE_HOLD(
        code = "voice_hold",
        label = "按住说话",
        shortLabel = "按住说话",
        hint = "按下开始识别，松开结束并显示结果；适合配置在常规模式的按键上。",
        needsRelease = true,
    ),
    VOICE_TOGGLE(
        code = "voice_toggle",
        label = "点按开始 / 结束",
        shortLabel = "点按说话",
        hint = "按一次开始识别，再按一次结束；适合配置在单击手势或普通键上。",
        needsRelease = false,
    ),
    COPY_LAST(
        code = "copy_last",
        label = "复制最新识别结果",
        shortLabel = "复制结果",
        hint = "把最近一次最终识别文本复制到系统剪贴板。",
        needsRelease = false,
    ),
    SEND_ENTER(
        code = "send_enter",
        label = "发送 / 回车",
        shortLabel = "发送",
        hint = "对当前输入框执行“发送/回车”（例如抖音评论发送），优先触发输入框的发送动作，找不到时点击“发送/发布”按钮；需开启无障碍服务。",
        needsRelease = false,
    ),
    OPEN_VOICE(
        code = "open_voice",
        label = "打开 VibeKey 语音页",
        shortLabel = "打开语音页",
        hint = "把 VibeKey 切到前台，适合在开启无障碍前确认按键能触发。",
        needsRelease = false,
    );

    companion object {
        fun fromCode(code: String?): AppAction = entries.firstOrNull { it.code == code } ?: NONE
    }
}

data class BindingMatch(
    val binding: KeyBinding,
    val androidKeyCode: Int,
    val isModifierOnly: Boolean,
)

object TriggerMatcher {
    private const val META_ALT_ON = 0x02
    private const val META_CTRL_ON = 0x1000
    private const val META_META_ON = 0x10000
    private const val META_SUPER_COMBO = META_ALT_ON or META_CTRL_ON or META_META_ON

    fun match(input: KeyInput, bindings: Collection<KeyBinding>): BindingMatch? {
        if (!input.isFromVibeKey) return null
        for (b in bindings) {
            if (b.action == AppAction.NONE) continue
            val hid = b.hid ?: continue
            if (hid.androidKeyCode != input.keyCode) continue
            if (!hid.isModifierOnly && (input.metaState and META_SUPER_COMBO) != 0) continue
            return BindingMatch(b, hid.androidKeyCode, hid.isModifierOnly)
        }
        return null
    }
}

class TriggerRouter(
    private val context: Context,
    private val voice: VoiceSessionManager,
    private val bindingsProvider: () -> Collection<KeyBinding>,
) {
    private val appContext = context.applicationContext
    private val handledKeys = HashSet<Int>()

    /** Returns true when the event was consumed as an App trigger. */
    fun handle(input: KeyInput): Boolean {
        val match = TriggerMatcher.match(input, bindingsProvider())
        if (input.isFromVibeKey) {
            android.util.Log.i(
                "VibeKeyTrigger",
                "handle key=${input.keyCode} action=${input.action} repeat=${input.repeatCount} " +
                    "meta=${input.metaState} device=${input.deviceId} match=${match?.binding?.specId}:${match?.binding?.action?.code}",
            )
        }
        match ?: return false
        val action = match.binding.action
        return when (action) {
            AppAction.NONE -> false
            AppAction.VOICE_HOLD -> handleHold(input)
            AppAction.VOICE_TOGGLE -> handlePressAction(input) { voice.toggle() }
            AppAction.COPY_LAST -> handlePressAction(input) { copyLastResult() }
            AppAction.SEND_ENTER -> handlePressAction(input) { sendEnterKey() }
            AppAction.OPEN_VOICE -> handlePressAction(input) { openVoiceActivity() }
        }
    }

    fun reset() {
        handledKeys.clear()
    }

    private fun handleHold(input: KeyInput): Boolean {
        if (input.isDown) {
            handledKeys.add(input.keyCode)
            if (input.repeatCount == 0) voice.startListening()
            return true
        }
        if (input.isUp) {
            if (handledKeys.remove(input.keyCode)) {
                voice.stopListening()
                return true
            }
        }
        return false
    }

    private fun handlePressAction(input: KeyInput, action: () -> Unit): Boolean {
        if (input.isDown) {
            val firstDown = handledKeys.add(input.keyCode)
            if (firstDown && input.repeatCount == 0) action()
            return true
        }
        if (input.isUp) {
            return handledKeys.remove(input.keyCode)
        }
        return false
    }

    private fun copyLastResult() {
        val text = voice.lastResult.value
        if (text.isBlank()) {
            toast("还没有可复制的识别结果")
            return
        }
        val cm = appContext.getSystemService(Context.CLIPBOARD_SERVICE) as? ClipboardManager
        if (cm == null) {
            toast("系统剪贴板不可用")
            return
        }
        cm.setPrimaryClip(ClipData.newPlainText("VibeKey 识别结果", text))
        toast("已复制识别结果")
    }

    private fun sendEnterKey() {
        val ok = VibeKeyAccessibilityService.performSendEnter()
        if (!ok) toast("未能发送：请确认无障碍已开启，且当前有可编辑的输入框")
    }

    private fun openVoiceActivity() {
        val intent = Intent(appContext, MainActivity::class.java).apply {
            addFlags(Intent.FLAG_ACTIVITY_NEW_TASK or Intent.FLAG_ACTIVITY_SINGLE_TOP)
        }
        try {
            appContext.startActivity(intent)
        } catch (_: Throwable) {
        }
    }

    private fun toast(message: String) {
        android.widget.Toast.makeText(appContext, message, android.widget.Toast.LENGTH_SHORT).show()
    }
}