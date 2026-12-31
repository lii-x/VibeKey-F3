package com.vibekey.f3.ui

import android.content.Context
import android.graphics.Canvas
import android.graphics.DashPathEffect
import android.graphics.Paint
import android.graphics.Path
import android.graphics.Rect
import android.util.AttributeSet
import android.view.View
import android.widget.FrameLayout

/**
 * Key mapping board container (device in the middle, summary cards on both sides).
 *
 * After drawing its children it paints Studio / web-style dashed curves from every card's side
 * midpoint to the matching key position on the centred device render. v0.2.8 removed the arrow
 * heads; v0.2.14 thinned the stroke to match the web connectors.
 */
class KeyBoardLayout @JvmOverloads constructor(
    context: Context,
    attrs: AttributeSet? = null,
) : FrameLayout(context, attrs) {

    data class Link(
        val card: View,
        val fromLeftColumn: Boolean,
        val anchorXFrac: Float,
        val anchorYFrac: Float,
    )

    private var deviceFrame: View? = null
    private val links = ArrayList<Link>()

    private val density = resources.displayMetrics.density

    private val linePaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        style = Paint.Style.STROKE
        strokeWidth = 1f * density
        strokeCap = Paint.Cap.ROUND
        color = 0xFFC5CCD3.toInt()
        pathEffect = DashPathEffect(floatArrayOf(3.5f * density, 3f * density), 0f)
    }
    private val path = Path()
    private val rect = Rect()

    init {
        setWillNotDraw(false)
    }

    fun setConnections(deviceFrame: View, links: List<Link>) {
        this.deviceFrame = deviceFrame
        this.links.clear()
        this.links.addAll(links)
        invalidate()
    }

    override fun onLayout(changed: Boolean, left: Int, top: Int, right: Int, bottom: Int) {
        super.onLayout(changed, left, top, right, bottom)
        // Card heights / positions can change after every render; keep connectors in sync.
        invalidate()
    }

    override fun dispatchDraw(canvas: Canvas) {
        super.dispatchDraw(canvas)
        drawConnectors(canvas)
    }

    private fun drawConnectors(canvas: Canvas) {
        val device = deviceFrame ?: return
        if (device.width == 0 || device.height == 0) return

        rect.set(0, 0, device.width, device.height)
        offsetDescendantRectToMyCoords(device, rect)
        val devLeft = rect.left.toFloat()
        val devTop = rect.top.toFloat()
        val devW = rect.width().toFloat()
        val devH = rect.height().toFloat()

        for (link in links) {
            val card = link.card
            if (card.width == 0 || card.height == 0) continue
            rect.set(0, 0, card.width, card.height)
            offsetDescendantRectToMyCoords(card, rect)

            val cardX = if (link.fromLeftColumn) rect.right.toFloat() else rect.left.toFloat()
            val cardY = rect.exactCenterY()
            val anchorX = devLeft + devW * link.anchorXFrac
            val anchorY = devTop + devH * link.anchorYFrac
            val mx = (cardX + anchorX) / 2f

            path.reset()
            path.moveTo(cardX, cardY)
            path.cubicTo(mx, cardY, mx, anchorY, anchorX, anchorY)
            canvas.drawPath(path, linePaint)
        }
    }
}