#include "root_capture.h"

#include <fcntl.h>
#include <sys/mman.h>
#include <time.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstring>

namespace aimbuddy {

namespace {

/// How many slots the ring has. Three is what the in-process mailbox uses, for the same reason: one being written,
/// one waiting, one being read, and no lock between the two processes.
constexpr int kRingSlots = 3;

/**
 * The smallest share of the display the stream may be recorded at.
 *
 * A guard against a nonsense setting rather than a real limit: at 0.2 a 1600x2560 display still records 320x512,
 * which is more than enough for any square a model of this size reads. See the note where the scale is worked out.
 */
constexpr float kLeastRecordScale = 0.2f;

/**
 * How much smaller than the display the stream must be recorded for the saving to be worth the resampling.
 *
 * Below this the recorded area is at most 56% of the display's, so the `glReadPixels` and the per-pixel reduction
 * fall by nearly half; above it the difference is small enough that the two resamplings the smaller recording costs
 * would damage the picture for a few percent. See where the scale is chosen in [start].
 */
constexpr float kScaledRecordWorthBelow = 0.75f;

/// Nanoseconds on CLOCK_MONOTONIC, the clock the frames are stamped with.
int64_t monotonicNs() {
    timespec now{};
    clock_gettime(CLOCK_MONOTONIC, &now);
    return static_cast<int64_t>(now.tv_sec) * 1'000'000'000 + now.tv_nsec;
}

void logLine(bool verbose, const char* format, ...) {
    if (!verbose) {
        return;
    }
    va_list arguments;
    va_start(arguments, format);
    std::vfprintf(stderr, format, arguments);
    std::fputc('\n', stderr);
    va_end(arguments);
}

/**
 * The square to crop, from the detection zone and the model's input size.
 *
 * The same arithmetic `computeRoi()` does in the app, done here so the two cannot disagree about where the square is.
 * It runs before the stream is opened — the recording's size is derived from the square — and again afterwards, which
 * costs nothing and keeps one code path.
 */
void computeRegion(int displayWidth, int displayHeight, RootCapture::Region* region, const RootCapture::Options& options) {
    const int shortEdge = std::min(displayWidth, displayHeight);
    int maxSide = std::min(static_cast<int>(static_cast<float>(options.modelSize) * 1.75f), shortEdge);
    // The app's file was made for a particular side; a larger square would not fit the slots it allocated.
    if (options.sideMax > 0) {
        maxSide = std::min(maxSide, options.sideMax);
    }
    const int minSide = std::min(options.modelSize, maxSide);
    // One display pixel is one capture pixel on this route, so the zone's diameter is already in the right unit.
    int side = static_cast<int>(2.0f * options.zoneRadiusPx + 0.5f);
    side = std::max(minSide, std::min(side, maxSide));
    side &= ~1;   // even, so the centre lands on a pixel boundary, exactly as computeRoi does
    region->side = side;
    region->x = std::max(0, (displayWidth - side) / 2);
    region->y = std::max(0, (displayHeight - side) / 2);
}

}  // namespace

bool RootCapture::start(const Options& options, std::string* reason) {
    stop();
    options_ = options;

    if (options_.ringPath.empty()) {
        if (reason != nullptr) {
            *reason = "No ring file was given";
        }
        return false;
    }

    // The streaming source first, because it is the faster one by a wide margin: `screenrecord` is started once and
    // writes frames for as long as it runs, where `screencap` costs a process per picture. It has to be told the
    // display's size, which is learned by asking `screencap` for one picture — that single picture is the whole of
    // the streaming route's start-up cost, and it is paid once per run rather than once per frame.
    source_ = nullptr;
    if (options_.useStreaming) {
        const std::string screencap = options_.screencapPath.empty() ? "/system/bin/screencap"
                                                                    : options_.screencapPath;
        int probeWidth = 0;
        int probeHeight = 0;
        std::string probeWhy;
        ScreenSource* probe = ScreenSource::openWithScreencap(screencap, &probeWhy);
        if (probe != nullptr) {
            probeWidth = probe->width();
            probeHeight = probe->height();
            delete probe;
        }
        if (probeWidth > 0 && probeHeight > 0) {
            // The square has to be known before the stream is opened, because how small the recording may be made is
            // derived from it: the square must arrive at the network with at least the pixels the network reads.
            Region planned = options_.region;
            if (planned.side <= 0) {
                computeRegion(probeWidth, probeHeight, &planned, options_);
            }
            // How small the recording may be made.
            //
            // `screenrecord` costs a `glReadPixels` of the whole recorded surface per frame plus a per-pixel
            // reduction, all proportional to the recorded area — that is the dominant cost of this route, and it is
            // paid on a display that is mostly not the square the detector looks at. Recording smaller is therefore
            // the largest saving available, and the limit on how small is the square: it must still arrive with at
            // least as many pixels as the network reads, or the detector is fed an upscaled guess.
            //
            // The square is `regionSide` display pixels and the network wants `modelSize`. Recording at a scale of
            // `modelSize / regionSide` makes the square arrive at exactly the network's size — the point past which
            // more pixels buy nothing. It is capped at 1 (never record larger than the display) and floored so a
            // pathological setting cannot ask for a 4-pixel picture.
            const int recordWidth = probeWidth;
            const int recordHeight = probeHeight;
            int scaledWidth = recordWidth;
            int scaledHeight = recordHeight;
            if (options_.allowScaledRecord && planned.side > 0 && options_.modelSize > 0) {
                const float wanted = static_cast<float>(options_.modelSize) /
                                     static_cast<float>(planned.side);
                // Only when the saving is worth what it costs the picture.
                //
                // Recording smaller means the square is resampled twice: SurfaceFlinger scales the display into the
                // virtual display, and this side then scales the square back up to the size the caller asked for. At
                // a 4% difference — which is what the defaults give, 400 px against a 384 px input — that is two
                // resamplings, one of them nearest-neighbour, to save 8% of a readback. The picture is damaged and
                // nothing is gained: the detector then resizes the result to the network's input anyway, so the
                // detail lost on the way up never comes back. A model fed a picture that went through that is a model
                // that does not find what it should, which is exactly the "it stopped recognising anything" this was
                // found from.
                //
                // The threshold is where the saving stops being noise: below three-quarters the recorded area is
                // halved or better, and then the trade is worth making.
                if (wanted < kScaledRecordWorthBelow) {
                    const float scale = std::max(wanted, kLeastRecordScale);
                    // Even sizes, because `screenrecord` floors its own output to even and the mapping has to agree.
                    scaledWidth = std::max(2, (static_cast<int>(static_cast<float>(probeWidth) * scale)) & ~1);
                    scaledHeight = std::max(2, (static_cast<int>(static_cast<float>(probeHeight) * scale)) & ~1);
                }
            }
            std::string streamWhy;
            source_ = ScreenSource::openWithScreenrecord(options_.screenrecordPath, probeWidth, probeHeight,
                                                         scaledWidth, scaledHeight, &streamWhy);
            if (source_ == nullptr && scaledWidth != probeWidth) {
                // A phone whose screenrecord refuses a size it was given still gets the full-size stream.
                logLine(options_.verbose, "streaming at %dx%d refused (%s), trying the display's own size",
                        scaledWidth, scaledHeight, streamWhy.c_str());
                streamWhy.clear();
                source_ = ScreenSource::openWithScreenrecord(options_.screenrecordPath, probeWidth, probeHeight,
                                                             &streamWhy);
            }
            if (source_ == nullptr) {
                logLine(options_.verbose, "streaming capture unavailable (%s), falling back to screencap",
                        streamWhy.c_str());
            }
        }
    }
    if (source_ == nullptr) {
        source_ = options_.screencapPath.empty() ? ScreenSource::open(reason)
                                                 : ScreenSource::openWithScreencap(options_.screencapPath, reason);
    }
    if (source_ == nullptr) {
        return false;
    }
    sourceDescription_ = source_->describe();
    logLine(options_.verbose, "capture source: %s", sourceDescription_.c_str());

    const int displayWidth = source_->displayWidth();
    const int displayHeight = source_->displayHeight();

    // The region: what the app asked for, or the square computeRoi() would have chosen — the detection zone's
    // diameter in display pixels, kept between the model's input size and 1.75 times it, centred on the screen.
    // Doing the same arithmetic here is what keeps the app and the helper from disagreeing about where the square is.
    // It was worked out before the source was opened, because how small the stream may be recorded depends on the
    // square's size; this call re-derives it against the size actually reported, which is the same number.
    region_ = options_.region;
    if (region_.side <= 0) {
        computeRegion(displayWidth, displayHeight, &region_, options_);
    }
    if (region_.side <= 0 || region_.x < 0 || region_.y < 0 ||
        region_.x + region_.side > displayWidth || region_.y + region_.side > displayHeight) {
        if (reason != nullptr) {
            *reason = "The region the app asked for does not fit the display";
        }
        stop();
        return false;
    }
    region_.side &= ~1;   // even, so the centre lands on a pixel boundary, as the app's own computeRoi does
    logLine(options_.verbose, "region: %dx%d at (%d,%d) of %dx%d", region_.side, region_.side, region_.x, region_.y,
            displayWidth, displayHeight);

    // The ring lives in the file the app made. Opening it here is the whole handshake: root may open any file, so
    // nothing about SELinux has to be arranged for this to work, and no descriptor has to cross a socket.
    mappingBytes_ = RingWriter::bytesFor(kRingSlots, region_.side);
    ringFd_ = ::open(options_.ringPath.c_str(), O_RDWR | O_CLOEXEC);
    if (ringFd_ < 0) {
        if (reason != nullptr) {
            *reason = "Could not open the capture ring at " + options_.ringPath + ": " + std::strerror(errno);
        }
        stop();
        return false;
    }
    struct stat info {};
    if (::fstat(ringFd_, &info) != 0 || static_cast<size_t>(info.st_size) < mappingBytes_) {
        if (reason != nullptr) {
            char text[192];
            std::snprintf(text, sizeof(text),
                          "The capture ring is %lld bytes but a %d px square needs %zu",
                          static_cast<long long>(info.st_size), region_.side, mappingBytes_);
            *reason = text;
        }
        stop();
        return false;
    }
    mapping_ = ::mmap(nullptr, mappingBytes_, PROT_READ | PROT_WRITE, MAP_SHARED, ringFd_, 0);
    if (mapping_ == MAP_FAILED) {
        mapping_ = nullptr;
        if (reason != nullptr) {
            *reason = std::string("mmap: ") + std::strerror(errno);
        }
        stop();
        return false;
    }
    RingWriter formatter;
    if (!formatter.format(mapping_, mappingBytes_, kRingSlots, region_.side, region_.x, region_.y, displayWidth,
                          displayHeight)) {
        if (reason != nullptr) {
            *reason = "The ring could not be formatted";
        }
        stop();
        return false;
    }
    logLine(options_.verbose, "ring: %d slots of %d px, %.2f MB in %s", kRingSlots, region_.side,
            mappingBytes_ / 1048576.0, options_.ringPath.c_str());

    // The ring is filled from now on, so a frame is already there when the app maps it.
    stopRequested_.store(false, std::memory_order_release);
    running_.store(true, std::memory_order_release);
    worker_ = std::thread([this] { captureLoop(); });
    return true;
}

void RootCapture::captureLoop() {
    // The header is already formatted, with the region in it, before the app maps it. Formatting it again here would
    // wipe those fields and leave the app guessing where the square came from.
    RingWriter writer;
    if (!writer.adopt(mapping_, mappingBytes_)) {
        running_.store(false, std::memory_order_release);
        return;
    }

    const int64_t periodNs = options_.maxFps > 0.0f ? static_cast<int64_t>(1e9f / options_.maxFps) : 0;
    int64_t nextNs = 0;
    int64_t loggedAt = 0;
    uint64_t loggedFrames = 0;
    // Where the time goes, so an optimisation can be aimed at the part that costs it. `grab` is everything the
    // source does — fork, exec, the compositor read, the pipe — and the rest is the ring's own work.
    int64_t grabNsTotal = 0;
    int64_t publishNsTotal = 0;
    int64_t windowStartNs = 0;

    while (!stopRequested_.load(std::memory_order_acquire)) {
        int64_t captureNs = 0;
        // The square is read straight into the ring's slot. Asking the source for the rows it covers means the
        // display above and below is never copied: the old path read the whole display into a buffer, then copied
        // the square out of it, which is two passes over ten megabytes for the few hundred kilobytes the detector
        // looks at. The slot has to be picked before the read now, because that is where the pixels go.
        const int64_t grabStartNs = monotonicNs();
        uint8_t* slot = writer.beginFrame(0);
        if (slot == nullptr) {
            // Every slot is still in use by the app: this frame is dropped rather than written over one it is reading.
            // A slow reader costs updates, never a torn picture — and a dropped frame is not a reason to stop, so this
            // waits a moment and tries the next one instead of ending the run.
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            continue;
        }
        if (!source_->grabSquare(region_.x, region_.y, region_.side, slot, &captureNs)) {
            // A frame that could not be read is not fatal: the display may be turning, or the child may have been
            // refused. Sleep a frame's worth so a broken read does not spin the CPU of a root process.
            std::this_thread::sleep_for(std::chrono::milliseconds(8));
            continue;
        }
        if (periodNs > 0 && captureNs < nextNs) {
            continue;   // over the frame rate the app asked for
        }
        if (periodNs > 0) {
            nextNs = captureNs + periodNs;
        }

        // The slot was written in place, so publishing is all that is left. The stamp goes in here because the frame
        // had to be named before it was read: beginFrame takes the time the picture was taken, and the source only
        // knows that once it has the picture.
        const int64_t grabDoneNs = monotonicNs();
        // Published so the app can tell the capture's cost from the detector's without reading a log that has rolled.
        writer.setGrabNs(grabDoneNs - grabStartNs);
        writer.publish(captureNs);
        published_.store(writer.publishedCount(), std::memory_order_relaxed);
        dropped_.store(writer.droppedCount(), std::memory_order_relaxed);
        const int64_t publishDoneNs = monotonicNs();
        grabNsTotal += grabDoneNs - grabStartNs;
        publishNsTotal += publishDoneNs - grabDoneNs;
        if (windowStartNs == 0) {
            windowStartNs = grabStartNs;
        }

        if (options_.verbose) {
            if (loggedAt == 0) {
                loggedAt = captureNs;
                loggedFrames = writer.publishedCount();
            } else if (captureNs - loggedAt >= 1'000'000'000) {
                const uint64_t now = writer.publishedCount();
                const uint64_t frames = now - loggedFrames;
                const double windowS = static_cast<double>(captureNs - loggedAt) * 1e-9;
                logLine(true, "%.1f frames/s, %.1f ms a frame (grab %.1f, publish %.1f), %llu dropped",
                        static_cast<double>(frames) / windowS,
                        windowS * 1e3 / static_cast<double>(frames),
                        static_cast<double>(grabNsTotal) * 1e-6 / static_cast<double>(frames),
                        static_cast<double>(publishNsTotal) * 1e-6 / static_cast<double>(frames),
                        static_cast<unsigned long long>(writer.droppedCount()));
                grabNsTotal = 0;
                publishNsTotal = 0;
                loggedAt = captureNs;
                loggedFrames = now;
            }
        }
    }
    running_.store(false, std::memory_order_release);
}

void RootCapture::stop() {
    stopRequested_.store(true, std::memory_order_release);
    if (worker_.joinable()) {
        worker_.join();
    }
    running_.store(false, std::memory_order_release);
    if (mapping_ != nullptr) {
        ::munmap(mapping_, mappingBytes_);
        mapping_ = nullptr;
    }
    mappingBytes_ = 0;
    if (ringFd_ >= 0) {
        ::close(ringFd_);
        ringFd_ = -1;
    }
    delete source_;
    source_ = nullptr;
}

}  // namespace aimbuddy
