#ifndef AIMBUDDY_CAPTURE_ROOT_CAPTURE_H
#define AIMBUDDY_CAPTURE_ROOT_CAPTURE_H

#include <atomic>
#include <cstdint>
#include <string>
#include <thread>
#include <vector>

#include "frame_ring.h"
#include "screen_source.h"

namespace aimbuddy {

/**
 * The root capture helper: reads the display as root and keeps a shared-memory ring full of the detector's square.
 *
 * Why it exists. MediaProjection is the only supported way for an app to see the screen, and it is slow in a way the
 * app cannot fix: the system composites a second copy of the display into a virtual display the app owns, and every
 * frame crosses from the compositor into the app's `ImageReader` before the app copies its region out. The app pays
 * for a full-screen second copy it then throws almost all of away. With root, the region can be cropped before it is
 * ever handed over, and the read goes straight to the compositor rather than through a virtual display — so what the
 * app receives is one small square that is already the size the model wants.
 *
 * How the two sides meet. The *app* creates the ring file, in its own files directory, and passes its path on this
 * program's command line. The helper opens that file as root and formats the ring inside it. There is no socket and
 * no descriptor passing: a socket from a root process to an ordinary app is exactly what SELinux forbids — an
 * `untrusted_app` may not `connectto` the `su` domain — and the first version of this helper did pass its ring over
 * one, which is why the root route never worked on a phone with SELinux enforcing. A file the app owns is reachable
 * from root without any policy exception, because root may open anything.
 *
 * What it does per frame: read the display, crop the detector's square out of it, copy the square into a free slot of
 * the ring, publish the slot. The app maps the same file and takes the newest slot.
 *
 * Threading: one capture thread, which is the only writer of the ring.
 */
class RootCapture {
public:
    /// Where the detector's square sits, in display pixels, and how big it is.
    struct Region {
        int x = 0;
        int y = 0;
        int side = 0;
    };

    struct Options {
        /// The ring file the app created. Required: the helper formats the ring inside it.
        std::string ringPath;
        /// Where the display is read from. Empty uses `/system/bin/screencap`.
        std::string screencapPath = "/system/bin/screencap";
        /// Where the streaming reader is started from. Empty uses `/system/bin/screenrecord`.
        std::string screenrecordPath = "/system/bin/screenrecord";
        /**
         * Whether to try the streaming route before the per-picture one.
         *
         * On by default, because it is the faster route by a wide margin: one process for the whole run instead of one
         * per frame. It needs a pseudo-terminal, since `screenrecord --raw-frames` configures its output as a terminal
         * and refuses a pipe; that is what `ScreenrecordSource` gives it. The first frame is bounded by `poll()` and
         * checked for a header, so a phone where any of this does not hold falls back to `screencap` with a reason
         * rather than starting a run that never produces a picture.
         */
        bool useStreaming = true;
        /// The detector's square in display pixels; zero means the largest centred square the display allows.
        Region region;
        /// The largest side the app's ring file has room for. The chosen square is never wider than this.
        int sideMax = 0;
        /// The network's input size, which sets the smallest useful square (see computeRoi in core/geometry.h).
        int modelSize = 384;
        /// The player's detection-zone radius, in display pixels, which sets the square's size.
        float zoneRadiusPx = 200.0f;
        /**
         * Whether the stream may be recorded smaller than the display.
         *
         * On by default, because `screenrecord` pays a `glReadPixels` of the whole recorded surface per frame. But a
         * size that is not the display's also makes SurfaceFlinger scale every frame into the virtual display, and on
         * some phones that costs more than it saves — so it can be turned off, and the two are worth measuring rather
         * than assuming. `--no-scaled-record` is the command-line form.
         */
        bool allowScaledRecord = true;
        /// Most frames a second to publish. Zero publishes every frame read.
        float maxFps = 0.0f;
        /// Print each step to standard error.
        bool verbose = false;
    };

    RootCapture() = default;
    ~RootCapture() { stop(); }
    RootCapture(const RootCapture&) = delete;
    RootCapture& operator=(const RootCapture&) = delete;

    /**
     * Opens the display, maps the app's ring file, formats the ring inside it and starts the capture thread.
     *
     * Returns false with `reason` set when the display cannot be read, the file cannot be opened, or the ring does
     * not fit the file the app made.
     */
    bool start(const Options& options, std::string* reason);

    /// Stops the capture thread, unmaps the ring and closes everything. Safe to call more than once.
    void stop();

    /// True once the ring is being filled.
    bool isRunning() const { return running_.load(std::memory_order_acquire); }

    /// Frames read from the display and published to the ring.
    uint64_t framesPublished() const { return published_.load(std::memory_order_relaxed); }

    /// Frames the app did not reach before the writer replaced them.
    uint64_t framesDropped() const { return dropped_.load(std::memory_order_relaxed); }

    /// What the display is being read with, for the log: "screencap 1440x3200" and the like.
    std::string sourceDescription() const { return sourceDescription_; }

    /// The region being cropped, in display pixels.
    Region region() const { return region_; }

    /// The display being read, in pixels.
    int displayWidth() const { return source_ != nullptr ? source_->width() : 0; }
    int displayHeight() const { return source_ != nullptr ? source_->height() : 0; }

private:
    void captureLoop();

    Options options_;
    ScreenSource* source_ = nullptr;
    std::string sourceDescription_;
    Region region_;
    int ringFd_ = -1;
    void* mapping_ = nullptr;
    size_t mappingBytes_ = 0;
    std::thread worker_;
    std::atomic<bool> running_{false};
    std::atomic<bool> stopRequested_{false};
    std::atomic<uint64_t> published_{0};
    std::atomic<uint64_t> dropped_{0};
};

}  // namespace aimbuddy

#endif  // AIMBUDDY_CAPTURE_ROOT_CAPTURE_H
