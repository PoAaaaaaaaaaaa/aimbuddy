#include <cmath>

#include "core/aim_point.h"
#include "test_harness.h"

using namespace aimbuddy;

// The aim point at each distance. These tests exist because of two specific complaints, and they are written against
// those complaints rather than against the arithmetic:
//
//   1. "the aim point does not match the setting" — the head setting put the crosshair on the neck, or the chest
//      setting put it on the head, at some ranges but not others;
//   2. "with the head selected the crosshair sits above the head" — the point was outside the figure entirely.
//
// Both are geometric properties, so both can be asserted directly: the point is inside the box, it is inside the head
// band when the head is asked for, and it is where the anatomy says at every range.

namespace {

TrackView bodyOfHeight(float heightPx) {
    TrackView view;
    view.centerX = 500.0f;
    view.centerY = 400.0f;
    view.height = heightPx;
    // A standing figure, the way the detector boxes one: three times as tall as it is wide, at any distance.
    view.width = heightPx / 3.0f;
    return view;
}

float topOf(const TrackView& view) { return view.centerY - view.height * 0.5f; }
float bottomOf(const TrackView& view) { return view.centerY + view.height * 0.5f; }

}  // namespace

TEST(aim_point_is_always_inside_the_box_at_every_distance) {
    // The invariant that makes "the crosshair sits above the head" impossible. Whatever the band, the zone or the box
    // size, the point is strictly inside the figure — never above its top edge, never below its feet.
    for (const float height : {400.0f, 220.0f, 110.0f, 90.0f, 55.0f, 44.0f, 24.0f, 18.0f, 12.0f, 6.0f, 3.0f}) {
        const TrackView body = bodyOfHeight(height);
        for (const AimZone zone : {AimZone::kHead, AimZone::kChest, AimZone::kCenter}) {
            for (const DistanceBand band : {DistanceBand::kNear, DistanceBand::kMid, DistanceBand::kFar}) {
                const AimPointResult result = chooseAimPointForBody(body, nullptr, zone, band);
                CHECK(result.point.y > topOf(body) - 1e-3f);
                CHECK(result.point.y < bottomOf(body) + 1e-3f);
                CHECK(result.point.x >= body.centerX - body.width * 0.5f - 1e-3f);
                CHECK(result.point.x <= body.centerX + body.width * 0.5f + 1e-3f);
            }
        }
    }
}

TEST(aim_point_for_the_head_is_inside_the_head_at_every_distance) {
    // The head band is the top of the figure. A point below it is on the neck, whatever the setting says — and a point
    // above the box is off the figure. Both are excluded here, at every size the detector reports.
    for (const float height : {400.0f, 220.0f, 110.0f, 90.0f, 55.0f, 44.0f, 24.0f, 18.0f, 12.0f, 8.0f}) {
        const TrackView body = bodyOfHeight(height);
        for (const DistanceBand band : {DistanceBand::kNear, DistanceBand::kMid, DistanceBand::kFar}) {
            const AimPointResult result = chooseAimPointForBody(body, nullptr, AimZone::kHead, band);
            CHECK(result.insideHeadBand);
            // Where the head is big enough to hold the point inside both the box and the band, both must hold. Below
            // that the two constraints meet, and the band is kept while `headTooSmall` says why.
            if (!result.headTooSmall) {
                CHECK(result.fraction <= kHeadBandShare + 1e-3f);
            }
            CHECK(result.fraction > 0.0f);   // and not on the very top edge either
        }
    }
}

TEST(aim_point_for_the_chest_is_below_the_head_band) {
    // The other half of "the aim point does not match the setting": the chest setting must not land in the head band
    // at any distance, or a player asking for the chest is getting the head.
    for (const float height : {400.0f, 220.0f, 110.0f, 90.0f, 55.0f, 44.0f, 24.0f}) {
        const TrackView body = bodyOfHeight(height);
        for (const DistanceBand band : {DistanceBand::kNear, DistanceBand::kMid, DistanceBand::kFar}) {
            const AimPointResult result = chooseAimPointForBody(body, nullptr, AimZone::kChest, band);
            CHECK(result.fraction > kHeadBandShare);
        }
    }
}

TEST(aim_point_for_the_centre_is_the_middle_at_every_distance) {
    for (const float height : {400.0f, 220.0f, 90.0f, 44.0f, 24.0f}) {
        const TrackView body = bodyOfHeight(height);
        for (const DistanceBand band : {DistanceBand::kNear, DistanceBand::kMid, DistanceBand::kFar}) {
            const AimPointResult result = chooseAimPointForBody(body, nullptr, AimZone::kCenter, band);
            CHECK_NEAR(result.fraction, 0.5, 1e-3);
        }
    }
}

TEST(aim_point_at_a_distance_never_moves_between_head_and_chest) {
    // The complaint in one assertion. As a target comes closer, the head point has to stay in the head band and the
    // chest point has to stay below it, at every step of the way. A point that crosses between the two as the box
    // crosses a threshold is exactly the "it aims at the wrong place" report.
    float previousHeadFraction = -1.0f;
    for (float height = 24.0f; height <= 400.0f; height += 2.0f) {
        const TrackView body = bodyOfHeight(height);
        const AimPointResult head = chooseAimPointOn(body, nullptr, AimZone::kHead);
        const AimPointResult chest = chooseAimPointOn(body, nullptr, AimZone::kChest);
        CHECK(head.fraction <= kHeadBandShare + 1e-4f);
        CHECK(chest.fraction > kHeadBandShare);
        // The head point must not jump: it moves by at most a small share of the box between two sizes two pixels
        // apart, so a target walking towards the camera does not make the crosshair jitter.
        if (previousHeadFraction >= 0.0f) {
            CHECK(std::fabs(head.fraction - previousHeadFraction) < 0.02f);
        }
        previousHeadFraction = head.fraction;
    }
}

TEST(a_detected_head_inside_the_body_is_used) {
    // When the model detects heads, that is a measurement and it beats the shape estimate. The point is the head's
    // centre, and it is inside the body.
    const TrackView body = bodyOfHeight(200.0f);
    TrackView head;
    head.centerX = body.centerX + 2.0f;
    head.centerY = topOf(body) + 10.0f;
    head.width = 22.0f;
    head.height = 24.0f;
    const AimPointResult result = chooseAimPointForBody(body, &head, AimZone::kHead, DistanceBand::kMid);
    CHECK(result.usedDetectedHead);
    CHECK_NEAR(result.point.x, head.centerX, 1e-3);
    CHECK_NEAR(result.point.y, head.centerY, 1e-3);
}

TEST(a_head_that_is_not_inside_this_body_is_not_used) {
    // This is the bug that produced "the crosshair sits above the head": a head detected for a figure standing behind
    // this one was accepted, and its centre put the crosshair above the body entirely. A head belongs to a body only
    // when it is inside that body's box.
    const TrackView body = bodyOfHeight(200.0f);
    TrackView behind;
    behind.centerX = body.centerX;
    behind.centerY = topOf(body) - 40.0f;   // above this body's top edge
    behind.width = 22.0f;
    behind.height = 24.0f;
    CHECK(!headBelongsToBody(body, behind));
    const AimPointResult result = chooseAimPointForBody(body, &behind, AimZone::kHead, DistanceBand::kMid);
    CHECK(!result.usedDetectedHead);
    CHECK(result.point.y > topOf(body));   // still inside the body it was asked about

    // A box down at the legs is inside the rectangle but is not this body's head.
    TrackView atTheKnees;
    atTheKnees.centerX = body.centerX;
    atTheKnees.centerY = topOf(body) + body.height * 0.8f;
    atTheKnees.width = 22.0f;
    atTheKnees.height = 24.0f;
    CHECK(!headBelongsToBody(body, atTheKnees));

    // A second body nested inside this one is not a head either.
    TrackView secondBody;
    secondBody.centerX = body.centerX;
    secondBody.centerY = topOf(body) + 20.0f;
    secondBody.width = 40.0f;
    secondBody.height = body.height * 0.9f;
    CHECK(!headBelongsToBody(body, secondBody));
}

TEST(the_far_band_aims_low_in_the_head_and_the_near_band_at_its_centre) {
    // The distance correction, stated as a property. It is deliberately inside the head: at long range the box's top
    // edge is uncertain by about a pixel, so the lower part of the head is the part that is reliably measured. It is
    // not a move down the body — that would be aiming at the chest while the player asked for the head.
    const TrackView far_ = bodyOfHeight(30.0f);
    const TrackView near_ = bodyOfHeight(300.0f);
    const AimPointResult farResult = chooseAimPointForBody(far_, nullptr, AimZone::kHead, DistanceBand::kFar);
    const AimPointResult nearResult = chooseAimPointForBody(near_, nullptr, AimZone::kHead, DistanceBand::kNear);
    CHECK(farResult.fraction > nearResult.fraction);        // lower in the head
    CHECK(farResult.fraction <= kHeadBandShare + 1e-4f);    // but still inside it
    CHECK(nearResult.fraction <= kHeadBandShare + 1e-4f);
}

TEST(a_head_too_small_to_be_aimed_at_is_reported) {
    // Below about 18 px of box the head is a couple of pixels tall and the detector's own jitter is the same size.
    // The assist still aims as close as the geometry allows, and says it could not do better, rather than claiming a
    // precision it does not have.
    const TrackView tiny = bodyOfHeight(12.0f);
    const AimPointResult result = chooseAimPointForBody(tiny, nullptr, AimZone::kHead, DistanceBand::kFar);
    CHECK(result.headTooSmall);
    CHECK(result.point.y > topOf(tiny));
    const TrackView workable = bodyOfHeight(60.0f);
    CHECK(!chooseAimPointForBody(workable, nullptr, AimZone::kHead, DistanceBand::kFar).headTooSmall);
}

TEST(the_distance_bands_are_read_from_the_box_height) {
    CHECK(bandForHeight(300.0f) == DistanceBand::kNear);
    CHECK(bandForHeight(110.0f) == DistanceBand::kNear);
    CHECK(bandForHeight(109.0f) == DistanceBand::kMid);
    CHECK(bandForHeight(56.0f) == DistanceBand::kMid);
    CHECK(bandForHeight(55.0f) == DistanceBand::kFar);
    CHECK(bandForHeight(20.0f) == DistanceBand::kFar);
}

TEST(a_squatting_target_aims_towards_the_middle_of_what_is_visible) {
    // Only the head and shoulders show over cover: the box is nearly square, and the head is no longer a tenth of the
    // way down it. The point moves towards the centre of what can be seen, which is the only sensible reading.
    TrackView squatting;
    squatting.centerX = 500.0f;
    squatting.centerY = 400.0f;
    squatting.width = 60.0f;
    squatting.height = 60.0f;   // as tall as wide
    const AimPointResult result = chooseAimPointForBody(squatting, nullptr, AimZone::kHead, DistanceBand::kMid);
    CHECK(result.fraction > 0.1f);              // lower than a standing figure's head
    CHECK(result.fraction <= kHeadBandShare);   // still inside the head band of what is visible
}
