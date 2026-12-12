#ifndef AIMBUDDY_PIPELINE_DETECTION_PIPELINE_H
#define AIMBUDDY_PIPELINE_DETECTION_PIPELINE_H

#include <array>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "../capture/roi_capture.h"
#include "../core/camera_motion.h"
#include "../core/short_tracker.h"
#include "../core/colour_blobs.h"
#include "../core/detection_batch.h"
#include "../core/global_motion.h"
#include "../core/model_profile.h"
#include "../core/tracker.h"
#include "../detector/detector.h"

namespace aimbuddy {

/**
 * Turns captured frames into tracked targets.
 *
 * It owns the chain  capture mailbox -> detector -> tracker  and the threads that run it. Before
 * each frame is detected, how far the whole picture slid since the frame before is measured and
 * recorded, so the tracker knows how much of a target's apparent motion was the camera's. The
 * pipeline always takes the newest frame, so when the phone cannot keep up it drops frames instead
 * of falling behind, and what it reports is never older than one detection.
 *
 * The CPU thread prepares inputs and decodes answers; the inference thread both chooses the
 * backend and invokes it (important for thread-affine GPU delegates). New captures AND finished
 * inferences wake the CPU thread. Results never wait for a following camera frame. One pending
 * input can overlap an inference and is replaced with a newer capture rather than building a queue.
 *
 * Two threads mean two frames inside the detector at once, which is what the detector's stage slots
 * are for. Slot ownership moves strictly in one direction: the CPU thread fills a slot and hands it to
 * the inference thread, which runs it and hands it back; neither thread ever touches a slot the other
 * has. That is enforced by the queue between them, not by a lock around the detector.
 *
 * Other parts of the app read the result through tracker() and are told about every new batch
 * through the observer, so the pipeline does not depend on whoever uses the targets.
 */
class DetectionPipeline {
public:
    /// Called on the pipeline thread after every detection; must return quickly.
    using BatchObserver = std::function<void(const DetectionBatch&)>;

    /**
     * Called on the pipeline thread the moment a result is finished and in the tracker, with its sequence number.
     *
     * This is what makes the aim frame-synchronous: instead of finding the new picture at the next 8 ms tick of its
     * own clock, the aim loop is woken by it and acts on it at once. It is a separate callback from the observer
     * because the two are asked for different things — the observer is told what was detected, this is told that
     * something is ready — and the aim loop needs an answer even for a frame that found nothing.
     */
    using FrameSink = std::function<void(uint32_t sequence, int64_t readyNs)>;

    /// Measurements of the running pipeline, smoothed over the last second or so.
    struct Stats {
        float inferenceMs = 0.0f;           ///< Runtime inference only, including runtime input/output handoff.
        float frameAgeMs = 0.0f;            ///< From the frame being on screen to its result being ready.
        float detectionsPerSecond = 0.0f;
        float captureWaitMs = 0.0f;
        float preprocessMs = 0.0f;
        float queueMs = 0.0f;
        float resultWaitMs = 0.0f;
        float decodeMs = 0.0f;
        float trackingMs = 0.0f;
        float observerMs = 0.0f;
        uint64_t replacedFrames = 0;        ///< Frames skipped because a newer one arrived first.
        const char* backend = "";
        /// Why the network is not on the fastest processor it could have used; empty when it is. See Detector::backendNote.
        const char* backendNote = "";
    };

    DetectionPipeline();
    ~DetectionPipeline() { stop(); }
    DetectionPipeline(const DetectionPipeline&) = delete;
    DetectionPipeline& operator=(const DetectionPipeline&) = delete;

    /// What the colour detector looks for, as the player has set it.
    struct ColourTarget {
        bool learned = false;          ///< A colour has been learned; without one nothing is found.
        ColourRange range;
        float minHeightScreenPx = 40.0f;   ///< Patches shorter than this are not targets.
    };

    /// What came of the latest request to learn the colour the player tapped.
    enum class ColourLearning { kNone, kLearned, kNotFound };

    /// Told, on the pipeline thread, what the colour the player tapped is (or that there was none).
    using ColourSink = std::function<void(bool found, const ColourRange& range)>;

    /**
     * Loads the model, in place of the one loaded before, which is released first. Must not be called
     * while running. Returns false, with no model loaded, if the model is unusable.
     */
    bool loadModel(const ModelFiles& files, const ModelProfile& profile);
    bool isModelLoaded() const { return detector_ != nullptr; }

    /**
     * Width and height of the loaded model's input, or 0 when nothing is loaded. The root capture helper crops its
     * square from this: a square smaller than the network input is only upscaled, and one much larger costs a copy
     * for detail the network cannot use. It was previously read from a setting called "modelInputSize", which no
     * part of the app ever wrote, so the helper always cropped as if the model were 384 pixels wide.
     */
    int modelInputSize() const { return detector_ != nullptr ? detector_->inputSize() : 0; }

    /// Releases the loaded model, as a load that failed does. Must not be called while running.
    void unloadModel() {
        detector_.reset();
        // The note points into the detector that made it, so it cannot outlive it: cleared here rather than left
        // dangling, which would be read the moment the screen asked for stats after an unload.
        backend_.store("", std::memory_order_relaxed);
        backendNote_.store("", std::memory_order_relaxed);
    }

    /**
     * Chooses what finds the targets: the loaded model (the default) or a colour, which needs no model.
     * Must not be called while running; the choice is taken when the pipeline starts.
     */
    void setColourDetection(bool on);
    bool detectsByColour() const { return colourMode_.load(std::memory_order_acquire); }

    /// True when there is something to detect with: the model is loaded, or the colour detector is chosen.
    bool canStart() const { return detectsByColour() || isModelLoaded(); }

    /// What the colour detector looks for. Thread safe.
    void setColourTarget(const ColourTarget& target);

    /// Asks for the colour at a place on the screen (display pixels) to be learned from the next frame. Thread safe.
    void requestColourPick(float screenX, float screenY) {
        pickX_.store(screenX, std::memory_order_relaxed);
        pickY_.store(screenY, std::memory_order_relaxed);
        learningResult_.store(static_cast<int>(ColourLearning::kNone), std::memory_order_release);
        learnRequested_.store(true, std::memory_order_release);
    }
    ColourLearning colourLearning() const { return static_cast<ColourLearning>(learningResult_.load(std::memory_order_acquire)); }

    /// Sets where a learned colour is reported. Must be called while stopped.
    void setColourSink(ColourSink sink) { colourSink_ = std::move(sink); }

    /// Starts the pipeline thread. Does nothing if it is running or there is nothing to detect with.
    void start();

    /// Stops the pipeline thread and waits for it. Safe to call when not running.
    void stop();

    /// The screen turned: where the targets were, and the picture the camera's slide is measured against, mean nothing now.
    void forgetScene();

    bool isRunning() const { return running_.load(std::memory_order_acquire); }

    /// Sets the observer. Must be called while stopped.
    void setObserver(BatchObserver observer) { observer_ = std::move(observer); }

    /// Sets where finished results are announced for the aim loop. Must be called while stopped.
    void setFrameSink(FrameSink sink) { frameSink_ = std::move(sink); }

    /// How many results have been finished in this run. Read from another thread.
    uint32_t lastSequence() const { return sequence_.load(std::memory_order_relaxed); }

    /// Sets where the camera's movement between frames is recorded. Must be called while stopped.
    void setCameraMotion(CameraMotion* motion) { cameraMotion_ = motion; }

    /// The player's "minimum confidence" setting; retunes the detector and the tracker. Thread safe.
    void setConfidenceThreshold(float threshold) { confidence_.store(threshold, std::memory_order_relaxed); }

    /// What each class of the loaded model means; one body class when a colour is looked for.
    const ModelProfile& profile() const { return profile_; }

    /// True when the two threads are actually overlapping work: the network runs on its own thread.
    bool stagesOverlap() const { return stagesOverlap_.load(std::memory_order_relaxed); }

    /// Inputs submitted to the network since start(), and frames handled entirely on the CPU
    /// worker (colour detection or synthetic scenes). Pending inputs superseded by newer ones
    /// are intentionally not counted as submitted inferences.
    uint64_t splitFrames() const { return splitFrames_.load(std::memory_order_relaxed); }
    uint64_t wholeFrames() const { return wholeFrames_.load(std::memory_order_relaxed); }

#ifdef AIMBUDDY_DEBUG_HOOKS
    /// Testing only: with this on, targets come from a test scene (see feedSynthetic) instead of the model.
    void setSyntheticMode(bool on) { syntheticMode_.store(on, std::memory_order_release); }

    /// Testing only: the scene's true targets, in screen pixels, as they are at `sceneNs` (steady clock).
    void feedSynthetic(const Detection* detections, int count, int64_t sceneNs);

    /// Testing only: starts keeping every measurement of how the picture slid between frames.
    void startMotionTrace();

    /// Testing only: writes the measurements kept since startMotionTrace to `path` as CSV and stops keeping them.
    /// The reduced pictures the measurements were made from go to `path` + ".grey" as raw floats, for replaying them.
    bool writeMotionTrace(const std::string& path);

    /// Testing only: the next frame the detector's region is copied from is written to `path` as a PPM picture,
    /// exactly as the detector will see it (the app's own overlay included).
    void requestFrameDump(const std::string& path);
#endif

    RoiCapture& capture() { return capture_; }
    Tracker& tracker() { return tracker_; }
    Stats stats() const;

private:
    void run();
    /// The network thread: takes prepared frames, runs the model on them, hands them back to [run].
    void inferenceLoop();
    /// Runs one frame the whole way on the calling thread, for when there is no second thread to overlap with.
    bool detectWhole(const RoiFrame& frame, DetectionBatch& batch);
    /// Gives a prepared slot to the network thread.
    void handToInference(int slot);
    struct StagedFrame;
    /// Takes an already completed result without waiting for another capture.
    bool takeInference(StagedFrame& result);
    /// The part every path ends with: the tracker, the observer and the statistics.
    void finishBatch(DetectionBatch& batch);
    void applyConfidenceIfChanged(float& applied);
    bool detectByColour(const RoiFrame& frame, DetectionBatch& batch);
    void learnColourFrom(const RoiFrame& frame);
    void measureCameraMotion(const RoiFrame& frame);

    /// Keeps the locked target's box on it between detections. See the definition.
    void trackLockedTargetInPicture(const RoiFrame& frame);
    void clearPictureTarget();

public:
    /**
     * Tells the pipeline which target the assist is following, so the picture tracker knows what to watch.
     *
     * Called from the aim loop, which is where the lock lives. -1 means nothing is followed and the template is
     * dropped. Safe from any thread.
     */
    void setLockedTrackId(int id) { lockedTrackId_.store(id, std::memory_order_relaxed); }

private:
    std::atomic<int> lockedTrackId_{-1};
#ifdef AIMBUDDY_DEBUG_HOOKS
    bool detectSynthetic(const RoiFrame& frame, DetectionBatch& batch);
    void dumpFrameIfAsked(const RoiFrame& frame);
#endif
    void recordStats(const DetectionBatch& batch, int64_t finishedNs);

    RoiCapture capture_;
    std::unique_ptr<Detector> detector_;  ///< The loaded model; null when there is none. Changed only while stopped.
    ModelProfile profile_;                ///< What the detections mean; the model's, or one body class for a colour. Fixed while running.
    ColourBlobFinder colourFinder_;       ///< Pipeline thread only.
    std::atomic<bool> colourMode_{false};
    std::mutex colourMutex_;              ///< Guards colourTarget_, which the capture thread sets and the pipeline thread reads.
    ColourTarget colourTarget_;
    std::atomic<bool> learnRequested_{false};
    std::atomic<float> pickX_{0.0f};      ///< Where on the screen the colour is to be read, while learnRequested_ is set.
    std::atomic<float> pickY_{0.0f};
    std::atomic<int> learningResult_{static_cast<int>(ColourLearning::kNone)};
    ColourSink colourSink_;
    Tracker tracker_;
    /**
     * Watches the locked target between detections and corrects for motion the filter has not seen yet.
     *
     * The filter carries a target forward at its last measured speed. Over one 62 ms interval at 16 detections a
     * second that is right for a steady runner and 19 to 56 px out for one that reverses, stops, or breaks into a
     * sprint — measured against a simulation, and on a distant body most of a body. This looks at the pixels instead.
     *
     * It holds one template at a time, for the target the assist is following. That is deliberate: a second template
     * would double the cost for a target nothing is aiming at.
     */
    ShortTracker shortTracker_;
    int pictureTrackId_ = -1;             ///< Identity and detection the template belongs to (motionMutex_).
    int64_t pictureSeenNs_ = 0;
    int64_t pictureFrameNs_ = 0;          ///< The frame used for the template, never a future frame for an old result.
    ShortBox pictureBox_;                 ///< Original template box in capture pixels.
    RoiRect pictureRoi_;
    CaptureGeometry pictureGeometry_;
    BatchObserver observer_;
    FrameSink frameSink_;
    std::atomic<uint32_t> sequence_{0};   ///< Results finished in this run; see DetectionBatch::sequence.
    CameraMotion* cameraMotion_ = nullptr;
    std::mutex motionMutex_;              ///< Guards everything about reading the picture's slide: it runs on the capture thread, the log line on the pipeline's.
    GlobalMotionEstimator sceneMotion_;   ///< Reads how the picture slid between frames.
    int64_t lastFrameNs_ = 0;             ///< The last frame it was read on.
    float slideSum_ = 0.0f;               ///< Over the frames since the last log line: summed slide (screen pixels)...
    float qualitySum_ = 0.0f;             ///< ...summed quality...
    float lookMsSum_ = 0.0f;              ///< ...summed time the look took (milliseconds)...
    float lookMsMax_ = 0.0f;              ///< ...the longest of them...
    int slideFrames_ = 0;                 ///< ...and how many frames that is.
    std::thread worker_;
    std::thread inferenceWorker_;
    std::atomic<bool> running_{false};

    /**
     * One frame on its way between the CPU thread and the network thread.
     *
     * Only the slot travels, not the frame: the detector's own stage slot already holds the prepared picture and
     * the region, size and time that picture belongs to, so handing the index over is the whole message. That is
     * also why nothing is copied here — the pixels were copied once, into the slot, by [Detector::prepare].
     */
    struct StagedFrame {
        int slot = 0;
        bool ok = false;  ///< False when the network failed on it, which ends the frame without an answer.
    };
    struct FrameTiming {
        int64_t prepareStartNs = 0;
        int64_t preparedNs = 0;
        int64_t inferStartNs = 0;
        int64_t inferEndNs = 0;
    };
    FrameTiming frameTimings_[Detector::kStageSlots];
    std::mutex stageMutex_;
    std::condition_variable stageReady_;    ///< Signalled when a prepared frame is waiting for the network.
    std::condition_variable stageDone_;     ///< Signalled when the network has finished with a slot.
    StagedFrame toInfer_;                   ///< Written by [run], read by [inferenceLoop]. Guarded by stageMutex_.
    StagedFrame fromInfer_;                 ///< Written by [inferenceLoop], read by [run]. Guarded by stageMutex_.
    bool toInferFilled_ = false;            ///< A prepared frame is waiting.
    bool fromInferFilled_ = false;          ///< A finished frame is waiting to be decoded.
    uint64_t workGeneration_ = 0;         ///< Protected by stageMutex_; prevents missed capture/completion wakes.
    bool backendReady_ = false;
    bool inferenceStop_ = false;            ///< The network thread is to end.
    std::atomic<bool> stagesOverlap_{false};
    std::atomic<uint64_t> splitFrames_{0};
    std::atomic<uint64_t> wholeFrames_{0};
    std::atomic<float> confidence_{0.5f};
#ifdef AIMBUDDY_DEBUG_HOOKS
    struct SyntheticScene {
        int64_t sceneNs = 0;
        int count = 0;
        Detection detections[kMaxDetections];
    };
    std::mutex syntheticMutex_;
    std::deque<SyntheticScene> synthetic_;
    std::atomic<bool> syntheticMode_{false};
    std::mutex dumpMutex_;
    std::string dumpPath_;   ///< Where the next frame is to be written; empty when none is wanted.

    /// Boxes kept with each recorded measurement.
    static constexpr int kTracedMovers = 8;

    /// One measurement of the picture's slide between two frames, in screen pixels.
    struct MotionRow {
        int64_t fromNs = 0;
        int64_t toNs = 0;
        float dx = 0.0f;
        float dy = 0.0f;
        float quality = 0.0f;
        int movers = 0;   ///< How many detected enemies were left out of the measurement.
        std::array<MovingBox, kTracedMovers> boxes{};   ///< The first few of them, in pixels of the reduced picture.
        std::array<float, GlobalMotionEstimator::kGrid * GlobalMotionEstimator::kGrid> grey{};   ///< The frame the slide ends at, reduced.
    };
    std::mutex motionTraceMutex_;
    std::vector<MotionRow> motionTrace_;
    std::atomic<bool> tracingMotion_{false};
#endif

    std::atomic<float> inferenceMs_{0.0f};
    std::atomic<float> frameAgeMs_{0.0f};
    std::atomic<float> captureWaitMs_{0.0f};
    std::atomic<float> preprocessMs_{0.0f};
    std::atomic<float> queueMs_{0.0f};
    std::atomic<float> resultWaitMs_{0.0f};
    std::atomic<float> decodeMs_{0.0f};
    std::atomic<float> trackingMs_{0.0f};
    std::atomic<float> observerMs_{0.0f};
    std::atomic<float> detectionsPerSecond_{0.0f};
    std::atomic<const char*> backend_{""};
    /// Why the detector is on its slower processor, when it is; set beside `backend_` and never freed.
    std::atomic<const char*> backendNote_{""};
    std::atomic<int64_t> lastBatchNs_{0};   ///< When the newest result came; read by stats() from another thread.
    int64_t lastLogNs_ = 0;
};

}  // namespace aimbuddy

#endif  // AIMBUDDY_PIPELINE_DETECTION_PIPELINE_H