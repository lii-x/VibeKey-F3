package com.vibekey.f3.accessibility

import android.content.Context
import android.graphics.Color
import android.graphics.PixelFormat
import android.os.Handler
import android.os.Looper
import android.text.TextUtils
import android.view.Gravity
import android.view.View
import android.view.WindowManager
import android.widget.FrameLayout
import android.widget.TextView
import com.vibekey.f3.R
import com.vibekey.f3.core.voice.VoiceUiState
import kotlin.math.roundToInt

/** Non-focusable accessibility overlay that mirrors voice state above other apps. */
class VoiceOverlayController(private val context: Context) {
    private val wm = context.getSystemService(Context.WINDOW_SERVICE) as WindowManager
    private val handler = Handler(Looper.getMainLooper())
    private var root: FrameLayout? = null
    private var label: TextView? = null
    private var attached = false
    private var hideRunnable: Runnable? = null

    fun render(state: VoiceUiState) {
        when (state) {
            VoiceUiState.Idle -> hideNow()
            is VoiceUiState.Listening -> {
                cancelHide()
                show(getString(R.string.app_name))
                val partial = state.partial.takeIf { it.isNotBlank() }
                setText(if (partial == null) "正在听… 松开结束" else "正在听…\n$partial")
            }
            is VoiceUiState.Processing -> {
                cancelHide()
                show(getString(R.string.app_name))
                val partial = state.partial.takeIf { it.isNotBlank() }
                setText(if (partial == null) "识别中…" else "识别中…\n$partial")
            }
            is VoiceUiState.Error -> showTemporary("${state.message}")
            is VoiceUiState.Result -> Unit
        }
    }

    fun showResult(text: String, message: String) {
        cancelHide()
        val preview = if (text.length > 90) text.take(90) + "…" else text
        show(getString(R.string.app_name))
        setText("$message\n$preview")
        scheduleHide(2200L)
    }

    private fun showTemporary(message: String) {
        cancelHide()
        show(getString(R.string.app_name))
        setText("VibeKey：$message")
        scheduleHide(2200L)
    }

    private fun show(title: String) {
        ensureView(title)
        if (!attached) {
            val params = WindowManager.LayoutParams(
                WindowManager.LayoutParams.MATCH_PARENT,
                WindowManager.LayoutParams.WRAP_CONTENT,
                WindowManager.LayoutParams.TYPE_ACCESSIBILITY_OVERLAY,
                WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE or
                    WindowManager.LayoutParams.FLAG_NOT_TOUCHABLE or
                    WindowManager.LayoutParams.FLAG_LAYOUT_IN_SCREEN,
                PixelFormat.TRANSLUCENT,
            ).apply {
                gravity = Gravity.TOP or Gravity.CENTER_HORIZONTAL
                y = dp(64)
            }
            try {
                wm.addView(root, params)
                attached = true
            } catch (_: Throwable) {
            }
        }
        root?.visibility = View.VISIBLE
    }

    private fun ensureView(title: String) {
        if (root != null) return
        val density = context.resources.displayMetrics.density
        val wrapper = FrameLayout(context).apply {
            setPadding((20 * density).roundToInt(), 0, (20 * density).roundToInt(), 0)
            clipToPadding = false
        }
        val tv = TextView(context).apply {
            background = context.getDrawable(R.drawable.bg_overlay)
            setTextColor(Color.WHITE)
            textSize = 14f
            maxLines = 6
            ellipsize = TextUtils.TruncateAt.END
            setPadding(
                (14 * density).roundToInt(),
                (10 * density).roundToInt(),
                (14 * density).roundToInt(),
                (10 * density).roundToInt(),
            )
            text = title
        }
        wrapper.addView(
            tv,
            FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.MATCH_PARENT,
                FrameLayout.LayoutParams.WRAP_CONTENT,
            ),
        )
        root = wrapper
        label = tv
    }

    private fun setText(text: String) {
        label?.text = text
    }

    private fun scheduleHide(delayMs: Long) {
        val r = Runnable {
            if (root?.visibility == View.VISIBLE) {
                root?.visibility = View.GONE
            }
        }
        hideRunnable = r
        handler.postDelayed(r, delayMs)
    }

    private fun cancelHide() {
        hideRunnable?.let { handler.removeCallbacks(it) }
        hideRunnable = null
    }

    fun hideNow() {
        cancelHide()
        if (root?.visibility == View.VISIBLE) root?.visibility = View.GONE
    }

    fun destroy() {
        cancelHide()
        if (attached) {
            try {
                wm.removeView(root)
            } catch (_: Throwable) {
            }
            attached = false
        }
        root = null
        label = null
    }

    private fun getString(id: Int): String = context.getString(id)
    private fun dp(value: Int): Int = (value * context.resources.displayMetrics.density).roundToInt()
}