#include <atomic>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "pipeline/detection_pipeline.h"
#include "test_harness.h"

using namespace aimbuddy;
using namespace std::chrono_literals;

namespace {
struct FakeState {
    std::atomic<int> prepares{0}, infers{0}, decodes{0};
    std::atomic<bool> wrongThread{false}, overlapError{false}, preparing{false}, cleanedWhilePreparing{false};
    std::atomic<int> cleanups{0};
    std::atomic<bool> hold{false}, release{false};
    std::atomic<bool> failInfer{false}, failPrepare{false};
    std::atomic<int> prepareDelayMs{0};
    std::thread::id backendThread;
};
FakeState* nextState = nullptr;
class PipelineDetector final : public Detector {
public:
    explicit PipelineDetector(FakeState& s) : s_(s) {}
    bool load(const ModelFiles&, const ModelProfile&) override { loaded_=true; inputSize_=8; return true; }
    void chooseBackend(const std::function<bool()>&) override { s_.backendThread=std::this_thread::get_id(); }
    bool prepare(int slot, const RoiFrame& f) override {
        if (busy_[slot].load()) s_.overlapError=true;
        s_.preparing=true;
        if (s_.prepareDelayMs>0) std::this_thread::sleep_for(std::chrono::milliseconds(s_.prepareDelayMs.load()));
        stamp_[slot]=f.captureTimeNs;
        ++s_.prepares;
        s_.preparing=false;
        return !s_.failPrepare.load();
    }
    bool infer(int slot) override {
        if (s_.backendThread!=std::this_thread::get_id()) s_.wrongThread=true;
        busy_[slot]=true;
        ++s_.infers;
        while (s_.hold && !s_.release) std::this_thread::sleep_for(1ms);
        std::this_thread::sleep_for(1ms);
        busy_[slot]=false;
        return !s_.failInfer;
    }
    bool decode(int slot, DetectionBatch& b) override {
        if (busy_[slot]) s_.overlapError=true;
        b=DetectionBatch{};
        b.captureNs=stamp_[slot]; b.inferenceMs=1.0f;
        ++s_.decodes;
        return true;
    }
    void releaseThreadResources() override {
        if (s_.backendThread!=std::this_thread::get_id()) s_.wrongThread=true;
        if (s_.preparing) s_.cleanedWhilePreparing=true;
        ++s_.cleanups;
    }
    const char* backendName() const override { return "Fake network"; }
private:
    FakeState& s_;
    std::atomic<bool> busy_[kStageSlots]{};
    int64_t stamp_[kStageSlots]{};
};
int64_t nowNs() { return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
template<class F> bool eventually(F f, int ms=1000) {
    const auto end=std::chrono::steady_clock::now()+std::chrono::milliseconds(ms);
    while(!f() && std::chrono::steady_clock::now()<end) std::this_thread::sleep_for(1ms);
    return f();
}
struct Fixture {
    FakeState state;
    DetectionPipeline pipeline;
    std::mutex mutex;
    std::vector<int64_t> results;
    Fixture() {
        nextState=&state;
        pipeline.loadModel(ModelFiles{},ModelProfile::defaultsFor(1));
        pipeline.setObserver([this](const DetectionBatch& b){std::lock_guard<std::mutex> l(mutex); results.push_back(b.captureNs);});
    }
    ~Fixture(){state.release=true;pipeline.stop();}
    void feed(int64_t stamp) {
        uint8_t rgba[8*8*4]={};
        pipeline.capture().ingestRegion(rgba,8,stamp,RoiRect{0,0,8},CaptureGeometry{8,8,8,8});
    }
    int count() { std::lock_guard<std::mutex> l(mutex);return static_cast<int>(results.size()); }
    int64_t last() { std::lock_guard<std::mutex> l(mutex);return results.empty()?0:results.back(); }
};
}

// This test binary deliberately links no concrete runtime. Only this factory is replaced;
// DetectionPipeline, RoiCapture and the tracking code under test are the production files.
namespace aimbuddy {
std::unique_ptr<Detector> makeDetector(ModelFormat) { return std::make_unique<PipelineDetector>(*nextState); }
}

TEST(pipeline_publishes_last_result_without_waiting_for_another_frame) {
    Fixture f;
    f.pipeline.start();
    const auto stamp=nowNs();f.feed(stamp);
    CHECK(eventually([&]{return f.count()==1;}));
    CHECK(f.last()==stamp);
    CHECK(!f.state.wrongThread);
    CHECK(!f.state.overlapError);
}
TEST(pipeline_replaces_pending_input_with_latest_without_corrupting_inflight) {
    Fixture f;f.state.hold=true;f.pipeline.start();
    f.feed(nowNs());CHECK(eventually([&]{return f.state.infers==1;}));
    f.feed(nowNs());CHECK(eventually([&]{return f.state.prepares>=2;}));
    const auto newest=nowNs();f.feed(newest);CHECK(eventually([&]{return f.state.prepares>=3;}));
    f.state.release=true;
    CHECK(eventually([&]{return f.count()==2;}));
    CHECK(f.last()==newest);
    CHECK(f.state.infers==2);
    CHECK(!f.state.overlapError);
}
TEST(pipeline_stop_and_restart_do_not_republish_an_old_answer) {
    Fixture f;f.pipeline.start();f.feed(nowNs());CHECK(eventually([&]{return f.count()==1;}));
    f.pipeline.stop();f.pipeline.start();
    const auto newest=nowNs();f.feed(newest);CHECK(eventually([&]{return f.count()==2;}));
    CHECK(f.last()==newest);CHECK(!f.state.wrongThread);
}
TEST(pipeline_stop_waits_for_inference_without_reusing_its_slot) {
    Fixture f;f.state.hold=true;f.pipeline.start();f.feed(nowNs());
    CHECK(eventually([&]{return f.state.infers==1;}));
    std::atomic<bool> stopped{false};
    std::thread stopper([&]{f.pipeline.stop();stopped=true;});
    std::this_thread::sleep_for(10ms);CHECK(!stopped);
    f.state.release=true;stopper.join();CHECK(stopped);CHECK(!f.state.overlapError);
}
TEST(pipeline_does_not_publish_failed_inference_or_failed_pending_prepare) {
    Fixture f;f.state.failInfer=true;f.pipeline.start();f.feed(nowNs());
    CHECK(eventually([&]{return f.state.infers==1;}));
    std::this_thread::sleep_for(10ms);CHECK(f.count()==0);
    f.state.failInfer=false;const auto stamp=nowNs();f.feed(stamp);
    CHECK(eventually([&]{return f.count()==1;}));CHECK(f.last()==stamp);
}
TEST(pipeline_burst_frames_keep_slots_disjoint_and_publish_final_frame) {
    Fixture f;f.pipeline.start();int64_t finalStamp=0;
    for(int i=0;i<100;++i){ finalStamp=nowNs();f.feed(finalStamp);std::this_thread::sleep_for(100us); }
    CHECK(eventually([&]{return f.last()==finalStamp;}));
    CHECK(!f.state.overlapError);CHECK(!f.state.wrongThread);
}
TEST(pipeline_frame_age_includes_observer_work_and_reports_stages) {
    Fixture f;
    f.pipeline.setObserver([&](const DetectionBatch& b){std::this_thread::sleep_for(8ms);std::lock_guard<std::mutex> l(f.mutex);f.results.push_back(b.captureNs);});
    f.pipeline.start();f.feed(nowNs());CHECK(eventually([&]{return f.count()==1;}));
    CHECK(eventually([&]{return f.pipeline.stats().observerMs>=6;}));
    const auto stats=f.pipeline.stats();
    CHECK(stats.frameAgeMs>=stats.observerMs);
    CHECK(stats.preprocessMs>=0.0f && stats.decodeMs>=0.0f && stats.resultWaitMs>=0.0f);
}

TEST(pipeline_failed_preparation_drops_pending_input_not_the_completed_result) {
    Fixture f;f.state.hold=true;f.pipeline.start();
    const auto first=nowNs();f.feed(first);CHECK(eventually([&]{return f.state.infers==1;}));
    f.feed(nowNs());CHECK(eventually([&]{return f.state.prepares==2;}));
    f.state.failPrepare=true;f.feed(nowNs());CHECK(eventually([&]{return f.state.prepares==3;}));
    f.state.release=true;CHECK(eventually([&]{return f.count()==1;}));
    std::this_thread::sleep_for(10ms);CHECK(f.state.infers==1);CHECK(f.last()==first);
}
TEST(pipeline_releases_gpu_resources_on_owner_thread_after_preparation_stops) {
    Fixture f;f.pipeline.start();f.feed(nowNs());CHECK(eventually([&]{return f.count()==1;}));
    f.state.prepareDelayMs=30;f.feed(nowNs());CHECK(eventually([&]{return f.state.preparing.load();}));
    f.pipeline.stop();CHECK(f.state.cleanups==1);CHECK(!f.state.wrongThread);CHECK(!f.state.cleanedWhilePreparing);
}
TEST(pipeline_repeated_start_stop_never_hangs_while_worker_starts) {
    Fixture f;
    for(int i=0;i<30;++i){f.pipeline.start();if(i%2)f.feed(nowNs());f.pipeline.stop();}
    CHECK(!f.state.wrongThread);CHECK(!f.state.overlapError);CHECK(!f.state.cleanedWhilePreparing);
}


namespace {
constexpr int kPictureSide = 180;
constexpr int64_t kPictureStepNs = 40'000'000;

std::vector<uint8_t> pictureWithTarget(int left, int top, bool patterned = true) {
    std::vector<uint8_t> pixels(kPictureSide * kPictureSide * 4, 30);
    for (size_t i = 3; i < pixels.size(); i += 4) pixels[i] = 255;
    for (int y = 0; y < 24; ++y) {
        for (int x = 0; x < 24; ++x) {
            const int px = left + x, py = top + y;
            if (px < 0 || py < 0 || px >= kPictureSide || py >= kPictureSide) continue;
            const uint8_t value = patterned ? static_cast<uint8_t>(55 + (x * 37 + y * 53 + x * y * 11) % 175) : 30;
            uint8_t* p = pixels.data() + (py * kPictureSide + px) * 4;
            p[0] = p[1] = p[2] = value;
        }
    }
    return pixels;
}

Detection pictureDetection(int left, int top) {
    Detection d;
    d.x = static_cast<float>(left); d.y = static_cast<float>(top);
    d.width = d.height = 24.0f; d.score = 0.9f;
    return d;
}

// Uses the production capture observer, image matcher and tracker, with no inference fake involved.
// Frame capture times stay behind wall clock, so ingestRegion preserves them without any sleeps.
struct PictureScene {
    CameraMotion motion;
    DetectionPipeline pipeline;
    int64_t time = nowNs() - 400'000'000;
    int first = -1;
    int second = -1;
    Detection boxes[2] = {pictureDetection(40, 50), pictureDetection(110, 100)};

    explicit PictureScene(bool two = false) {
        pipeline.setCameraMotion(&motion);
        TrackerConfig config;
        config.minPositionSigmaPx = 20.0f; // uncertain initial centre makes a repeated wrong correction observable
        pipeline.tracker().setConfig(config);
        for (int i = 0; i < 3; ++i) pipeline.tracker().update(boxes, two ? 2 : 1, time - (2-i) * 16'000'000, nullptr);
        TrackView views[kMaxTracks];
        const int count = pipeline.tracker().snapshot(time, views, kMaxTracks, true);
        CHECK(count == (two ? 2 : 1));
        if (count > 0) first = views[0].id;
        if (count > 1) second = views[1].id;
        pipeline.setLockedTrackId(first);
        frame(40, 50);
    }

    void frame(int left, int top, bool patterned = true) {
        const auto pixels = pictureWithTarget(left, top, patterned);
        CHECK(pipeline.capture().ingestRegion(pixels.data(), kPictureSide, time,
              RoiRect{0,0,kPictureSide}, CaptureGeometry{kPictureSide,kPictureSide,kPictureSide,kPictureSide}));
        time += kPictureStepNs;
    }
    TrackView view(int id) {
        TrackView views[kMaxTracks];
        const int count = pipeline.tracker().snapshot(time, views, kMaxTracks, true);
        for (int i = 0; i < count; ++i) if (views[i].id == id) return views[i];
        CHECK(false);
        return TrackView{};
    }
};
}  // namespace

TEST(pipeline_picture_correction_does_not_accumulate_the_same_old_displacement) {
    PictureScene scene;
    for (int i = 0; i < 9; ++i) scene.frame(48, 54);
    const TrackView seen = scene.view(scene.first);
    // The target moved once by (8,4), then stood still. Repeatedly adding that displacement drives x past 60.
    CHECK(seen.centerX > 52.2f);
    CHECK(seen.centerX <= 61.5f);
    CHECK(seen.centerY >= 62.0f && seen.centerY <= 67.5f);
}

TEST(pipeline_picture_template_is_replaced_when_the_lock_changes_without_a_gap) {
    PictureScene scene(true);
    scene.pipeline.setLockedTrackId(scene.second);
    scene.frame(48, 54);  // the old enemy moves; its template must not pull the new enemy's box
    scene.frame(48, 54);
    const TrackView seen = scene.view(scene.second);
    CHECK_NEAR(seen.centerX, 122.0, 1e-5);
    CHECK_NEAR(seen.centerY, 112.0, 1e-5);
}

TEST(pipeline_picture_failure_waits_for_detection_instead_of_learning_background) {
    PictureScene scene;
    scene.frame(40, 50, false);  // target gone, uniform frame: no possible match
    const TrackView before = scene.view(scene.first);
    scene.frame(50, 54);        // a similar-looking patch alone cannot re-arm the failed template
    const TrackView after = scene.view(scene.first);
    CHECK_NEAR(after.centerX, before.centerX, 1e-5);
    CHECK_NEAR(after.centerY, before.centerY, 1e-5);
    // A new detector result is sufficient to resume real image tracking.
    scene.pipeline.tracker().update(scene.boxes, 1, scene.time, nullptr);
    scene.frame(40, 50);
    scene.frame(46, 52);
    CHECK(scene.view(scene.first).centerX > before.centerX + 0.1f);
}

TEST(pipeline_picture_tracker_stops_correcting_as_soon_as_a_detection_misses) {
    PictureScene scene;
    scene.pipeline.tracker().update(nullptr, 0, scene.time, nullptr);
    const TrackView before = scene.view(scene.first);
    scene.frame(48, 54);
    const TrackView after = scene.view(scene.first);
    CHECK(after.phase == TrackPhase::kCoasting);
    CHECK_NEAR(after.centerX, before.centerX, 1e-5);
    CHECK_NEAR(after.centerY, before.centerY, 1e-5);
}

TEST(pipeline_picture_tracker_rebases_when_a_new_detection_replaces_the_box) {
    PictureScene scene;
    Detection updated = pictureDetection(48, 54);
    scene.pipeline.tracker().update(&updated, 1, scene.time, nullptr);
    const int64_t atNs = scene.time;
    TrackView views[kMaxTracks];
    scene.pipeline.tracker().snapshot(atNs, views, kMaxTracks, true);
    const TrackView before = views[0];
    scene.frame(48, 54); // first frame for this detection only captures its template
    scene.pipeline.tracker().snapshot(atNs, views, kMaxTracks, true);
    const TrackView after = views[0];
    CHECK_NEAR(after.centerX, before.centerX, 1e-5);
    CHECK_NEAR(after.centerY, before.centerY, 1e-5);
}
