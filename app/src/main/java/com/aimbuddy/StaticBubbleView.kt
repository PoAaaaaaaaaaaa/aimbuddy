package com.aimbuddy

import android.content.Context
import android.graphics.Canvas
import android.graphics.Color
import android.graphics.Paint
import android.graphics.RectF
import android.graphics.Typeface
import android.view.View
import kotlin.math.min

/** Origin-style entry button. Touch, dragging and emergency stop remain in OverlayController. */
class StaticBubbleView(context: Context) : View(context) {
    private val paint = Paint(Paint.ANTI_ALIAS_FLAG)
    private val bounds = RectF()

    override fun performClick(): Boolean = super.performClick()

    override fun onDraw(canvas: Canvas) {
        val side = min(width, height).toFloat()
        val inset = side * 0.045f
        bounds.set(inset, inset, width - inset, height - inset)
        paint.style = Paint.Style.FILL
        paint.color = Color.rgb(239, 233, 249)
        canvas.drawRoundRect(bounds, side * 0.29f, side * 0.29f, paint)
        paint.style = Paint.Style.STROKE
        paint.strokeWidth = maxOf(1f, side * 0.025f)
        paint.color = Color.WHITE
        canvas.drawRoundRect(bounds, side * 0.29f, side * 0.29f, paint)
        paint.style = Paint.Style.FILL
        paint.color = Color.rgb(119, 91, 169)
        paint.typeface = Typeface.create("sans-serif-medium", Typeface.NORMAL)
        paint.textAlign = Paint.Align.CENTER
        paint.textSize = side * 0.34f
        val baseline = height / 2f - (paint.ascent() + paint.descent()) / 2f
        canvas.drawText("AB", width / 2f, baseline, paint)
    }
}