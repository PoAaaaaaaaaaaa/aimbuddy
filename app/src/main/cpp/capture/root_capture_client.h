#ifndef AIMBUDDY_CAPTURE_ROOT_CAPTURE_CLIENT_H
#define AIMBUDDY_CAPTURE_ROOT_CAPTURE_CLIENT_H

#include <sys/types.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <thread>
#include <vector>

#include "frame_ring.h"

namespace aimbuddy {

/**
 * The app's end of the root capture helper: makes the ring file the helper fills, maps it, and turns each new frame
 * into a detector frame.
 *
 * This replaces nothing by itself — [CaptureSession] still drives MediaProjection when the root route is not in use.
 * What it gives the pipeline is the same thing the MediaProjection path gives it: a square of pixels, its place on
 * the screen, and when it was on screen. Which of the two is feeding the pipeline is the app's choice, made once
 * when the assist starts, and the pipeline cannot tell the difference.
 *
 * The ring is a file, not a socket and not a `memfd`. That is the point of this design: the file lives in the app's
 * own files directory, so the app owns its SELinux label, and the root helper opens it as root, which needs no policy
 * exception at all. The first version passed a `memfd` descriptor over an abstract Unix socket, which SELinux
 * forbids — an `untrusted_app` cannot `connectto` the `su` domain — so the connect failed before a single frame was
 * ever exchanged, on every phone with SELinux enforcing.
 *
 * The thread here does one job: wait for the newest ring slot, copy it into the capture object's mailbox, release
 * the slot. The copy is the only per-frame cost on the app side, and it is `side * side * 4` bytes — the same copy
 * the MediaProjection path already makes out of the locked hardware buffer.
 */
class RootCaptureClient {
public:
    RootCaptureClient() = default;
    ~RootCaptureClient() { stop(); }
    RootCaptureClient(const RootCaptureClient&) = delete;
    RootCaptureClient& operator=(const RootCaptureClient&) = delete;

    /// What came of arranging the ring.
    struct Outcome {
        bool ready = false;
        /// Why not, in words the app can show.
        std::string reason;
        /// The side of the square the ring has room for, which the helper must not exceed.
        int side = 0;
        /// Where the ring file is, which the helper is told on its command line.
        std::string ringPath;
    };

    /**
     * Creates the ring file at `path`, sized for `slots` slots of `side` by `side` pixels, and maps it.
     *
     * The helper formats the ring inside it once it has chosen the region, so this only has to make the file big
     * enough and leave it mapped. The file is created if it is not there and truncated if it is: a stale one from an
     * earlier run would otherwise be read as a ring the helper never wrote.
     */
    Outcome prepare(const std::string& path, int side, int slots = 3);

    /// Starts the thread that copies frames out of the ring. Does nothing unless [prepare] succeeded.
    void start();

    /// Stops the copy thread and unmaps the ring. Safe to call when it was never started.
    void stop();

    bool isRunning() const { return running_.load(std::memory_order_acquire); }

    /// Frames copied out of the ring since [start].
    uint64_t framesTaken() const { return taken_.load(std::memory_order_relaxed); }

    /// Frames the helper replaced before this side reached them.
    uint64_t framesDropped() const { return dropped_.load(std::memory_order_relaxed); }

    /**
     * How long the helper took to obtain the newest frame's pixels, in milliseconds.
     *
     * The one number that separates a slow capture from a slow detector. Read from the ring's header, which the
     * helper writes every frame; zero before the helper has published one.
     */
    float grabMs() const;

    /// The side of the square every frame holds, in pixels; 0 before the helper has formatted the ring.
    int side() const { return side_; }

    /// Where the square sits in the display and how big the display is, as the helper cropped it. Zero until it has.
    int regionX() const { return regionX_; }
    int regionY() const { return regionY_; }
    int displayWidth() const { return displayWidth_; }
    int displayHeight() const { return displayHeight_; }

    /**
     * Waits until the helper has formatted the ring, for at most `timeoutMs`, and reads the region out of it.
     * Returns false when the helper never got that far.
     */
    bool awaitFormatted(int timeoutMs);

    /**
     * Called on the copy thread with each frame, before the slot is released: the pixels are only valid during the
     * call. `captureNs` is the helper's stamp, on CLOCK_MONOTONIC.
     */
    using FrameSink = std::function<void(const uint8_t* rgba, int side, int64_t captureNs)>;
    void setFrameSink(FrameSink sink) { sink_ = std::move(sink); }

private:
    void copyLoop();
    /// Reads the region and the display size out of the ring's header, once the helper has written them.
    bool readHeader();

    int fd_ = -1;
    void* mapping_ = nullptr;
    size_t mappingBytes_ = 0;
    int side_ = 0;
    int regionX_ = 0;
    int regionY_ = 0;
    int displayWidth_ = 0;
    int displayHeight_ = 0;
    std::thread worker_;
    std::atomic<bool> running_{false};
    std::atomic<bool> stopRequested_{false};
    std::atomic<uint64_t> taken_{0};
    std::atomic<uint64_t> dropped_{0};
    FrameSink sink_;
};

}  // namespace aimbuddy

#endif  // AIMBUDDY_CAPTURE_ROOT_CAPTURE_CLIENT_H
