#include <algorithm>
#include <cmath>

#include "simulated_game.h"
#include "test_harness.h"

using namespace simulation;

namespace {

constexpr float kCrosshairX = 1200.0f;
constexpr float kCrosshairY = 540.0f;

/**
 * Which of two boxes the assist locks, given how far each is from the crosshair and how many times each has been seen.
 *
 * Returns 0 for the first, 1 for the second, -1 for neither. Both are fed as real detections, so their hit counts and
 * their smoothed scores are the tracker's own and not the test's idea of them — which matters, because the cost of a
 * candidate is a function of exactly those two numbers.
 */
int lockBetween(float firstX, int firstHits, float secondX, int secondHits, float firstScore = 0.85f,
                float secondScore = 0.85f, float firstHeight = 180.0f, float secondHeight = 180.0f) {
    AimSettings settings = baseSettings();
    settings.zone = AimZone::kCenter;
    settings.deadzoneMinPx = 4000.0f;   // the crosshair always counts as on target, so only the lock is looked at
    CameraMotion motion;
    AimController controller(settings, &motion);
    controller.setCrosshair(kCrosshairX, kCrosshairY);
    Tracker tracker;
    const ModelProfile profile = ModelProfile::defaultsFor(1);
    const int updates = std::max(firstHits, secondHits);
    for (int i = 0; i < updates; ++i) {
        Detection d[2];
        int count = 0;
        if (i >= updates - firstHits) {
            d[count].x = kCrosshairX + firstX - 30.0f;
            d[count].y = kCrosshairY - firstHeight * 0.5f;
            d[count].width = 60.0f;
            d[count].height = firstHeight;
            d[count].score = firstScore;
            ++count;
        }
        if (i >= updates - secondHits) {
            d[count].x = kCrosshairX + secondX - 30.0f;
            d[count].y = kCrosshairY - secondHeight * 0.5f;
            d[count].width = 60.0f;
            d[count].height = secondHeight;
            d[count].score = secondScore;
            ++count;
        }
        tracker.update(d, count, i * 16 * kMs, nullptr);
    }
    const int64_t nowMs = static_cast<int64_t>(updates) * 16 + 40;
    controller.step(nowMs * kMs, tracker, profile, PlayerInput());
    const int locked = controller.lockedTrackId();
    TrackView views[kMaxTracks];
    const int count = tracker.snapshot(nowMs * kMs, views, kMaxTracks);
    for (int i = 0; i < count; ++i) {
        if (views[i].id != locked) {
            continue;
        }
        const float toFirst = std::fabs(views[i].centerX - (kCrosshairX + firstX));
        const float toSecond = std::fabs(views[i].centerX - (kCrosshairX + secondX));
        return toFirst <= toSecond ? 0 : 1;
    }
    return -1;
}

}  // namespace

TEST(target_pick_prefers_the_box_closer_to_the_crosshair) {
    // Both equally sure and both proven: distance decides.
    CHECK(lockBetween(60.0f, 10, 300.0f, 10) == 0);
    CHECK(lockBetween(300.0f, 10, 60.0f, 10) == 1);
}

TEST(target_pick_prefers_a_certain_box_over_an_uncertain_one_at_the_same_distance) {
    // Two boxes the same distance away, one the detector is sure of and one it is not. This used to depend on a setting
    // the player had to guess at; now the doubt is counted into the same number as the distance.
    CHECK(lockBetween(150.0f, 10, -150.0f, 10, /*firstScore=*/0.92f, /*secondScore=*/0.42f) == 0);
    // And the other way round, so it is the confidence deciding and not the order of the two boxes.
    CHECK(lockBetween(150.0f, 10, -150.0f, 10, /*firstScore=*/0.42f, /*secondScore=*/0.92f) == 1);
}

TEST(target_pick_never_takes_a_box_that_is_not_yet_confirmed) {
    // The first line of defence is not the cost at all: a box seen once or twice is tentative, and a tentative box may
    // never start a pursuit. That is the tracker's own rule (confirmHits), and it is why a passing flash of scenery
    // cannot pull the aim away before it has been seen enough times to be believable.
    AimSettings settings = baseSettings();
    settings.zone = AimZone::kCenter;
    CameraMotion motion;
    AimController controller(settings, &motion);
    controller.setCrosshair(kCrosshairX, kCrosshairY);
    Tracker tracker;
    const ModelProfile profile = ModelProfile::defaultsFor(1);
    Detection d;
    d.x = kCrosshairX - 30.0f;
    d.y = kCrosshairY - 90.0f;
    d.width = 60.0f;
    d.height = 180.0f;
    d.score = 0.95f;   // as good as a box can look, standing on the crosshair, and still not taken
    tracker.update(&d, 1, 0, nullptr);
    controller.step(16 * kMs, tracker, profile, PlayerInput());
    CHECK(controller.lockedTrackId() == -1);
}

TEST(target_pick_lets_a_freshly_confirmed_box_win_only_when_it_is_clearly_closer) {
    // Once a box is confirmed it may be pursued, but being proven still costs something: a box seen three times has to
    // be clearly the better target before it is preferred over one that has been seen ten times.
    CHECK(lockBetween(40.0f, 3, 300.0f, 10) == 0);    // far and away the better target: taken
    CHECK(lockBetween(70.0f, 3, 60.0f, 10) == 1);     // only a little nearer, and far less proven: not taken
}

TEST(target_pick_prefers_the_closer_box_when_the_far_one_is_only_barely_surer) {
    // The cost of doubt is bounded on purpose: a box twelve times as far is never preferred however sure the detector
    // is of it. Doubt is worth, at most, three quarters of the distance — enough to matter, never enough to dominate.
    CHECK(lockBetween(50.0f, 10, 500.0f, 10, /*firstScore=*/0.60f, /*secondScore=*/0.95f) == 0);
}

TEST(target_pick_prefers_the_larger_box_when_everything_else_is_equal) {
    // A distant figure is only a few pixels of head, so the same distance means less: a small box pays for being small,
    // up to half again its distance. A box 100 px away and full height costs 100; one 90 px away but only 30 px tall
    // costs 90 * (1 + 0.5 * 110/140) = 125. So the larger, slightly further box wins on that alone.
    CHECK(lockBetween(90.0f, 10, 100.0f, 10, 0.85f, 0.85f, /*firstHeight=*/30.0f, /*secondHeight=*/180.0f) == 1);
}

namespace {

/// How long it takes the lock to move to a rival that is `ratio` times as far from the crosshair as the target.
/// Returns -1 when it never does.
float switchSeconds(float ratio, int64_t horizonMs = 2400) {
    AimSettings settings = baseSettings();
    settings.zone = AimZone::kCenter;
    settings.deadzoneMinPx = 4000.0f;   // the finger never moves: only the lock is looked at
    CameraMotion motion;
    AimController controller(settings, &motion);
    Tracker tracker;
    const ModelProfile profile = ModelProfile::defaultsFor(1);
    const float rightX = 1300.0f;
    const float leftX = 1100.0f;
    const float startX = 1250.0f;
    const float endX = (leftX + rightX * ratio) / (1.0f + ratio);
    const auto feedBoth = [&](int64_t atMs) {
        Detection d[2];
        d[0].x = rightX - 30.0f;
        d[0].y = 450.0f;
        d[0].width = 60.0f;
        d[0].height = 180.0f;
        d[0].score = 0.9f;
        d[1].x = leftX - 30.0f;
        d[1].y = 450.0f;
        d[1].width = 60.0f;
        d[1].height = 180.0f;
        d[1].score = 0.9f;
        tracker.update(d, 2, atMs * kMs, nullptr);
    };
    controller.setCrosshair(startX, 540.0f);
    for (int64_t atMs = 0; atMs < 100; atMs += 16) {
        feedBoth(atMs);
    }
    controller.step(100 * kMs, tracker, profile, PlayerInput());
    const int first = controller.lockedTrackId();
    for (int64_t atMs = 104; atMs < horizonMs; atMs += 8) {
        if (atMs % 16 == 0) {
            feedBoth(atMs);
        }
        const float slid = std::clamp(static_cast<float>(atMs - 100) / 300.0f, 0.0f, 1.0f);
        controller.setCrosshair(startX + (endX - startX) * slid, 540.0f);
        controller.step(atMs * kMs, tracker, profile, PlayerInput());
        if (controller.lockedTrackId() != first) {
            return static_cast<float>(atMs - 400) * 0.001f;
        }
    }
    return -1.0f;
}

}  // namespace

TEST(target_pick_switches_sooner_to_a_rival_that_is_much_closer) {
    // The policy is derived rather than chosen: a rival half as far is taken quickly, one only a little nearer takes a
    // while, and one that is barely nearer is not taken at all within the window.
    const float muchCloser = switchSeconds(0.5f);
    const float aLittleCloser = switchSeconds(0.8f);
    CHECK(muchCloser >= 0.0f);
    CHECK(muchCloser < 0.35f);   // a decisive difference is acted on at once
    CHECK(aLittleCloser < 0.0f || aLittleCloser > muchCloser);
    // 95% as far is not worth leaving a target for, at any hold time.
    CHECK(switchSeconds(0.95f) < 0.0f);
}

TEST(target_pick_switching_needs_no_player_setting) {
    // Nothing in the settings can make it sticky or quick any more; the two presets are still honoured when a test or an
    // old build sets them, which is what keeps the old measurements meaningful.
    AimSettings derived;
    CHECK(derived.autoSwitch);
    AimSettings pinned = derived;
    pinned.setSwitching(Switching::kQuick);
    CHECK(!pinned.autoSwitch);
    CHECK_NEAR(pinned.switchRatio, 0.85, 1e-6);
    CHECK_NEAR(pinned.switchHoldSeconds, 0.06, 1e-6);
}