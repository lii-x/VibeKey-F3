package com.vibekey.f3.ui

import android.content.Context
import android.graphics.BlurMaskFilter
import android.graphics.Canvas
import android.graphics.Paint
import android.graphics.RectF
import android.util.AttributeSet
import android.widget.FrameLayout

/**
 * Root container for a key summary card. Draws a smooth all-around outer glow behind
 * its child card using a software-layer BlurMaskFilter, then lets the white card
 * (laid out with a 3dp margin) cover the inner half of the blurred outline.
 *
 * Uses the container's own bounds instead of a match_parent child view, so the
 * wrap_content height stays equal to card height + 6dp regardless of parent specs.
 */
class KeyGlowLayout @JvmOverloads constructor(
    context: Context,
    attrs: AttributeSet? = null,
) : FrameLayout(context, attrs) {

    private val density = resources.displayMetrics.density
    private val inset = INSET_DP * density
    private val cornerRadius = CARD_RADIUS_DP * density

    private val paint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        color = 0x12000000 // ~7% black; half is covered by the card, edge glow ~3.5%
        maskFilter = BlurMaskFilter(BLUR_RADIUS_DP * density, BlurMaskFilter.Blur.NORMAL)
    }
    private val rect = RectF()

    init {
        setWillNotDraw(false)
        setLayerType(LAYER_TYPE_SOFTWARE, null)
    }

    override fun dispatchDraw(canvas: Canvas) {
        drawGlow(canvas)
        super.dispatchDraw(canvas)
    }

    private fun drawGlow(canvas: Canvas) {
        if (width <= 0 || height <= 0) return
        rect.set(inset, inset, width - inset, height - inset)
        canvas.drawRoundRect(rect, cornerRadius, cornerRadius, paint)
    }

    override fun onSizeChanged(w: Int, h: Int, oldw: Int, oldh: Int) {
        super.onSizeChanged(w, h, oldw, oldh)
        invalidate()
    }

    companion object {
        const val INSET_DP = 3f
        const val CARD_RADIUS_DP = 8f
        const val BLUR_RADIUS_DP = 2f
    }
}