package com.vibekey.f3.ui

import android.app.Activity
import android.app.Dialog
import android.graphics.Color
import android.graphics.Typeface
import android.graphics.drawable.ColorDrawable
import android.text.TextUtils
import android.util.TypedValue
import android.view.Gravity
import android.view.View
import android.view.ViewGroup
import android.view.WindowManager
import android.widget.LinearLayout
import android.widget.PopupWindow
import android.widget.ScrollView
import android.widget.TextView
import androidx.core.content.ContextCompat
import com.vibekey.f3.R
import kotlin.math.max
import kotlin.math.min

/**
 * Web-parity self-drawn option pickers (replaces default Material PopupMenu / single-choice AlertDialog).
 * Selected row uses the web `.sel-opt.cur` soft-green card; options are plain rows with no radio/checkbox circles.
 */
object OptionPicker {
    data class Option(
        val id: Int,
        val title: String,
        val subtitle: String? = null,
        val selected: Boolean = false,
        val enabled: Boolean = true,
    )

    private fun dp(activity: Activity, value: Int): Int =
        (value * activity.resources.displayMetrics.density + 0.5f).toInt()

    private fun buildRow(activity: Activity, option: Option, onPick: () -> Unit): View {
        val container = LinearLayout(activity).apply {
            orientation = LinearLayout.VERTICAL
            gravity = Gravity.CENTER_VERTICAL
            setBackgroundResource(
                if (option.selected) R.drawable.bg_option_row_selected else R.drawable.bg_option_row_normal
            )
            setPadding(dp(activity, 12), dp(activity, 10), dp(activity, 12), dp(activity, 10))
            alpha = if (option.enabled) 1f else 0.4f
            if (option.enabled) {
                isClickable = true
                setOnClickListener { onPick() }
            } else {
                isEnabled = false
            }
        }
        val title = TextView(activity).apply {
            text = option.title
            setTextSize(TypedValue.COMPLEX_UNIT_SP, 14f)
            typeface = Typeface.create(
                Typeface.DEFAULT,
                if (option.selected) Typeface.BOLD else Typeface.NORMAL,
            )
            setTextColor(
                ContextCompat.getColor(
                    activity,
                    if (option.selected) R.color.vk_brand_dark else R.color.vk_title,
                )
            )
            includeFontPadding = false
            isSingleLine = true
            ellipsize = TextUtils.TruncateAt.END
        }
        container.addView(title)
        if (!option.subtitle.isNullOrBlank()) {
            val sub = TextView(activity).apply {
                text = option.subtitle
                setTextSize(TypedValue.COMPLEX_UNIT_SP, 11f)
                setTextColor(ContextCompat.getColor(activity, R.color.vk_text_secondary))
                includeFontPadding = false
                maxLines = 2
            }
            container.addView(
                sub,
                LinearLayout.LayoutParams(
                    ViewGroup.LayoutParams.MATCH_PARENT,
                    ViewGroup.LayoutParams.WRAP_CONTENT,
                ).apply { topMargin = dp(activity, 2) },
            )
        }
        return container
    }

    fun showAnchored(
        activity: Activity,
        anchor: View,
        options: List<Option>,
        alignCenter: Boolean = true,
        onPick: (Int) -> Unit,
    ) {
        if (options.isEmpty()) return
        var popup: PopupWindow? = null
        val container = LinearLayout(activity).apply {
            orientation = LinearLayout.VERTICAL
            setBackgroundResource(R.drawable.bg_option_menu)
            setPadding(dp(activity, 6), dp(activity, 6), dp(activity, 6), dp(activity, 6))
            minimumWidth = anchor.width
        }
        options.forEachIndexed { index, opt ->
            val row = buildRow(activity, opt) {
                popup?.dismiss()
                onPick(opt.id)
            }
            val lp = LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.WRAP_CONTENT,
            )
            if (index > 0) lp.topMargin = dp(activity, 2)
            container.addView(row, lp)
        }
        val scroll = ScrollView(activity).apply {
            isVerticalScrollBarEnabled = false
            overScrollMode = View.OVER_SCROLL_NEVER
            addView(container)
        }

        val maxWidth = dp(activity, 320)
        scroll.measure(
            View.MeasureSpec.makeMeasureSpec(maxWidth, View.MeasureSpec.AT_MOST),
            View.MeasureSpec.makeMeasureSpec(0, View.MeasureSpec.UNSPECIFIED),
        )
        val menuWidth = max(container.measuredWidth, anchor.width).coerceAtMost(maxWidth)
        val popupWindow = PopupWindow(
            scroll,
            menuWidth,
            ViewGroup.LayoutParams.WRAP_CONTENT,
            true,
        ).apply {
            isOutsideTouchable = true
            isFocusable = true
            elevation = dp(activity, 10).toFloat()
            setBackgroundDrawable(ColorDrawable(Color.TRANSPARENT))
        }
        popup = popupWindow

        var xoff = if (alignCenter) (anchor.width - menuWidth) / 2 else 0
        val loc = IntArray(2)
        anchor.getLocationOnScreen(loc)
        val screenWidth = activity.resources.displayMetrics.widthPixels
        val margin = dp(activity, 8)
        val absX = loc[0] + xoff
        if (absX < margin) xoff += margin - absX
        if (absX + menuWidth > screenWidth - margin) xoff -= (absX + menuWidth) - (screenWidth - margin)
        popupWindow.showAsDropDown(anchor, xoff, dp(activity, 4))
    }

    fun showDialog(
        activity: Activity,
        title: String,
        options: List<Option>,
        onPick: (Int) -> Unit,
    ) {
        if (options.isEmpty()) return
        val dialog = Dialog(activity)
        dialog.requestWindowFeature(android.view.Window.FEATURE_NO_TITLE)
        val content = LinearLayout(activity).apply {
            orientation = LinearLayout.VERTICAL
            setBackgroundResource(R.drawable.bg_dialog_sheet)
            setPadding(dp(activity, 8), dp(activity, 16), dp(activity, 8), dp(activity, 8))
        }
        val titleView = TextView(activity).apply {
            text = title
            setTextSize(TypedValue.COMPLEX_UNIT_SP, 18f)
            setTextColor(ContextCompat.getColor(activity, R.color.vk_text))
            typeface = Typeface.DEFAULT_BOLD
            setPadding(dp(activity, 12), 0, dp(activity, 12), dp(activity, 10))
        }
        content.addView(titleView)
        val scroll = ScrollView(activity).apply {
            isVerticalScrollBarEnabled = false
            overScrollMode = View.OVER_SCROLL_NEVER
        }
        val list = LinearLayout(activity).apply { orientation = LinearLayout.VERTICAL }
        scroll.addView(list)
        content.addView(
            scroll,
            LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.WRAP_CONTENT,
            ),
        )

        options.forEachIndexed { index, opt ->
            val row = buildRow(activity, opt) {
                dialog.dismiss()
                onPick(opt.id)
            }
            val lp = LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.WRAP_CONTENT,
            )
            if (index > 0) lp.topMargin = dp(activity, 2)
            list.addView(row, lp)
        }
        val cancel = TextView(activity).apply {
            text = "取消"
            gravity = Gravity.CENTER
            setTextSize(TypedValue.COMPLEX_UNIT_SP, 14f)
            setTextColor(ContextCompat.getColor(activity, R.color.vk_brand))
            setOnClickListener { dialog.dismiss() }
        }
        content.addView(
            cancel,
            LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, dp(activity, 40)).apply {
                topMargin = dp(activity, 4)
            },
        )

        dialog.setContentView(content)
        dialog.show()
        dialog.window?.apply {
            setBackgroundDrawable(ColorDrawable(Color.TRANSPARENT))
            val metrics = activity.resources.displayMetrics
            val width = min((metrics.widthPixels * 0.86f).toInt(), dp(activity, 360))
            setLayout(width, WindowManager.LayoutParams.WRAP_CONTENT)
            setDimAmount(0.35f)
            addFlags(WindowManager.LayoutParams.FLAG_DIM_BEHIND)
        }
        val maxListHeight = (activity.resources.displayMetrics.heightPixels * 0.55f).toInt()
        scroll.post {
            if (scroll.height > maxListHeight) {
                scroll.layoutParams = scroll.layoutParams.apply { height = maxListHeight }
            }
        }
    }
}