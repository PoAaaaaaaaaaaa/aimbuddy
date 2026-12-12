#include "core/frame_sync.h"
#include "test_harness.h"

using namespace aimbuddy;

namespace {

constexpr int64_t kMs = 1'000'000;

}  // namespace

TEST(frame_sync_asks_for_a_step_when_a_result_is_ready) {
    FrameSync sync;
    CHECK(!sync.due(1'000 * kMs));
    sync.noteFrame(1, 1'000 * kMs);
    CHECK(sync.pending());
    CHECK(sync.due(1'000 * kMs));
    sync.stepped(1'001 * kMs);
    CHECK(!sync.pending());
    CHECK(!sync.due(1'008 * kMs));
    // The wait between the result and the step is the number the log needs: it is the latency the old fixed period hid.
    CHECK(sync.lastLagNs() == 1 * kMs);
}

TEST(frame_sync_ignores_a_result_it_has_already_seen) {
    FrameSync sync;
    sync.noteFrame(7, 0);
    sync.stepped(1 * kMs);
    // The same picture, announced again: no second step. Without this the loop would do the PID's work twice on the
    // same numbers, which is how a derivative term ends up braking on timing noise.
    sync.noteFrame(7, 2 * kMs);
    CHECK(!sync.due(10 * kMs));
    sync.noteFrame(8, 10 * kMs);
    CHECK(sync.due(10 * kMs));
}

TEST(frame_sync_never_steps_twice_within_the_guard_gap) {
    FrameSync sync;
    sync.noteFrame(1, 0);
    sync.stepped(0);
    // Two results in a row, one right after the other: the second waits for the guard gap rather than stepping on the
    // heels of the first.
    sync.noteFrame(2, 1 * kMs);
    CHECK(!sync.due(1 * kMs + 500'000));
    CHECK(sync.due(2 * kMs));
    sync.stepped(2 * kMs);
    CHECK(!sync.pending());
}

TEST(frame_sync_does_not_act_on_a_stale_result_at_once) {
    FrameSync sync;
    // The loop was busy for 80 ms (the touchscreen settling, a screen that turned). Acting on this now would pretend the
    // picture is fresh; the next regular step takes it, and the controller is told its age through the frame age.
    sync.noteFrame(1, 0);
    CHECK(!sync.due(80 * kMs));
    // And once a regular step has happened, the pending result is not kept for later either.
    sync.stepped(80 * kMs);
    CHECK(!sync.pending());
}

TEST(frame_sync_reset_forgets_the_sequence) {
    FrameSync sync;
    sync.noteFrame(42, 0);
    sync.stepped(1 * kMs);
    sync.reset();
    CHECK(!sync.due(2 * kMs));
    CHECK(sync.sequence() == 0);
    // A new run's first result is new even if the pipeline's counter happens to start over at the same number.
    sync.noteFrame(42, 10 * kMs);
    CHECK(sync.due(10 * kMs));
}
