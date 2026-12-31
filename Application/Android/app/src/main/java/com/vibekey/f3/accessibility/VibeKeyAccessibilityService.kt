package com.vibekey.f3.accessibility

import android.accessibilityservice.AccessibilityService
import android.content.ComponentName
import android.content.Context
import android.content.Intent
import android.provider.Settings
import android.util.Log
import android.view.KeyEvent
import android.view.accessibility.AccessibilityEvent
import com.vibekey.f3.VibeKeyApp
import com.vibekey.f3.core.voice.VoiceUiState
import com.vibekey.f3.trigger.KeyInput
import com.vibekey.f3.voice.VoiceForegroundService
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.cancel
import kotlinx.coroutines.delay
import kotlinx.coroutines.launch

class VibeKeyAccessibilityService : AccessibilityService() {
    private lateinit var overlay: VoiceOverlayController
    private lateinit var injector: AccessibilityTextInjector
    private val scope = CoroutineScope(SupervisorJob() + Dispatchers.Main.immediate)
    private var lastHandledFinal: String? = null
    private var injectionJob: Job? = null

    override fun onServiceConnected() {
        super.onServiceConnected()
        overlay = VoiceOverlayController(this)
        injector = AccessibilityTextInjector(this)
        val app = application as VibeKeyApp
        // If the OS allows it, make sure the microphone foreground service is alive; MainActivity
        // also starts it whenever the user opens the app.
        val fgsOk = VoiceForegroundService.start(this)
        Log.i(TAG, "accessibility connected; fgsStarted=$fgsOk")
        // Do not re-inject a result that was produced before the service (re)connected.
        lastHandledFinal = (app.voice.state.value as? VoiceUiState.Result)?.text
        isRunning = true
        instance = this
        scope.launch {
            app.voice.state.collect { state -> handleVoiceState(state) }
        }
    }

    override fun onKeyEvent(event: KeyEvent): Boolean {
        val app = application as? VibeKeyApp ?: return false
        val input = KeyInput.fromKeyEvent(event)
        val handled = app.triggerRouter.handle(input)
        if (event.deviceId > 0) {
            Log.i(
                TAG,
                "onKeyEvent key=${event.keyCode} action=${event.action} repeat=${event.repeatCount} " +
                    "meta=${event.metaState} device=${event.deviceId} deviceName=${event.device?.name} handled=$handled",
            )
        }
        return handled
    }

    override fun onAccessibilityEvent(event: AccessibilityEvent?) = Unit

    override fun onInterrupt() = Unit

    override fun onDestroy() {
        isRunning = false
        if (instance === this) instance = null
        injectionJob?.cancel()
        scope.cancel()
        if (::overlay.isInitialized) overlay.destroy()
        super.onDestroy()
    }

    private fun sendEnterNow(): Boolean {
        if (!::injector.isInitialized) return false
        return injector.sendEnter()
    }

    private fun handleVoiceState(state: VoiceUiState) {
        val app = application as VibeKeyApp
        when (state) {
            VoiceUiState.Idle -> overlay.hideNow()
            is VoiceUiState.Listening -> {
                lastHandledFinal = null
                overlay.render(state)
            }
            is VoiceUiState.Processing -> {
                overlay.render(state)
            }
            is VoiceUiState.Error -> {
                overlay.render(state)
            }
            is VoiceUiState.Result -> {
                if (lastHandledFinal == state.text) return
                lastHandledFinal = state.text
                if (app.appForeground.value) {
                    // The foreground MainActivity renders the result itself.
                    overlay.hideNow()
                    return
                }
                injectionJob?.cancel()
                injectionJob = scope.launch {
                    val outcome = injectWithCommentFallback(state.text)
                    Log.i(TAG, "result inject outcome=$outcome textLength=${state.text.length}")
                    when (outcome) {
                        is InjectionOutcome.Inserted -> {
                            val base = when {
                                outcome.appendedTo != null -> "已追加到当前输入框"
                                outcome.usedPasteFallback -> "已粘贴到当前输入框"
                                else -> "已写入当前输入框"
                            }
                            overlay.showResult(state.text, base)
                        }
                        is InjectionOutcome.CopiedFallback -> overlay.showResult(state.text, outcome.message)
                        is InjectionOutcome.Failed -> overlay.showResult(state.text, outcome.message)
                    }
                }
            }
        }
    }

    /**
     * Writes the transcript into an input box. On Douyin's video feed there is no input box until
     * the comment panel is opened, so fall back to clicking the comment entry, waiting for the
     * editor to appear and then writing into it.
     */
    private suspend fun injectWithCommentFallback(text: String): InjectionOutcome {
        val first = injector.injectOrCopy(text)
        if (first !is InjectionOutcome.CopiedFallback) return first
        if (!injector.isDouyinForeground()) return first
        Log.i(TAG, "no editable input on Douyin; trying to open comment panel")
        if (!injector.clickDouyinCommentEntry()) return first
        var node = injector.findEditableNode()
        var waited = 0
        while (node == null && waited < 2400) {
            delay(300)
            waited += 300
            node = injector.findEditableNode()
        }
        if (node == null) {
            Log.i(TAG, "comment panel opened but no editable input found after ${waited}ms")
            return first
        }
        Log.i(TAG, "comment input found after ${waited}ms; writing transcript")
        return injector.injectIntoNode(node, text, clickFirst = true)
    }

    companion object {
        private const val TAG = "VibeKeyA11y"
        @Volatile
        private var instance: VibeKeyAccessibilityService? = null

        @Volatile
        var isRunning: Boolean = false
            private set

        /** Runs the "发送 / 回车" app action against the currently focused input. */
        fun performSendEnter(): Boolean {
            val svc = instance ?: return false
            return svc.sendEnterNow()
        }

        fun isEnabled(context: Context): Boolean {
            val expected = ComponentName(context, VibeKeyAccessibilityService::class.java)
            val enabled = try {
                Settings.Secure.getString(
                    context.contentResolver,
                    Settings.Secure.ENABLED_ACCESSIBILITY_SERVICES,
                )
            } catch (_: Throwable) {
                null
            } ?: return false
            return enabled.split(':').any { ComponentName.unflattenFromString(it.trim()) == expected }
        }

        fun openSettings(context: Context) {
            try {
                context.startActivity(
                    Intent(Settings.ACTION_ACCESSIBILITY_SETTINGS).apply {
                        addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)
                    }
                )
            } catch (_: Throwable) {
            }
        }
    }
}