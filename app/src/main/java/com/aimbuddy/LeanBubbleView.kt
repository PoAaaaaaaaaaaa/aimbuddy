package com.aimbuddy

import android.content.Context
import android.graphics.Canvas
import android.graphics.Paint
import android.graphics.Rect
import android.graphics.RectF
import android.graphics.drawable.BitmapDrawable
import android.hardware.Sensor
import android.hardware.SensorEvent
import android.hardware.SensorEventListener
import android.hardware.SensorManager
import android.os.Handler
import android.os.Looper
import android.os.SystemClock
import android.view.View
import kotlin.math.abs
import kotlin.math.atan2
import kotlin.math.cos
import kotlin.math.hypot
import kotlin.math.max
import kotlin.math.min
import kotlin.math.sin

/**
 * The floating button: the picture the player supplied, at the middle of the screen, turned and moved for the way the
 * phone is held.
 *
 * Four things it does that the old round badge did not:
 *
 *  - **It opens at the middle of the screen.** It used to appear in a corner it had been left in, which on a phone held
 *    in landscape is under a palm; the player had to find it before being able to use it. In the middle it is where the
 *    eye already is, and it can be dragged anywhere from there.
 *  - **It is drawn from a picture.** `overlay_bubble` is the image the player supplied, so the button is theirs rather
 *    than a monogram drawn by the app.
 *  - **It turns and slides with the phone's roll.** The device is read from the accelerometer, steadied by the
 *    gyroscope where there is one. The geometry is decided by [BubblePlacement], which mirrors core/overlay_lean.h and is
 *    tested without a phone; this class only draws what it is told.
 *  - **It is still the way to the menu.** A tap toggles the menu, a drag moves the button, and holding it stops
 *    AimBuddy, exactly as before, so nothing the player learned has to be unlearned.
 *
 * The picture is turned *inside* the window rather than by turning the window, and the window is exactly as large as the
 * picture. A window turned by the system is still an axis-aligned square as far as touches are concerned, so a window big
 * enough to hold the turned picture whole would swallow taps on the game in its four corners while the picture itself was
 * not there. Turning the drawing instead means the button occupies exactly the pixels it looks like it occupies.
 *
 * Touches, dragging and the hold-to-stop live in [OverlayController]; this class is the picture and its turn. Use it
 * from the main thread only.
 */
class LeanBubbleView(context: Context) : View(context) {

    private val paint = Paint(Paint.ANTI_ALIAS_FLAG or Paint.FILTER_BITMAP_FLAG)
    private val bitmap = (context.getResources().getDrawable(R.drawable.overlay_bubble, context.theme) as? BitmapDrawable)
        ?.bitmap
    private val sourceRect = Rect()
    private val targetRect = RectF()

    /** How far the picture is turned, in degrees. */
    var rotationDegrees = 0f
        private set

    init {
        if (bitmap != null) {
            sourceRect.set(0, 0, bitmap.width, bitmap.height)
        }
        isSoundEffectsEnabled = false
    }

    /** Turns the picture. The window and its hit area do not move: only what is drawn inside them does. */
    fun turnTo(degrees: Float) {
        if (degrees == rotationDegrees) {
            return
        }
        rotationDegrees = degrees
        invalidate()
    }

    override fun onDraw(canvas: Canvas) {
        super.onDraw(canvas)
        val picture = bitmap ?: return
        val radians = Math.toRadians(rotationDegrees.toDouble())
        // A square turned by θ needs cos θ + sin θ of its own side to fit in the same square, so the picture is drawn
        // this much smaller while it is turned. It then never leaves the window, and never spills outside the pixels a
        // touch can land on — which is what keeps the button exactly as big as it looks.
        val fit = 1.0 / max(abs(cos(radians)) + abs(sin(radians)), 1.0)
        val side = min(width, height).toFloat() * fit.toFloat()
        if (side <= 0f) {
            return
        }
        // The picture keeps its own proportions inside the square it is given: a phone with an unusually shaped window
        // must not stretch the player's image.
        val scale = side / max(picture.width, picture.height).toFloat()
        val drawnWidth = picture.width * scale
        val drawnHeight = picture.height * scale
        val left = (width - drawnWidth) * 0.5f
        val top = (height - drawnHeight) * 0.5f
        targetRect.set(left, top, left + drawnWidth, top + drawnHeight)

        val saved = canvas.save()
        canvas.rotate(rotationDegrees, width * 0.5f, height * 0.5f)
        canvas.drawBitmap(picture, sourceRect, targetRect, paint)
        canvas.restoreToCount(saved)
    }
}

/**
 * Reads how the phone is being held: its roll (which way it is tilted side to side) and its tip.
 *
 * The accelerometer alone is enough to say which way is up, and its reading is steady while the phone is still. It is not
 * steady while the phone is being moved — a thumb dragging the button shakes it by several degrees — so a gyroscope,
 * where there is one, carries the reading through a sudden movement and the accelerometer corrects the slow drift.
 *
 * Everything is kept in a listener registered only while the button is on the screen, so an assist that is not running
 * costs no sensor power. Use it from the main thread only.
 */
class TiltReader(context: Context, private val onTilt: (rollDegrees: Float, pitchDegrees: Float) -> Unit) :
    SensorEventListener {

    private val manager = context.getSystemService(Context.SENSOR_SERVICE) as? SensorManager
    private val accelerometer = manager?.getDefaultSensor(Sensor.TYPE_ACCELEROMETER)
    private val gyroscope = manager?.getDefaultSensor(Sensor.TYPE_GYROSCOPE)
    private val handler = Handler(Looper.getMainLooper())

    /** How far the phone is rolled, in degrees: positive when its right side is lower. */
    var rollDegrees = 0f
        private set

    /** How far the phone is tipped, in degrees: positive when its top is further away from the player. */
    var pitchDegrees = 0f
        private set

    private var started = false
    private var haveReading = false
    private var haveGyro = false

    // Which way is up, in the device's own frame. Started from the accelerometer, then carried by the gyroscope and
    // pulled back towards the accelerometer a little on every sample.
    private var upX = 0f
    private var upY = 9.81f
    private var upZ = 0f

    private var lastGyroNs = 0L
    private var lastNotifyMs = 0L

    /** Starts listening. Does nothing if there is no accelerometer, or if it is already started. */
    fun start() {
        if (started) {
            return
        }
        val accel = accelerometer ?: return
        started = true
        // The button is drawn on the screen's own frames; asking for the UI rate keeps the reading in step with them.
        manager?.registerListener(this, accel, SensorManager.SENSOR_DELAY_UI, handler)
        gyroscope?.let { gyro ->
            manager?.registerListener(this, gyro, SensorManager.SENSOR_DELAY_GAME, handler)
            haveGyro = true
        }
    }

    /** Stops listening and forgets the reading: a button that is not shown has no orientation. */
    fun stop() {
        if (!started) {
            return
        }
        started = false
        manager?.unregisterListener(this)
        haveReading = false
        haveGyro = false
        lastGyroNs = 0L
        lastNotifyMs = 0L
        handler.removeCallbacksAndMessages(null)
    }

    override fun onSensorChanged(event: SensorEvent) {
        when (event.sensor.type) {
            Sensor.TYPE_ACCELEROMETER -> onAccelerometer(event)
            Sensor.TYPE_GYROSCOPE -> onGyroscope(event)
        }
    }

    override fun onAccuracyChanged(sensor: Sensor?, accuracy: Int) {}

    private fun onAccelerometer(event: SensorEvent) {
        val x = event.values[0]
        val y = event.values[1]
        val z = event.values[2]
        val magnitude = hypot(hypot(x, y), z)
        if (magnitude < 1.0f) {
            return   // in free fall: what it says about which way is up means nothing
        }
        if (!haveReading) {
            upX = x
            upY = y
            upZ = z
            haveReading = true
        } else {
            // The gyroscope has carried the estimate since the last sample; the accelerometer pulls it back towards the
            // truth. Where the two agree, only a little of it is taken, so a shaking hand does not move the button. Where
            // they disagree — a turn faster than the gyroscope could follow, or no gyroscope at all — all of it is taken.
            val current = max(hypot(hypot(upX, upY), upZ), 1e-3f)
            val agree = (upX * x + upY * y + upZ * z) / (magnitude * current)
            val share = if (haveGyro && agree > 0.985f) ACCEL_TRUST else 1.0f
            upX += (x - upX) * share
            upY += (y - upY) * share
            upZ += (z - upZ) * share
        }
        publish(event.timestamp)
    }

    private fun onGyroscope(event: SensorEvent) {
        // Rotation rates about the device's own axes, radians a second. The "up" vector is turned by them, which is what
        // keeps the reading steady while the phone is being swung about.
        val now = SystemClock.elapsedRealtimeNanos()
        val dt = if (lastGyroNs != 0L) min((now - lastGyroNs) * 1e-9f, 0.1f) else 0f
        lastGyroNs = now
        if (dt <= 0f || !haveReading) {
            return
        }
        val rx = event.values[0] * dt
        val ry = event.values[1] * dt
        val rz = event.values[2] * dt
        // up x (1 + r) to first order, which is the turn of the vector by a small rotation r.
        val x = upX - rz * upY + ry * upZ
        val y = upY + rz * upX - rx * upZ
        val z = upZ - ry * upX + rx * upY
        upX = x
        upY = y
        upZ = z
    }

    /**
     * Turns which-way-is-up into a roll and a tip, and passes them on, at most once every few milliseconds.
     *
     * The device's own axes are: x to its right, y towards its top, z out of the screen. Held upright in front of the
     * player, the accelerometer reads "up" along +y; rolled so that its right side goes down, that turns towards -x; and
     * tipped so that its top goes away, towards +z. So the roll is the angle of that vector in the screen's plane,
     * positive with the right side down, and the tip is how far it has left that plane.
     */
    private fun publish(timestampNs: Long) {
        val planar = hypot(upX, upY)
        rollDegrees = Math.toDegrees(atan2(-upX.toDouble(), upY.toDouble())).toFloat()
        pitchDegrees = Math.toDegrees(atan2(upZ.toDouble(), max(planar, 1e-3f).toDouble())).toFloat()
        val nowMs = timestampNs / 1_000_000
        if (nowMs - lastNotifyMs < NOTIFY_EVERY_MS) {
            return
        }
        lastNotifyMs = nowMs
        onTilt(rollDegrees, pitchDegrees)
    }

    private companion object {
        /** How much of the accelerometer's reading is taken on each sample once the gyroscope is carrying the estimate. */
        const val ACCEL_TRUST = 0.06f
        /** The button is drawn on display frames; telling it more often than this is wasted work. */
        const val NOTIFY_EVERY_MS = 8L
    }
}

/**
 * Where the button goes and how far it is turned, for a device rolled and tipped this way.
 *
 * The same arithmetic as `core/overlay_lean.h`, which is where the reasoning and the tests are. It is mirrored here
 * rather than called through JNI because it is eight lines of trigonometry on the main thread, and a JNI call per
 * display frame to compute it would be the more expensive half of the work. A unit test pins the two together.
 */
object BubblePlacement {

    /** A placement: the centre of the button in window pixels, and the angle it is turned through. */
    data class Pose(val centreX: Float, val centreY: Float, val rotationDegrees: Float)

    fun placementFor(
        rollDegrees: Float,
        pitchDegrees: Float,
        areaWidthPx: Float,
        areaHeightPx: Float,
        bubbleSizePx: Float,
        restX: Float,
        restY: Float,
    ): Pose {
        if (areaWidthPx <= 0f || areaHeightPx <= 0f) {
            return Pose(restX, restY, 0f)
        }
        val strength = if (abs(rollDegrees) <= LEAN_START_DEGREES) {
            0f
        } else {
            ((abs(rollDegrees) - LEAN_START_DEGREES) / (LEAN_FULL_DEGREES - LEAN_START_DEGREES)).coerceIn(0f, 1f)
        }
        // Turned back towards the eye, against the roll, and never past the cap.
        val rotation = (-rollDegrees * LEAN_TURN_SHARE).coerceIn(-LEAN_MAX_TURN_DEGREES, LEAN_MAX_TURN_DEGREES) * strength

        val shorter = min(areaWidthPx, areaHeightPx)
        val travel = shorter * LEAN_TRAVEL_SHARE
        val half = max(bubbleSizePx, 1f) * 0.5f
        val margin = half + bubbleSizePx * LEAN_EDGE_MARGIN_SHARE

        // Away from the side the roll lowered, which is the side under the holding hand, towards the middle.
        val direction = if (rollDegrees > 0f) -1f else 1f
        val slideX = direction * travel * strength
        val slideY = (pitchDegrees / 45f).coerceIn(-1f, 1f) * travel * LEAN_PITCH_SHARE * strength

        val x = (restX + slideX).coerceIn(margin, max(margin, areaWidthPx - margin))
        val y = (restY + slideY).coerceIn(margin, max(margin, areaHeightPx - margin))
        return Pose(x, y, rotation)
    }

    // Mirrors of the constants in core/overlay_lean.h. A test pins the two together, so they cannot drift apart quietly.
    const val LEAN_START_DEGREES = 6f
    const val LEAN_FULL_DEGREES = 26f
    const val LEAN_TURN_SHARE = 0.55f
    const val LEAN_MAX_TURN_DEGREES = 32f
    const val LEAN_TRAVEL_SHARE = 0.16f
    const val LEAN_PITCH_SHARE = 0.35f
    const val LEAN_EDGE_MARGIN_SHARE = 0.15f
}