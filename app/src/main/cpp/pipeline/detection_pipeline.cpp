#include "detection_pipeline.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>

#include "../detector/backend_timing.h"
#include "../utils/logger.h"

namespace aimbuddy {

namespace {

/// How long the pipeline thread waits for a frame before checking whether it should stop.
constexpr std::chrono::milliseconds kFrameWait{50};

/**
 * How long the CPU thread waits for the network to finish a frame before giving up on it.
 *
 * Generous on purpose. It is not a latency budget — the frame is abandoned, not the run — it is the point past which
 * something is wrong enough that waiting longer is pointless: a driver that hung, or a phone that has ended the
 * thread. A slow phone's ordinary inference is well under this, and the single-threaded path had no bound at all.
 */
constexpr std::chrono::milliseconds kStageWait{2000};

/// Weight of the newest sample in the smoothed statistics (about the last 20 samples).
constexpr float kStatsSmoothing = 0.05f;

/// The camera is looked at on a frame at least this long after the last one it was looked at on. That is 30 times a second:
/// often enough that the newest reading is never more than a frame or two old when a box is drawn, and cheap enough
/// not to take much from the game.
constexpr int64_t kCameraLookIntervalNs = 30'000'000;

/// How often debug builds print the statistics to the log.
constexpr int64_t kStatsLogIntervalNs = 5'000'000'000;

/// No result for this long means the screen is not changing (the capture delivers a frame only when it does): the
/// rate is shown as 0 then, not the last one, and the average starts again with the next results.
constexpr int64_t kIdleAfterNs = 1'000'000'000;

/// With a colour to look for there is no model to say how large the region should be: it is sized as for a model this big.
constexpr int kColourModelSize = 256;

/// The score a patch of the colour is given, and the detection confidence the tracker works with for it. The score
/// does not vary: a patch that has the colour and the shape of a person is as certain as it gets.
constexpr float kColourScore = 0.9f;
constexpr float kColourConfidence = 0.5f;

/// Learning looks at the square of pixels this far from the place the player tapped, each way: a thin outline a
/// finger's width from where it landed is in it, and not so much round it that the scenery outweighs the outline.
constexpr int kPickHalfPx = 5;

/// A patch of the colour is never counted shorter than this, whatever the minimum height set in screen pixels comes to in the region.
constexpr int kLeastPatchHeightPx = 8;

#ifdef AIMBUDDY_DEBUG_HOOKS
/// A test scene is shown on screen about this long after it is drawn, and no more than this many are kept.
constexpr int64_t kSyntheticScreenLatencyNs = 8'000'000;
constexpr size_t kSyntheticBacklog = 16;

/// Rows reserved for a motion trace: a couple of minutes of frames.
constexpr size_t kMotionTraceReserve = 8000;
#endif

int64_t steadyNowNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

/// Blends a new sample into a smoothed value; the first sample is taken as is.
float smooth(float current, float sample) {
    return current <= 0.0f ? sample : current + (sample - current) * kStatsSmoothing;
}

}  // namespace

DetectionPipeline::DetectionPipeline() {
    capture_.setFrameObserver([this](const RoiFrame& frame) { measureCameraMotion(frame); });
}

bool DetectionPipeline::loadModel(const ModelFiles& files, const ModelProfile& profile) {
    if (isRunning()) {
        LOGE("Cannot load a model while the pipeline is running");
        return false;
    }
    // The old model goes first, so two are never held in memory at once.
    detector_.reset();
    std::unique_ptr<Detector> detector = makeDetector(files.format);
    if (detector == nullptr || !detector->load(files, profile)) {
        return false;
    }
    detector_ = std::move(detector);
    profile_ = detector_->profile();
    if (!detectsByColour()) {
        capture_.setModelSize(detector_->inputSize());
    }
    return true;
}

void DetectionPipeline::setColourDetection(bool on) {
    if (isRunning()) {
        LOGE("Cannot change what finds the targets while running");
        return;
    }
    colourMode_.store(on, std::memory_order_release);
    if (on) {
        profile_ = ModelProfile::defaultsFor(1);   // a patch of the colour is one enemy body
        capture_.setModelSize(kColourModelSize);
    } else if (detector_ != nullptr) {
        profile_ = detector_->profile();
        capture_.setModelSize(detector_->inputSize());
    }
}

void DetectionPipeline::setColourTarget(const ColourTarget& target) {
    std::lock_guard<std::mutex> lock(colourMutex_);
    colourTarget_ = target;
}

void DetectionPipeline::start() {
    if (isRunning() || !canStart()) {
        return;
    }
    capture_.mailbox().reopen();
    tracker_.reset();
    {
        std::lock_guard<std::mutex> lock(motionMutex_);
        sceneMotion_.reset();
        lastFrameNs_ = 0;
    }
    lastBatchNs_ = 0;
    {
        // The staging queues start empty; a frame left in one by a run that ended is not this run's.
        std::lock_guard<std::mutex> lock(stageMutex_);
        toInferFilled_ = false;
        fromInferFilled_ = false;
        inferenceStop_ = false;
        stagesOverlap_.store(false, std::memory_order_relaxed);
    }
    splitFrames_.store(0, std::memory_order_relaxed);
    wholeFrames_.store(0, std::memory_order_relaxed);
    running_.store(true, std::memory_order_release);
    worker_ = std::thread([this] { run(); });
}

void DetectionPipeline::stop() {
    if (!running_.exchange(false, std::memory_order_acq_rel) && !worker_.joinable()) {
        return;
    }
    capture_.mailbox().close();
    // The network thread first: the CPU thread may be waiting for it to hand a slot back, so telling the network
    // thread to stop and joining the CPU thread in that order would be a deadlock. The network thread is told to
    // end after the frame it is on, and the CPU thread is woken by its own stop flag.
    {
        std::lock_guard<std::mutex> lock(stageMutex_);
        inferenceStop_ = true;
    }
    stageReady_.notify_all();
    stageDone_.notify_all();
    if (inferenceWorker_.joinable()) {
        inferenceWorker_.join();
    }
    if (worker_.joinable()) {
        worker_.join();
    }
    {
        std::lock_guard<std::mutex> lock(stageMutex_);
        toInferFilled_ = false;
        fromInferFilled_ = false;
        inferenceStop_ = false;
        stagesOverlap_.store(false, std::memory_order_relaxed);
    }
}

void DetectionPipeline::forgetScene() {
    tracker_.reset();
    std::lock_guard<std::mutex> lock(motionMutex_);
    sceneMotion_.reset();
    lastFrameNs_ = 0;
}

void DetectionPipeline::applyConfidenceIfChanged(float& applied) {
    const float requested = confidence_.load(std::memory_order_relaxed);
    if (std::fabs(requested - applied) < 1e-4f) {
        return;
    }
    const TrackerConfig config = TrackerConfig::forConfidence(requested);
    tracker_.setConfig(config);
    detector_->setMinScore(config.lowScore);
    applied = requested;
}

/**
 * Measures how the picture slid since the last frame it was looked at on, 30 times a second at
 * most. This runs on the capture thread, for frames the detector never sees as well: a box found
 * in a frame is drawn well over a tenth of a second later, and the camera must be known up to
 * that moment, not only up to the picture the box was found in. The enemies being followed move
 * by themselves, so they are left out: a large one crossing the middle of the view would otherwise
 * be taken for the camera turning.
 */
void DetectionPipeline::measureCameraMotion(const RoiFrame& frame) {
#ifdef AIMBUDDY_DEBUG_HOOKS
    dumpFrameIfAsked(frame);
#endif
    if (cameraMotion_ == nullptr) {
        return;
    }
    std::lock_guard<std::mutex> lock(motionMutex_);
    const float limit = maxRate_.load(std::memory_order_relaxed);
    const int64_t intervalNs = std::max(kCameraLookIntervalNs, limit > 0.0f ? static_cast<int64_t>(1e9f / limit) : int64_t{0});
    // A frame stamped no later than the last one looked at cannot be placed after it: after a stall one frame takes
    // the time it arrived and the next its own, earlier time. The next newer frame is compared with the last one looked
    // at, so no slide is lost.
    if (lastFrameNs_ > 0 && (frame.captureTimeNs <= lastFrameNs_ || frame.captureTimeNs - lastFrameNs_ < intervalNs)) {
        return;
    }
    const int64_t lookStartNs = steadyNowNs();

    // Where the targets are in this frame, in pixels of the region the odometry is given.
    MovingBox movers[kMaxTracks];
    int moverCount = 0;
    TrackView views[kMaxTracks];
    const int viewCount = tracker_.snapshot(frame.captureTimeNs, views, kMaxTracks, true);
    const float captureOfScreen = 1.0f / frame.geometry.screenPerCapture();
    for (int i = 0; i < viewCount; ++i) {
        const TrackView& view = views[i];
        const float left = (view.centerX - view.width * 0.5f) * captureOfScreen - static_cast<float>(frame.roi.x);
        const float top = (view.centerY - view.height * 0.5f) * captureOfScreen - static_cast<float>(frame.roi.y);
        movers[moverCount++] = {left, top, left + view.width * captureOfScreen, top + view.height * captureOfScreen};
    }
    const GlobalShift shift = sceneMotion_.push(frame.rgba.data(), frame.roi.side, frame.roi.side * 4, movers, moverCount);
    if (lastFrameNs_ > 0) {
        // The measurement is in capture pixels; everything else works in screen pixels.
        const float scale = frame.geometry.screenPerCapture();
        cameraMotion_->addMeasurement(lastFrameNs_, frame.captureTimeNs, shift.dx * scale, shift.dy * scale, shift.quality);
#ifdef AIMBUDDY_DEBUG_HOOKS
        if (tracingMotion_.load(std::memory_order_acquire)) {
            std::lock_guard<std::mutex> lock(motionTraceMutex_);
            MotionRow row;
            row.fromNs = lastFrameNs_;
            row.toNs = frame.captureTimeNs;
            row.dx = shift.dx * scale;
            row.dy = shift.dy * scale;
            row.quality = shift.quality;
            row.movers = moverCount;
            const float toGrid = static_cast<float>(GlobalMotionEstimator::kGrid) / static_cast<float>(frame.roi.side);
            for (int i = 0; i < moverCount && i < kTracedMovers; ++i) {
                row.boxes[i] = {movers[i].left * toGrid, movers[i].top * toGrid, movers[i].right * toGrid, movers[i].bottom * toGrid};
            }
            row.grey = sceneMotion_.lastGrey();
            motionTrace_.push_back(row);
        }
#endif
        slideSum_ += std::hypot(shift.dx, shift.dy) * scale;
        qualitySum_ += shift.quality;
        const float lookMs = static_cast<float>(steadyNowNs() - lookStartNs) * 1e-6f;
        lookMsSum_ += lookMs;
        lookMsMax_ = std::max(lookMsMax_, lookMs);
        ++slideFrames_;
    }
    lastFrameNs_ = frame.captureTimeNs;
    trackLockedTargetInPicture(frame);
}

/**
 * Keeps the locked target's box on it between detections, by looking at the picture.
 *
 * Runs on the capture thread for every frame, including the ones the detector never sees. What it corrects is the gap
 * between two detections: the filter carries a target forward at its last measured speed, and a target that reverses,
 * stops or accelerates does something else. Measured against a simulation, that gap is 19 to 56 px over one 62 ms
 * interval at the speeds this game runs at, and a distant body is 40 px tall.
 *
 * It is deliberately narrow. Only the target the assist is following is tracked — a template for every box would cost
 * the same work again for targets nothing is aiming at — and the correction is passed to the filter as a hint with a
 * large variance, never as an observation. A short tracker that locked onto the wrong patch can then bend the box a
 * little; it cannot drag it away from where the detector says the target is.
 */
void DetectionPipeline::trackLockedTargetInPicture(const RoiFrame& frame) {
    const int lockedId = lockedTrackId_.load(std::memory_order_relaxed);
    if (lockedId < 0 || frame.rgba.empty() || frame.roi.side <= 0) {
        shortTracker_.clear();
        return;
    }
    // Where the target is in the capture image, and where the filter says it will be in this frame.
    TrackView views[kMaxTracks];
    const int count = tracker_.snapshot(frame.captureTimeNs, views, kMaxTracks, true);
    const TrackView* locked = nullptr;
    for (int i = 0; i < count; ++i) {
        if (views[i].id == lockedId) {
            locked = &views[i];
            break;
        }
    }
    if (locked == nullptr) {
        shortTracker_.clear();
        return;
    }
    // Everything here is in capture pixels; the tracker's views are in screen pixels.
    const float captureOfScreen = 1.0f / frame.geometry.screenPerCapture();
    const float offsetX = static_cast<float>(frame.roi.x);
    const float offsetY = static_cast<float>(frame.roi.y);
    const ShortBox box{(locked->centerX - locked->width * 0.5f) * captureOfScreen - offsetX,
                       (locked->centerY - locked->height * 0.5f) * captureOfScreen - offsetY,
                       locked->width * captureOfScreen, locked->height * captureOfScreen};

    if (!shortTracker_.hasTarget()) {
        // First frame with a lock: take the template from what the detector has already placed.
        shortTracker_.setTarget(frame.rgba.data(), frame.roi.side, box);
        return;
    }
    // The filter already moved the box to this frame's instant, so the prediction is that it has not moved further.
    const ShortTracker::Result found = shortTracker_.match(frame.rgba.data(), frame.roi.side, 0.0f, 0.0f);
    if (!found.found) {
        // Nothing convincing in the picture. Re-take the template from the filter's own position, which keeps the
        // template following the target through a bad patch instead of holding one that no longer exists.
        shortTracker_.setTarget(frame.rgba.data(), frame.roi.side, box);
        return;
    }
    // Back to screen pixels, and only a correction: the box the filter holds is already at this frame's instant.
    const float screenPerCapture = frame.geometry.screenPerCapture();
    tracker_.nudgeFromPicture(lockedId, found.dx * screenPerCapture, found.dy * screenPerCapture);
}

#ifdef AIMBUDDY_DEBUG_HOOKS
void DetectionPipeline::requestFrameDump(const std::string& path) {
    std::lock_guard<std::mutex> lock(dumpMutex_);
    dumpPath_ = path;
}

/// Writes the frame as a binary PPM (RGB, no alpha) if a dump was asked for, once.
void DetectionPipeline::dumpFrameIfAsked(const RoiFrame& frame) {
    std::string path;
    {
        std::lock_guard<std::mutex> lock(dumpMutex_);
        path.swap(dumpPath_);
    }
    if (path.empty()) {
        return;
    }
    FILE* file = std::fopen(path.c_str(), "wb");
    if (file == nullptr) {
        LOGE("Could not write the frame to %s", path.c_str());
        return;
    }
    const int side = frame.roi.side;
    std::fprintf(file, "P6\n%d %d\n255\n", side, side);
    std::vector<uint8_t> row(static_cast<size_t>(side) * 3);
    for (int y = 0; y < side; ++y) {
        const uint8_t* source = frame.rgba.data() + static_cast<size_t>(y) * side * 4;
        for (int x = 0; x < side; ++x) {
            row[x * 3] = source[x * 4];
            row[x * 3 + 1] = source[x * 4 + 1];
            row[x * 3 + 2] = source[x * 4 + 2];
        }
        std::fwrite(row.data(), 1, row.size(), file);
    }
    std::fclose(file);
    LOGI("Wrote the %dx%d frame to %s", side, side, path.c_str());
}

void DetectionPipeline::feedSynthetic(const Detection* detections, int count, int64_t sceneNs) {
    std::lock_guard<std::mutex> lock(syntheticMutex_);
    synthetic_.emplace_back();
    SyntheticScene& scene = synthetic_.back();
    scene.sceneNs = sceneNs;
    scene.count = std::min(count, kMaxDetections);
    std::copy(detections, detections + scene.count, scene.detections);
    while (synthetic_.size() > kSyntheticBacklog) {
        synthetic_.pop_front();
    }
}

void DetectionPipeline::startMotionTrace() {
    std::lock_guard<std::mutex> lock(motionTraceMutex_);
    motionTrace_.clear();
    motionTrace_.reserve(kMotionTraceReserve);
    tracingMotion_.store(true, std::memory_order_release);
}

bool DetectionPipeline::writeMotionTrace(const std::string& path) {
    tracingMotion_.store(false, std::memory_order_release);
    std::lock_guard<std::mutex> lock(motionTraceMutex_);
    FILE* file = std::fopen(path.c_str(), "w");
    if (file == nullptr) {
        return false;
    }
    std::fprintf(file, "from_ns,to_ns,dx,dy,quality,movers\n");
    for (const MotionRow& row : motionTrace_) {
        std::fprintf(file, "%lld,%lld,%.3f,%.3f,%.3f,%d\n", static_cast<long long>(row.fromNs), static_cast<long long>(row.toNs),
                     row.dx, row.dy, row.quality, row.movers);
    }
    std::fclose(file);

    // The pictures: for each row the time it ends at, then its values.
    FILE* pictures = std::fopen((path + ".grey").c_str(), "wb");
    if (pictures != nullptr) {
        for (const MotionRow& row : motionTrace_) {
            std::fwrite(&row.toNs, sizeof(row.toNs), 1, pictures);
            std::fwrite(row.grey.data(), sizeof(float), row.grey.size(), pictures);
            const int kept = std::min(row.movers, kTracedMovers);
            std::fwrite(&kept, sizeof(kept), 1, pictures);
            std::fwrite(row.boxes.data(), sizeof(MovingBox), static_cast<size_t>(kept), pictures);
        }
        std::fclose(pictures);
    }
    motionTrace_.clear();
    return true;
}

bool DetectionPipeline::detectSynthetic(const RoiFrame& frame, DetectionBatch& batch) {
    // The frame shows the scene as it was drawn a moment before it was composed: take the newest
    // scene at least that old, like a detector that looked at this very frame.
    SyntheticScene scene;
    bool found = false;
    {
        std::lock_guard<std::mutex> lock(syntheticMutex_);
        while (!synthetic_.empty() && synthetic_.front().sceneNs <= frame.captureTimeNs - kSyntheticScreenLatencyNs) {
            scene = synthetic_.front();
            synthetic_.pop_front();
            found = true;
        }
    }
    if (!found) {
        return false;
    }
    const float scale = frame.geometry.screenPerCapture();
    batch.scanned.left = static_cast<float>(frame.roi.x) * scale;
    batch.scanned.top = static_cast<float>(frame.roi.y) * scale;
    batch.scanned.right = static_cast<float>(frame.roi.x + frame.roi.side) * scale;
    batch.scanned.bottom = static_cast<float>(frame.roi.y + frame.roi.side) * scale;
    batch.count = 0;
    for (int i = 0; i < scene.count; ++i) {
        const Detection& d = scene.detections[i];
        if (batch.scanned.contains(d.x + d.width * 0.5f, d.y + d.height * 0.5f)) {
            batch.detections[batch.count++] = d;
        }
    }
    batch.captureNs = frame.captureTimeNs;
    batch.inferenceMs = 0.0f;
    return true;
}
#endif

/// Finds the patches of the learned colour that could be players, and reports them as the model would.
bool DetectionPipeline::detectByColour(const RoiFrame& frame, DetectionBatch& batch) {
    const int side = frame.roi.side;
    if (side <= 0 || frame.rgba.size() < static_cast<size_t>(side) * static_cast<size_t>(side) * 4) {
        return false;
    }
    const auto start = std::chrono::steady_clock::now();
    ColourTarget target;
    {
        std::lock_guard<std::mutex> lock(colourMutex_);
        target = colourTarget_;
    }
    const float screenPerCapture = frame.geometry.screenPerCapture();
    batch.count = 0;
    if (target.learned) {
        BlobFilter filter;
        filter.minHeightPx = std::max(kLeastPatchHeightPx, static_cast<int>(std::lround(target.minHeightScreenPx / screenPerCapture)));
        ColourBlob blobs[ColourBlobFinder::kMaxBlobs];
        const int found = colourFinder_.find(frame.rgba.data(), side, side * 4, target.range, filter, blobs, ColourBlobFinder::kMaxBlobs);
        for (int i = 0; i < found && batch.count < kMaxDetections; ++i) {
            const ColourBlob& blob = blobs[i];
            Detection detection;
            detection.x = static_cast<float>(frame.roi.x + blob.left) * screenPerCapture;
            detection.y = static_cast<float>(frame.roi.y + blob.top) * screenPerCapture;
            detection.width = static_cast<float>(blob.width()) * screenPerCapture;
            detection.height = static_cast<float>(blob.height()) * screenPerCapture;
            detection.score = kColourScore;
            detection.classId = 0;
            // A patch that reaches the edge of the region goes on beyond it: its box is cut off there.
            detection.clipFlags = static_cast<uint8_t>((blob.left <= 0 ? kClipLeft : 0) | (blob.right >= side ? kClipRight : 0) |
                                                       (blob.top <= 0 ? kClipTop : 0) | (blob.bottom >= side ? kClipBottom : 0));
            batch.detections[batch.count++] = detection;
        }
    }
    batch.scanned.left = static_cast<float>(frame.roi.x) * screenPerCapture;
    batch.scanned.top = static_cast<float>(frame.roi.y) * screenPerCapture;
    batch.scanned.right = static_cast<float>(frame.roi.x + frame.roi.side) * screenPerCapture;
    batch.scanned.bottom = static_cast<float>(frame.roi.y + frame.roi.side) * screenPerCapture;
    batch.captureNs = frame.captureTimeNs;
    batch.inferenceMs = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - start).count();
    return true;
}

/// Takes the most vivid colour round the place the player tapped as the one to look for.
void DetectionPipeline::learnColourFrom(const RoiFrame& frame) {
    const int side = frame.roi.side;
    ColourRange range;
    {
        std::lock_guard<std::mutex> lock(colourMutex_);
        range = colourTarget_.range;   // keeps the player's tolerance
    }
    // The tap is in display pixels; the frame is the region of the capture image the detector reads.
    const float screenPerCapture = frame.geometry.screenPerCapture();
    const int pickX = static_cast<int>(std::lround(pickX_.load(std::memory_order_relaxed) / screenPerCapture)) - frame.roi.x;
    const int pickY = static_cast<int>(std::lround(pickY_.load(std::memory_order_relaxed) / screenPerCapture)) - frame.roi.y;
    const bool inside = pickX >= 0 && pickY >= 0 && pickX < side && pickY < side;
    const bool found = inside && frame.rgba.size() >= static_cast<size_t>(side) * static_cast<size_t>(side) * 4 &&
                       learnColour(frame.rgba.data(), side, side * 4, pickX, pickY, kPickHalfPx, &range);
    if (found) {
        LOGI("Learned the colour: hue %.0f, saturation from %.2f, brightness from %.2f", range.hueDegrees, range.minSaturation,
             range.minValue);
    } else {
        LOGI("No vivid colour where the player tapped (%s)", inside ? "it is dull" : "outside the region");
    }
    if (colourSink_) {
        colourSink_(found, range);
    }
    learningResult_.store(static_cast<int>(found ? ColourLearning::kLearned : ColourLearning::kNotFound), std::memory_order_release);
}

void DetectionPipeline::recordStats(const DetectionBatch& batch, int64_t finishedNs) {
    inferenceMs_.store(smooth(inferenceMs_.load(std::memory_order_relaxed), batch.inferenceMs),
                       std::memory_order_relaxed);
    const float ageMs = static_cast<float>(finishedNs - batch.captureNs) * 1e-6f;
    frameAgeMs_.store(smooth(frameAgeMs_.load(std::memory_order_relaxed), ageMs), std::memory_order_relaxed);
    const int64_t previousNs = lastBatchNs_.load(std::memory_order_relaxed);
    if (previousNs > 0 && finishedNs > previousNs) {
        if (finishedNs - previousNs > kIdleAfterNs) {
            detectionsPerSecond_.store(0.0f, std::memory_order_relaxed);   // the rate over a pause says nothing about now
        } else {
            const float perSecond = 1e9f / static_cast<float>(finishedNs - previousNs);
            detectionsPerSecond_.store(smooth(detectionsPerSecond_.load(std::memory_order_relaxed), perSecond),
                                       std::memory_order_relaxed);
        }
    }
    lastBatchNs_.store(finishedNs, std::memory_order_relaxed);

    if (finishedNs - lastLogNs_ >= kStatsLogIntervalNs) {
        const Stats snapshot = stats();
        // Where the delay goes, split into the two things it can be.
        //
        // `frame age` is capture-to-result and says nothing about *which* half is slow: a 190 ms age with a 30 ms
        // inference means the frames are arriving 160 ms apart, and a 190 ms age with a 180 ms inference means the
        // capture is fine and the network is the whole problem. The two are logged apart so that question is answered
        // by the log rather than guessed at — the earlier rounds on this route optimised the capture while the
        // number that mattered was the inference, and there was nothing in the log to say so.
        const float arrivalGapMs = detectionsPerSecond_.load(std::memory_order_relaxed) > 0.0f
                                       ? 1000.0f / detectionsPerSecond_.load(std::memory_order_relaxed)
                                       : 0.0f;
        const float waitingMs = snapshot.frameAgeMs - snapshot.inferenceMs;
        LOGI("Pipeline: %.1f detections/s (%.1f ms apart), inference %.1f ms, frame age %.1f ms "
             "(%.1f ms waiting for a frame), %llu frames replaced, %s, %s",
             snapshot.detectionsPerSecond, arrivalGapMs, snapshot.inferenceMs, snapshot.frameAgeMs, waitingMs,
             static_cast<unsigned long long>(snapshot.replacedFrames), snapshot.backend,
             stagesOverlap_.load(std::memory_order_relaxed)
                 ? "CPU and network overlapped"
                 : "one thread (no overlap on this path)");
        float bestScore = 0.0f;
        for (int i = 0; i < batch.count; ++i) {
            bestScore = std::max(bestScore, batch.detections[i].score);
        }
        LOGI("Last frame: %d detections, best score %.2f", batch.count, bestScore);
        if (cameraMotion_ != nullptr) {
            float slidePx = 0.0f;
            float quality = 0.0f;
            float lookMs = 0.0f;
            float worstLookMs = 0.0f;
            int frames = 0;
            {
                std::lock_guard<std::mutex> lock(motionMutex_);
                frames = slideFrames_;
                slidePx = frames > 0 ? slideSum_ / static_cast<float>(frames) : 0.0f;
                quality = frames > 0 ? qualitySum_ / static_cast<float>(frames) : 0.0f;
                lookMs = frames > 0 ? lookMsSum_ / static_cast<float>(frames) : 0.0f;
                worstLookMs = lookMsMax_;
                slideSum_ = 0.0f;
                qualitySum_ = 0.0f;
                lookMsSum_ = 0.0f;
                lookMsMax_ = 0.0f;
                slideFrames_ = 0;
            }
            if (frames > 0) {
                const CameraResponse response = cameraMotion_->response();
                LOGI("Camera: scene slid %.1f px a look on average (measurement quality %.2f, %d looks, %.1f ms each, %.1f ms at most); response gain %.2f/%.2f, delay %.0f ms, confidence %.2f",
                     slidePx, quality, frames, lookMs, worstLookMs, response.gainX, response.gainY, response.delayS * 1000.0f,
                     cameraMotion_->confidence());
            }
        }
        lastLogNs_ = finishedNs;
    }
}

void DetectionPipeline::run() {
    LOGI("Detection pipeline started");
    // Pins this thread to the fast cores and times the CPU against the GPU. It runs here, not at
    // load time, because the thread that does it is the one that gets pinned. A stop does not have
    // to wait for the timing to end: it takes seconds on a slow phone.
    const bool byColourMode = detectsByColour();
    if (byColourMode) {
        backend_.store("Colour", std::memory_order_relaxed);
    } else {
        detector_->chooseBackend([this] { return !running_.load(std::memory_order_acquire); });
        backend_.store(detector_->backendName(), std::memory_order_relaxed);
        // Stored once here, beside the backend: the note is a fixed property of the session, not something that changes
        // frame to frame, and the string it points at lives as long as the detector does.
        backendNote_.store(detector_->backendNote(), std::memory_order_relaxed);
    }

    // The network gets a thread of its own, so the CPU can prepare the next frame and decode the last one while it
    // runs. It is started after chooseBackend() on purpose: that call pins the calling thread to the fast cores and
    // picks the processor, and both are properties of the thread that will run the inferences. Starting it before
    // would put every inference on a thread that was never pinned and never timed.
    if (!byColourMode && running_.load(std::memory_order_acquire)) {
        {
            std::lock_guard<std::mutex> lock(stageMutex_);
            inferenceStop_ = false;
        }
        inferenceWorker_ = std::thread([this] { inferenceLoop(); });
        stagesOverlap_.store(true, std::memory_order_relaxed);
        LOGI("The network runs on its own thread: the CPU prepares and decodes while it works");
    }

    DetectionBatch batch;
    float appliedConfidence = -1.0f;
    // The slot the network is working on, or -1 when it is idle. With two slots, the other one is always free at the
    // moment a frame is prepared: one frame is in the network and the other is either being filled or being decoded.
    int inFlight = -1;
    while (running_.load(std::memory_order_acquire)) {
        RoiFrame* frame = capture_.mailbox().waitForLatest(kFrameWait);
        if (frame == nullptr) {
            continue;
        }
        if (!thinner_.accept(frame->captureTimeNs)) {
            capture_.mailbox().endRead();   // the phone asked for fewer detections: this frame is left out
            continue;
        }
        const bool byColour = detectsByColour();
        if (byColour) {
            if (appliedConfidence != kColourConfidence) {
                tracker_.setConfig(TrackerConfig::forConfidence(kColourConfidence));   // the player's confidence is for the model
                appliedConfidence = kColourConfidence;
            }
            if (learnRequested_.exchange(false, std::memory_order_acq_rel)) {
                learnColourFrom(*frame);
            }
        } else {
            applyConfidenceIfChanged(appliedConfidence);
        }

        // One frame the whole way on this thread, when there is no network thread to overlap with: a colour, a test
        // scene, or a detector whose second thread could not be started.
        const bool split = stagesOverlap_.load(std::memory_order_relaxed) && !byColour
#ifdef AIMBUDDY_DEBUG_HOOKS
                           && !syntheticMode_.load(std::memory_order_acquire)
#endif
            ;
        if (!split) {
#ifdef AIMBUDDY_DEBUG_HOOKS
            const bool detected = syntheticMode_.load(std::memory_order_acquire)
                                      ? detectSynthetic(*frame, batch)
                                      : (byColour ? detectByColour(*frame, batch) : detectWhole(*frame, batch));
#else
            const bool detected = byColour ? detectByColour(*frame, batch) : detectWhole(*frame, batch);
#endif
            wholeFrames_.fetch_add(1, std::memory_order_relaxed);
            capture_.mailbox().endRead();  // the pixels are consumed; let the capture thread reuse the slot
            if (!detected) {
                continue;
            }
            finishBatch(batch);
            continue;
        }

        // The split path. Prepare into the slot the network is not using — that copy is the last time the captured
        // pixels are touched, so the capture slot is released right after it, earlier than before.
        const int slot = inFlight == 0 ? 1 : 0;
        const bool prepared = detector_->prepare(slot, *frame);
        capture_.mailbox().endRead();
        if (!prepared) {
            continue;
        }

        if (inFlight >= 0) {
            // Wait for the answer that is already being computed, then hand the freshly prepared frame over *before*
            // decoding it. That order is the whole point: the decode of the last frame runs on this thread while the
            // network works on the next one, instead of the two taking turns.
            const bool finished = waitForInference(inFlight);
            if (!running_.load(std::memory_order_acquire)) {
                break;
            }
            handToInference(slot);
            splitFrames_.fetch_add(1, std::memory_order_relaxed);
            if (finished && detector_->decode(inFlight, batch)) {
                finishBatch(batch);
            }
            inFlight = slot;
        } else {
            handToInference(slot);
            splitFrames_.fetch_add(1, std::memory_order_relaxed);
            inFlight = slot;
        }
    }
    // A frame still in the network when the run ends has nobody to decode it: the loop is over.
    LOGI("Detection pipeline stopped (%llu frames split across the CPU and the network thread, %llu run whole)",
         static_cast<unsigned long long>(splitFrames_.load(std::memory_order_relaxed)),
         static_cast<unsigned long long>(wholeFrames_.load(std::memory_order_relaxed)));
}

bool DetectionPipeline::detectWhole(const RoiFrame& frame, DetectionBatch& batch) {
    // The three steps back to back on this thread, for the cases where a second thread would only add handovers.
    return detector_ != nullptr && detector_->detect(frame, batch);
}

void DetectionPipeline::handToInference(int slot) {
    {
        std::lock_guard<std::mutex> lock(stageMutex_);
        toInfer_.slot = slot;
        toInfer_.ok = false;
        toInferFilled_ = true;
    }
    stageReady_.notify_one();
}

bool DetectionPipeline::waitForInference(int slot) {
    std::unique_lock<std::mutex> lock(stageMutex_);
    // The wait ends on an answer or on a stop, and on nothing else.
    //
    // It is deliberately not abandoned on a timeout. The slot being waited for belongs to the network thread, which
    // is still writing it; preparing the next frame into it or decoding it from here would read and write the same
    // pixels at the same time, and the result would be boxes that move on their own. A frame given up on is cheap;
    // a slot used by two threads is not. So a timeout is only a thing to say in the log — after which the wait
    // carries on, and `stop()` is what ends it. The old single-threaded path had no bound at all, so this is not a
    // regression: it is the same unbounded wait, with a complaint when it takes too long.
    bool complained = false;
    while (true) {
        const bool answered = stageDone_.wait_for(lock, kStageWait, [this] {
            return fromInferFilled_ || !running_.load(std::memory_order_acquire);
        });
        if (fromInferFilled_) {
            break;
        }
        if (!running_.load(std::memory_order_acquire)) {
            return false;
        }
        if (!answered && !complained) {
            complained = true;
            LOGW("The network has been running slot %d for over %lld ms; waiting for it rather than reusing its slot",
                 slot, static_cast<long long>(kStageWait.count()));
        }
    }
    const int finishedSlot = fromInfer_.slot;
    const bool ok = fromInfer_.ok;
    fromInferFilled_ = false;
    lock.unlock();
    // A result for another slot than the one being waited on is not expected: the handover is one frame at a time.
    if (finishedSlot != slot) {
        LOGW("The network finished slot %d while slot %d was waited on", finishedSlot, slot);
        return false;
    }
    return ok;
}

void DetectionPipeline::inferenceLoop() {
    // The same binding the CPU thread took in chooseBackend(): a thread started afterwards does not inherit it on
    // every platform, and an inference that lands on a little core is several times slower for no reason.
    pinToFastCores();
    LOGI("The network thread is running");
    while (true) {
        int slot = 0;
        {
            std::unique_lock<std::mutex> lock(stageMutex_);
            stageReady_.wait(lock, [this] { return toInferFilled_ || inferenceStop_; });
            if (inferenceStop_) {
                break;
            }
            slot = toInfer_.slot;
            toInferFilled_ = false;
        }
        const bool ok = detector_ != nullptr && detector_->infer(slot);
        {
            std::lock_guard<std::mutex> lock(stageMutex_);
            fromInfer_.slot = slot;
            fromInfer_.ok = ok;
            fromInferFilled_ = true;
        }
        stageDone_.notify_one();
    }
    LOGI("The network thread stopped");
}

void DetectionPipeline::finishBatch(DetectionBatch& batch) {
    const int64_t arrivedNs = steadyNowNs();
    tracker_.update(batch.detections, batch.count, batch.captureNs, &batch.scanned, arrivedNs);
    if (observer_) {
        observer_(batch);
    }
    recordStats(batch, arrivedNs);
}

DetectionPipeline::Stats DetectionPipeline::stats() const {
    Stats stats;
    stats.inferenceMs = inferenceMs_.load(std::memory_order_relaxed);
    stats.frameAgeMs = frameAgeMs_.load(std::memory_order_relaxed);
    const int64_t lastNs = lastBatchNs_.load(std::memory_order_relaxed);
    const bool idle = lastNs > 0 && steadyNowNs() - lastNs > kIdleAfterNs;
    stats.detectionsPerSecond = idle ? 0.0f : detectionsPerSecond_.load(std::memory_order_relaxed);
    stats.replacedFrames = capture_.mailbox().overwrittenCount();
    stats.backend = backend_.load(std::memory_order_relaxed);
    stats.backendNote = backendNote_.load(std::memory_order_relaxed);
    return stats;
}

}  // namespace aimbuddy