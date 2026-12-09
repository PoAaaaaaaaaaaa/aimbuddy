package com.aimbuddy

import android.app.Notification
import android.app.NotificationChannel
import android.app.NotificationManager
import android.app.PendingIntent
import android.app.Service
import android.content.Context
import android.content.Intent
import android.content.pm.ServiceInfo
import android.hardware.display.DisplayManager
import android.media.projection.MediaProjectionManager
import android.os.Build
import android.os.Handler
import android.os.IBinder
import android.os.Looper
import android.os.SystemClock
import android.provider.Settings
import android.util.Log
import android.view.Display
import android.view.WindowManager
import android.widget.Toast
import androidx.core.app.NotificationCompat
import androidx.core.app.ServiceCompat
import java.io.File
import java.io.IOException
import java.util.concurrent.Executors

/**
 * Runs the assist: screen capture, detection, the overlay, and the touch helper.
 *
 * Everything that has to be stopped together lives here, so there is exactly one place that does
 * it, and it does it however the assist ends: the Stop button, the notification, the overlay's
 * menu, the player holding the overlay icon, the system ending the screen capture, or the service
 * being destroyed. [shutdown] is written so that no step can prevent the ones after it.
 *
 * Because the service owns the overlay, the app's screen can be closed at any time while the
 * assist keeps running over the game, and reopening the app shows its state again (AssistState).
 */
class AssistService : Service(), NativeBridge.StreamerModeListener, NativeBridge.StopListener, NativeBridge.OverlayActionListener,
    NativeBridge.OverlayVisibilityListener {

    private var activeModelTitle = ""
    private val mainHandler = Handler(Looper.getMainLooper())
    private val worker = Executors.newSingleThreadExecutor { runnable -> Thread(runnable, "aimbuddy-assist-start") }

    private var capture: CaptureSession? = null

    /** The root capture route, when it is the one feeding the pipeline instead of [capture]. */
    private var rootCapture: RootCapture? = null

    /** Why the root route did not work, when it was tried and failed; shown when the choice was pinned to root. */
    private var lastRootFailure: String? = null

    /**
     * True when this run reads the display through the root helper rather than MediaProjection.
     *
     * Set before the notification is shown, because the notification's foreground type depends on it: asking for
     * `mediaProjection` on a run that has no projection is a `startForeground` the system refuses on Android 14+.
     * It is decided from the settings and whether the helper announced a ring, never guessed.
     */
    private var rootRouteInUse = false

    /** The route the current notification's foreground service type was chosen for; see [showForegroundNotification]. */
    private var routeUsedForNotification = false

    /**
     * True while the root route is being started again after a display change. A turn produces several display
     * callbacks in a row, and each one would otherwise start another helper and stop the one the last had just made.
     */
    private var restartingRootCapture = false
    private var overlay: OverlayController? = null
    private var touchHelper: TouchHelper? = null
    private var displayManager: DisplayManager? = null
    private var shown = DisplayShape(0, 0, 0, 0, 0)

    /** Between the start and the end of a run; false once [shutdown] has begun. */
    private var running = false

    /** Whether streamer mode is on, which decides what the notification's icon shows. */
    private var streamerMode = false

    /** Asks now and then whether the touch helper is still there once it has connected. */
    private val touchWatch = object : Runnable {
        override fun run() {
            if (!running) {
                return
            }
            checkTouchHelper()
            mainHandler.postDelayed(this, TOUCH_WATCH_MS)
        }
    }
    private val helperRestarts = RestartBudget(MAX_HELPER_RESTARTS, HELPER_RESTART_WINDOW_MS)

    private val displayListener = object : DisplayManager.DisplayListener {
        override fun onDisplayAdded(displayId: Int) {}
        override fun onDisplayRemoved(displayId: Int) {}
        override fun onDisplayChanged(displayId: Int) {
            if (displayId == Display.DEFAULT_DISPLAY && running) {
                onDisplayChanged()
            }
        }
    }

    /** The display's size and turn, and the panel's size as it was built (larger than the display after `wm size`). */
    private data class DisplayShape(val width: Int, val height: Int, val rotation: Int, val panelWidth: Int, val panelHeight: Int)

    override fun onBind(intent: Intent?): IBinder? = null

    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int {
        when (intent?.action) {
            ACTION_START -> startRun(intent)
            ACTION_STOP -> {
                shutdown()
                stopSelf()   // also covers a stop that reaches a service which was not running
            }
            ACTION_MENU -> overlay?.toggleMenu()
        }
        return START_NOT_STICKY
    }

    override fun onDestroy() {
        shutdown()
        worker.shutdownNow()
        super.onDestroy()
    }

    // ---------------------------------------------------------------------------------------
    // Starting
    // ---------------------------------------------------------------------------------------

    private fun startRun(intent: Intent) {
        if (!running) {
            // Streamer mode set in an earlier run holds from the first moment, even for the notification's icon.
            streamerMode = savedStreamerMode()
        }
        // Which route this run is on decides the notification's foreground service type, and the notification has to
        // exist before anything else because a foreground service has seconds to show one. The route is read from the
        // settings here, before the helper has been tried: a run that ends up falling back to the projection only
        // needs the type the fallback needs, and that is decided again by showForegroundNotification() then.
        rootRouteInUse = wantsRootCapture() && readCaptureBackend() == CAPTURE_ROOT
        showForegroundNotification()
        if (running) {
            Log.i(TAG, "Start ignored: already running")
            return
        }
        running = true
        AssistState.set(AssistState.Phase.STARTING)
        AssistState.setTouch(AssistState.Touch.Off)

        val resultCode = intent.getIntExtra(EXTRA_RESULT_CODE, 0)
        val resultData = intent.getParcelableExtraCompat<Intent>(EXTRA_RESULT_DATA)
        // A start with no projection is a start on the root route: the helper reads the display itself, so there is
        // no permission to hand over and nothing to ask for. It is only allowed when the settings pin the route to
        // root — an "Automatic" run with no projection has no fallback and would fail later for a reason that looks
        // like a bug rather than a missing permission.
        val rootOnly = resultData == null
        if (rootOnly && !isCaptureBackendPinnedToRoot()) {
            fail(AssistState.Failure.CAPTURE_DENIED, "Screen capture was not allowed")
            return
        }
        if (!Settings.canDrawOverlays(this)) {
            fail(AssistState.Failure.OVERLAY_DENIED, "The display over other apps permission is missing")
            return
        }

        NativeBridge.setStreamerModeListener(this)
        NativeBridge.setStopListener(this)
        NativeBridge.setOverlayActionListener(this)
        NativeBridge.setOverlayVisibilityListener(this)

        // Loading the model takes a moment, so it happens off the main thread.
        worker.execute {
            val loaded = try {
                loadSettingsAndModel()
            } catch (e: Exception) {
                // An unreadable file or a damaged list has to end this start with a message, not the whole app.
                Log.e(TAG, "The model could not be set up: ${e.message}", e)
                false
            }
            if (!loaded) {
                mainHandler.post {
                    if (running) {
                        fail(AssistState.Failure.MODEL_FAILED, "The detection model could not be loaded")
                    }
                }
                return@execute
            }

            // The root route is started here, on the worker, and not on the main thread: it asks the superuser binary
            // for root (which can show a prompt) and then waits up to ROOT_CAPTURE_WAIT_MS for the helper to announce
            // its socket. On the main thread that is an ANR, and on a phone where root is slow to answer it is one
            // every single time.
            var rootOutcome: RootCapture.Outcome? = null
            if (wantsRootCapture()) {
                rootOutcome = startRootCapture()
                lastRootFailure = (rootOutcome as? RootCapture.Outcome.Unavailable)?.reason
            }
            val streaming = rootOutcome as? RootCapture.Outcome.Streaming

            mainHandler.post {
                if (!running) {
                    // The assist was stopped while root was being asked for: let go of whatever it produced.
                    rootCapture?.stop()
                    rootCapture = null
                    return@post
                }
                try {
                    beginCapture(resultCode, resultData, streaming)
                } catch (e: Exception) {
                    Log.e(TAG, "Failed to start: ${e.message}", e)
                    fail(AssistState.Failure.START_FAILED, "Could not start: ${e.message}")
                }
            }
        }
    }

    private fun loadSettingsAndModel(): Boolean {
        NativeBridge.loadSettings(File(filesDir, SETTINGS_FILE).path)
        if (NativeBridge.usesColourDetection()) {
            activeModelTitle = "Colour detector"
            return true   // a colour is looked for: there is no model to load
        }
        val catalog = ModelCatalog(this)
        catalog.tidy()
        // The service can be started without the app's screens having been opened since install, so the models the
        // APK ships are released here too. On a phone where they are already there this is three size checks.
        BundledModels.ensureInstalled(this, catalog)
        val model = catalog.getActiveModel() ?: run {
            Log.e(TAG, "No model is installed")
            return false
        }
        activeModelTitle = model.title
        return NativeBridge.loadModel(model.files, ModelProfileSpec.readFor(model.files.modelPath))
    }

    /**
     * Starts the root capture route and returns what came of it. Blocks — asking for root can show a prompt and the
     * helper takes a moment to announce its socket — so it must be called off the main thread.
     */
    private fun startRootCapture(): RootCapture.Outcome {
        val root = RootCapture(this)
        // The model's input size and the player's detection radius, so the helper crops the same square the
        // hardware-buffer route would have: the square is a setting, not whatever the display allows.
        val settings = NativeBridge.settingsSnapshot()
        // The model's real input size, from the loaded detector. This used to read a setting called "modelInputSize"
        // that nothing ever wrote, so the helper always cropped as if the model were 384 px wide — wrong for every
        // model trained at another size, and a silent reason for a square that did not match what was detected.
        val modelInputPx = NativeBridge.modelInputSize().takeIf { it > 0 } ?: DEFAULT_MODEL_INPUT_PX
        val zoneRadiusPx = readFloatSetting(settings, "detectionZoneRadius") ?: DEFAULT_ZONE_RADIUS_PX
        val outcome = root.start(ROOT_CAPTURE_WAIT_MS, modelInputPx, zoneRadiusPx)
        if (outcome is RootCapture.Outcome.Streaming) {
            rootCapture = root
            rootRouteInUse = true
        } else {
            root.stop()
            rootRouteInUse = false
        }
        // The notification was shown before the helper had been tried, with the type the settings predicted. Now the
        // route is known, so the type is re-declared to match it: a pinned-root run that fell back, and an automatic
        // run that found root, both end up with the type their actual capture needs.
        if (rootRouteInUse != routeUsedForNotification) {
            mainHandler.post { if (running) showForegroundNotification() }
        }
        return outcome
    }

    /**
     * Starts whichever capture route is in use. [streaming] is what the root route produced, when it worked; null
     * means the projection is to be used.
     */
    private fun beginCapture(resultCode: Int, resultData: Intent?, streaming: RootCapture.Outcome.Streaming?) {
        val shape = readDisplayShape()

        if (streaming != null) {
            // The capture grid is the whole display, not the square: the square is a region inside it. Passing the
            // square as the capture size makes the two grids disagree in shape, which zeroes the region and sends
            // every box to the top left corner of the screen.
            NativeBridge.configureDisplay(
                shape.width, shape.height, streaming.displayWidth, streaming.displayHeight,
                shape.rotation, shape.panelWidth, shape.panelHeight,
            )
            shown = shape
            Log.i(TAG, "Capturing through root: a ${streaming.side} px square at (${streaming.regionX},${streaming.regionY}) of ${streaming.displayWidth}x${streaming.displayHeight}")
            finishStart()
            return
        }

        if (wantsRootCapture()) {
            // It was asked for and did not work: say why, and fall back unless the player pinned the choice to root.
            val reason = (lastRootFailure ?: getString(R.string.root_unspecified))
            Log.w(TAG, "Root capture is not usable, falling back to the screen capture dialog: $reason")
            if (resultData == null) {
                // There is nothing to fall back to: this run was started without a projection because the root route
                // was the one chosen. Saying so with the helper's own reason is the whole point of pinning it.
                fail(AssistState.Failure.ROOT_CAPTURE_FAILED, reason, detail = reason)
                return
            }
            if (isCaptureBackendPinnedToRoot()) {
                // Pinned to root on purpose: silently switching routes would hide that the choice is not working.
                // The reason is shown as it is, not as "the screen capture was not allowed" — that sentence is about
                // a permission dialog the player did allow, and saying it here sent them to the wrong place twice.
                fail(AssistState.Failure.ROOT_CAPTURE_FAILED, reason, detail = reason)
                return
            }
        }

        if (resultData == null) {
            // Reached only when the root route was not tried at all and no projection was handed over: the start
            // flow always gives one or the other.
            fail(AssistState.Failure.ROOT_CAPTURE_FAILED, "There is no screen capture and the root route was not used")
            return
        }
        val projectionManager = getSystemService(Context.MEDIA_PROJECTION_SERVICE) as MediaProjectionManager
        val projection = projectionManager.getMediaProjection(resultCode, resultData)
            ?: throw IllegalStateException("The system did not give out a screen capture")

        val session = try {
            CaptureSession(projection, resources.displayMetrics.densityDpi) {
                mainHandler.post {
                    shutdown(AssistState.Failure.CAPTURE_ENDED)
                    // The player is in the game, not on the home screen that says why: say it over the game.
                    Toast.makeText(this, R.string.capture_ended_short, Toast.LENGTH_LONG).show()
                }
            }
        } catch (e: Exception) {
            projection.stop()   // nothing owns the projection yet, so it would otherwise stay shared
            throw e
        }
        capture = session
        val (captureWidth, captureHeight) = session.start(shape.width, shape.height)
        NativeBridge.configureDisplay(shape.width, shape.height, captureWidth, captureHeight, shape.rotation, shape.panelWidth, shape.panelHeight)
        shown = shape
        finishStart()
    }

    /**
     * Whether to try the root route. Automatic tries it and falls back; "screen capture" never does; "root" does and
     * reports the failure instead of falling back.
     */
    private fun wantsRootCapture(): Boolean {
        val choice = readCaptureBackend()
        return choice != CAPTURE_PROJECTION
    }

    /** True when the player chose root explicitly, so a failure must be reported rather than worked around. */
    private fun isCaptureBackendPinnedToRoot(): Boolean = readCaptureBackend() == CAPTURE_ROOT

    /**
     * One floating-point setting from a snapshot, or null when it is not there or not a number.
     *
     * Read as a float rather than as a whole number, because the detection-zone radius is one: read as an int, every
     * fractional value — 240.5, say — failed to parse, and the helper then cropped as if it were 200. A setting the
     * player moved would have had no effect on the square, with nothing said about it.
     */
    private fun readFloatSetting(snapshot: String, name: String): Float? =
        snapshot.lineSequence()
            .firstOrNull { it.trimStart().startsWith("$name=") }
            ?.substringAfter('=')
            ?.trim()
            ?.toFloatOrNull()

    /**
     * The capture backend the player chose, from the settings file the native side owns.
     *
     * The settings are read here rather than held: they are the native side's, and the file is written before the
     * service starts, so this is one read of a small file per start, not per frame.
     */
    private fun readCaptureBackend(): Int {
        val line = runCatching {
            File(filesDir, SETTINGS_FILE).useLines { lines ->
                lines.firstOrNull { it.trimStart().startsWith("captureBackend=") }
            }
        }.getOrNull() ?: return CAPTURE_AUTO
        return line.substringAfter('=').trim().toIntOrNull() ?: CAPTURE_AUTO
    }

    /** Everything both capture routes do once a picture is coming in. */
    private fun finishStart() {
        if (!NativeBridge.start()) {
            throw IllegalStateException("The detector would not start")
        }

        OverlayNative.setRuntimeInfo(activeModelTitle, if (rootRouteInUse) "Root" else "MediaProjection")
        val controller = OverlayController(this) { mainHandler.post { shutdown() } }
        overlay = controller
        // Streamer mode set in an earlier run holds from the start, so the button is never on the screen even for a moment.
        val streamerWas = streamerMode
        streamerMode = NativeBridge.settingsSnapshot().lineSequence().any { it.trim() == "streamerMode=1" }
        controller.show(streamerMode)
        if (streamerMode != streamerWas) {
            showForegroundNotification()   // changed since the file was written
        }

        displayManager = (getSystemService(Context.DISPLAY_SERVICE) as DisplayManager).also {
            it.registerDisplayListener(displayListener, mainHandler)
        }

        AssistState.set(AssistState.Phase.RUNNING)
        startTouchHelper()
        mainHandler.postDelayed(touchWatch, TOUCH_WATCH_MS)
    }

    /**
     * Notices that the helper went away after it had connected: the system stopped it, the touchscreen's
     * device vanished, or the player took the screen back with the volume keys. Without this the Home
     * screen would go on saying the aim is assisted. Unless it was the player, the helper is started
     * again, a few times; then the screen says why it is not there.
     */
    private fun checkTouchHelper() {
        val touch = AssistState.state.value.touch as? AssistState.Touch.Connected ?: return
        val status = decodeLinkStatus(NativeBridge.touchStatus())
        if (status.connected) {
            // Another program holding the touchscreen leaves the finger with nothing to do: the Home screen says so.
            val blocked = isTakeoverRefused(status)
            if (blocked != touch.blocked) {
                AssistState.setTouch(touch.copy(blocked = blocked))
            }
            return
        }
        // A helper that died without a word leaves no reason behind: it could not be reached.
        val reason = status.reason.takeIf { it != TouchHelper.Reason.NONE } ?: TouchHelper.Reason.UNREACHABLE
        Log.w(TAG, "The touch helper went away (reason $reason)")
        if (isWorthRestarting(reason) && helperRestarts.tryUse(SystemClock.elapsedRealtime())) {
            startTouchHelper()
        } else {
            AssistState.setTouch(AssistState.Touch.Unavailable(reason, TouchHelper.Reason.describe(reason)))
        }
    }

    /** Starts the touch helper in the background; the assist runs without it, drawing targets only. */
    private fun startTouchHelper() {
        AssistState.setTouch(AssistState.Touch.Starting)
        val helper = touchHelper ?: TouchHelper(this).also { touchHelper = it }
        worker.execute {
            val outcome = try {
                helper.start(NativeBridge.touchBackend())
            } catch (e: Exception) {
                // Whatever went wrong while starting the helper, the assist goes on without it: it draws targets only.
                Log.e(TAG, "The touch helper could not be started: ${e.message}", e)
                TouchHelper.Outcome.Failed(TouchHelper.Reason.UNREACHABLE, e.message ?: e.javaClass.simpleName)
            }
            mainHandler.post {
                if (!running) {
                    helper.stop()
                    return@post
                }
                when (outcome) {
                    is TouchHelper.Outcome.Connected -> AssistState.setTouch(AssistState.Touch.Connected(outcome.route))
                    is TouchHelper.Outcome.Failed -> {
                        Log.w(TAG, "Touch helper unavailable: ${outcome.detail}")
                        AssistState.setTouch(AssistState.Touch.Unavailable(outcome.reason, outcome.detail))
                    }
                }
            }
        }
    }

    private fun fail(failure: AssistState.Failure, log: String, detail: String? = null) {
        Log.w(TAG, log)
        shutdown(failure, detail)
    }

    // ---------------------------------------------------------------------------------------
    // Display changes
    // ---------------------------------------------------------------------------------------

    private fun onDisplayChanged() {
        val shape = readDisplayShape()
        if (shape == shown) {
            return
        }
        Log.i(TAG, "Display changed: $shown -> $shape")
        try {
            val sizeChanged = shape.width != shown.width || shape.height != shown.height
            val session = capture
            // The root route has no CaptureSession: its "capture image" is the whole display, as the helper reported
            // it. Reading the size from the session here — which is null on that route — produced (0, 0), and a
            // geometry with a zero capture grid fails isValid(), so computeRoi() returned nothing and detection
            // stopped dead. Turning the phone was enough to lose every target on the root route.
            val (captureWidth, captureHeight) = when {
                session != null -> if (sizeChanged) session.resize(shape.width, shape.height) else session.imageSize
                rootCapture != null -> shape.width to shape.height
                else -> 0 to 0
            }
            NativeBridge.configureDisplay(shape.width, shape.height, captureWidth, captureHeight, shape.rotation, shape.panelWidth, shape.panelHeight)
            shown = shape
            // The root helper crops its square from the display as it was when it started. After a turn the display's
            // shape is the other way round, the square it was told to crop no longer matches, and every frame is
            // refused by ScreenSource::grab(). Restarting the route is what makes the helper measure the display
            // again — it is a few hundred milliseconds, once per turn.
            if (sizeChanged && rootCapture != null) {
                restartRootCapture()
            }
            overlay?.keepIconOnScreen()
        } catch (e: Exception) {
            Log.e(TAG, "Could not follow the display change: ${e.message}", e)
        }
    }

    /**
     * Starts the root route again after the display changed shape, so the helper measures the display as it is now.
     *
     * It runs on the worker for the same reason the first start does: asking for root can show a prompt and the
     * helper takes a moment to announce its ring. While it runs the old route is already stopped, so no frame from
     * the previous shape can reach the pipeline.
     */
    private fun restartRootCapture() {
        if (restartingRootCapture) {
            return   // a turn arrives as several display callbacks; one restart covers them all
        }
        restartingRootCapture = true
        val previous = rootCapture
        rootCapture = null
        previous?.stop()
        worker.execute {
            val outcome = try {
                startRootCapture()
            } catch (e: Exception) {
                Log.e(TAG, "The root route could not be restarted: ${e.message}", e)
                RootCapture.Outcome.Unavailable(e.message ?: e.javaClass.simpleName)
            }
            mainHandler.post {
                restartingRootCapture = false
                val streaming = outcome as? RootCapture.Outcome.Streaming
                if (!running) {
                    rootCapture?.stop()
                    rootCapture = null
                    return@post
                }
                if (streaming == null) {
                    // The route could not be brought back. Saying so is better than a run that looks alive and
                    // detects nothing, which is exactly what a stale square produced.
                    val reason = (outcome as? RootCapture.Outcome.Unavailable)?.reason
                        ?: getString(R.string.root_unspecified)
                    Log.w(TAG, "Root capture did not come back after the display turned: $reason")
                    fail(AssistState.Failure.ROOT_CAPTURE_FAILED, reason, detail = reason)
                    return@post
                }
                val shape = readDisplayShape()
                NativeBridge.configureDisplay(
                    shape.width, shape.height, streaming.displayWidth, streaming.displayHeight,
                    shape.rotation, shape.panelWidth, shape.panelHeight,
                )
                shown = shape
                Log.i(TAG, "Root capture restarted after a display change: a ${streaming.side} px square at (${streaming.regionX},${streaming.regionY}) of ${streaming.displayWidth}x${streaming.displayHeight}")
            }
        }
    }

    private fun realDisplay(): Display =
        (getSystemService(Context.DISPLAY_SERVICE) as DisplayManager).getDisplay(Display.DEFAULT_DISPLAY)

    /**
     * The whole display in its current orientation: system bars and cutouts included, as the capture sees it. The
     * panel's size is the display mode's, which does not turn with the display and does not shrink with `wm size`.
     */
    private fun readDisplayShape(): DisplayShape {
        val bounds = (getSystemService(Context.WINDOW_SERVICE) as WindowManager).maximumWindowMetrics.bounds
        val display = realDisplay()
        return DisplayShape(bounds.width(), bounds.height(), display.rotation, display.mode.physicalWidth, display.mode.physicalHeight)
    }

    // ---------------------------------------------------------------------------------------
    // Stopping
    // ---------------------------------------------------------------------------------------

    /**
     * Ends the run. The order matters: first the aim loop (its finger comes off and the touchscreen
     * goes back to the system), then the helper, then the overlay and the capture. Each step is
     * guarded so a failure in one cannot leave the rest undone.
     */
    private fun shutdown(failure: AssistState.Failure? = null, detail: String? = null) {
        if (!running && AssistState.state.value.phase == AssistState.Phase.IDLE) {
            return
        }
        running = false
        mainHandler.removeCallbacks(touchWatch)
        AssistState.set(AssistState.Phase.STOPPING)

        guarded("native stop") { NativeBridge.stop() }
        // On the thread that loads the model, after any load still under way: the two never overlap.
        guarded("model release") { worker.execute { guarded("model release") { NativeBridge.unloadModel() } } }
        guarded("touch helper") { touchHelper?.stop() }
        touchHelper = null
        guarded("overlay") { overlay?.hide() }
        overlay = null
        guarded("display listener") { displayManager?.unregisterDisplayListener(displayListener) }
        displayManager = null
        guarded("root capture") { rootCapture?.stop() }
        rootCapture = null
        rootRouteInUse = false
        restartingRootCapture = false
        guarded("capture") { capture?.stop() }
        capture = null
        guarded("native shutdown") { NativeBridge.shutdown() }
        NativeBridge.setStreamerModeListener(null)
        NativeBridge.setStopListener(null)
        NativeBridge.setOverlayActionListener(null)
        NativeBridge.setOverlayVisibilityListener(null)

        AssistState.setTouch(AssistState.Touch.Off)
        AssistState.set(AssistState.Phase.IDLE, failure, detail)
        leaveForeground()
        Log.i(TAG, "Stopped" + (failure?.let { " ($it)" } ?: ""))
    }

    /** Whether the settings file says streamer mode is on. Read straight from the file: this runs before the settings are loaded. */
    private fun savedStreamerMode(): Boolean = try {
        File(filesDir, SETTINGS_FILE).useLines { lines -> lines.any { it.trim() == "streamerMode=1" } }
    } catch (e: IOException) {
        false   // no file yet: the defaults hold
    }

    /** Removes the notification and ends the service. */
    private fun leaveForeground() {
        ServiceCompat.stopForeground(this, ServiceCompat.STOP_FOREGROUND_REMOVE)
        stopSelf()
    }

    private inline fun guarded(what: String, action: () -> Unit) {
        try {
            action()
        } catch (e: Throwable) {
            Log.e(TAG, "Stopping $what failed: ${e.message}", e)
        }
    }

    // ---------------------------------------------------------------------------------------
    // Calls from native code
    // ---------------------------------------------------------------------------------------

    override fun onStreamerModeChanged(enabled: Boolean) {
        mainHandler.post {
            streamerMode = enabled
            overlay?.setStreamerMode(enabled)
            if (running) {
                showForegroundNotification()
            }
        }
    }

    override fun onStopRequested() {
        mainHandler.post { shutdown() }
    }

    /**
     * The volume keys asked for the floating window. Hiding it leaves the run alone: capture, detection and the aim
     * keep working, so the next press brings the boxes straight back instead of starting everything again.
     */
    override fun onOverlayVisibilityChanged(shown: Boolean) {
        mainHandler.post {
            if (!running) {
                return@post
            }
            Log.i(TAG, "The floating window is ${if (shown) "shown" else "hidden"} by the volume key")
            overlay?.setVisible(shown)
        }
    }

    override fun onOverlayAction(action: Int) {
        val page = OverlayNavigation.pageForAction(action) ?: return
        mainHandler.post {
            // A user-initiated action from a visible overlay. No background auto-launches.
            runCatching { NativeBridge.saveSettings() }
            val intent = Intent(this, MainActivity::class.java)
                .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK or Intent.FLAG_ACTIVITY_CLEAR_TOP or Intent.FLAG_ACTIVITY_SINGLE_TOP)
                .putExtra(OverlayNavigation.EXTRA_PAGE, page)
            runCatching { startActivity(intent) }
                .onFailure { Log.w(TAG, "Could not open app page $page", it) }
        }
    }

    // ---------------------------------------------------------------------------------------
    // Notification
    // ---------------------------------------------------------------------------------------

    /**
     * Shows the notification that keeps the assist alive and has the Menu and Stop buttons. In streamer
     * mode its small icon is empty: the system never lets a foreground service's notification out of the
     * status bar, so what shows there must be nothing, or a recording that includes the status bar would show AimBuddy.
     */
    private fun showForegroundNotification() {
        val manager = getSystemService(NotificationManager::class.java)
        manager.createNotificationChannel(
            NotificationChannel(CHANNEL_ID, getString(R.string.notification_channel), NotificationManager.IMPORTANCE_LOW)
        )
        val open = PendingIntent.getActivity(
            this, 0, Intent(this, MainActivity::class.java), PendingIntent.FLAG_IMMUTABLE
        )
        val stop = PendingIntent.getService(
            this, 1, Intent(this, AssistService::class.java).setAction(ACTION_STOP), PendingIntent.FLAG_IMMUTABLE
        )
        val menu = PendingIntent.getService(
            this, 2, Intent(this, AssistService::class.java).setAction(ACTION_MENU), PendingIntent.FLAG_IMMUTABLE
        )
        val notification: Notification = NotificationCompat.Builder(this, CHANNEL_ID)
            .setContentTitle(getString(R.string.notification_title))
            .setContentText(getString(R.string.notification_text))
            .setSmallIcon(if (streamerMode) R.drawable.ic_stat_blank else R.drawable.ic_stat_aim)
            .setOngoing(true)
            .setContentIntent(open)
            .addAction(0, getString(R.string.notification_menu), menu)
            .addAction(0, getString(R.string.notification_stop), stop)
            .build()
        routeUsedForNotification = rootRouteInUse
        ServiceCompat.startForeground(this, NOTIFICATION_ID, notification, foregroundType())
    }

    /**
     * The foreground service type this run needs.
     *
     * `mediaProjection` is only legal once a projection has been granted: the system refuses `startForeground` with
     * it otherwise, and on Android 14+ it throws rather than ignoring the type. A run on the root route has no
     * projection — that is the whole point of it — so it asks for `specialUse`, which is the type for a long-running
     * service doing work the platform has no other category for. Both are declared on the service in the manifest;
     * asking for a type that is not declared fails the same way.
     */
    private fun foregroundType(): Int =
        if (rootRouteInUse) {
            ServiceInfo.FOREGROUND_SERVICE_TYPE_SPECIAL_USE
        } else {
            ServiceInfo.FOREGROUND_SERVICE_TYPE_MEDIA_PROJECTION
        }

    companion object {
        private const val TAG = "AssistService"
        private const val CHANNEL_ID = "aimbuddy_assist"
        private const val NOTIFICATION_ID = 12345
        private const val SETTINGS_FILE = "settings.cfg"

        /** How often the touch helper is asked for, and how many times it is started again before the player is told. */
        private const val TOUCH_WATCH_MS = 500L
        private const val MAX_HELPER_RESTARTS = 3
        private const val HELPER_RESTART_WINDOW_MS = 60_000L

        const val ACTION_START = "com.aimbuddy.action.START"
        const val ACTION_STOP = "com.aimbuddy.action.STOP"
        const val ACTION_MENU = "com.aimbuddy.action.MENU"
        private const val EXTRA_RESULT_CODE = "resultCode"
        private const val EXTRA_RESULT_DATA = "resultData"

        /** Capture backend values, matching CaptureBackend in settings.h. */
        const val CAPTURE_AUTO = 0
        const val CAPTURE_PROJECTION = 1
        const val CAPTURE_ROOT = 2

        /** How long the root capture helper may take to announce its ring before the route is given up on. */
        const val ROOT_CAPTURE_WAIT_MS = 8000

        /** The network input size to assume when the detector cannot say, which is what the shipped model uses. */
        private const val DEFAULT_MODEL_INPUT_PX = 384

        /** The detection-zone radius to assume when the settings file cannot say; matches Settings' own default. */
        private const val DEFAULT_ZONE_RADIUS_PX = 200.0f

        /** Starts the assist with the result of the screen capture permission dialog. */
        fun start(context: Context, resultCode: Int, resultData: Intent) {
            val intent = Intent(context, AssistService::class.java)
                .setAction(ACTION_START)
                .putExtra(EXTRA_RESULT_CODE, resultCode)
                .putExtra(EXTRA_RESULT_DATA, resultData)
            context.startForegroundService(intent)
        }

        /**
         * Starts the assist without the screen capture dialog, for the root route.
         *
         * There is no projection here and nothing to hand over: the helper reads the display as root and the app maps
         * the ring it fills. The result code and data are left out on purpose rather than filled with a dummy, and
         * [startRun] treats their absence as "this run is on the root route" — so a run that starts this way and then
         * finds the root helper unusable fails with the helper's own reason instead of asking for a permission the
         * player was never shown.
         */
        fun startWithRootCapture(context: Context) {
            val intent = Intent(context, AssistService::class.java).setAction(ACTION_START)
            context.startForegroundService(intent)
        }

        /** Asks a running assist to stop. */
        fun stop(context: Context) {
            context.startService(Intent(context, AssistService::class.java).setAction(ACTION_STOP))
        }
    }
}

/** Reads a parcelable extra without the deprecated untyped call on newer Android versions. */
private inline fun <reified T : android.os.Parcelable> Intent.getParcelableExtraCompat(name: String): T? =
    if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
        getParcelableExtra(name, T::class.java)
    } else {
        @Suppress("DEPRECATION")
        getParcelableExtra(name)
    }