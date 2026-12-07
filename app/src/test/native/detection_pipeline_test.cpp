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
