package com.aimbuddy

import android.hardware.HardwareBuffer

/**
 * The native side of the app: the detection pipeline, the aim loop and the connection to the
 * touch helper. Everything here is a thin call into C++ (see esp_jni.cpp); the decisions are made
 * there, and the Android parts (service, overlay, helper launcher) only start and stop them.
 */
object NativeBridge {

    init {
        System.loadLibrary("esp_native")
    }

    /** Called when the player changes streamer mode in the overlay menu. */
    interface StreamerModeListener {
        fun onStreamerModeChanged(enabled: Boolean)
    }

    /** Called when the floating menu opens a real application page. 0 home, 1 models, 2 touch, 3 settings. */
    interface OverlayActionListener {
        fun onOverlayAction(action: Int)
    }

    @Volatile
    private var overlayActionListener: OverlayActionListener? = null

    fun setOverlayActionListener(listener: OverlayActionListener?) {
        overlayActionListener = listener
    }

    @JvmStatic
    fun onOverlayAction(action: Int) {
        overlayActionListener?.onOverlayAction(action)
    }

    /** Called when the player asks, from the overlay menu, to stop the assist. */
    interface StopListener {
        fun onStopRequested()
    }

    /**
     * Called when the player shows or hides the floating window with the volume keys.
     *
     * The gesture is read by the touch helper, so it works while the game is in front; the windows themselves belong to
     * Kotlin, which is why this comes back through a callback.
     */
    interface OverlayVisibilityListener {
        fun onOverlayVisibilityChanged(shown: Boolean)
    }

    @Volatile
    private var streamerListener: StreamerModeListener? = null

    @Volatile
    private var stopListener: StopListener? = null

    @Volatile
    private var overlayVisibilityListener: OverlayVisibilityListener? = null

    fun setOverlayVisibilityListener(listener: OverlayVisibilityListener?) {
        overlayVisibilityListener = listener
    }

    fun setStreamerModeListener(listener: StreamerModeListener?) {
        streamerListener = listener
    }

    fun setStopListener(listener: StopListener?) {
        stopListener = listener
    }

    /** Called from native code on the overlay's render thread. */
    @JvmStatic
    fun onStreamerModeChanged(enabled: Boolean) {
        streamerListener?.onStreamerModeChanged(enabled)
    }

    /** Called from native code on the overlay's render thread. */
    @JvmStatic
    fun onStopRequested() {
        stopListener?.onStopRequested()
    }

    /** Called from native code on the aim loop's thread when the volume keys ask for the floating window. */
    @JvmStatic
    fun onOverlayVisibilityChanged(shown: Boolean) {
        overlayVisibilityListener?.onOverlayVisibilityChanged(shown)
    }

    /** Loads the player's settings from `settingsPath` (a file in the app's private storage). */
    @JvmStatic
    external fun loadSettings(settingsPath: String)

    /** All settings as `name=value` lines (the names are the ones in the settings file). */
    @JvmStatic
    external fun settingsSnapshot(): String

    /** Changes one setting by name; unknown names and unreadable numbers change nothing. */
    @JvmStatic
    external fun setSetting(name: String, value: String)

    /** Puts every setting back to how a fresh install starts, keeping the language. */
    @JvmStatic
    external fun resetSettings()

    /** Writes the settings to their file now, if anything changed. */
    @JvmStatic
    external fun saveSettings()

    /** Loads the detection model, with what its description says about it (see [ModelProfileSpec]). */
    fun loadModel(files: ModelFiles, spec: ModelProfileSpec): Boolean =
        loadModelFiles(files.formatCode, files.modelPath, files.weightsPath, spec.roles, spec.endToEnd, spec.inputSize)

    /**
     * Whether a model's files can be used as a detection model: it is loaded and run once on a blank picture.
     * Slow enough (a moment on a phone) to be called off the main thread. For a model the player imports, so that one
     * the detector cannot read is refused then and not at the next Start.
     */
    fun canReadModel(files: ModelFiles): Boolean = canReadModelFiles(files.formatCode, files.modelPath, files.weightsPath)

    /** `roles` is a comma separated list such as "body,head" saying what each class of the model means. */
    @JvmStatic
    private external fun loadModelFiles(
        format: Int,
        modelPath: String,
        weightsPath: String?,
        roles: String?,
        endToEnd: Boolean,
        inputSize: Int,
    ): Boolean

    @JvmStatic
    private external fun canReadModelFiles(format: Int, modelPath: String, weightsPath: String?): Boolean

    /** True when the player has chosen to find targets by a colour, which needs no model. */
    @JvmStatic
    external fun usesColourDetection(): Boolean

    /**
     * Tells native code the display's size and rotation, the size of the capture image, and the panel's size as it
     * was built. The display is shown on part of the panel when it was given another shape (`wm size`).
     */
    @JvmStatic
    external fun configureDisplay(
        displayWidth: Int,
        displayHeight: Int,
        captureWidth: Int,
        captureHeight: Int,
        rotation: Int,
        panelWidth: Int,
        panelHeight: Int,
    )

    @JvmStatic
    external fun start(): Boolean

    /** Stops the aim loop first (the assist's finger comes off, the touchscreen goes back), then detection. */
    @JvmStatic
    external fun stop()

    /** Releases the model after a run. Waits for a model that is still loading, so call it off the main thread. */
    @JvmStatic
    external fun unloadModel()

    @JvmStatic
    external fun isRunning(): Boolean

    /** Stops everything, closes the touch connection and saves the settings. */
    @JvmStatic
    external fun shutdown()

    /** Hands native code one captured frame; the buffer is only valid during the call. */
    @JvmStatic
    external fun onFrame(hardwareBuffer: HardwareBuffer, timestamp: Long)

    /// The loaded model's input size in pixels, or 0 when no model is loaded. The root route crops its square to it.
    @JvmStatic
    external fun modelInputSize(): Int

    /**
     * Creates the ring file the root capture helper will fill, and maps it here. [side] is the largest square it
     * must have room for. Returns an empty string on success, or the reason it could not be made.
     *
     * The file is the app's own, in its files directory, and the helper opens it as root. That is deliberate: a
     * descriptor passed over a socket from the `su` domain to an app is exactly what SELinux forbids, which is why
     * the first version of this route never connected at all.
     */
    @JvmStatic
    external fun rootCapturePrepare(ringPath: String, side: Int): String

    /**
     * Starts feeding the pipeline from the ring the helper has formatted, instead of from [onFrame]. The square the
     * helper chose, and the display it cropped it from, are passed in as it announced them. Returns an empty string
     * on success, or the reason the route could not be used.
     *
     * Call it with the pipeline stopped. The two routes never run at once: whoever switches calls [rootCaptureStop]
     * first, so a frame can only ever come from one of them.
     */
    @JvmStatic
    external fun rootCaptureStart(
        regionX: Int,
        regionY: Int,
        side: Int,
        displayWidth: Int,
        displayHeight: Int,
        timeoutMs: Int,
    ): String

    /// Stops the root capture route. Safe when it was never started.
    @JvmStatic
    external fun rootCaptureStop()

    /// Frames the root route has taken, and frames it never reached: `[taken, dropped]`.
    @JvmStatic
    external fun rootCaptureStats(): LongArray

    /** Connects to the touch helper. Returns 0 on success, otherwise a reason code (see TouchHelper.Reason). */
    @JvmStatic
    external fun touchConnect(port: Int, tokenHex: String): Int

    @JvmStatic
    external fun touchDisconnect()

    /** The player's choice of route to the touchscreen: 0 automatic, 1 Shizuku, 2 root. */
    @JvmStatic
    external fun touchBackend(): Int

    /**
     * What the touch helper last reported: bit 24 is set while connected, bits 8 to 23 hold the
     * reason (0 when nothing went wrong) and the low byte the state.
     */
    @JvmStatic
    external fun touchStatus(): Int
}