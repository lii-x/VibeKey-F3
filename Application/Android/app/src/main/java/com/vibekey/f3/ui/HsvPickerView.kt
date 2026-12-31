package com.vibekey.f3.ui

import android.content.Context
import android.graphics.Canvas
import android.graphics.Color
import android.graphics.LinearGradient
import android.graphics.Paint
import android.graphics.Path
import android.graphics.RectF
import android.graphics.Shader
import android.util.AttributeSet
import android.view.MotionEvent
import android.view.View

/**
 * Compact HSV colour picker matching Studio's "RGB 底光" popup: a saturation/value panel with a
 * horizontal hue bar underneath. Colours are reported as opaque 0xRRGGBB values.
 */
class HsvPickerView @JvmOverloads constructor(
    context: Context,
    attrs: AttributeSet? = null,
) : View(context, attrs) {

    var onColorChanged: ((Int) -> Unit)? = null

    private val density = resources.displayMetrics.density
    private val hueHeight = 16f * density
    private val gap = 8f * density
    private val svRadius = 10f * density
    private val hueRadius = 8f * density
    private val touchSlop = 8f * density
    private val markerRadius = 7f * density

    private var hue = 200f
    private var sat = 0.875f
    private var value = 1f
    private var dragMode = 0 // 0 = none, 1 = saturation/value panel, 2 = hue bar

    private val svRect = RectF()
    private val hueRect = RectF()
    private val clipPath = Path()
    private val fillPaint = Paint(Paint.ANTI_ALIAS_FLAG)
    private val markStroke = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        style = Paint.Style.STROKE
        strokeWidth = 2f * density
        color = Color.WHITE
    }
    private val markShadow = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        style = Paint.Style.STROKE
        strokeWidth = 4f * density
        color = 0x66000000
    }
    private val hsv = FloatArray(3)
    private val hueColors = intArrayOf(
        0xFFFF0000.toInt(), 0xFFFFFF00.toInt(), 0xFF00FF00.toInt(),
        0xFF00FFFF.toInt(), 0xFF0000FF.toInt(), 0xFFFF00FF.toInt(), 0xFFFF0000.toInt(),
    )

    /** Positions the picker at [rgb] (0xRRGGBB); does not fire [onColorChanged]. */
    fun setColor(rgb: Int) {
        Color.colorToHSV(rgb and 0xFFFFFF, hsv)
        hue = hsv[0].coerceIn(0f, 359.9f)
        sat = hsv[1].coerceIn(0f, 1f)
        value = hsv[2].coerceIn(0f, 1f)
        invalidate()
    }

    fun currentColor(): Int = Color.HSVToColor(floatArrayOf(hue, sat, value)) and 0xFFFFFF

    override fun onMeasure(widthMeasureSpec: Int, heightMeasureSpec: Int) {
        val desiredW = (260f * density).toInt() + paddingLeft + paddingRight
        val desiredH = (96f * density).toInt() + paddingTop + paddingBottom
        setMeasuredDimension(
            resolveSize(desiredW, widthMeasureSpec),
            resolveSize(desiredH, heightMeasureSpec),
        )
    }

    override fun onSizeChanged(w: Int, h: Int, oldw: Int, oldh: Int) {
        super.onSizeChanged(w, h, oldw, oldh)
        val left = paddingLeft.toFloat()
        val right = (w - paddingRight).toFloat()
        val top = paddingTop.toFloat()
        val bottom = (h - paddingBottom).toFloat()
        hueRect.set(left, bottom - hueHeight, right, bottom)
        svRect.set(left, top, right, (hueRect.top - gap).coerceAtLeast(top))
    }

    override fun onDraw(canvas: Canvas) {
        if (svRect.width() <= 0f || svRect.height() <= 0f || hueRect.width() <= 0f) return

        // Saturation (white -> hue) overlaid by value (transparent -> black).
        val base = Color.HSVToColor(floatArrayOf(hue, 1f, 1f))
        clipPath.reset()
        clipPath.addRoundRect(svRect, svRadius, svRadius, Path.Direction.CW)
        canvas.save()
        canvas.clipPath(clipPath)
        fillPaint.shader = LinearGradient(svRect.left, 0f, svRect.right, 0f, Color.WHITE, base, Shader.TileMode.CLAMP)
        canvas.drawRect(svRect, fillPaint)
        fillPaint.shader = LinearGradient(0f, svRect.top, 0f, svRect.bottom, Color.TRANSPARENT, Color.BLACK, Shader.TileMode.CLAMP)
        canvas.drawRect(svRect, fillPaint)
        canvas.restore()

        val cx = svRect.left + sat * svRect.width()
        val cy = svRect.top + (1f - value) * svRect.height()
        canvas.drawCircle(cx, cy, markerRadius, markShadow)
        canvas.drawCircle(cx, cy, markerRadius, markStroke)

        // Hue bar.
        clipPath.reset()
        clipPath.addRoundRect(hueRect, hueRadius, hueRadius, Path.Direction.CW)
        canvas.save()
        canvas.clipPath(clipPath)
        fillPaint.shader = LinearGradient(hueRect.left, 0f, hueRect.right, 0f, hueColors, null, Shader.TileMode.CLAMP)
        canvas.drawRect(hueRect, fillPaint)
        canvas.restore()

        val hx = hueRect.left + (hue / 360f).coerceIn(0f, 1f) * hueRect.width()
        val halfW = 3f * density
        val marker = RectF(hx - halfW, hueRect.top, hx + halfW, hueRect.bottom)
        canvas.drawRoundRect(marker, halfW, halfW, markShadow)
        canvas.drawRoundRect(marker, halfW, halfW, markStroke)
    }

    override fun onTouchEvent(event: MotionEvent): Boolean {
        when (event.actionMasked) {
            MotionEvent.ACTION_DOWN -> {
                dragMode = when {
                    hitRect(svRect, event.x, event.y) -> 1
                    hitRect(hueRect, event.x, event.y) -> 2
                    else -> 0
                }
                if (dragMode == 0) return false
                parent?.requestDisallowInterceptTouchEvent(true)
                updateFromTouch(event.x, event.y)
                return true
            }
            MotionEvent.ACTION_MOVE -> {
                if (dragMode != 0) {
                    updateFromTouch(event.x, event.y)
                    return true
                }
            }
            MotionEvent.ACTION_UP, MotionEvent.ACTION_CANCEL -> {
                if (dragMode != 0) {
                    dragMode = 0
                    parent?.requestDisallowInterceptTouchEvent(false)
                    return true
                }
            }
        }
        return super.onTouchEvent(event)
    }

    private fun hitRect(rect: RectF, x: Float, y: Float): Boolean =
        x >= rect.left - touchSlop && x <= rect.right + touchSlop &&
            y >= rect.top - touchSlop && y <= rect.bottom + touchSlop

    private fun updateFromTouch(x: Float, y: Float) {
        if (dragMode == 1 && svRect.width() > 0f && svRect.height() > 0f) {
            sat = ((x - svRect.left) / svRect.width()).coerceIn(0f, 1f)
            value = (1f - (y - svRect.top) / svRect.height()).coerceIn(0f, 1f)
        } else if (dragMode == 2 && hueRect.width() > 0f) {
            hue = (((x - hueRect.left) / hueRect.width()).coerceIn(0f, 1f) * 360f).coerceAtMost(359.9f)
        } else {
            return
        }
        invalidate()
        onColorChanged?.invoke(currentColor())
    }
}
