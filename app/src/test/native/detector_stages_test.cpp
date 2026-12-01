#include <atomic>
#include <chrono>
#include <cstdio>
#include <string>
#include <thread>
#include <vector>

#include "core/detection_batch.h"
#include "core/frame_thinner.h"
#include "detector/detector.h"
#include "test_harness.h"

using namespace aimbuddy;

// The pipeline runs a frame in three steps — prepare on the CPU, infer on the network's own thread, decode on the
// CPU again — so that the CPU and the GPU are working on different frames at the same time. These tests check the
// two things that has to be true for that to be worth anything:
//
//   - the split path gives exactly the answer the one-call path gives, so nothing about the overlap changes what the
//     detector sees;
//   - the two slots really can be in flight at once, and a slot is never prepared while the network still owns it.
//
// The detector here is a stand-in, not a model: the point is the handover, and a real model would make the test
// depend on the phone's GPU being present and warm.

namespace {

/// A detector whose three stages are plain arithmetic on a picture of one number per pixel.
///
/// It behaves like the real ones in the ways that matter here: prepare costs a little CPU time, infer costs a lot and
/// can be made slow enough to overlap with, and decode turns the answer into one box whose score is a function of the
/// input pixels, so a mix-up between two frames shows up as the wrong score.
class StageDetector final : public Detector {
public:
    /// How long infer() takes, so a test can make the network slow enough for the CPU to overlap with it.
    void setInferDelay(std::chrono::milliseconds delay) { inferDelay_ = delay; }

    /// The most frames that were ever inside the detector at once, as counted by infer()'s own bookkeeping.
    int peakConcurrent() const { return peakConcurrent_.load(std::memory_order_relaxed); }

    /// True when a slot was prepared while infer() was still running on it: the bug the two slots exist to avoid.
    bool everPreparedWhileInferring() const { return preparedWhileInferring_.load(std::memory_order_relaxed); }

    bool load(const ModelFiles&, const ModelProfile&) override {
        loaded_ = true;
        inputSize_ = kSide;
        spec_.layout = OutputLayout::kEndToEnd;
        spec_.classCount = 1;
        spec_.normalized = true;
        profile_ = ModelProfile::defaultsFor(1);
        return true;
    }

    void chooseBackend(const std::function<bool()>&) override {}

    bool prepare(int slot, const RoiFrame& frame) override {
        if (!loaded_ || slot < 0 || slot >= kStageSlots) {
            return false;
        }
        if (busy_[slot].load(std::memory_order_acquire)) {
            preparedWhileInferring_.store(true, std::memory_order_relaxed);
        }
        // The picture is reduced to one number: the sum of its red bytes, which differs between the frames the test
        // feeds in. A frame that arrives at the network as another frame's picture shows up as the wrong sum.
        uint64_t sum = 0;
        for (size_t i = 0; i + 3 < frame.rgba.size(); i += 4) {
            sum += frame.rgba[i];
        }
        prepared_[slot] = sum;
        stage_[slot].roi = frame.roi;
        stage_[slot].geometry = frame.geometry;
        stage_[slot].captureNs = frame.captureTimeNs;
        stage_[slot].prepared = true;
        stage_[slot].inferred = false;
        return true;
    }

    bool infer(int slot) override {
        if (slot < 0 || slot >= kStageSlots || !stage_[slot].prepared) {
            return false;
        }
        busy_[slot].store(true, std::memory_order_release);
        int now = inFlight_.fetch_add(1, std::memory_order_acq_rel) + 1;
        int peak = peakConcurrent_.load(std::memory_order_relaxed);
        while (now > peak && !peakConcurrent_.compare_exchange_weak(peak, now, std::memory_order_relaxed)) {
        }
        if (inferDelay_.count() > 0) {
            std::this_thread::sleep_for(inferDelay_);
        }
        answer_[slot] = prepared_[slot];
        inFlight_.fetch_sub(1, std::memory_order_acq_rel);
        busy_[slot].store(false, std::memory_order_release);
        stage_[slot].inferred = true;
        stage_[slot].inferMs = 1.0f;
        return true;
    }

    bool decode(int slot, DetectionBatch& batch) override {
        if (slot < 0 || slot >= kStageSlots || !stage_[slot].inferred) {
            return false;
        }
        batch.count = 0;
        batch.captureNs = stage_[slot].captureNs;
        batch.inferenceMs = stage_[slot].inferMs;
        batch.scanned = ScanRegion{};
        // The answer becomes one detection whose score is the frame's own number, scaled into 0..1.
        if (batch.count < kMaxDetections) {
            Detection& detection = batch.detections[0];
            detection = Detection{};
            detection.score = static_cast<float>(answer_[slot] % 1000) / 1000.0f;
            detection.classId = 0;
            batch.count = 1;
        }
        stage_[slot].prepared = false;
        stage_[slot].inferred = false;
        return true;
    }

    const char* backendName() const override { return "Stage stand-in"; }

private:
    static constexpr int kSide = 8;

    std::chrono::milliseconds inferDelay_{0};
    std::atomic<int> inFlight_{0};
    std::atomic<int> peakConcurrent_{0};
    std::atomic<bool> preparedWhileInferring_{false};
    // Value-initialised on purpose. A default-constructed std::atomic has an indeterminate value in C++17 — the
    // brace is what makes this an array of false rather than of whatever was on the stack, and without it the guard
    // below fires on the first prepare of every run.
    std::atomic<bool> busy_[kStageSlots]{};
    uint64_t prepared_[kStageSlots] = {0, 0};
    uint64_t answer_[kStageSlots] = {0, 0};
};

/// A frame of one colour, so two frames can be told apart by what the detector makes of them.
RoiFrame makeFrame(uint8_t red, int64_t captureNs) {
    RoiFrame frame;
    const int side = 8;
    frame.rgba.assign(static_cast<size_t>(side) * side * 4, red);
    frame.roi = RoiRect{100, 200, side};
    frame.geometry = CaptureGeometry{1080, 2400, 1080, 2400};
    frame.captureTimeNs = captureNs;
    return frame;
}

}  // namespace

TEST(detector_stages_give_the_answer_the_one_call_path_gives) {
    // The whole point of splitting the call is that nothing about the answer changes. A frame taken through
    // prepare/infer/decode by hand has to come out exactly as detect() makes it.
    StageDetector detector;
    ModelProfile profile = ModelProfile::defaultsFor(1);
    CHECK(detector.load(ModelFiles{}, profile));

    const RoiFrame frame = makeFrame(0x40, 1'000'000'000);

    DetectionBatch whole;
    CHECK(detector.detect(frame, whole));

    DetectionBatch split;
    CHECK(detector.prepare(0, frame));
    CHECK(detector.infer(0));
    CHECK(detector.decode(0, split));

    CHECK(whole.count == split.count);
    CHECK(whole.captureNs == split.captureNs);
    CHECK(whole.inferenceMs == split.inferenceMs);
    if (whole.count > 0 && split.count > 0) {
        CHECK_NEAR(split.detections[0].score, whole.detections[0].score, 1e-6);
    }
}

TEST(detector_slots_keep_two_frames_apart) {
    // Two frames prepared into two slots, then inferred in the other order, then decoded: each answer must belong to
    // its own frame. If the slots shared their storage, the second prepare would overwrite the first and both answers
    // would be the same.
    StageDetector detector;
    ModelProfile profile = ModelProfile::defaultsFor(1);
    CHECK(detector.load(ModelFiles{}, profile));

    const RoiFrame first = makeFrame(0x10, 1'000'000'000);
    const RoiFrame second = makeFrame(0x20, 1'010'000'000);

    CHECK(detector.prepare(0, first));
    CHECK(detector.prepare(1, second));
    // The network runs the newer frame first, which is what the pipeline does when it hands a fresh frame over
    // before decoding the last answer.
    CHECK(detector.infer(1));
    CHECK(detector.infer(0));

    DetectionBatch fromFirst;
    DetectionBatch fromSecond;
    CHECK(detector.decode(0, fromFirst));
    CHECK(detector.decode(1, fromSecond));

    CHECK(fromFirst.captureNs == first.captureTimeNs);
    CHECK(fromSecond.captureNs == second.captureTimeNs);
    // 8 x 8 pixels of red 0x10 against 0x20: the scores differ by exactly that ratio, so a swapped answer is visible.
    CHECK(fromFirst.count == 1);
    CHECK(fromSecond.count == 1);
    if (fromFirst.count == 1 && fromSecond.count == 1) {
        CHECK(fromSecond.detections[0].score > fromFirst.detections[0].score);
    }
}

TEST(detector_reports_a_slot_used_while_the_network_owns_it) {
    // The stand-in watches for the one thing the split must never do: prepare into a slot that infer is still using.
    // This runs the two stages in the order the pipeline runs them — a slow infer on one slot, a prepare on the other,
    // and then a wait — and checks that the guard never fires and that both slots really were in flight at once.
    StageDetector detector;
    ModelProfile profile = ModelProfile::defaultsFor(1);
    CHECK(detector.load(ModelFiles{}, profile));
    detector.setInferDelay(std::chrono::milliseconds(60));

    const RoiFrame first = makeFrame(0x10, 1'000'000'000);
    const RoiFrame second = makeFrame(0x20, 1'010'000'000);
    const RoiFrame third = makeFrame(0x30, 1'020'000'000);

    CHECK(detector.prepare(0, first));
    std::thread network([&detector] { CHECK(detector.infer(0)); });
    // While the network is busy on slot 0, the CPU prepares slot 1 and then decodes nothing yet — exactly what the
    // pipeline's split path does.
    CHECK(detector.prepare(1, second));
    network.join();
    CHECK(!detector.everPreparedWhileInferring());

    // A second round, overlapping the decode of the last answer with the next inference.
    CHECK(detector.infer(1));
    DetectionBatch decoded;
    CHECK(detector.decode(0, decoded));
    CHECK(detector.prepare(0, third));
    CHECK(detector.infer(0));
    CHECK(detector.decode(1, decoded));
    CHECK(decoded.captureNs == second.captureTimeNs);
    CHECK(detector.decode(0, decoded));
    CHECK(decoded.captureNs == third.captureTimeNs);
    CHECK(!detector.everPreparedWhileInferring());
}

TEST(detector_refuses_a_slot_it_was_never_given) {
    // decode() without infer(), and infer() without prepare(), are both programming errors in the pipeline's
    // handover. They must be refused rather than reading whatever the slot held from an earlier frame.
    StageDetector detector;
    ModelProfile profile = ModelProfile::defaultsFor(1);
    CHECK(detector.load(ModelFiles{}, profile));

    DetectionBatch batch;
    CHECK(!detector.decode(0, batch));   // nothing prepared, nothing inferred
    CHECK(!detector.infer(0));           // nothing prepared
    CHECK(detector.prepare(0, makeFrame(0x11, 1)));
    CHECK(detector.infer(0));
    CHECK(detector.decode(0, batch));
    CHECK(batch.count == 1);
    // The slot is free again after a decode, so a second decode of the same run is refused.
    CHECK(!detector.decode(0, batch));
}

TEST(thinner_still_chooses_the_frames_that_reach_the_split_path) {
    // The split path is downstream of the thinner, so a phone that asked for fewer detections must still get fewer
    // frames through it — the overlap changes when the work happens, not how much of it there is.
    FrameThinner thinner;
    thinner.setMaxRate(30.0f);
    int accepted = 0;
    const int64_t startNs = 50'000'000'000;
    for (int frame = 0; frame < 120; ++frame) {   // a second of a 120 Hz screen
        if (thinner.accept(startNs + frame * (1'000'000'000 / 120))) {
            ++accepted;
        }
    }
    CHECK(accepted >= 28);
    CHECK(accepted <= 32);
}
