package com.aimbuddy

import android.content.Context
import android.util.Log
import java.io.File
import kotlin.math.roundToInt

/**
 * Starts the root capture helper and hands the app the frames it produces.
 *
 * This is the alternative to `MediaProjection`, and the reason it exists is latency. `MediaProjection` makes the
 * system composite a second copy of the whole display into a virtual display the app owns, and every frame crosses
 * from the compositor into the app's `ImageReader` before the app crops the few hundred pixels it wants. With root,
 * the helper reads the display itself, crops the detector's square, and puts it in a shared file the app maps — the
 * app never sees the rest of the screen, and nothing is composited twice.
 *
 * The ring is a **file the app creates**, in its own files directory, whose path the helper is given. The first
 * version had the helper create a `memfd` and pass its descriptor over an abstract Unix socket, which SELinux
 * forbids: an `untrusted_app` may not `connectto` the `su` domain, so the connect failed with EACCES before a single
 * frame was exchanged, on every phone with SELinux enforcing. A file the app owns is opened by root without any
 * policy exception, which is why the route works now.
 *
 * It is deliberately all-or-nothing: if the helper cannot read the display, or the ring cannot be mapped, the caller
 * is told why and falls back to `MediaProjection`. A player who chose root gets the reason in the log and on the
 * readout rather than a silent downgrade.
 *
 * The helper runs as a program of its own, exactly like the touch helper: the same file-in-nativeLibraryDir trick so
 * the package manager unpacks it where root can execute it, the same `su -c` route, the same line of standard output
 * ("listening …") that says it is ready. It is a separate program rather than a thread in the app because a process
 * that can read the display as root should not also be the process that runs the game-facing overlay.
 */
class RootCapture(private val context: Context) {

    /** What came of starting the root route. */
    sealed interface Outcome {
        /** The helper is filling a ring the app has mapped; frames now arrive through the pipeline. */
        data class Streaming(
            val displayWidth: Int,
            val displayHeight: Int,
            val side: Int,
            /** Where that square sits in the display: the helper crops it, and the app maps boxes back through it. */
            val regionX: Int,
            val regionY: Int,
        ) : Outcome

        /**
         * The route is not usable. [reason] is shown to the player, because falling back to MediaProjection without
         * saying why would look like the setting does nothing.
         */
        data class Unavailable(val reason: String) : Outcome
    }

    private var helper: HelperProcess? = null
    private var ringFile: File? = null

    /**
     * Starts the helper as root and connects the native side to its ring. Blocks for a few seconds, so call it off
     * the main thread. Returns [Outcome.Unavailable] — never throws — when root is refused, the program is missing,
     * or the display cannot be read.
     */
    fun start(timeoutMs: Int, modelInputPx: Int, zoneRadiusPx: Float): Outcome {
        stop()
        if (!RootShell.requestRoot(ROOT_PROMPT_SECONDS)) {
            return Outcome.Unavailable(context.getString(R.string.root_no_root))
        }
        val program = File(context.applicationInfo.nativeLibraryDir, HELPER_FILE)
        if (!program.exists()) {
            return Outcome.Unavailable(context.getString(R.string.root_helper_missing, program.path))
        }

        // The square the helper must crop is the one computeRoi() would have chosen: the detection zone's diameter
        // in display pixels, kept between the model's input size and 1.75 times it, centred on the screen. The helper
        // is given the two numbers and does the same arithmetic, so the app and the helper cannot disagree about
        // where the square is — and the settings' detection radius actually reaches the capture.
        //
        // The ring file is made for the largest square that arithmetic can produce, so whatever the helper picks
        // fits: a file that turned out to be too small would fail the start rather than shrink the square silently.
        val sideMax = (modelInputPx * MAX_SQUARE_PER_MODEL).roundToInt() and 1.inv()
        val ring = File(context.filesDir, RING_FILE)
        ringFile = ring
        val prepared = NativeBridge.rootCapturePrepare(ring.path, sideMax)
        if (prepared.isNotEmpty()) {
            Log.w(TAG, "The capture ring could not be made: $prepared")
            ringFile = null
            return Outcome.Unavailable(prepared)
        }

        val command = buildList {
            add(program.path)
            add("--ring")
            add(ring.path)
            add("--side-max")
            add(sideMax.toString())
            add("--model-size")
            add(modelInputPx.toString())
            add("--zone-radius")
            add(zoneRadiusPx.roundToInt().toString())
            add("--max-fps")
            add(MAX_CAPTURE_FPS.toString())
            if (BuildConfig.DEBUG) add("--verbose")
        }

        val process = try {
            RootShell.start(command)
        } catch (e: Exception) {
            Log.w(TAG, "Could not start the capture helper: ${e.message}")
            NativeBridge.rootCaptureStop()
            ringFile = null
            return Outcome.Unavailable(context.getString(R.string.root_helper_failed, e.message ?: e.javaClass.simpleName))
        }
        val running = HelperProcess(process)
        helper = running

        // "listening 384x384 at 200 500 1080x2400": the square, and where it sits. The socket name is gone with the
        // socket: the helper already knows the file, because the app told it.
        val announcement = running.awaitLine(LISTENING, timeoutMs.toLong())
        if (announcement == null) {
            val log = running.log()
            Log.w(TAG, "The capture helper did not announce a ring: $log")
            stop()
            return Outcome.Unavailable(
                context.getString(R.string.root_helper_silent) + if (log.isNotBlank()) "\n$log" else ""
            )
        }
        val side = announcement.groupValues[1].toIntOrNull() ?: 0
        if (side <= 0) {
            stop()
            return Outcome.Unavailable(context.getString(R.string.root_unusable, announcement.value))
        }
        val regionX = announcement.groupValues[3].toIntOrNull() ?: 0
        val regionY = announcement.groupValues[4].toIntOrNull() ?: 0
        val displayWidth = announcement.groupValues[5].toIntOrNull() ?: 0
        val displayHeight = announcement.groupValues[6].toIntOrNull() ?: 0

        val failure = NativeBridge.rootCaptureStart(
            regionX, regionY, side, displayWidth, displayHeight, timeoutMs,
        )
        if (failure.isNotEmpty()) {
            val log = running.log()
            Log.w(TAG, "The app could not read the capture ring: $failure")
            stop()
            return Outcome.Unavailable(failure + if (log.isNotBlank()) "\n$log" else "")
        }

        Log.i(TAG, "Root capture streaming a $side px square at ($regionX,$regionY) of ${displayWidth}x$displayHeight")
        return Outcome.Streaming(
            displayWidth = displayWidth,
            displayHeight = displayHeight,
            side = side,
            regionX = regionX,
            regionY = regionY,
        )
    }

    /** Stops the native side, then the helper. Safe to call when nothing is running. */
    fun stop() {
        NativeBridge.rootCaptureStop()
        helper?.stop()
        helper = null
        // The ring file is the app's own; leaving it behind would waste a few megabytes of internal storage.
        ringFile?.delete()
        ringFile = null
    }

    /** Frames taken since the last start, and frames the helper replaced first. */
    fun stats(): Pair<Long, Long> {
        val values = NativeBridge.rootCaptureStats()
        return (values.getOrNull(0) ?: 0L) to (values.getOrNull(1) ?: 0L)
    }

    private companion object {
        const val TAG = "RootCapture"

        /** The capture helper, named like a library so the package manager unpacks it where root can run it. */
        const val HELPER_FILE = "libaimcapture.so"

        /** The ring file, in the app's own files directory, so root can open it and nothing else can find it. */
        const val RING_FILE = "capture-ring"

        /** The largest square the helper may choose, as a multiple of the model input; matches kMaxRoiToModelRatio. */
        const val MAX_SQUARE_PER_MODEL = 1.75f

        /**
         * The most frames a second the helper reads the display.
         *
         * This used to be 12, on the reasoning that `screencap` costs a process per frame and twelve is about what a
         * phone sustains through that. That reasoning no longer applies: the helper streams through
         * `screenrecord --raw-frames` and starts no process per frame, so the ceiling is the compositor and the read,
         * not a `fork`. Left at twelve, the number was not a limit on what the phone could do — it was the limit on
         * what this route was allowed to do, and it is why the root route read as "higher ceiling, lower throughput".
         *
         * Sixty is a cap, not a promise: the helper publishes whatever it can produce and the ring's `dropped`
         * counter says how much of it the app did not reach. A phone that cannot do sixty simply produces fewer
         * frames, which costs nothing — the detector takes the newest and the aim loop is built to run on the newest.
         * The real ceiling is the display's refresh rate, and it is not this app's business to ask for more.
         */
        const val MAX_CAPTURE_FPS = 60

        /** How long the superuser prompt may take before the player is assumed to have said no. */
        const val ROOT_PROMPT_SECONDS = 20L

        /**
         * "listening <side>x<side> at <x> <y> <displayW>x<displayH>" — the line the helper writes once the ring is
         * being filled. The square comes first because that is what the app needs; the rest is for the log and the
         * readout.
         */
        val LISTENING = Regex("""listening\s+(\d+)x(\d+)\s+at\s+(-?\d+)\s+(-?\d+)(?:\s+(\d+)x(\d+))?""")
    }
}
