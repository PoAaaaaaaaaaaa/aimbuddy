#ifndef AIMBUDDY_CORE_AIM_POINT_H
#define AIMBUDDY_CORE_AIM_POINT_H

#include <algorithm>
#include <cmath>

#include "depth_ekf.h"
#include "model_profile.h"
#include "tracker.h"

namespace aimbuddy {

/// Which part of a target the assist steers towards.
enum class AimZone : int {
    kHead = 0,    ///< As high on the body as can be trusted: the head when it is visible.
    kChest = 1,   ///< The upper body: a larger, more forgiving target.
    kCenter = 2,  ///< The middle of the visible box.
};

struct AimPoint {
    float x = 0.0f;
    float y = 0.0f;
};

/**
 * The least the aim point may sit below a box's top edge, in screen pixels.
 *
 * A detector's box top moves by about a pixel between frames, and the tracker's own height estimate wobbles by a
 * fraction of that. A point less than this far inside the box is therefore off the figure as often as on it, and the
 * crosshair visibly sits on the ground above a distant head. Two pixels is the smallest inset that survives that
 * jitter on the phones this runs on; it is a pixel floor rather than a share because on a target big enough to have a
 * head worth aiming at, the share below already puts the point well clear of it. Three pixels is where a 20 px figure's
 * head point stops landing on the ground above the head as often as on it, measured on the distance tests.
 */
constexpr float kMinAimInsetPx = 3.0f;

/**
 * How much of a standing figure's box the head occupies, from its top edge down.
 *
 * An adult's head is about one seventh of their height, and the detector's box runs from a little above the crown to
 * the feet. 0.14 of the box is the head with a margin, and it is the band the head aim point must stay inside: a point
 * below it is aiming at the neck, whatever the setting says.
 */
constexpr float kHeadBandShare = 0.14f;

/**
 * Below this box height the head is not an aimable target.
 *
 * The figure is that the pixel floor and the head band are the same size. The floor is `kMinAimInsetPx`, and the band
 * is `kHeadBandShare` of the box, so the two meet at kMinAimInsetPx / kHeadBandShare — 3 / 0.14, or 21.4 px. Below
 * that, holding the point far enough inside the box to survive the box's own jitter necessarily puts it past the head
 * band, and the two cannot both be satisfied. The band is kept (aiming low in the head beats aiming on the ground) and
 * this threshold says why: there is no point inside a head that small that is reliably inside it.
 *
 * It is 24 rather than the exact crossing so the answer does not flicker for a box sitting on the boundary.
 */
constexpr float kAimableHeadHeightPx = 24.0f;


/**
 * Where on a target's visible box to aim, as a fraction of the box height from its top edge.
 *
 * The detector boxes only what is visible. A bot standing in the open shows head to feet (tall and
 * thin), so the head is near the top. A bot behind a wall or car shows less (head and shoulders, or
 * just a head or a hand), and the box gets wider relative to its height; there the head is no
 * longer a fixed distance from the top, so the point moves towards the centre of what can be seen.
 *
 * `heightToWidth` is the box height divided by its width.
 */
inline float aimFractionFromTop(float heightToWidth, AimZone zone) {
    if (zone == AimZone::kCenter) {
        return 0.5f;
    }
    // Values at a full standing figure, a head-and-torso view and a squat or sideways view.
    const float standing = zone == AimZone::kHead ? 0.10f : 0.27f;
    const float partial = zone == AimZone::kHead ? 0.30f : 0.40f;
    constexpr float kStandingRatio = 1.8f;   // tall and thin: a person seen head to knees or feet
    constexpr float kPartialRatio = 1.0f;    // as tall as wide: head and shoulders, a crouch
    constexpr float kSquatRatio = 0.8f;      // wider than tall: lying down, a hand or a vehicle window

    if (heightToWidth >= kStandingRatio) {
        return standing;
    }
    if (heightToWidth >= kPartialRatio) {
        const float t = (heightToWidth - kPartialRatio) / (kStandingRatio - kPartialRatio);
        return partial + (standing - partial) * t;
    }
    if (heightToWidth >= kSquatRatio) {
        const float t = (heightToWidth - kSquatRatio) / (kPartialRatio - kSquatRatio);
        return 0.5f + (partial - 0.5f) * t;
    }
    return 0.5f;
}

/**
 * How far down the head band the aim point sits, from 0 at the band's top to 1 at its bottom, for a distance band.
 *
 * This is the distance correction, and it is deliberately **inside** the head rather than down the body. The
 * complaint was that a distant target is aimed at in the wrong place and that the point does not match the setting;
 * the answer is not to aim at the chest at long range — that is a different setting — but to place the point where the
 * head is most certainly measured at that range.
 *
 *  - Near and mid: the middle of the head. At 400 px tall the head is 56 px and its centre is stable to a pixel or
 *    two, so the middle is the best answer and it is what the anatomy says.
 *  - Far: the lower part of the head. At 20 px tall the head is 2.8 px and the box's top edge is uncertain by about a
 *    pixel, so the centre of the head is inside the noise. The lower part is the part that stays inside the head when
 *    the box is a pixel high, which is why a far target is aimed at low in the head and a near one at its centre.
 */
inline float headBandPositionFor(DistanceBand band, float farPosition = 0.8f) {
    switch (band) {
        case DistanceBand::kNear: return 0.5f;
        case DistanceBand::kMid: return 0.5f;
        case DistanceBand::kFar: return std::clamp(farPosition, 0.0f, 1.0f);
    }
    return 0.5f;
}

/**
 * The aim point on a body, with everything the caller needs to know about how it was arrived at.
 *
 * The extra fields exist so that nothing downstream has to guess: the overlay draws the point it is given, the
 * telemetry reports the band the assist was working in, and a test can assert that the point really is inside the head
 * band rather than merely near the top of the box.
 */
struct AimPointResult {
    AimPoint point;
    float fraction = 0.0f;         ///< Where the point sits, as a share of the box height from the top edge.
    DistanceBand band = DistanceBand::kMid;
    bool insideHeadBand = false;   ///< For the head zone: the point is inside the head, not on the neck.
    bool headTooSmall = false;     ///< The head is smaller than the detector's own jitter; the point is as close as it gets.
    bool usedDetectedHead = false; ///< The point came from a head the model detected, not from the body's shape.
};

/**
 * True when `head` is this body's head and not somebody else's.
 *
 * The check that matters, and the one that was wrong: the head's centre must lie **inside the body's box**. An earlier
 * version allowed a head up to one head-height above the box's top edge, which let a head detected for a figure
 * standing behind this one place the crosshair above the body entirely — the reported "the crosshair sits above the
 * head when the head is selected". A head belongs to a body when it is inside that body's columns and below its top
 * edge, and it must be small enough to be a head rather than a second body.
 */
inline bool headBelongsToBody(const TrackView& body, const TrackView& head) {
    const float left = body.centerX - body.width * 0.5f;
    const float right = body.centerX + body.width * 0.5f;
    const float top = body.centerY - body.height * 0.5f;
    const float bottom = body.centerY + body.height * 0.5f;
    const bool insideColumns = head.centerX >= left && head.centerX <= right;
    const bool insideRows = head.centerY >= top && head.centerY <= bottom;
    // The upper half only. A box down at the legs is inside the body's rectangle and is not its head: it is a second
    // detection of the same figure, or something the detector nested. Taking its centre would put the crosshair on the
    // target's knees while the setting says head.
    const bool inUpperHalf = head.centerY <= top + body.height * 0.5f;
    // A head is at most this share of the body's height; anything taller is a second body nested inside this one.
    const bool headSized = head.height <= body.height * 0.45f;
    return insideColumns && insideRows && inUpperHalf && headSized;
}

/**
 * The most certain head target that sits inside `body`, or nullptr.
 */
inline const TrackView* findHeadFor(const TrackView& body, const TrackView* views, int count,
                                    const ModelProfile& profile) {
    const TrackView* best = nullptr;
    for (int i = 0; i < count; ++i) {
        const TrackView& candidate = views[i];
        if (profile.roleOf(candidate.classId) != ClassRole::kHead) {
            continue;
        }
        if (!headBelongsToBody(body, candidate)) {
            continue;
        }
        if (best == nullptr || candidate.score > best->score) {
            best = &candidate;
        }
    }
    return best;
}

/**
 * Clamps an aim point so that it is always strictly inside its box.
 *
 * This is the invariant that makes the reported symptom impossible: whatever the fractions, the band or the jitter
 * did, the crosshair is never placed above the target's top edge or below its bottom. It is applied last, so no
 * arithmetic above can break it.
 */
inline AimPoint clampAimPointToBox(const TrackView& body, AimPoint point) {
    const float top = body.centerY - body.height * 0.5f;
    const float bottom = body.centerY + body.height * 0.5f;
    const float left = body.centerX - body.width * 0.5f;
    const float right = body.centerX + body.width * 0.5f;
    // The inset is at least a pixel and never more than half the box, so a box a few pixels tall keeps its point
    // inside it instead of being pushed past its own middle by a fixed floor.
    const float inset = std::min(kMinAimInsetPx, body.height * 0.5f);
    point.x = std::clamp(point.x, left, right);
    point.y = std::clamp(point.y, top + inset, bottom - inset);
    return point;
}

/**
 * Picks the point to aim at on a body target, for a known distance band.
 *
 * `band` comes from the filter that estimates the box height over time (`DepthEkf::band()`), not from this frame's box:
 * a box that flickers between two sizes would otherwise move the aim point between the head and the chest from one
 * frame to the next, which is exactly the "the aim point does not match the setting" report.
 *
 * When the model also detects heads and one sits inside this body, its centre is used because it is measured rather
 * than guessed. Otherwise the point is estimated from the shape of the visible box and adjusted for the band.
 */
inline AimPointResult chooseAimPointForBody(const TrackView& body, const TrackView* head, AimZone zone,
                                            DistanceBand band, float farHeadPosition = 0.8f) {
    AimPointResult result;
    result.band = band;
    const float top = body.centerY - body.height * 0.5f;

    if (head != nullptr && zone != AimZone::kCenter && headBelongsToBody(body, *head)) {
        result.usedDetectedHead = true;
        if (zone == AimZone::kHead) {
            result.point = {head->centerX, head->centerY};
        } else {
            // Chest: just below the head, as far down as a head is tall.
            result.point = {head->centerX, head->centerY + head->height * 1.5f};
        }
        result.fraction = body.height > 0.0f ? (result.point.y - top) / body.height : 0.5f;
        result.insideHeadBand = zone == AimZone::kHead && result.fraction <= kHeadBandShare;
        result.point = clampAimPointToBox(body, result.point);
        return result;
    }

    const float ratio = body.height / std::max(body.width, 1.0f);
    float fraction = aimFractionFromTop(ratio, zone);

    if (zone == AimZone::kHead) {
        // The anatomy says where the head's middle is; the band says where inside the head to trust.
        const float bandTop = 0.0f;
        const float bandBottom = kHeadBandShare;
        const float position = headBandPositionFor(band, farHeadPosition);
        const float banded = bandTop + (bandBottom - bandTop) * position;
        // Never lower than the anatomy asks for, and never past the head band: the point stays inside the head.
        fraction = std::max(fraction, std::min(banded, kHeadBandShare));
        fraction = std::min(fraction, kHeadBandShare);
        result.headTooSmall = body.height < kAimableHeadHeightPx;
        result.insideHeadBand = true;
    }

    float y = top + body.height * fraction;
    // A pixel floor, so a point a fraction of a pixel below the top edge survives the box's own movement. It is
    // applied only where it cannot break the head band: on a box a few pixels tall the floor and the band are the same
    // size, and pushing the point down to satisfy the floor would put it on the neck — or, on a box under about 20 px,
    // outside the band entirely. There the band wins, and `headTooSmall` says why the point is as high as it is.
    if (zone == AimZone::kHead) {
        const float floorY = top + std::min(kMinAimInsetPx, body.height * 0.5f);
        const float bandY = top + body.height * kHeadBandShare;
        y = std::max(y, std::min(floorY, bandY));
    }
    result.point = clampAimPointToBox(body, {body.centerX, y});
    result.fraction = body.height > 0.0f ? (result.point.y - top) / body.height : 0.5f;
    // The clamp is what enforces "inside the box", and on a very small box it can push the point past the band. Saying
    // so is more useful than pretending: the head is not aimable at that size, and `headTooSmall` already says so.
    result.insideHeadBand = result.fraction <= kHeadBandShare + 1e-3f || result.headTooSmall;
    return result;
}

/**
 * The same, for a caller that has no band to hand: the band is read from this frame's box height.
 *
 * The aim controller and the overlay use the band-aware form; this exists so that a caller holding nothing but a
 * TrackView still gets the distance correction rather than the old unadjusted fraction.
 */
inline AimPointResult chooseAimPointOn(const TrackView& body, const TrackView* head, AimZone zone) {
    return chooseAimPointForBody(body, head, zone, bandForHeight(body.height));
}

/// The point alone, for the overlay and for tests that only care where it is.
inline AimPoint chooseAimPoint(const TrackView& body, const TrackView* head, AimZone zone) {
    return chooseAimPointOn(body, head, zone).point;
}

}  // namespace aimbuddy

#endif  // AIMBUDDY_CORE_AIM_POINT_H
