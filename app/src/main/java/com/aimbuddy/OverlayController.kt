package com.aimbuddy

import android.content.Context
import android.graphics.PixelFormat
import android.os.Build
import android.os.Handler
import android.os.Looper
import android.os.SystemClock
import android.provider.Settings
import android.util.Log
import android.widget.Toast
import android.view.Gravity
import android.view.MotionEvent
import android.view.View
import android.view.WindowManager
import kotlin.math.abs

/**
 * The two windows AimBuddy puts over the game: a full screen one that draws the targets and the
 * menu, and the floating button that opens the menu.
 *
 * The button is the player's own picture, opened at the middle of the screen, and it follows the way the phone is held
 * (see [LeanBubbleView] and [TiltReader]): it turns towards the eye and slides away from the lowered side, which is the
 * side under the holding hand, so it is not the one thing on the screen that gets hidden by it.
 *
 * The rules that keep the overlay from ever getting in the player's way:
 *  - The full screen window lets every touch through to the game. It only takes touches while the
 *    menu is open, and a tap outside the menu closes it again (see the native menu code).
 *  - While touches pass through, the window is kept below the opacity limit of Android 12 and later
 *    (see [passThroughAlpha]). Above it the system silently drops every touch meant for the app
 *    underneath, and the phone looks frozen.
 *  - If the menu is open but nothing is being drawn, the window stops taking touches after a short
 *    while, so a broken renderer cannot leave an invisible layer over the screen.
 *  - Holding the icon for a moment stops AimBuddy, whatever state the menu is in.
 *  - A secure window shows as solid black in a recording, and AimBuddy's own picture of the screen is
 *    a recording too. So no window that covers the game is ever secure. In streamer mode the full screen
 *    window draws nothing but the menu and the icon is made invisible, but it stays where it is and works,
 *    so the player is never locked out of the menu or of stopping. While the menu is open a secure window
 *    covers its column of the display (see [SecureShield]): a recording sees black there, and the game
 *    everywhere else.
 *  - Every window is removed in [hide], which cannot fail halfway: each step is guarded.
 *
 * Use it from the main thread only.
 */
class OverlayController(
    private val context: Context,
    private val onStopRequested: () -> Unit,
) {
    private val windowManager = context.getSystemService(Context.WINDOW_SERVICE) as WindowManager
    private val handler = Handler(Looper.getMainLooper())

    private var surface: OverlayView? = null
    private var surfaceParams: WindowManager.LayoutParams? = null
    private var icon: LeanBubbleView? = null
    private var iconParams: WindowManager.LayoutParams? = null
    private var tilt: TiltReader? = null
    private val shield = SecureShield(context)

    private var streamerMode = false
    private var touchable = false

    // After restoring the overlay, wait for its first frame before opening the menu.
    private var menuRequested = false

    // In streamer mode the menu waits for the secure window that covers it; a second tap on the button while it waits cancels it.
    private var opening = false
    private var openTicket = 0
    private var lastFrameCount = -1L
    private var lastFrameChangeMs = 0L

    // Where the button sits, as the centre of its window in display pixels. Kept so it comes back to the same place after
    // streamer mode, and so a drag is remembered.
    private var iconX = -1
    private var iconY = -1

    // Dragging and holding the icon.
    private var downRawX = 0f
    private var downRawY = 0f
    private var startX = 0
    private var startY = 0
    private var moved = false
    private var held = false
    private val holdToStop = Runnable {
        held = true
        Log.i(TAG, "Icon held: stopping")
        onStopRequested()
    }

    // Takes the secure window away once the menu has had time to be cleared from the screen (see releaseTouches).
    private val removeShield = Runnable {
        if (!OverlayNative.wantsTouches()) {
            shield.hide()
        }
    }

    private val monitor = object : Runnable {
        override fun run() {
            syncTouchability()
            handler.postDelayed(this, MONITOR_INTERVAL_MS)
        }
    }

    val isShown: Boolean get() = surface != null

    /** Volume up opens the menu, even if only the bubble is visible. Volume down hides both windows. */
    fun applyVolumeCommand(openMenu: Boolean) {
        if (openMenu) {
            show(streamerMode)
            requestMenuOpen()
        } else if (isShown) {
            hide()
        }
    }

    /** Adds both windows. Needs the overlay permission. */
    fun show(streamerMode: Boolean) {
        if (isShown) {
            return
        }
        this.streamerMode = streamerMode
        touchable = false
        lastFrameCount = -1L
        lastFrameChangeMs = SystemClock.uptimeMillis()

        val view = OverlayView(context) { readyView ->
            if (readyView === surface && menuRequested) {
                requestMenuOpen()
            }
        }
        val params = WindowManager.LayoutParams(
            WindowManager.LayoutParams.MATCH_PARENT,
            WindowManager.LayoutParams.MATCH_PARENT,
            overlayType(),
            surfaceFlags(touchable = false),
            PixelFormat.TRANSLUCENT
        ).apply {
            gravity = Gravity.TOP or Gravity.START
            alpha = passThroughAlpha()
            // Draw under a notch or pill on every edge too, so the overlay lines up with the display.
            layoutInDisplayCutoutMode = WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_ALWAYS
        }
        windowManager.addView(view, params)
        surface = view
        surfaceParams = params

        try {
            addIcon()
        } catch (e: Exception) {
            hide()
            throw e
        }
        handler.postDelayed(monitor, MONITOR_INTERVAL_MS)
        Log.i(TAG, "Overlay shown")
    }

    /** Removes both windows. Safe to call at any time, any number of times. */
    fun hide() {
        menuRequested = false
        handler.removeCallbacks(monitor)
        handler.removeCallbacks(removeShield)
        opening = false
        shield.hide()
        removeIcon()
        // The next time the windows open, the button opens at the middle of the screen again rather than where it was
        // last left. That is what "it opens where the eye already is" means: a corner it was dragged to in a previous
        // run is not where the player wants it in this one, and on a phone held in landscape it is under a palm.
        iconX = -1
        iconY = -1
        surface?.let {
            runCatching { OverlayNative.showMenu(false) }
            removeQuietly(it, "overlay")
        }
        surface = null
        surfaceParams = null
        touchable = false
        Log.i(TAG, "Overlay hidden")
    }

    /**
     * Turns streamer mode on or off: nothing of AimBuddy may show in a screenshot or a recording.
     *
     * While it is on, the icon is invisible (it still opens the menu and still stops AimBuddy when held) and the full
     * screen window draws nothing but the menu (see the native overlay). The menu is covered by a secure window of
     * its own (see [SecureShield]), which exists only while the menu is open, so a recording is never black all over.
     */
    fun setStreamerMode(enabled: Boolean) {
        streamerMode = enabled
        icon?.alpha = if (enabled) 0f else 1f
        handler.removeCallbacks(removeShield)
        if (!enabled) {
            shield.hide()
        } else if (touchable && !shield.cover(shieldBounds())) {   // the menu is already open: cover it now
            closeMenu()
        }
    }

    /** Opens the menu, or closes it if it is open. */
    fun toggleMenu() {
        if (!isShown) {
            return
        }
        if (menuRequested || opening || OverlayNative.wantsTouches()) {
            closeMenu()
        } else {
            requestMenuOpen()
        }
    }

    private fun requestMenuOpen() {
        val view = surface ?: return
        if (!view.hasFrame) {
            menuRequested = true
            return
        }
        menuRequested = false
        if (!opening && !OverlayNative.wantsTouches()) {
            openMenu()
        }
    }

    private fun openMenu() {
        lastFrameChangeMs = SystemClock.uptimeMillis()
        handler.removeCallbacks(removeShield)
        if (!streamerMode) {
            showMenuNow()
            return
        }
        // In streamer mode the menu appears only once the secure window that covers it is on the screen, never before...
        opening = true
        val ticket = ++openTicket
        val covering = shield.show(shieldBounds()) {
            if (opening && ticket == openTicket) {
                opening = false
                showMenuNow()
            }
        }
        if (!covering) {
            opening = false
            Log.w(TAG, "The menu stays shut: it could not be hidden from recordings")
            Toast.makeText(context, R.string.streamer_menu_unavailable, Toast.LENGTH_LONG).show()
        }
    }

    private fun showMenuNow() {
        setTouchable(true)
        OverlayNative.showMenu(true)
    }

    /** ...and the menu stops being drawn before that window goes (see releaseTouches). */
    private fun closeMenu() {
        menuRequested = false
        opening = false
        lastFrameChangeMs = SystemClock.uptimeMillis()
        OverlayNative.showMenu(false)
        releaseTouches()
    }

    /**
     * Gives the touches back to the game. In streamer mode the secure window stays for a few frames more: a recording
     * must not catch a last frame of the menu, so the renderer gets time to draw the cleared picture and the system to show it.
     */
    private fun releaseTouches() {
        if (touchable) {
            setTouchable(false)
        }
        if (shield.isShown && !opening) {
            scheduleShieldRemoval()
        }
    }

    private fun scheduleShieldRemoval() {
        if (!handler.hasCallbacks(removeShield)) {
            handler.postDelayed(removeShield, SHIELD_RELEASE_DELAY_MS)
        }
    }

    /** Where the secure window goes: the menu's column of the display, found from where the menu is (or would open) now. */
    private fun shieldBounds(): Bounds {
        val menu = OverlayNative.menuBounds()
        val windowOrigin = IntArray(2)
        surface?.getLocationOnScreen(windowOrigin)
        val display = windowManager.maximumWindowMetrics.bounds
        val margin = (SHIELD_MARGIN_DP * context.resources.displayMetrics.density).toInt()
        return shieldBoundsFor(Bounds(menu[0], menu[1], menu[2], menu[3]), windowOrigin[0], display.width(), display.height(), margin)
    }

    /**
     * Brings the button back inside the display after the screen has turned or changed size. In streamer mode an open
     * menu is closed: the secure window that covers it would be a moment behind the menu's new place.
     */
    fun keepIconOnScreen() {
        if (streamerMode && (touchable || opening)) {
            closeMenu()
        }
        val params = iconParams ?: return
        val bounds = windowManager.maximumWindowMetrics.bounds
        val halfW = params.width / 2
        val halfH = params.height / 2
        iconX = iconX.coerceIn(halfW, maxOf(halfW, bounds.width() - halfW))
        iconY = iconY.coerceIn(halfH, maxOf(halfH, bounds.height() - halfH))
        val x = iconX - halfW
        val y = iconY - halfH
        if (x != params.x || y != params.y) {
            params.x = x
            params.y = y
            update(icon, params)
            OverlayNative.setIconPosition(iconX.toFloat(), iconY.toFloat())
        }
        // A turn can change how the phone is held with respect to the screen: the placement is worked out again at once
        // rather than waiting for the next sensor sample, which on a phone without a gyroscope can be a moment.
        tilt?.let { onTilt(it.rollDegrees, it.pitchDegrees) }
    }

    private fun overlayType(): Int = WindowManager.LayoutParams.TYPE_APPLICATION_OVERLAY

    private fun surfaceFlags(touchable: Boolean): Int {
        var flags = WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE or
            WindowManager.LayoutParams.FLAG_NOT_TOUCH_MODAL or
            WindowManager.LayoutParams.FLAG_LAYOUT_IN_SCREEN or
            WindowManager.LayoutParams.FLAG_LAYOUT_NO_LIMITS or
            WindowManager.LayoutParams.FLAG_HARDWARE_ACCELERATED
        if (!touchable) {
            flags = flags or WindowManager.LayoutParams.FLAG_NOT_TOUCHABLE
        }
        return flags
    }

    /**
     * How opaque the full screen window may be while touches pass through it to the game.
     *
     * From Android 12 the system drops touches that go through another app's overlay when the
     * overlay is more opaque than a limit (0.8 unless the phone's maker changed it). The limit is
     * about the window's alpha, not its pixels, so even an empty window is blocked at alpha 1. The
     * window therefore stays just below the limit while it is see-through, and only takes full
     * opacity while it is the one receiving the touches (the menu).
     */
    private fun passThroughAlpha(): Float {
        val limit = Settings.Global.getFloat(
            context.contentResolver, OBSCURING_OPACITY_SETTING, DEFAULT_OBSCURING_OPACITY
        )
        return (limit - OPACITY_MARGIN).coerceIn(MIN_PASS_THROUGH_ALPHA, DEFAULT_OBSCURING_OPACITY - OPACITY_MARGIN)
    }

    /** Makes the full screen window take touches (menu open) or pass them all through. */
    private fun setTouchable(wanted: Boolean) {
        if (touchable == wanted) {
            return
        }
        val params = surfaceParams ?: return
        touchable = wanted
        params.flags = surfaceFlags(wanted)
        params.alpha = if (wanted) 1f else passThroughAlpha()
        update(surface, params)
    }

    /** Brings the window's touchability in line with what the menu needs, and stops it if the renderer has hung. */
    private fun syncTouchability() {
        val now = SystemClock.uptimeMillis()
        val frames = OverlayNative.framesDrawn()
        if (frames != lastFrameCount) {
            lastFrameCount = frames
            lastFrameChangeMs = now
        }
        val wanted = OverlayNative.wantsTouches()
        if (wanted && now - lastFrameChangeMs > STALL_MS) {
            Log.w(TAG, "The menu is open but nothing is being drawn: giving the screen back")
            OverlayNative.showMenu(false)
            releaseTouches()
            return
        }
        if (wanted) {
            setTouchable(true)
            if (streamerMode) {
                handler.removeCallbacks(removeShield)
                if (!shield.cover(shieldBounds())) {   // follows the menu, and covers it however it came to be open
                    closeMenu()
                    return
                }
            }
        } else {
            releaseTouches()
        }
    }

    private fun addIcon() {
        val density = context.resources.displayMetrics.density
        val bounds = windowManager.maximumWindowMetrics.bounds
        // The window is exactly as large as the picture. A window larger than the picture — room for the turn, say —
        // would swallow taps meant for the game in its corners, because the system judges a turned window by its
        // unturned rectangle. The picture is turned inside the window instead, and shrunk to fit while it is (see
        // LeanBubbleView), so the button occupies exactly the pixels it looks like it occupies.
        val bubbleHeightPx = (BUBBLE_HEIGHT_DP * density).toInt().coerceAtLeast(1)
        val aspect = bubbleAspect()
        val bubbleWidthPx = (bubbleHeightPx * aspect).toInt().coerceAtLeast(1)
        // The button is round in its proportions here, and it is a thumb's target: neither side is allowed to be smaller
        // than a thumb.
        val minimumSidePx = (MIN_BUBBLE_DP * density).toInt()
        val windowWidthPx = maxOf(bubbleWidthPx, minimumSidePx)
        val windowHeightPx = maxOf(bubbleHeightPx, minimumSidePx)

        val view = LeanBubbleView(context).apply {
            contentDescription = context.getString(R.string.overlay_button_description)
            // Invisible, not gone, in streamer mode: it still takes touches.
            alpha = if (streamerMode) 0f else 1f
        }

        // The middle of the screen, the first time. Where it was left in this run is kept across a hide and a show, and
        // a previous run's place is forgotten: on a phone held in landscape the corner it used to open in is under a palm.
        val halfW = windowWidthPx / 2
        val halfH = windowHeightPx / 2
        val centreX = if (iconX >= 0) iconX else bounds.width() / 2
        val centreY = if (iconY >= 0) iconY else bounds.height() / 2
        iconX = centreX.coerceIn(halfW, maxOf(halfW, bounds.width() - halfW))
        iconY = centreY.coerceIn(halfH, maxOf(halfH, bounds.height() - halfH))

        val params = WindowManager.LayoutParams(
            windowWidthPx, windowHeightPx, overlayType(),
            WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE or
                WindowManager.LayoutParams.FLAG_LAYOUT_IN_SCREEN or
                WindowManager.LayoutParams.FLAG_LAYOUT_NO_LIMITS,
            PixelFormat.TRANSLUCENT
        ).apply {
            gravity = Gravity.TOP or Gravity.START
            x = iconX - halfW
            y = iconY - halfH
        }
        view.setOnTouchListener { touched, event -> onIconTouch(touched, event, params) }
        // Touch exploration, switch access and voice control press the button without touches: they come through these two.
        view.setOnClickListener {
            // The menu opens beside the button wherever it now is, so the player never opens it out of sight.
            OverlayNative.setIconPosition((params.x + params.width * 0.5f), (params.y + params.height * 0.5f))
            toggleMenu()
        }
        view.setOnLongClickListener {
            onStopRequested()
            true
        }
        windowManager.addView(view, params)
        icon = view
        iconParams = params
        OverlayNative.setIconPosition(params.x + params.width * 0.5f, params.y + params.height * 0.5f)
        startTilt()
    }

    /**
     * Starts following the way the phone is held, which is what keeps the button out of the holding hand's way.
     *
     * The reading is deliberately not required: a phone without an accelerometer, or one whose sensor the system will
     * not give out, simply leaves the button where it is. Nothing else about the overlay depends on it.
     */
    private fun startTilt() {
        if (tilt != null) {
            return
        }
        val reader = TiltReader(context) { roll, pitch -> onTilt(roll, pitch) }
        tilt = reader
        reader.start()
    }

    /** Moves and turns the button for a roll and a tip of the device. */
    private fun onTilt(rollDegrees: Float, pitchDegrees: Float) {
        val view = icon ?: return
        val params = iconParams ?: return
        val display = windowManager.maximumWindowMetrics.bounds
        // The placement decides where the centre goes; where it rests is where the player left it, and never where the
        // lean last put it — otherwise a button held at an angle would creep across the screen.
        val pose = BubblePlacement.placementFor(
            rollDegrees = rollDegrees,
            pitchDegrees = pitchDegrees,
            areaWidthPx = display.width().toFloat(),
            areaHeightPx = display.height().toFloat(),
            bubbleSizePx = maxOf(params.width, params.height).toFloat(),
            restX = iconX.toFloat(),
            restY = iconY.toFloat(),
        )
        params.x = (pose.centreX - params.width * 0.5f).toInt()
        params.y = (pose.centreY - params.height * 0.5f).toInt()
        update(view, params)
        // The picture turns inside its window: the window itself stays the size and shape of the picture, so a touch that
        // lands beside the turned picture reaches the game rather than the button.
        view.turnTo(pose.rotationDegrees)
    }

    /** How much wider than tall the picture is. Falls back to a square if it cannot be read. */
    private fun bubbleAspect(): Float {
        val drawable = context.getResources().getDrawable(R.drawable.overlay_bubble, context.theme)
        val width = drawable.intrinsicWidth
        val height = drawable.intrinsicHeight
        return if (width > 0 && height > 0) width.toFloat() / height.toFloat() else 1f
    }

    /** Takes the icon off the screen, keeping where it was. */
    private fun removeIcon() {
        handler.removeCallbacks(holdToStop)
        tilt?.stop()
        tilt = null
        icon?.let { removeQuietly(it, "icon") }
        icon = null
        iconParams = null
    }

    private fun onIconTouch(view: View, event: MotionEvent, params: WindowManager.LayoutParams): Boolean {
        when (event.actionMasked) {
            MotionEvent.ACTION_DOWN -> {
                downRawX = event.rawX
                downRawY = event.rawY
                startX = params.x
                startY = params.y
                moved = false
                held = false
                handler.postDelayed(holdToStop, HOLD_TO_STOP_MS)
            }
            MotionEvent.ACTION_MOVE -> {
                val dx = (event.rawX - downRawX).toInt()
                val dy = (event.rawY - downRawY).toInt()
                if (abs(dx) > MOVE_SLOP_PX || abs(dy) > MOVE_SLOP_PX) {
                    moved = true
                    handler.removeCallbacks(holdToStop)
                }
                if (moved) {
                    params.x = startX + dx
                    params.y = startY + dy
                    // Where the player drags it to is where it rests; the lean moves it from there, never back to
                    // where it used to be.
                    iconX = params.x + params.width / 2
                    iconY = params.y + params.height / 2
                    update(icon, params)
                    OverlayNative.setIconPosition(iconX.toFloat(), iconY.toFloat())
                }
            }
            MotionEvent.ACTION_UP -> {
                handler.removeCallbacks(holdToStop)
                if (!moved && !held) {
                    view.performClick()
                }
            }
            MotionEvent.ACTION_CANCEL -> handler.removeCallbacks(holdToStop)
        }
        return true
    }

    private fun update(view: View?, params: WindowManager.LayoutParams) {
        if (view == null) {
            return
        }
        try {
            windowManager.updateViewLayout(view, params)
        } catch (e: IllegalArgumentException) {
            Log.w(TAG, "Window already gone: ${e.message}")
        }
    }

    private fun removeQuietly(view: View, what: String) {
        try {
            windowManager.removeViewImmediate(view)
        } catch (e: IllegalArgumentException) {
            Log.w(TAG, "The $what window was already removed")
        } catch (e: Exception) {
            Log.e(TAG, "Could not remove the $what window: ${e.message}", e)
        }
    }

    private companion object {
        const val TAG = "OverlayController"

        // The system setting behind the opacity limit for touches that pass through an overlay.
        const val OBSCURING_OPACITY_SETTING = "maximum_obscuring_opacity_for_touch"
        const val DEFAULT_OBSCURING_OPACITY = 0.8f
        const val OPACITY_MARGIN = 0.01f
        const val MIN_PASS_THROUGH_ALPHA = 0.05f
        /** How tall the picture is drawn on the screen, in dp. Big enough to see, small enough not to cover the game. */
        const val BUBBLE_HEIGHT_DP = 74
        /** The smallest a thumb's target may be, in dp: the picture is drawn no smaller than this. */
        const val MIN_BUBBLE_DP = 56
        const val MONITOR_INTERVAL_MS = 100L
        const val STALL_MS = 1500L
        const val SHIELD_RELEASE_DELAY_MS = 60L   // a few frames
        const val SHIELD_MARGIN_DP = 16
        const val HOLD_TO_STOP_MS = 1500L
        const val MOVE_SLOP_PX = 10
    }
}
