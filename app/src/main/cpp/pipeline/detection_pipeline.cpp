#include "detection_pipeline.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>

#include "../detector/backend_timing.h"
#include "../utils/logger.h"

namespace aimbuddy {

namespace {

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

float milliseconds(int64_t nanoseconds) {
    return static_cast<float>(std::max<int64_t>(0, nanoseconds)) * 1e-6f;
}

/// Blends a new sample into a smoothed value; the first sample is taken as is.
float smooth(float current, float sample) {
    return current <= 0.0f ? sample : current + (sample - current) * kStatsSmoothing;
}

}  // namespace

DetectionPipeline::DetectionPipeline() {
    capture_.setFrameObserver([this](const RoiFrame& frame) { measureCameraMotion(frame); });
    capture_.setFrameReadyCallback([this] {
        // The generation and condition variable share a mutex: a publication between the consumer's
        // nonblocking polls and its wait must never turn into a lost wakeup.
        {
            std::lock_guard<std::mutex> lock(stageMutex_);
            ++workGeneration_;
        }
        stageDone_.notify_one();
    });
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
        clearPictureTarget();
        lastFrameNs_ = 0;
    }
    lastBatchNs_ = 0;
    lastLogNs_ = 0;
    inferenceMs_.store(0.0f);
    frameAgeMs_.store(0.0f);
    detectionsPerSecond_.store(0.0f);
    captureWaitMs_.store(0.0f);
    preprocessMs_.store(0.0f);
    queueMs_.store(0.0f);
    resultWaitMs_.store(0.0f);
    decodeMs_.store(0.0f);
    trackingMs_.store(0.0f);
    observerMs_.store(0.0f);
    {
        // The staging queues start empty; a frame left in one by a run that ended is not this run's.
        std::lock_guard<std::mutex> lock(stageMutex_);
        toInferFilled_ = false;
        fromInferFilled_ = false;
        inferenceStop_ = false;
        backendReady_ = false;
        workGeneration_ = 0;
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
    // Only run() owns inferenceWorker_. First wake the CPU worker; it stops touching detector
    // storage before requesting inference-thread cleanup. Otherwise stop could destroy a GPU
    // delegate while prepare() or decode() is still accessing its engine on the CPU worker.
    stageDone_.notify_all();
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
    clearPictureTarget();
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
 * Measures how the picture slid since the last frame it was looked at on, at a fixed rate.
 * This runs on the capture thread, for frames the detector never sees as well: a box found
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
    const int64_t intervalNs = kCameraLookIntervalNs;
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
void DetectionPipeline::clearPictureTarget() {
    shortTracker_.clear();
    pictureTrackId_ = -1;
    pictureSeenNs_ = 0;
    pictureFrameNs_ = 0;
    pictureBox_ = ShortBox();
}

void DetectionPipeline::trackLockedTargetInPicture(const RoiFrame& frame) {
    const int lockedId = lockedTrackId_.load(std::memory_order_relaxed);
    const size_t required = frame.roi.side > 0
                                ? static_cast<size_t>(frame.roi.side) * frame.roi.side * 4
                                : 0;
    if (lockedId < 0 || required == 0 || frame.rgba.size() < required) {
        clearPictureTarget();
        return;
    }
    TrackView views[kMaxTracks];
    const int count = tracker_.snapshot(frame.captureTimeNs, views, kMaxTracks, true);
    const TrackView* locked = nullptr;
    for (int i = 0; i < count; ++i) {
        if (views[i].id == lockedId) {
            locked = &views[i];
            break;
        }
    }
    // An unobserved prediction is not a template source. A death or occlusion must not turn the
    // patch of background now occupying its box into another target to chase.
    if (locked == nullptr || locked->phase != TrackPhase::kTracked || locked->opacity < 0.6f ||
        locked->lastSeenNs > frame.captureTimeNs) {
        clearPictureTarget();
        return;
    }
    const float screenPerCapture = frame.geometry.screenPerCapture();
    if (!std::isfinite(screenPerCapture) || screenPerCapture <= 0.0f) {
        clearPictureTarget();
        return;
    }
    const float captureOfScreen = 1.0f / screenPerCapture;
    const ShortBox box{(locked->centerX - locked->width * 0.5f) * captureOfScreen - frame.roi.x,
                       (locked->centerY - locked->height * 0.5f) * captureOfScreen - frame.roi.y,
                       locked->width * captureOfScreen, locked->height * captureOfScreen};
    const bool sameGeometry = pictureRoi_.x == frame.roi.x && pictureRoi_.y == frame.roi.y &&
                              pictureRoi_.side == frame.roi.side &&
                              pictureGeometry_.captureWidth == frame.geometry.captureWidth &&
                              pictureGeometry_.captureHeight == frame.geometry.captureHeight &&
                              pictureGeometry_.screenWidth == frame.geometry.screenWidth &&
                              pictureGeometry_.screenHeight == frame.geometry.screenHeight;
    const bool freshDetection = pictureTrackId_ != lockedId || pictureSeenNs_ != locked->lastSeenNs;
    if (freshDetection) {
        // A new identity or real detection owns a new template. Never carry the old enemy's
        // appearance across a lock switch, nor keep an old template overriding a new box.
        clearPictureTarget();
        pictureTrackId_ = lockedId;
        pictureSeenNs_ = locked->lastSeenNs;
        pictureFrameNs_ = frame.captureTimeNs;
        pictureBox_ = box;
        pictureRoi_ = frame.roi;
        pictureGeometry_ = frame.geometry;
        shortTracker_.setTarget(frame.rgba.data(), frame.roi.side, box);
        return;
    }
    if (!sameGeometry) {
        // Retaking from an unobserved projection after the crop changes could learn background.
        // Keep the detection stamp so only a new detector observation can arm another template.
        shortTracker_.clear();
        return;
    }
    if (!shortTracker_.hasTarget() || frame.captureTimeNs <= pictureFrameNs_) {
        return;
    }
    // match() returns the residual around a prediction relative to the ORIGINAL template.
    // Passing zero repeatedly would add the whole old displacement to the track on every frame.
    const float predictedDx = box.centreX() - pictureBox_.centreX();
    const float predictedDy = box.centreY() - pictureBox_.centreY();
    const ShortTracker::Result found =
        shortTracker_.match(frame.rgba.data(), frame.roi.side, predictedDx, predictedDy);
    if (!found.found) {
        // Do not replace a failed match with whatever now occupies the old box. Wait for a
        // real detection to re-arm it, so a wall cannot become a self-sustaining target.
        shortTracker_.clear();
        return;
    }
    if (lockedTrackId_.load(std::memory_order_relaxed) == lockedId) {
        tracker_.nudgeFromPicture(lockedId, found.dx * screenPerCapture, found.dy * screenPerCapture,
                                 locked->lastSeenNs);
    }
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
    captureWaitMs_.store(smooth(captureWaitMs_.load(std::memory_order_relaxed), batch.captureWaitMs), std::memory_order_relaxed);
    preprocessMs_.store(smooth(preprocessMs_.load(std::memory_order_relaxed), batch.preprocessMs), std::memory_order_relaxed);
    queueMs_.store(smooth(queueMs_.load(std::memory_order_relaxed), batch.queueMs), std::memory_order_relaxed);
    resultWaitMs_.store(smooth(resultWaitMs_.load(std::memory_order_relaxed), batch.resultWaitMs), std::memory_order_relaxed);
    decodeMs_.store(smooth(decodeMs_.load(std::memory_order_relaxed), batch.decodeMs), std::memory_order_relaxed);
    trackingMs_.store(smooth(trackingMs_.load(std::memory_order_relaxed), batch.trackingMs), std::memory_order_relaxed);
    observerMs_.store(smooth(observerMs_.load(std::memory_order_relaxed), batch.observerMs), std::memory_order_relaxed);
    const float ageMs = milliseconds(finishedNs - batch.captureNs);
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
        const float arrivalGapMs = snapshot.detectionsPerSecond > 0.0f ? 1000.0f / snapshot.detectionsPerSecond : 0.0f;
        LOGI("Pipeline: %.1f detections/s (%.1f ms apart), inference %.2f ms, frame age %.2f ms, "
             "capture wait %.2f, prepare %.2f, input queue %.2f, result wait %.2f, decode %.2f, track %.2f, observer %.2f ms; "
             "%llu frames replaced, %s, %s",
             snapshot.detectionsPerSecond, arrivalGapMs, snapshot.inferenceMs, snapshot.frameAgeMs,
             snapshot.captureWaitMs, snapshot.preprocessMs, snapshot.queueMs, snapshot.resultWaitMs,
             snapshot.decodeMs, snapshot.trackingMs, snapshot.observerMs,
             static_cast<unsigned long long>(snapshot.replacedFrames), snapshot.backend,
             stagesOverlap_.load(std::memory_order_relaxed) ? "CPU and network overlapped" : "one thread");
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
    const bool byColourMode = detectsByColour();
    if (byColourMode) {
        backend_.store("Colour", std::memory_order_relaxed);
    } else if (running_.load(std::memory_order_acquire)) {
        // Selection, GPU delegate creation and invocation all use this SAME thread. Some GPU
        // backends own a thread-local EGL context and cannot migrate after chooseBackend().
        inferenceWorker_ = std::thread([this] { inferenceLoop(); });
        std::unique_lock<std::mutex> lock(stageMutex_);
        stageDone_.wait(lock, [this] { return backendReady_ || !running_.load(std::memory_order_acquire); });
        if (backendReady_ && running_.load(std::memory_order_acquire)) {
            stagesOverlap_.store(true, std::memory_order_relaxed);
        }
    }

    DetectionBatch batch;
    float appliedConfidence = -1.0f;
    int inFlight = -1;
    int pending = -1;
    while (running_.load(std::memory_order_acquire)) {
        uint64_t observedGeneration;
        {
            std::lock_guard<std::mutex> lock(stageMutex_);
            observedGeneration = workGeneration_;
        }

        // A completed answer has priority over more preparation. It is consumed even if capture
        // has stopped publishing. If another input is already ready, launch it before decoding.
        StagedFrame result;
        if (inFlight >= 0 && takeInference(result)) {
            const int completed = inFlight;
            inFlight = -1;
            if (pending >= 0) {
                handToInference(pending);
                inFlight = pending;
                pending = -1;
                splitFrames_.fetch_add(1, std::memory_order_relaxed);
            }
            const int64_t decodeStart = steadyNowNs();
            if (result.slot == completed && result.ok && detector_->decode(completed, batch)) {
                const FrameTiming& timing = frameTimings_[completed];
                batch.captureWaitMs = milliseconds(timing.prepareStartNs - batch.captureNs);
                batch.preprocessMs = milliseconds(timing.preparedNs - timing.prepareStartNs);
                batch.queueMs = milliseconds(timing.inferStartNs - timing.preparedNs);
                batch.resultWaitMs = milliseconds(decodeStart - timing.inferEndNs);
                batch.decodeMs = milliseconds(steadyNowNs() - decodeStart);
                finishBatch(batch);
            }
            continue;
        }

        // Never wait only for a camera frame while a network answer may arrive. Both sources
        // signal stageDone_ below. A single pending slot is refreshed with the newest frame,
        // rather than queuing old pictures behind a slow inference.
        RoiFrame* frame = capture_.mailbox().tryTakeLatest();
        if (frame != nullptr) {
            const bool byColour = detectsByColour();
            if (byColour) {
                if (appliedConfidence != kColourConfidence) {
                    tracker_.setConfig(TrackerConfig::forConfidence(kColourConfidence));
                    appliedConfidence = kColourConfidence;
                }
                if (learnRequested_.exchange(false, std::memory_order_acq_rel)) {
                    learnColourFrom(*frame);
                }
            } else {
                applyConfidenceIfChanged(appliedConfidence);
            }
            const bool split = stagesOverlap_.load(std::memory_order_relaxed) && !byColour
#ifdef AIMBUDDY_DEBUG_HOOKS
                               && !syntheticMode_.load(std::memory_order_acquire)
#endif
                ;
            if (!split) {
                batch = DetectionBatch{};
#ifdef AIMBUDDY_DEBUG_HOOKS
                const bool detected = syntheticMode_.load(std::memory_order_acquire)
                                          ? detectSynthetic(*frame, batch)
                                          : (byColour ? detectByColour(*frame, batch) : detectWhole(*frame, batch));
#else
                const bool detected = byColour ? detectByColour(*frame, batch) : detectWhole(*frame, batch);
#endif
                wholeFrames_.fetch_add(1, std::memory_order_relaxed);
                capture_.mailbox().endRead();
                if (detected) {
                    finishBatch(batch);
                }
                continue;
            }

            const int slot = pending >= 0 ? pending : (inFlight == 0 ? 1 : 0);
            pending = -1;  // if replacement preparation fails, do not submit its half-written input
            FrameTiming& timing = frameTimings_[slot];
            timing.prepareStartNs = steadyNowNs();
            const bool prepared = detector_->prepare(slot, *frame);
            timing.preparedNs = steadyNowNs();
            capture_.mailbox().endRead();
            if (prepared) {
                if (inFlight < 0) {
                    handToInference(slot);
                    inFlight = slot;
                    splitFrames_.fetch_add(1, std::memory_order_relaxed);
                } else {
                    pending = slot;
                }
            }
            continue;
        }

        std::unique_lock<std::mutex> lock(stageMutex_);
        stageDone_.wait(lock, [this, observedGeneration] {
            return workGeneration_ != observedGeneration || fromInferFilled_ ||
                   !running_.load(std::memory_order_acquire);
        });
    }
    {
        std::lock_guard<std::mutex> lock(stageMutex_);
        inferenceStop_ = true;
    }
    stageReady_.notify_all();
    if (inferenceWorker_.joinable()) {
        inferenceWorker_.join();
    }
    stagesOverlap_.store(false, std::memory_order_relaxed);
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

bool DetectionPipeline::takeInference(StagedFrame& result) {
    std::lock_guard<std::mutex> lock(stageMutex_);
    if (!fromInferFilled_) {
        return false;
    }
    result = fromInfer_;
    fromInferFilled_ = false;
    return true;
}

void DetectionPipeline::inferenceLoop() {
    // Keep backend setup, execution and thread-affine resource cleanup on this one worker.
    // Leave the preprocessing thread unpinned so it does not unnecessarily reserve fast cores.
    pinToFastCores();
    detector_->chooseBackend([this] { return !running_.load(std::memory_order_acquire); });
    backend_.store(detector_->backendName(), std::memory_order_relaxed);
    backendNote_.store(detector_->backendNote(), std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> lock(stageMutex_);
        backendReady_ = true;
        ++workGeneration_;
    }
    stageDone_.notify_all();
    LOGI("The network thread is running (backend selection and invocation share the thread)");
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
        frameTimings_[slot].inferStartNs = steadyNowNs();
        const bool ok = detector_ != nullptr && detector_->infer(slot);
        frameTimings_[slot].inferEndNs = steadyNowNs();
        {
            std::lock_guard<std::mutex> lock(stageMutex_);
            fromInfer_.slot = slot;
            fromInfer_.ok = ok;
            fromInferFilled_ = true;
            ++workGeneration_;
        }
        stageDone_.notify_one();
    }
    detector_->releaseThreadResources();
    LOGI("The network thread stopped");
}

void DetectionPipeline::finishBatch(DetectionBatch& batch) {
    const int64_t arrivedNs = steadyNowNs();
    tracker_.update(batch.detections, batch.count, batch.captureNs, &batch.scanned, arrivedNs);
    const int64_t trackedNs = steadyNowNs();
    batch.trackingMs = milliseconds(trackedNs - arrivedNs);
    // Numbered here, before anything is told about it, so the number the aim loop is woken with is the number of the
    // picture the tracker already holds. It starts at one, because zero is what a loop that has seen nothing has.
    batch.sequence = sequence_.fetch_add(1, std::memory_order_relaxed) + 1;
    if (observer_) {
        observer_(batch);
    }
    const int64_t finishedNs = steadyNowNs();
    batch.observerMs = milliseconds(finishedNs - trackedNs);
    // The aim loop is woken last, once the tracker and the observer have been served: what it will read is then the
    // newest state, not a state that is still being written.
    if (frameSink_) {
        frameSink_(batch.sequence, finishedNs);
    }
    recordStats(batch, finishedNs);
}

DetectionPipeline::Stats DetectionPipeline::stats() const {
    Stats stats;
    stats.inferenceMs = inferenceMs_.load(std::memory_order_relaxed);
    stats.frameAgeMs = frameAgeMs_.load(std::memory_order_relaxed);
    stats.captureWaitMs = captureWaitMs_.load(std::memory_order_relaxed);
    stats.preprocessMs = preprocessMs_.load(std::memory_order_relaxed);
    stats.queueMs = queueMs_.load(std::memory_order_relaxed);
    stats.resultWaitMs = resultWaitMs_.load(std::memory_order_relaxed);
    stats.decodeMs = decodeMs_.load(std::memory_order_relaxed);
    stats.trackingMs = trackingMs_.load(std::memory_order_relaxed);
    stats.observerMs = observerMs_.load(std::memory_order_relaxed);
    const int64_t lastNs = lastBatchNs_.load(std::memory_order_relaxed);
    const bool idle = lastNs > 0 && steadyNowNs() - lastNs > kIdleAfterNs;
    stats.detectionsPerSecond = idle ? 0.0f : detectionsPerSecond_.load(std::memory_order_relaxed);
    stats.replacedFrames = capture_.mailbox().overwrittenCount();
    stats.backend = backend_.load(std::memory_order_relaxed);
    stats.backendNote = backendNote_.load(std::memory_order_relaxed);
    return stats;
}

}  // namespace aimbuddy