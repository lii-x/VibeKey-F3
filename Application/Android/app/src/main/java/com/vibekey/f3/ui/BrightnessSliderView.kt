package com.vibekey.f3.ui

import android.content.Context
import android.graphics.Canvas
import android.graphics.Paint
import android.graphics.RectF
import android.util.AttributeSet
import android.view.MotionEvent
import android.view.View
import kotlin.math.roundToInt

/**
 * Web-parity RGB brightness bar (css/04-modal.css .rgb-track/.rgb-fill/.rgb-knob):
 * 10dp rounded grey track, fill + knob border painted with the current RGB colour,
 * 18dp white knob with a 3dp coloured outline. Replaces Material Slider whose tick marks
 * and vertical thumb did not match the web UI.
 */
class BrightnessSliderView @JvmOverloads constructor(
    context: Context,
    attrs: AttributeSet? = null,
) : View(context, attrs) {

    private val density = resources.displayMetrics.density
    private val trackHeight = 10f * density
    private val knobOuterRadius = 9f * density
    private val knobStroke = 3f * density
    private val knobCircleRadius = knobOuterRadius - knobStroke / 2f
    private val hPad = knobOuterRadius

    var max: Int = 30
        set(v) {
            field = v.coerceAtLeast(1)
            value = value.coerceIn(0, field)
            invalidate()
        }

    var value: Int = 15
        private set

    var color: Int = 0xFF07C160.toInt()
        private set

    var onValueChanged: ((Int) -> Unit)? = null

    private val trackPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        style = Paint.Style.FILL
        color = 0xFFE0E0E0.toInt()
    }
    private val fillPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply { style = Paint.Style.FILL }
    private val knobFillPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        style = Paint.Style.FILL
        color = 0xFFFFFFFF.toInt()
    }
    private val knobStrokePaint = Paint(Paint.ANTI_ALIAS_FLAG).apply { style = Paint.Style.STROKE }
    private val trackRect = RectF()
    private val fillRect = RectF()

    init {
        isClickable = true
        isFocusable = true
        knobStrokePaint.strokeWidth = knobStroke
    }

    fun setValue(newValue: Int) {
        val clamped = newValue.coerceIn(0, max)
        if (clamped != value) {
            value = clamped
            invalidate()
        }
    }

    fun setColor(rgb: Int) {
        val c = 0xFF000000.toInt() or (rgb and 0xFFFFFF)
        if (c != color) {
            color = c
            invalidate()
        }
    }

    override fun onMeasure(widthMeasureSpec: Int, heightMeasureSpec: Int) {
        val desiredH = (knobOuterRadius * 2f + 10f * density).toInt()
        val w = MeasureSpec.getSize(widthMeasureSpec)
        val h = resolveSize(desiredH, heightMeasureSpec)
        setMeasuredDimension(w, h)
    }

    private fun trackLeft(): Float = hPad
    private fun trackRight(): Float = width - hPad

    override fun onDraw(canvas: Canvas) {
        super.onDraw(canvas)
        val cy = height / 2f
        val left = trackLeft()
        val right = trackRight()
        if (right <= left) return

        val half = trackHeight / 2f
        trackRect.set(left, cy - half, right, cy + half)
        canvas.drawRoundRect(trackRect, half, half, trackPaint)

        val frac = (value.toFloat() / max).coerceIn(0f, 1f)
        val cx = left + (right - left) * frac
        if (cx > left) {
            fillRect.set(left, cy - half, cx, cy + half)
            canvas.drawRoundRect(fillRect, half, half, fillPaint.apply { color = this@BrightnessSliderView.color })
        }

        knobStrokePaint.color = color
        canvas.drawCircle(cx, cy, knobCircleRadius, knobFillPaint)
        canvas.drawCircle(cx, cy, knobCircleRadius, knobStrokePaint)
    }

    private fun updateFromX(x: Float) {
        val left = trackLeft()
        val right = trackRight()
        if (right <= left) return
        val frac = ((x - left) / (right - left)).coerceIn(0f, 1f)
        val newValue = (frac * max).roundToInt().coerceIn(0, max)
        if (newValue != value) {
            value = newValue
            invalidate()
            onValueChanged?.invoke(newValue)
        }
    }

    override fun onTouchEvent(event: MotionEvent): Boolean {
        when (event.actionMasked) {
            MotionEvent.ACTION_DOWN -> {
                parent?.requestDisallowInterceptTouchEvent(true)
                updateFromX(event.x)
                return true
            }
            MotionEvent.ACTION_MOVE -> {
                updateFromX(event.x)
                return true
            }
            MotionEvent.ACTION_UP, MotionEvent.ACTION_CANCEL -> {
                parent?.requestDisallowInterceptTouchEvent(false)
                return true
            }
        }
        return super.onTouchEvent(event)
    }

    override fun performClick(): Boolean {
        super.performClick()
        return true
    }
}