package com.vibekey.f3.ui

import android.content.Context
import android.graphics.Canvas
import android.graphics.Paint
import android.graphics.RectF
import android.util.AttributeSet
import android.view.MotionEvent
import android.view.View

/**
 * Transparent overlay on top of the device render:
 *  - tints the C1 / C2 / C3 keycaps with their RGB colours (Studio / web overlay);
 *  - acts as the tap target for those keycaps so the matching card editor opens.
 */
class KeycapOverlayView @JvmOverloads constructor(
    context: Context,
    attrs: AttributeSet? = null,
) : View(context, attrs) {

    data class Cap(
        val groupId: String,
        val topFrac: Float,
        val color: Int?, // ARGB tint, or null for the subtle default highlight
    )

    private val caps = ArrayList<Cap>()
    private var onCapClick: ((String) -> Unit)? = null
    private var pressedId: String? = null
    private val density = resources.displayMetrics.density
    private val cornerRadius = 9f * density
    private val rect = RectF()

    private val fillPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply { style = Paint.Style.FILL }
    private val strokePaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        style = Paint.Style.STROKE
        strokeWidth = 2f * density
        color = 0xFF07C160.toInt()
    }

    init {
        isClickable = true
    }

    fun setCaps(list: List<Cap>) {
        caps.clear()
        caps.addAll(list)
        invalidate()
    }

    fun setOnCapClick(listener: (String) -> Unit) {
        onCapClick = listener
    }

    private fun capRect(cap: Cap, out: RectF) {
        val w = width.toFloat()
        val h = height.toFloat()
        out.set(
            w * KeyBoardGeometry.KEYCAP_LEFT,
            h * cap.topFrac,
            w * KeyBoardGeometry.KEYCAP_RIGHT,
            h * (cap.topFrac + KeyBoardGeometry.KEYCAP_HEIGHT),
        )
    }

    private fun capAt(x: Float, y: Float): Cap? {
        if (width == 0 || height == 0) return null
        for (cap in caps) {
            capRect(cap, rect)
            if (rect.contains(x, y)) return cap
        }
        return null
    }

    override fun onDraw(canvas: Canvas) {
        super.onDraw(canvas)
        for (cap in caps) {
            capRect(cap, rect)
            fillPaint.color = cap.color ?: 0x14FFFFFF
            canvas.drawRoundRect(rect, cornerRadius, cornerRadius, fillPaint)
            if (cap.groupId == pressedId) {
                canvas.drawRoundRect(rect, cornerRadius, cornerRadius, strokePaint)
            }
        }
    }

    override fun onTouchEvent(event: MotionEvent): Boolean {
        when (event.actionMasked) {
            MotionEvent.ACTION_DOWN -> {
                pressedId = capAt(event.x, event.y)?.groupId
                if (pressedId == null) return false
                invalidate()
                return true
            }
            MotionEvent.ACTION_MOVE -> {
                val current = capAt(event.x, event.y)?.groupId
                if (current != pressedId) {
                    pressedId = current
                    invalidate()
                }
                return true
            }
            MotionEvent.ACTION_UP -> {
                val id = pressedId
                pressedId = null
                invalidate()
                val hit = capAt(event.x, event.y)
                if (id != null && hit != null && hit.groupId == id) {
                    performClick()
                    onCapClick?.invoke(id)
                }
                return true
            }
            MotionEvent.ACTION_CANCEL -> {
                pressedId = null
                invalidate()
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
