package com.vibekey.f3.ui

import android.animation.ValueAnimator
import android.content.Context
import android.graphics.Canvas
import android.graphics.Color
import android.graphics.Paint
import android.graphics.Path
import android.graphics.RectF
import android.os.SystemClock
import android.util.AttributeSet
import android.view.MotionEvent
import android.view.View
import kotlin.math.ceil
import kotlin.math.floor
import kotlin.math.min
import kotlin.math.roundToInt

/**
 * Custom touchpad-trajectory recorder, matching web js/20-touchpad.js:
 * drag to record raw points, resampled on release to <= 40 points (0..32767) at a fixed
 * 4..100ms interval. Also renders a saved trajectory and plays it back with an orange cursor.
 */
class TouchpadPadView @JvmOverloads constructor(
    context: Context,
    attrs: AttributeSet? = null,
    defStyleAttr: Int = 0,
) : View(context, attrs, defStyleAttr) {

    var onRecorded: ((flat: List<Int>, count: Int, intervalMs: Int) -> Unit)? = null

    private data class RawPoint(val t: Long, val x: Int, val y: Int)

    private val density = resources.displayMetrics.density
    private val pad = 10f * density
    private val fillPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply { color = 0xFFF2F3F5.toInt() }
    private val strokePaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        color = 0xFFE3E6E8.toInt()
        style = Paint.Style.STROKE
        strokeWidth = 1f * density
    }
    private val pathPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        color = 0xFF07C160.toInt()
        style = Paint.Style.STROKE
        strokeWidth = 2.5f * density
        strokeJoin = Paint.Join.ROUND
        strokeCap = Paint.Cap.ROUND
    }
    private val dotPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply { color = 0xFF07C160.toInt() }
    private val endDotPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        color = Color.WHITE
        style = Paint.Style.FILL
    }
    private val endStrokePaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        color = 0xFF07C160.toInt()
        style = Paint.Style.STROKE
        strokeWidth = 2f * density
    }
    private val cursorPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply { color = 0xFFFF8A00.toInt() }
    private val hintPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        color = 0xFF9AA4B2.toInt()
        textSize = 11f * density
        textAlign = Paint.Align.CENTER
    }
    private val bgRect = RectF()

    private var flatPts: List<Int> = emptyList()
    private var pointCount: Int = 0
    private var rawPoints = ArrayList<RawPoint>()
    private var recording = false
    private var playFraction: Float? = null
    private var animator: ValueAnimator? = null

    init {
        isClickable = true
        setWillNotDraw(false)
    }

    fun setProfilePoints(points: List<Int>, count: Int, intervalMs: Int) {
        stopPlayback()
        flatPts = points.toList()
        pointCount = count.coerceIn(0, 40).coerceAtMost(flatPts.size / 2)
        if (flatPts.isEmpty()) {
            invalidate()
            return
        }
        // interval is kept by the caller in session.tpProfile; replay reads it from there.
        lastIntervalMs = intervalMs.coerceIn(4, 100)
        invalidate()
    }

    private var lastIntervalMs: Int = 10

    fun play() {
        val n = pointCount.coerceAtMost(flatPts.size / 2)
        if (n < 1) return
        stopPlayback()
        val recMs = (n - 1) * lastIntervalMs
        val total = maxOf(1200L, min(4000L, (recMs * 2.5f).toLong()))
        animator = ValueAnimator.ofFloat(0f, 1f).apply {
            duration = total
            addUpdateListener {
                playFraction = it.animatedValue as Float
                invalidate()
            }
            addListener(object : android.animation.AnimatorListenerAdapter() {
                override fun onAnimationEnd(animation: android.animation.Animator) {
                    playFraction = null
                    animator = null
                    invalidate()
                }
            })
            start()
        }
    }

    fun stopPlayback() {
        animator?.cancel()
        animator = null
        playFraction = null
        invalidate()
    }

    override fun onDetachedFromWindow() {
        stopPlayback()
        super.onDetachedFromWindow()
    }

    private fun normPoint(x: Float, y: Float): Pair<Int, Int> {
        val w = (width - pad * 2).coerceAtLeast(1f)
        val h = (height - pad * 2).coerceAtLeast(1f)
        val nx = ((x - pad) / w).coerceIn(0f, 1f)
        val ny = ((y - pad) / h).coerceIn(0f, 1f)
        return (nx * 32767f).toInt() to (ny * 32767f).toInt()
    }

    override fun onTouchEvent(event: MotionEvent): Boolean {
        when (event.actionMasked) {
            MotionEvent.ACTION_DOWN -> {
                stopPlayback()
                parent?.requestDisallowInterceptTouchEvent(true)
                rawPoints.clear()
                val (x, y) = normPoint(event.x, event.y)
                rawPoints.add(RawPoint(SystemClock.uptimeMillis(), x, y))
                recording = true
                invalidate()
                return true
            }
            MotionEvent.ACTION_MOVE -> {
                if (!recording) return false
                val (x, y) = normPoint(event.x, event.y)
                val last = rawPoints.lastOrNull()
                if (last == null || kotlin.math.abs(x - last.x) + kotlin.math.abs(y - last.y) >= 60) {
                    rawPoints.add(RawPoint(SystemClock.uptimeMillis(), x, y))
                    invalidate()
                }
                return true
            }
            MotionEvent.ACTION_UP, MotionEvent.ACTION_CANCEL -> {
                if (!recording) return false
                recording = false
                parent?.requestDisallowInterceptTouchEvent(false)
                finishRecord()
                invalidate()
                return true
            }
        }
        return super.onTouchEvent(event)
    }

    private fun finishRecord() {
        if (rawPoints.isEmpty()) return
        val t0 = rawPoints.first().t
        val tEnd = rawPoints.last().t
        val dur = (tEnd - t0).toInt()
        var iv = ceil(dur / 39.0).toInt()
        iv = iv.coerceIn(4, 100)
        val n = (floor(dur.toDouble() / iv).toInt() + 1).coerceIn(1, 40)
        val flat = ArrayList<Int>(n * 2)
        var j = 0
        for (i in 0 until n) {
            val tAbs = t0 + min(dur, i * iv)
            while (j < rawPoints.size - 2 && rawPoints[j + 1].t < tAbs) j++
            val a = rawPoints[j]
            val b = rawPoints[min(rawPoints.size - 1, j + 1)]
            val span = (b.t - a.t).toFloat()
            val k = if (span > 0f) ((tAbs - a.t) / span).coerceIn(0f, 1f) else 1f
            flat.add((a.x + (b.x - a.x) * k).roundToInt())
            flat.add((a.y + (b.y - a.y) * k).roundToInt())
        }
        lastIntervalMs = iv
        flatPts = flat
        pointCount = n
        onRecorded?.invoke(flat, n, iv)
    }

    private fun mapX(x: Int): Float = mapX(x.toFloat())
    private fun mapY(y: Int): Float = mapY(y.toFloat())
    private fun mapX(x: Float): Float = pad + (x / 32767f) * (width - pad * 2)
    private fun mapY(y: Float): Float = pad + (y / 32767f) * (height - pad * 2)

    override fun onDraw(canvas: Canvas) {
        super.onDraw(canvas)
        bgRect.set(0f, 0f, width.toFloat(), height.toFloat())
        val r = 10f * density
        canvas.drawRoundRect(bgRect, r, r, fillPaint)
        canvas.drawRoundRect(bgRect, r, r, strokePaint)

        val n = pointCount.coerceAtMost(flatPts.size / 2)
        if (recording && rawPoints.isNotEmpty()) {
            if (rawPoints.size > 1) {
                val p = Path()
                p.moveTo(mapX(rawPoints[0].x), mapY(rawPoints[0].y))
                for (i in 1 until rawPoints.size) p.lineTo(mapX(rawPoints[i].x), mapY(rawPoints[i].y))
                canvas.drawPath(p, pathPaint)
            }
            val a = rawPoints.first()
            val b = rawPoints.last()
            canvas.drawCircle(mapX(a.x), mapY(a.y), 4f * density, dotPaint)
            canvas.drawCircle(mapX(b.x), mapY(b.y), 5f * density, endDotPaint)
            canvas.drawCircle(mapX(b.x), mapY(b.y), 5f * density, endStrokePaint)
            return
        }

        if (n > 0) {
            val p = Path()
            p.moveTo(mapX(flatPts[0]), mapY(flatPts[1]))
            for (i in 1 until n) p.lineTo(mapX(flatPts[i * 2]), mapY(flatPts[i * 2 + 1]))
            canvas.drawPath(p, pathPaint)
            val sx = mapX(flatPts[0])
            val sy = mapY(flatPts[1])
            val ex = mapX(flatPts[(n - 1) * 2])
            val ey = mapY(flatPts[(n - 1) * 2 + 1])
            canvas.drawCircle(sx, sy, 4f * density, dotPaint)
            canvas.drawCircle(ex, ey, 4f * density, endDotPaint)
            canvas.drawCircle(ex, ey, 4f * density, endStrokePaint)
        } else {
            val baseline = height / 2f - (hintPaint.descent() + hintPaint.ascent()) / 2f
            canvas.drawText("按住此处绘制轨迹", width / 2f, baseline, hintPaint)
        }

        val frac = playFraction
        if (frac != null && n > 0) {
            val pos = frac * (n - 1)
            val i0 = pos.toInt().coerceIn(0, n - 1)
            val i1 = min(n - 1, i0 + 1)
            val f = pos - i0
            val x = flatPts[i0 * 2] + (flatPts[i1 * 2] - flatPts[i0 * 2]) * f
            val y = flatPts[i0 * 2 + 1] + (flatPts[i1 * 2 + 1] - flatPts[i0 * 2 + 1]) * f
            val cx = mapX(x)
            val cy = mapY(y)
            canvas.drawCircle(cx, cy, 7f * density, cursorPaint)
            val white = Paint(Paint.ANTI_ALIAS_FLAG).apply {
                color = Color.WHITE
                style = Paint.Style.STROKE
                strokeWidth = 2f * density
            }
            canvas.drawCircle(cx, cy, 7f * density, white)
        }
    }
}