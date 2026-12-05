#include <cmath>

#include "core/depth_ekf.h"
#include "test_harness.h"

using namespace aimbuddy;

// The distance filter. What it is for is one number the detector does not give: how far away a target is, read from
// how tall its box is. These tests are written against the failure the filter exists to prevent — an aim point chosen
// for the wrong distance band, and a band that flickers between frames — not against the filter's internals.

namespace {

/// Feeds a constant box height for `frames` frames at 30 Hz and returns the estimate.
DepthEkf::Estimate settle(float height, int frames, float score = 0.9f) {
    DepthEkf filter;
    filter.reset(height);
    for (int i = 0; i < frames; ++i) {
        filter.predict(1.0f / 30.0f);
        filter.update(height, score);
    }
    return filter.estimate();
}

}  // namespace

TEST(depth_ekf_reads_a_constant_box_as_its_own_height) {
    for (const float height : {220.0f, 120.0f, 44.0f, 24.0f}) {
        const DepthEkf::Estimate estimate = settle(height, 40);
        CHECK(estimate.valid);
        CHECK_NEAR(estimate.height, height, 0.02 * height);
        CHECK(estimate.heightSigma < 0.05f * height);
    }
}

TEST(depth_ekf_turns_height_into_a_distance_band) {
    CHECK(settle(220.0f, 40).band == DistanceBand::kNear);
    CHECK(settle(120.0f, 40).band == DistanceBand::kNear);   // 120 >= kNearHeightPx (110)
    CHECK(settle(90.0f, 40).band == DistanceBand::kMid);     // between 55 and 110
    CHECK(settle(80.0f, 40).band == DistanceBand::kMid);
    CHECK(settle(24.0f, 40).band == DistanceBand::kFar);
    CHECK(settle(16.0f, 40).band == DistanceBand::kFar);
}

TEST(depth_ekf_depth_falls_as_the_box_grows) {
    // Depth is only a scale, but it has to move the right way: a bigger box is a closer target.
    const DepthEkf::Estimate far_ = settle(40.0f, 40);
    const DepthEkf::Estimate near_ = settle(160.0f, 40);
    CHECK(near_.depth < far_.depth);
    CHECK_NEAR(near_.depth * 4.0f, far_.depth, 0.15 * far_.depth);
}

TEST(depth_ekf_does_not_change_band_on_a_box_that_wobbles_around_the_threshold) {
    // This is the failure that made the aim point jump between the head and the chest from one frame to the next. A
    // box sitting exactly on a threshold, with detector noise, must stay in one band.
    DepthEkf filter;
    filter.reset(kNearHeightPx);
    int changes = 0;
    DistanceBand last = filter.band();
    for (int i = 0; i < 200; ++i) {
        // A box that alternates either side of the threshold by a few percent, the way a real one does.
        const float height = kNearHeightPx * (1.0f + (i % 2 == 0 ? 0.03f : -0.03f));
        filter.predict(1.0f / 30.0f);
        filter.update(height, 0.9f);
        if (filter.band() != last) {
            ++changes;
            last = filter.band();
        }
    }
    CHECK(changes == 0);
}

TEST(depth_ekf_follows_a_target_walking_towards_the_camera) {
    // A target closing at a constant rate: its box grows. The filter has to keep up and to report the growth, because
    // that growth is the only signal that the target is coming closer.
    DepthEkf filter;
    filter.reset(60.0f);
    for (int i = 0; i < 90; ++i) {
        const float t = static_cast<float>(i) / 30.0f;
        filter.predict(1.0f / 30.0f);
        filter.update(60.0f * std::exp(0.25f * t), 0.9f);   // 25% growth a second
    }
    const DepthEkf::Estimate estimate = filter.estimate();
    CHECK(estimate.height > 90.0f);          // it really did grow
    CHECK(estimate.logHeightRate > 0.1f);    // and the filter saw it coming
    CHECK(estimate.closingPxS > 0.0f);
}

TEST(depth_ekf_predicts_the_height_ahead) {
    DepthEkf filter;
    filter.reset(60.0f);
    for (int i = 0; i < 90; ++i) {
        const float t = static_cast<float>(i) / 30.0f;
        filter.predict(1.0f / 30.0f);
        filter.update(60.0f * std::exp(0.25f * t), 0.9f);
    }
    const float now = filter.estimate().height;
    const float ahead = filter.predictHeight(0.1f);
    CHECK(ahead > now);   // a target coming closer is bigger a moment later
}

TEST(depth_ekf_doubts_a_single_wild_box) {
    // One frame in which the detector reports a box ten times too tall must not move the estimate much. This is the
    // stray box of a real match: it must not make the aim point jump to the head of a target that is not there.
    DepthEkf filter;
    filter.reset(80.0f);
    for (int i = 0; i < 40; ++i) {
        filter.predict(1.0f / 30.0f);
        filter.update(80.0f, 0.9f);
    }
    const float before = filter.estimate().height;
    filter.predict(1.0f / 30.0f);
    filter.update(800.0f, 0.9f);
    const float after = filter.estimate().height;
    CHECK(after < before * 1.6f);   // it moved, but nowhere near the stray box
}

TEST(depth_ekf_keeps_a_distant_target_stable) {
    // The case the whole feature is for: a target 24 px tall, which is the far side of a street. Its height estimate
    // has to be steady enough that the aim point does not move between frames.
    DepthEkf filter;
    filter.reset(24.0f);
    float minHeight = 1e9f;
    float maxHeight = 0.0f;
    for (int i = 0; i < 120; ++i) {
        const float noise = (i % 3 == 0 ? 0.8f : (i % 3 == 1 ? -0.8f : 0.0f));
        filter.predict(1.0f / 30.0f);
        filter.update(24.0f + noise, 0.8f);
        if (i > 20) {
            const float height = filter.estimate().height;
            minHeight = std::min(minHeight, height);
            maxHeight = std::max(maxHeight, height);
        }
    }
    CHECK(maxHeight - minHeight < 2.0f);   // under two pixels of movement on a 24 px box
    CHECK(filter.band() == DistanceBand::kFar);
}

TEST(depth_ekf_survives_nonsense_input) {
    DepthEkf filter;
    filter.reset(80.0f);
    for (int i = 0; i < 20; ++i) {
        filter.predict(1.0f / 30.0f);
        filter.update(80.0f, 0.9f);
    }
    // A zero height, a negative one, and an enormous one: none may make the estimate invalid or not finite.
    for (const float bad : {0.0f, -5.0f, 1e9f}) {
        filter.predict(1.0f / 30.0f);
        filter.update(bad, 0.9f);
        const DepthEkf::Estimate estimate = filter.estimate();
        CHECK(estimate.valid);
        CHECK(std::isfinite(estimate.height));
        CHECK(estimate.height > 0.0f);
    }
}

TEST(depth_ekf_band_hysteresis_needs_a_real_change) {
    // A box that grows just past the near threshold and then comes back must not change band on the way out.
    DepthEkf filter;
    filter.reset(80.0f);
    for (int i = 0; i < 30; ++i) {
        filter.predict(1.0f / 30.0f);
        filter.update(80.0f, 0.9f);
    }
    CHECK(filter.band() == DistanceBand::kMid);
    // Just over the threshold, but inside the hysteresis margin: still mid.
    for (int i = 0; i < 10; ++i) {
        filter.predict(1.0f / 30.0f);
        filter.update(kNearHeightPx * 1.05f, 0.9f);
    }
    CHECK(filter.band() == DistanceBand::kMid);
    // Clear past it: now near.
    for (int i = 0; i < 30; ++i) {
        filter.predict(1.0f / 30.0f);
        filter.update(kNearHeightPx * 1.35f, 0.9f);
    }
    CHECK(filter.band() == DistanceBand::kNear);
}
