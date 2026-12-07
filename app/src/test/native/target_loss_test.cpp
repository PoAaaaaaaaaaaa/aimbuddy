#include "core/aim_controller.h"
#include "test_harness.h"

using namespace aimbuddy;

namespace {
constexpr int64_t kMs = 1'000'000;

Detection target(float cx, float cy, float score = 0.9f) {
    Detection d;
    d.x = cx - 20.0f;
    d.y = cy - 60.0f;
    d.width = 40.0f;
    d.height = 120.0f;
    d.score = score;
    return d;
}

struct LossScene {
    CameraMotion motion;
    AimSettings settings;
    Tracker tracker;
    ModelProfile profile = ModelProfile::defaultsFor(1);
    AimController controller;
    Detection enemies[2] = {target(1060.0f, 500.0f), target(900.0f, 500.0f)};
    int first = -1;
    int other = -1;

    explicit LossScene(bool two = true, Switching switching = Switching::kSticky)
        : controller(settings, &motion) {
        settings.zone = AimZone::kCenter;
        settings.fovRadiusPx = 220.0f;
        settings.setSwitching(switching);
        controller.setSettings(settings);
        controller.setCrosshair(1000.0f, 500.0f);
        for (int i = 0; i < 6; ++i) {
            tracker.update(enemies, two ? 2 : 1, (100 + i * 16) * kMs, nullptr);
        }
        TrackView views[kMaxTracks];
        const int count = tracker.snapshot(180 * kMs, views, kMaxTracks);
        CHECK(count == (two ? 2 : 1));
        if (count > 0) first = views[0].id;
        if (count > 1) other = views[1].id;
        CHECK(controller.step(184 * kMs, tracker, profile, PlayerInput()).action == AimAction::kTouchDown);
        CHECK(controller.lockedTrackId() == first);
    }
};
}  // namespace

TEST(target_loss_switches_to_a_confirmed_enemy_after_two_missing_results) {
    for (const Switching switching : {Switching::kSticky, Switching::kBalanced, Switching::kQuick}) {
        LossScene scene(true, switching);
        // The old target was closer. Its full-opacity prediction must not outrank a real, more distant enemy.
        scene.tracker.update(&scene.enemies[1], 1, 188 * kMs, nullptr);
        scene.tracker.update(&scene.enemies[1], 1, 196 * kMs, nullptr);
        scene.controller.step(200 * kMs, scene.tracker, scene.profile, PlayerInput());
        CHECK(scene.controller.lockedTrackId() == scene.other);
        CHECK(scene.controller.telemetry().targetId == scene.other);
    }
}

TEST(target_loss_stops_dragging_a_prediction_then_lifts_after_the_grace_period) {
    LossScene scene(false);
    scene.tracker.update(nullptr, 0, 184 * kMs, nullptr);
    scene.tracker.update(nullptr, 0, 188 * kMs, nullptr);
    scene.tracker.update(nullptr, 0, 196 * kMs, nullptr);
    CHECK(scene.controller.step(200 * kMs, scene.tracker, scene.profile, PlayerInput()).action == AimAction::kNone);
    CHECK(scene.controller.telemetry().targetId == -1);
    // Remember the identity briefly for a dropout, without issuing any more moves.
    CHECK(scene.controller.lockedTrackId() == scene.first);
    for (int ms = 208; ms < 344; ms += 8) {
        scene.tracker.update(nullptr, 0, ms * kMs, nullptr);
        CHECK(scene.controller.step(ms * kMs, scene.tracker, scene.profile, PlayerInput()).action == AimAction::kNone);
    }
    scene.tracker.update(nullptr, 0, 352 * kMs, nullptr);
    CHECK(scene.controller.step(352 * kMs, scene.tracker, scene.profile, PlayerInput()).action == AimAction::kTouchUp);
    CHECK(!scene.controller.isTouching());
    CHECK(scene.controller.lockedTrackId() == -1);
}

TEST(target_loss_does_not_acquire_a_coasting_track_when_started_after_the_miss) {
    LossScene scene(false);
    scene.tracker.update(nullptr, 0, 196 * kMs, nullptr);
    AimController fresh(scene.settings, &scene.motion);
    fresh.setCrosshair(1000.0f, 500.0f);
    CHECK(fresh.step(200 * kMs, scene.tracker, scene.profile, PlayerInput()).action == AimAction::kNone);
    CHECK(fresh.lockedTrackId() == -1);
}

TEST(target_loss_uses_a_new_confirmed_enemy_without_waiting_for_the_grace_period) {
    LossScene scene(false);
    scene.tracker.update(nullptr, 0, 188 * kMs, nullptr);
    scene.tracker.update(nullptr, 0, 196 * kMs, nullptr);
    scene.controller.step(200 * kMs, scene.tracker, scene.profile, PlayerInput());
    Detection rival = target(850.0f, 500.0f);
    // A one-frame false positive is not enough to take the lock.
    scene.tracker.update(&rival, 1, 212 * kMs, nullptr);
    scene.controller.step(216 * kMs, scene.tracker, scene.profile, PlayerInput());
    CHECK(scene.controller.telemetry().targetId == -1);
    scene.tracker.update(&rival, 1, 228 * kMs, nullptr);
    scene.controller.step(232 * kMs, scene.tracker, scene.profile, PlayerInput());
    CHECK(scene.controller.telemetry().targetId == -1);
    scene.tracker.update(&rival, 1, 244 * kMs, nullptr);
    scene.controller.step(248 * kMs, scene.tracker, scene.profile, PlayerInput());
    CHECK(scene.controller.lockedTrackId() > 0);
    CHECK(scene.controller.lockedTrackId() != scene.first);
    CHECK(scene.controller.telemetry().targetId == scene.controller.lockedTrackId());
}

TEST(target_loss_reacquires_a_real_target_after_one_dropped_detection) {
    LossScene scene(false);
    scene.tracker.update(nullptr, 0, 196 * kMs, nullptr);
    scene.controller.step(200 * kMs, scene.tracker, scene.profile, PlayerInput());
    scene.tracker.update(scene.enemies, 1, 212 * kMs, nullptr);
    CHECK(scene.controller.step(216 * kMs, scene.tracker, scene.profile, PlayerInput()).action == AimAction::kTouchMove);
    CHECK(scene.controller.lockedTrackId() == scene.first);
    CHECK(scene.controller.telemetry().targetId == scene.first);
}

TEST(target_loss_keeps_interframe_prediction_until_a_result_actually_misses) {
    LossScene scene(false);
    // There has been no new detector result. Normal high-rate pursuit remains enabled between detections.
    const AimOutput out = scene.controller.step(192 * kMs, scene.tracker, scene.profile, PlayerInput());
    CHECK(out.action == AimAction::kTouchMove);
    CHECK(scene.controller.lockedTrackId() == scene.first);
    CHECK(scene.controller.telemetry().targetId == scene.first);
}

TEST(target_loss_picture_nudges_cannot_move_a_missed_track) {
    LossScene scene(false);
    scene.tracker.update(nullptr, 0, 196 * kMs, nullptr);
    TrackView before[kMaxTracks], after[kMaxTracks];
    CHECK(scene.tracker.snapshot(196 * kMs, before, kMaxTracks, true) == 1);
    CHECK(!scene.tracker.nudgeFromPicture(scene.first, 30.0f, -20.0f));
    CHECK(scene.tracker.snapshot(196 * kMs, after, kMaxTracks, true) == 1);
    CHECK_NEAR(after[0].centerX, before[0].centerX, 1e-6);
    CHECK_NEAR(after[0].centerY, before[0].centerY, 1e-6);
}
