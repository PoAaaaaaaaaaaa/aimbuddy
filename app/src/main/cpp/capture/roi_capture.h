#ifndef AIMBUDDY_CAPTURE_ROI_CAPTURE_H
#define AIMBUDDY_CAPTURE_ROI_CAPTURE_H

#include <android/hardware_buffer.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <vector>

#include "../core/frame_mailbox.h"
#include "../core/geometry.h"

namespace aimbuddy {

/// The centre region of one captured frame, copied out of the capture buffer.
struct RoiFrame {
    std::vector<uint8_t> rgba;  ///< Tightly packed RGBA, side * side * 4 bytes.
    RoiRect roi;                ///< Where the region sits in the capture image.
    CaptureGeometry geometry;   ///< Grid sizes in effect when the frame was taken.
    int64_t captureTimeNs = 0;  ///< When the frame was on screen (steady clock).
};

/**
 * Copies the detector's region out of each captured frame and publishes it.
 *
 * The capture buffer belongs to the ImageReader and is recycled the moment the Kotlin
 * callback returns, so the pixels are copied synchronously instead of being queued by
 * reference. Only the region the detector needs is touched, a few hundred kilobytes
 * per frame instead of the whole screen.
 */
class RoiCapture {
public:
    /// Called on the capture thread with every frame, once it is filled in and published: the detector is already at work on it. It must only read the frame.
    using FrameObserver = std::function<void(const RoiFrame&)>;

    /// Sets the grid sizes. Call before frames arrive (capture stopped).
    void configure(const CaptureGeometry& geometry);

    /// Sets who is told about every frame. Call before frames arrive (capture stopped).
    void setFrameObserver(FrameObserver observer) { observer_ = std::move(observer); }

    /// Updates only the screen grid, for when the overlay surface changes size.
    void setScreenSize(int width, int height);

    /// Sets the detection-zone radius in screen pixels; takes effect on the next frame.
    void setZoneRadius(float screenPx) { zoneRadius_.store(screenPx, std::memory_order_relaxed); }

    /// Sets the width and height of the network input, which sets the smallest useful region.
    void setModelSize(int pixels) { modelSize_.store(pixels, std::memory_order_relaxed); }

    /// The region currently being copied, in capture pixels.
    RoiRect currentRoi() const;

    /// The grid sizes currently in effect.
    CaptureGeometry geometry() const;

    /// Copies the region out of `buffer` and publishes it. Returns false if the frame was skipped.
    bool ingest(AHardwareBuffer* buffer, int64_t imageTimestampNs);

    /**
     * Publishes a region that is already the detector's square, straight from ordinary memory.
     *
     * This is the root capture path: a helper process reads the display, crops the region itself and hands the
     * pixels over through shared memory, so there is no AHardwareBuffer to lock and no capture-side scaling left
     * to do. `pixels` is `side * side * 4` bytes of tightly packed RGBA, which is exactly what the model reads.
     * Returns false if the size is not the region's or the frame is unusable.
     */
    bool ingestRegion(const uint8_t* pixels, int side, int64_t captureTimeNs, const RoiRect& roi,
                      const CaptureGeometry& geometry);

    /// Wakes the pipeline as soon as pixels are published, before the optional image observer runs.
    /// Set only while capture is stopped. The callback must not block or consume the frame.
    void setFrameReadyCallback(std::function<void()> callback) { frameReady_ = std::move(callback); }

    LatestMailbox<RoiFrame>& mailbox() { return mailbox_; }
    const LatestMailbox<RoiFrame>& mailbox() const { return mailbox_; }

private:
    /// Publishes `frame`, which the caller has filled in, and tells the observer. Shared by both ingest paths.
    bool publishFrame(RoiFrame& frame);

    mutable std::mutex geometryMutex_;
    CaptureGeometry geometry_;
    std::atomic<float> zoneRadius_{200.0f};
    std::atomic<int> modelSize_{256};
    LatestMailbox<RoiFrame> mailbox_;
    FrameObserver observer_;
    std::function<void()> frameReady_;
    bool loggedBadFormat_ = false;
};

}  // namespace aimbuddy

#endif  // AIMBUDDY_CAPTURE_ROI_CAPTURE_H
