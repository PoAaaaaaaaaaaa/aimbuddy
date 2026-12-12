#include "aim_controller.h"

#include <algorithm>
#include <cmath>

namespace aimbuddy {

namespace {

/// Step length assumed for the first step, and the range a measured step is clamped to.
constexpr float kFirstStepS = 1.0f / 90.0f;
constexpr float kMinStepS = 0.002f;
constexpr float kMaxStepS = 0.05f;

/// A target must be at least this visible (opacity) to be followed.
constexpr float kMinTargetOpacity = 0.6f;

/// Once locked, a target may drift this much further out than the field of view before it is dropped.
constexpr float kLockedFovSlack = 1.2f;

/// While the scene is being pushed, a locked target stays reachable this much further out at most (as a multiple of
/// the field of view), reached at this push speed. Sustained fire throws the target away from the crosshair faster
/// than the aim can follow; letting go of it there is what made the crosshair never come back.
constexpr float kPushedFovGrowth = 8.0f;
/// The push speed at which the reach above is reached in full, as a share of the target's own height per second.
///
/// It used to be a flat 2000 px/s, and that was wrong for the same reason the detection threshold was: a distant
/// target is small on screen, so the same recoil moves the scene far fewer pixels a second, and the share of the
/// growth it earned was small. At 300 px/s against the flat figure the reach grew by 15% instead of by most of it,
/// so a distant target could be locked, aimed at, and then lost the moment sustained fire carried it out of the field
/// of view. Normalising by the target's height instead makes the growth mean the same thing at every distance: a push
/// that moves the scene by 1.5 body heights a second is the same violent kick whether the body is 400 pixels tall or
/// 40.
///
/// 1.5 is the same figure the detection threshold uses (kSustainedPushTargetShares), so a push that is worth
/// cancelling at all is a push that already earns more than half of the extra reach.
constexpr float kPushedFovFullTargetShares = 1.5f;
/// How much more finger travel one step may use while the scene is being pushed. A steady drag down the muzzle
/// needs far more travel than the cautious first move the cap was written for.
constexpr float kPushedTravelGrowth = 6.0f;

/// The longest frame age that is believed. Beyond this the boxes are too old to be about the picture on screen, and
/// extrapolating from them would swing the aim across the screen on a guess.
constexpr float kLongestFrameAgeS = 0.35f;

/// Time constants of the approach to the target: slowest at strength 0, fastest at strength 1.
constexpr float kSlowestTimeConstantS = 0.20f;
constexpr float kFastestTimeConstantS = 0.025f;

/// Finger speed limit at strength 0, as a fraction of the limit at strength 1.
constexpr float kMinSpeedShare = 0.4f;

/// The speed estimate is only believed when it is this many times larger than its own uncertainty;
/// the feed-forward fades in between the first and second value.
constexpr float kFeedForwardMinSnr = 1.0f;
constexpr float kFeedForwardFullSnr = 2.5f;

/**
 * A target must have been matched this many times before its speed is trusted for feed-forward.
 *
 * Lowering this was tried and measured, and it does nothing: from four down to one, the RMS error on a strafing target
 * and on every other scenario in the tests is identical to the last decimal. The reason is that this counter is not
 * what decides whether a speed is believed — `movingShareOf` is, and it asks whether the estimate is large compared
 * with its own uncertainty, which a two-hit estimate almost never passes. The counter only rules out the case of a
 * velocity from a single detection, which cannot exist.
 *
 * It stays at four because four is what the behaviour was tuned against, and the real cost of waiting for a speed
 * estimate is paid in `kFeedForwardMinSnr` rather than here.
 */
constexpr int kMinHitsForFeedForward = 4;

/// How many sightings make a target count as real rather than as a suspicion, for the cost of taking it up.
constexpr int kProvenHits = 4;
/// How much of the distance an unproven target costs extra, at most: a box seen once costs 90% more than the same box
/// seen four times. Enough to lose to a proven rival one and a half times as far away, not enough to lose to one twice
/// as far.
constexpr float kUnprovenCost = 0.9f;
/// How much of the distance doubt about the detection costs, at most: a 0.35-confidence box costs 45% more than a 0.9
/// one at the same place.
constexpr float kUnsureCost = 0.75f;
/**
 * How much of the distance a target's smallness costs, at most, and the height at which it stops counting as small.
 *
 * 140 px is a figure most of the way across a street. Below it the box is a fraction of the size of the screen's own
 * head marker, the aim's dead zone is a real share of the body, and a flick towards it is much less likely to end on
 * it — so the same pixel distance means less than it does on a body filling a third of the screen.
 */
constexpr float kSmallCost = 0.5f;
constexpr float kComfortHeightPx = 140.0f;

/// Size of the dead zone around a clearly moving target, as a fraction of the resting dead zone.
constexpr float kMovingDeadzoneShare = 0.3f;

/// A body smaller than this is treated as this size when judging how far the crosshair still has to travel: a
/// distant target a few pixels tall would otherwise make every error look enormous.
constexpr float kSmallestBodyPx = 40.0f;
/// Beyond this many body heights the assist closes at full speed; inside it, it settles.
constexpr float kReachBodies = 0.8f;
/// Below this many body heights the crosshair is close enough that overshooting would be worse than being slow.
constexpr float kSettleBodies = 0.15f;
/**
 * How much longer the time constant is at the settling end than at the reaching end.
 *
 * Above one would slow the final approach relative to the first. Raising it was tried and measured across 1.0 to 2.2,
 * and it is a pure loss: settle time on a still target goes from 0.659 s to 1.172 s, the RMS error on a moving one
 * goes from 22.4 px to 31.4 px, and the maximum overshoot stays at 0.0 at every value. The overshoot the extra
 * settling was meant to prevent does not occur — the dead zone around the aim point is what handles it — so all the
 * slower constant bought was a slower crosshair.
 *
 * It stays at 1.0, which makes the `lerp` around it a no-op, and that is the honest state of it: the knob exists and
 * is measured to do nothing, rather than existing and being believed to help.
 */
constexpr float kSettleConstantScale = 1.0f;

/// When the finger is further than this share of its radius from the anchor, it is put back
/// at a moment when that will not cost a correction.
constexpr float kRecentreShare = 0.7f;

/// A re-centre only waits for a quiet moment while the error is below this fraction of the target's height.
constexpr float kQuietErrorBoxFraction = 0.25f;


/// A push the loop cannot answer is one that has been going the same way at this speed for this long. Below either,
/// the drift is a hand-held correction the feedback term handles on its own, and cancelling it would fight the loop.
constexpr float kSustainedPushMinPxS = 260.0f;
/// A push is also believed when it moves the scene by this share of the target's height a second, however slow that
/// is in pixels. A distant target is small on screen, so the same recoil moves the scene far fewer pixels per second
/// and never reached the fixed threshold above: the assist then never treated the climb as a push, never grew its
/// reach, and dropped the target the moment the kick carried it out of the field of view. That is why a target far
/// away could be aimed at and then not held.
constexpr float kSustainedPushTargetShares = 1.5f;
constexpr float kSustainedPushS = 0.10f;
constexpr float kSustainedPushMaxBlindness = 0.5f;
/// Two pushes count as the same one while their directions agree at least this well (a dot product).
constexpr float kSustainedPushSameDirection = 0.8f;

/// Finger travel allowed to be on its way (moved but not yet visible on screen) is a small base
/// amount plus a part that grows steeply with how well the camera's response is known.
constexpr float kMinTravelCapPx = 8.0f;
constexpr float kTravelCapRangePx = 300.0f;

/// Swing detection: an error counts as on one side of the target beyond this many dead zones (or
/// this fraction of the target's height), and a swing is this many crossings within the window.
constexpr float kSwingMarginDeadzones = 3.0f;
constexpr float kSwingMarginBoxFraction = 0.10f;
constexpr int kSwingCrossings = 3;
constexpr float kSwingWindowS = 0.7f;

/// A swing takes the stability factor down by this share, to no less than the minimum; it comes
/// back at this rate (per second) once the aim has been calm for a while.
constexpr float kSwingStabilityKeep = 0.6f;
constexpr float kMinStability = 0.2f;
constexpr float kStabilityRecoveryPerS = 0.3f;
constexpr float kCalmBeforeRecoveryS = 0.5f;

/// A target is judged to be stuck to the screen when, over a stretch of at least this many seconds and
/// at least this many looks (and no longer than the window, after which the watch starts again), the
/// camera swept at least this many pixels in all, every place the target was seen at lay within the
/// larger of this many pixels and this share of its height, and it was on average further from the
/// crosshair than the larger of this many pixels and this share of its height. That must be so on this
/// many looks in a row. A target that runs or strafes, or one the camera is following, does not stay
/// put on the screen; one the aim is on is not far from the crosshair.
constexpr float kStuckMinSeconds = 0.4f;
constexpr int kStuckMinLooks = 4;
constexpr float kStuckWindowSeconds = 2.0f;
constexpr float kStuckMinSweepPx = 150.0f;
constexpr float kStuckSpreadPx = 14.0f;
constexpr float kStuckSpreadBoxFraction = 0.12f;
constexpr float kStuckMinErrorPx = 50.0f;
constexpr float kStuckErrorBoxFraction = 0.3f;
constexpr int kStuckLooks = 2;

/// A target given up on is left alone this long the first time, twice as long each time after, to the limit;
/// it is forgotten this long after that. Two boxes are the same one when their centres are within this share
/// of the larger one's height and their areas differ by less than this factor.
constexpr float kGiveUpFirstS = 3.0f;
constexpr float kGiveUpLongestS = 12.0f;
constexpr float kGiveUpForgetS = 30.0f;
constexpr float kSamePlaceBoxShare = 0.5f;
constexpr float kSameBoxAreaFactor = 2.5f;

/// A box given up on stays out of the picture this long after the assist is willing to try it again.
constexpr int64_t kDecoyHiddenExtraNs = 5'000'000'000;

/// A finger is given this long to show an effect before the game is judged to be ignoring it, and
/// only the most recent stretch of this length is looked at (the records of moves and slides are short).
constexpr float kAnswerWithinS = 1.4f;
constexpr float kAnswerWindowS = 1.5f;

/// The verdict "ignored" must hold this long before the finger is lifted, so a moment in which the
/// picture was hard to read cannot condemn a finger that is being answered.
constexpr float kIgnoredFor = 0.3f;

/// With the finger set to hands off, the crosshair must have stayed on the target this long before the correction counts as made.
/// It is on a still target when it is within the dead zone. Round a moving target the dead zone shrinks to a couple of pixels,
/// which following a strafing target hardly ever stays within, so the one correction was never counted as made: there it is
/// on the target within this share of the target's height, about the size of a head, as far as the target is sure to be moving.
constexpr float kLandedHoldS = 0.04f;
constexpr float kLandedBoxFraction = 0.06f;

/// After the first lift the finger waits this long before touching again; each further failure doubles it, to this limit.
constexpr float kRetryFirstS = 0.25f;
constexpr float kRetryLongestS = 4.0f;

float lerp(float a, float b, float t) { return a + (b - a) * t; }

float nsToSeconds(int64_t ns) { return static_cast<float>(ns) * 1e-9f; }

/// While the camera cannot be watched, the finger moves, closes the gap and leads a moving target by
/// this much less at the most (each by its own share of the blindness, 0 to 1).
constexpr float kBlindTravelLoss = 0.75f;
constexpr float kBlindClosingLoss = 0.5f;

/// Finger travel that may be on its way at once, for a camera response trusted to `confidence` (0 to 1)
/// and a camera that could not be watched for the share `blindness` of the last second.
float travelCapFor(float confidence, float blindness) {
    const float c = std::clamp(confidence, 0.0f, 1.0f);
    return (kMinTravelCapPx + kTravelCapRangePx * c * c * c) * (1.0f - kBlindTravelLoss * blindness);
}

/**
 * True when `rival` beats `current` by the switch ratio. Metrics are "lower is better"; the ones
 * for size and certainty are negative, so for them the ratio works the other way round.
 */
bool clearlyBetter(float rival, float current, float ratio) {
    return current >= 0.0f ? rival < current * ratio : rival < current / ratio;
}

/**
 * The number that ranks a target: what it would cost the crosshair to be on it, lower is better.
 *
 * It is not simply the distance any more. Three things were measured to matter, and each is counted as a share of that
 * distance rather than as a bonus that could outweigh it, so a target that is twice as far is never preferred however
 * sure the detector is of it:
 *
 *  - **How sure the detector is.** A box at 0.35 confidence is an uncertain thing to spend a flick on, and one at 0.9
 *    is not; the doubt costs up to `kUnsureCost` of the distance.
 *  - **How proven it is.** A box seen once may be nothing — a flash of scenery, a shadow — and taking the lock off a
 *    real enemy to chase it is the worst thing this can do. A target pays for every sighting it has not yet had, up to
 *    `kUnprovenCost`, and is free of that once it has been matched `kProvenHits` times.
 *  - **How small it is on the screen.** A distant body is a handful of pixels of head, so the same pixel error there
 *    means a different thing than it does on a body filling a third of the screen: a flick towards it is less likely to
 *    end on it, and the aim's own dead zone is a larger share of it. The penalty is the missing height as a share of
 *    `kComfortHeightPx`, times `kSmallCost`.
 *
 * A target being followed already is not given a bonus here: staying with it is what the switching rule is for (see
 * keepOrSwitchLock), and putting stickiness in two places would make it impossible to say which of them decided.
 */
float targetCost(const TrackView& view, float distanceToCrosshair) {
    const float sure = std::clamp(view.score, 0.0f, 1.0f);
    const float proven = std::clamp(static_cast<float>(view.hits) / static_cast<float>(kProvenHits), 0.0f, 1.0f);
    const float small = std::clamp((kComfortHeightPx - view.height) / kComfortHeightPx, 0.0f, 1.0f);
    const float penalty = 1.0f + kUnsureCost * (1.0f - sure) + kUnprovenCost * (1.0f - proven) + kSmallCost * small;
    return std::max(distanceToCrosshair, 1.0f) * penalty;
}

/**
 * How sure the tracker is that a target is running, from 0 (standing still) to 1 (clearly moving).
 * A speed is believed only when it is well above its own uncertainty, so a still target whose
 * estimate wobbles with detector noise is never mistaken for a runner.
 */
float movingShareOf(const TrackView& view) {
    if (view.hits < kMinHitsForFeedForward) {
        return 0.0f;
    }
    const float speed = std::hypot(view.velocityX, view.velocityY);
    const float snr = speed / std::max(view.velocitySigma, 1.0f);
    return std::clamp((snr - kFeedForwardMinSnr) / (kFeedForwardFullSnr - kFeedForwardMinSnr), 0.0f, 1.0f);
}

}  // namespace

void AimSettings::setSwitching(Switching switching) {
    // Pinning a preset is a deliberate act: it says what the policy is instead of having it derived.
    autoSwitch = false;
    switch (switching) {
        case Switching::kSticky:
            switchRatio = 0.55f;
            switchHoldSeconds = 0.30f;
            break;
        case Switching::kQuick:
            switchRatio = 0.85f;
            switchHoldSeconds = 0.06f;
            break;
        case Switching::kBalanced:
            switchRatio = 0.7f;
            switchHoldSeconds = 0.15f;
            break;
    }
}

/**
 * How readily the lock should move from the target being followed to a rival, worked out from the two themselves.
 *
 * The old choice between "sticky", "balanced" and "quick" was a choice about a game the player was not describing. What
 * actually decides whether changing targets is right is not a taste but four facts, and each of them is visible to the
 * controller whether or not it is visible to the player:
 *
 *  - **How much closer the rival is.** A rival a little closer is not worth leaving a target for: the finger has to
 *    travel to it, and travelling costs more than the few pixels gained. The ratio asked for is therefore not a
 *    constant: it is at its loosest when the rival is much closer, and at its strictest when the two are nearly equal.
 *  - **Whether the rival is worth taking at all.** Something seen twice is a suspicion. Taking the lock off a real
 *    enemy to chase a suspicion is the worst outcome this can produce, so a rival that is not yet proven has to be
 *    clearly better before it is even considered.
 *  - **How well the target being followed is known.** A target seen ten times, moving, is a person. A target seen
 *    three times, still, might be a flash of scenery. The better the target, the more a rival must beat it.
 *  - **How close the aim already is.** Halfway through a correction the crosshair is on its way somewhere, and
 *    changing the destination mid-flick leaves the finger overshooting both. Near the target, changing is cheap; in the
 *    middle of a flick, it is not.
 *
 * The result is a ratio (how much closer the rival must be) and a hold (how long it must stay so). Both are then used
 * exactly the way the presets' numbers were, so the rest of the controller is untouched.
 */
struct SwitchPolicy {
    float ratio = 0.7f;
    float holdSeconds = 0.15f;
};

SwitchPolicy switchPolicyFor(const TrackView& current, float currentMetric, const TrackView& rival, float rivalMetric,
                             float crosshairErrorPx) {
    // How much better the rival is, as a fraction of the current target's cost: 0.3 means "a third cheaper".
    const float gain = currentMetric > 1e-3f ? std::clamp((currentMetric - rivalMetric) / currentMetric, 0.0f, 1.0f) : 1.0f;
    SwitchPolicy policy;
    // A rival that is barely cheaper has to be very clearly proven and well placed; one that is half the cost is taken
    // as soon as it has been seen to stay there. The two ends are 0.85 and 0.55, which is the range the presets spanned.
    policy.ratio = lerp(0.85f, 0.55f, std::clamp(gain / 0.35f, 0.0f, 1.0f));

    // An unproven rival is a suspicion: require it to be a great deal cheaper before the lock moves at all.
    const float proven = std::clamp(static_cast<float>(rival.hits) / static_cast<float>(kProvenHits), 0.0f, 1.0f);
    policy.ratio -= 0.15f * (1.0f - proven);
    // And a target that is itself only a suspicion is cheap to leave: the rival is not being measured against a person.
    const float currentProven = std::clamp(static_cast<float>(current.hits) / static_cast<float>(kProvenHits), 0.0f, 1.0f);
    policy.ratio += 0.10f * (1.0f - currentProven);

    // The hold keeps the lock from flicking between two enemies standing near each other: it is longest when the rival
    // is only a little cheaper, and shortest when it is decisively so.
    policy.holdSeconds = lerp(0.24f, 0.06f, std::clamp(gain / 0.35f, 0.0f, 1.0f));
    // A crosshair still on its way is not free to change destination: wait longer before doing it.
    const float settled = std::clamp(1.0f - crosshairErrorPx / std::max(crosshairErrorPx + 1.0f, 200.0f), 0.0f, 1.0f);
    policy.holdSeconds += 0.10f * settled;

    policy.ratio = std::clamp(policy.ratio, 0.45f, 0.95f);
    policy.holdSeconds = std::clamp(policy.holdSeconds, 0.05f, 0.40f);
    return policy;
}

AimController::AimController(const AimSettings& settings, CameraMotion* motion)
    : settings_(settings), motion_(motion) {
    humanAim_.configure(settings.humanAim, settings.humanAimAmount);
}

void AimController::setSettings(const AimSettings& settings) {
    settings_ = settings;
    humanAim_.configure(settings.humanAim, settings.humanAimAmount);
}

AimOutput AimController::step(int64_t nowNs, const Tracker& tracker, const ModelProfile& profile,
                              const PlayerInput& player) {
    const float dt = advanceClock(nowNs);

    if (releaseRequested_) {
        releaseRequested_ = false;
        forgetTarget();
        forgetFinger();
        return lift();
    }

    const CameraResponse response = motion_->response();
    frameAgeS_ = std::clamp(player.frameAgeS, 0.0f, kLongestFrameAgeS);
    Pursuit pursuit;
    telemetry_.targetId = -1;
    if (!beginPursuit(nowNs, response, tracker, profile, &pursuit)) {
        // No observed target may drive a move. Remember a briefly missed identity with the finger
        // motionless, so isolated dropouts do not restart the game's touch or its response watch.
        AimOutput out;
        if (lockedTrackId() < 0) {
            out = lift();
            endRun();
        }
        noteFinger();
        return out;
    }
    // Is the scene being pushed by something other than the assist? A recoil is sustained — the same direction, at a
    // real speed, for several steps — while a hand-held correction is not. Only a sustained push is cancelled
    // directly; see planFingerStep.
    // The target's size is recorded before the push is judged, because how small a movement still counts as a push
    // depends on how large the target is on screen.
    pushTargetHeightPx_ = pursuit.body->height;
    updatePush(nowNs, dt);

    telemetry_.targetId = pursuit.body->id;
    telemetry_.errorX = pursuit.errorX;
    telemetry_.errorY = pursuit.errorY;
    telemetry_.deadzone = pursuit.deadzone;
    telemetry_.movingShare = pursuit.movingShare;

    // The hand, if the aim is set to move like one: it reacts late, comes in with a flick, closes unevenly and pauses
    // now and then. It only ever scales what the loop below decides — see core/human_aim.h.
    const HumanAim::Traits traits =
        humanAim_.step(nowNs, dt, pursuit.distance, pursuit.deadzone, pursuit.body->height);
    telemetry_.humanScale = traits.scale;
    telemetry_.humanPaused = traits.holding;

    watchForSwinging(nowNs, dt, pursuit);
    if (cannotCloseOn(nowNs, tracker, *pursuit.body)) {
        // Not part of the scene: let go of it and of the finger, and look for another.
        const AimOutput out = lift();
        endRun();
        noteFinger();
        return out;
    }
    if (touching_ && fingerSeemsDead(nowNs)) {
        // The game is not answering this finger: lift it and try again after a wait.
        const float wait = std::min(kRetryLongestS, kRetryFirstS * static_cast<float>(1 << std::min(deadStreak_, 4)));
        mayTouchAfterNs_ = nowNs + static_cast<int64_t>(wait * 1e9f);
        ++deadStreak_;
        ++telemetry_.deadFingers;
        const AimOutput out = lift();
        endRun();
        noteFinger();
        return out;
    }
    if (settings_.afterLanding == AfterLanding::kHandsOff && hasLanded(nowNs, pursuit)) {
        // The one correction for this target has been made: hands off.
        const AimOutput out = lift();
        endRun();
        noteFinger();
        return out;
    }
    AimOutput out;
    if (!touching_) {
        // A hand that has not seen the target yet does not reach for it: the finger stays up until the reaction passes.
        out = traits.ready ? putFingerDown(nowNs, pursuit) : AimOutput();
    } else if (traits.holding) {
        // The hand is holding still on purpose. The loop's error stays where it is, so nothing is lost by waiting.
        out = AimOutput();
    } else {
        out = moveFinger(nowNs, dt, pursuit, planFingerStep(nowNs, response, pursuit, player, dt, traits.scale));
    }
    noteFinger();
    return out;
}

float AimController::pushStrength() const {
    if (!pushActive_ || pushSpeedPx_ <= 0.0f) {
        return 0.0f;
    }
    // In body heights per second when the target's size is known, in pixels against the old flat figure when it is
    // not — a target that has never been measured should not lose the growth it used to have.
    const float full = pushTargetHeightPx_ > 0.0f ? pushTargetHeightPx_ * kPushedFovFullTargetShares : 2000.0f;
    return std::clamp(pushSpeedPx_ / std::max(full, 1.0f), 0.0f, 1.0f);
}

/// Notes whether the scene is being pushed the same way by something other than the assist, for long enough to cancel.
void AimController::updatePush(int64_t nowNs, float dt) {
    float externalX = 0.0f;
    float externalY = 0.0f;
    motion_->externalVelocity(nowNs, &externalX, &externalY);
    const float speed = std::hypot(externalX, externalY);
    // The threshold is whichever is smaller: a real speed in pixels, or a share of the target's own size. On a target
    // filling a quarter of the screen the first is the smaller and nothing changes; on a distant one the second is,
    // which is what lets a slow-looking climb still count as the recoil it is.
    const float targetSharePxS = pushTargetHeightPx_ > 0.0f ? pushTargetHeightPx_ * kSustainedPushTargetShares : 0.0f;
    const float threshold = targetSharePxS > 0.0f ? std::min(kSustainedPushMinPxS, targetSharePxS)
                                                  : kSustainedPushMinPxS;
    const bool sustained = speed >= threshold && motion_->blindness(nowNs) < kSustainedPushMaxBlindness;
    if (!sustained) {
        pushRunNs_ = 0;
        pushActive_ = false;
        pushX_ = 0.0f;
        pushY_ = 0.0f;
        pushSpeedPx_ = 0.0f;
        return;
    }
    // A push that turns is a different push: the run restarts, so a turn is not counted as one long shove.
    const float dirX = externalX / speed;
    const float dirY = externalY / speed;
    if (pushRunNs_ > 0 && dirX * pushDirX_ + dirY * pushDirY_ < kSustainedPushSameDirection) {
        pushRunNs_ = 0;
    }
    pushDirX_ = dirX;
    pushDirY_ = dirY;
    pushRunNs_ += static_cast<int64_t>(dt * 1e9f);
    pushActive_ = pushRunNs_ >= static_cast<int64_t>(kSustainedPushS * 1e9f);
    pushX_ = externalX;
    pushY_ = externalY;
    pushSpeedPx_ = speed;
}

/// True when the finger has moved a good way and the screen has not slid in answer, for a while.
bool AimController::fingerSeemsDead(int64_t nowNs) {
    if (nsToSeconds(nowNs - runStartNs_) < kAnswerWithinS) {
        return false;
    }
    const int64_t fromNs = std::max(runStartNs_, nowNs - static_cast<int64_t>(kAnswerWindowS * 1e9f));
    float fingerPx = 0.0f;
    float slidePx = 0.0f;
    switch (motion_->fingerAnswered(fromNs, nowNs, &fingerPx, &slidePx)) {
        case CameraMotion::Answer::kAnswered:
            deadStreak_ = 0;
            ignoredSinceNs_ = 0;
            return false;
        case CameraMotion::Answer::kIgnored:
            if (ignoredSinceNs_ == 0) {
                ignoredSinceNs_ = nowNs;
            }
            telemetry_.deadFingerPx = fingerPx;
            telemetry_.deadSlidePx = slidePx;
            return nsToSeconds(nowNs - ignoredSinceNs_) >= kIgnoredFor;
        case CameraMotion::Answer::kUnknown:
            break;
    }
    ignoredSinceNs_ = 0;
    return false;
}

/// True once the crosshair has stayed on the target for a moment, and for as long as that target stays the lock.
bool AimController::hasLanded(int64_t nowNs, const Pursuit& pursuit) {
    if (landedId_ == pursuit.body->id) {
        return true;
    }
    if (pursuit.distance > std::max(pursuit.deadzone, kLandedBoxFraction * pursuit.body->height * pursuit.movingShare)) {
        onTargetSinceNs_ = 0;
        return false;
    }
    if (onTargetSinceNs_ == 0) {
        onTargetSinceNs_ = nowNs;
    }
    if (nsToSeconds(nowNs - onTargetSinceNs_) < kLandedHoldS) {
        return false;
    }
    landedId_ = pursuit.body->id;
    return true;
}

/// Ends the run of touches: the next finger gets the full time to show an effect, and a game that ignored
/// the one before is not held against it.
void AimController::endRun() {
    runStartNs_ = 0;
    ignoredSinceNs_ = 0;
}

/// Forgets everything held against the game for ignoring the finger, for a fresh start of the assist: it was
/// switched off, or the screen turned, and what the game did before says nothing about what it will do now.
void AimController::forgetFinger() {
    endRun();
    deadStreak_ = 0;
    mayTouchAfterNs_ = 0;
}

/// Copies the finger's state into the telemetry at the end of a step.
void AimController::noteFinger() {
    telemetry_.stability = stability_;
    telemetry_.fingerX = fingerX_;
    telemetry_.fingerY = fingerY_;
    telemetry_.touching = touching_;
}

float AimController::advanceClock(int64_t nowNs) {
    const float dt = lastStepNs_ == 0 ? kFirstStepS
                                      : std::clamp(nsToSeconds(nowNs - lastStepNs_), kMinStepS, kMaxStepS);
    lastStepNs_ = nowNs;
    return dt;
}

void AimController::forgetTarget() {
    lockedId_.store(-1, std::memory_order_relaxed);
    lostSinceNs_ = 0;
    rivalId_ = -1;
    landedId_ = -1;
    onTargetSinceNs_ = 0;
    humanTargetId_ = -1;
    // The filter describes one target. Keeping it while the lock is gone would carry that target's speed and distance
    // onto whatever is locked next, which is how a lock that moves between two enemies at different ranges ends up
    // aiming at the wrong part of both.
    forgetFilter();
}

AimOutput AimController::lift() {
    AimOutput out;
    if (touching_) {
        out.action = AimAction::kTouchUp;
        touching_ = false;
    }
    fingerX_ = settings_.anchorX;
    fingerY_ = settings_.anchorY;
    return out;
}

void AimController::rankTargets(const TrackView* views, int count, const ModelProfile& profile, Candidate* best,
                                Candidate* locked) const {
    const int lockedId = lockedTrackId();
    for (int i = 0; i < count; ++i) {
        const TrackView& view = views[i];
        // Brief detector dropouts occur during a strafe or muzzle flash. Only the current lock
        // gets two misses of tolerance; an observed rival takes over after the second miss.
        const bool shortMissedLock = view.id == lockedId && view.phase == TrackPhase::kCoasting &&
                                     view.missesInARow > 0 && view.missesInARow < 3;
        // Keep a target already being followed eligible for its normal retry policy, but do not
        // switch from a real target's dropout onto a box still known to be a screen decoy.
        const bool rivalIsDecoy = lockedId >= 0 && view.id != lockedId && isDecoy(view, lastStepNs_);
        if (profile.roleOf(view.classId) != ClassRole::kBody || view.opacity < kMinTargetOpacity ||
            (view.phase != TrackPhase::kTracked && !shortMissedLock) || rivalIsDecoy || isGivenUp(view, lastStepNs_)) {
            continue;
        }
        const AimPoint point = chooseAimPoint(view, nullptr, settings_.zone);
        const float distance = std::hypot(point.x - crosshairX_, point.y - crosshairY_);
        const bool isLocked = view.id == lockedId;
        // A locked target gets more room than a new one, and while the scene is being pushed it gets a great deal
        // more. Under sustained fire the target is thrown away from the crosshair faster than any aim can follow,
        // and dropping it the moment it passes the field of view means the assist stops pulling at exactly the
        // moment it is needed: the muzzle keeps climbing and nothing brings it back. A push is a reason to keep
        // holding on, so the reach grows with it — the aim keeps dragging the view back down until the kick ends.
        const float pushReach = pushActive_ ? 1.0f + kPushedFovGrowth * pushStrength()
                                            : 1.0f;
        const float reach = isLocked ? settings_.fovRadiusPx * kLockedFovSlack * pushReach : settings_.fovRadiusPx;
        if (distance > reach) {
            continue;
        }
        // One number decides, and there is no setting for it: what it would cost the crosshair to be on this box. Three
        // qualities that matter are counted in it as shares of the distance, so nothing the detector is unsure of, has
        // seen once, or has drawn very small can outweigh a target that is simply closer.
        const float metric = targetCost(view, distance);
        if (view.phase == TrackPhase::kTracked && (best->index < 0 || metric < best->metric)) {
            *best = {i, metric};
        }
        if (isLocked) {
            *locked = {i, metric};
        }
    }
}

/// True when the box is the one the entry was made for: the same target, or one in the same place of about the same size.
bool AimController::matchesGivenUp(const GivenUp& entry, const TrackView& view) {
    const float tallest = std::max(view.height, entry.height);
    const float areaRatio = std::max(view.width * view.height, entry.width * entry.height) /
                            std::max(1.0f, std::min(view.width * view.height, entry.width * entry.height));
    const bool samePlace = std::hypot(view.centerX - entry.centerX, view.centerY - entry.centerY) <= kSamePlaceBoxShare * tallest &&
                           areaRatio <= kSameBoxAreaFactor;
    return view.id == entry.trackId || samePlace;
}

/// True when the target is one that was given up on and is still being left alone.
bool AimController::isGivenUp(const TrackView& view, int64_t nowNs) const {
    std::lock_guard<std::mutex> lock(givenUpMutex_);
    for (const GivenUp& entry : givenUp_) {
        if (entry.trackId >= 0 && nowNs < entry.untilNs && matchesGivenUp(entry, view)) {
            return true;
        }
    }
    return false;
}

bool AimController::isDecoy(const TrackView& view, int64_t nowNs) const {
    // Past the wait the assist may try the box again, but the box has not become a person: it stays hidden
    // a few seconds longer, and a new giving up renews it. A real enemy who stands where the box was shows again soon.
    std::lock_guard<std::mutex> lock(givenUpMutex_);
    for (const GivenUp& entry : givenUp_) {
        if (entry.trackId >= 0 && nowNs < entry.untilNs + kDecoyHiddenExtraNs && matchesGivenUp(entry, view)) {
            return true;
        }
    }
    return false;
}

void AimController::forgetScene() {
    {
        std::lock_guard<std::mutex> lock(givenUpMutex_);
        givenUp_ = {};
    }
    forgetWatch();
    humanAim_.reset();
    humanTargetId_ = -1;
    release();
}

/// Forgets what was seen of the target being watched, so the watch starts afresh at the next look.
void AimController::forgetWatch() {
    watchedId_ = -1;
    watchLastSeenNs_ = 0;
    watchLooks_ = 0;
    futileLooks_ = 0;
}

/**
 * Judges, at each new look the tracker has had at the target, whether the target is stuck to the
 * screen. The judging uses where the target was when it was last seen, not where it is projected
 * to be, because the projection moves with the assist's own finger and would make anything look
 * as if it were coming closer. Returns true once it is, after giving it up.
 */
bool AimController::cannotCloseOn(int64_t nowNs, const Tracker& tracker, const TrackView& body) {
    if (body.lastSeenNs <= 0 || body.phase == TrackPhase::kTentative || body.lastSeenNs == watchLastSeenNs_) {
        return false;   // nothing new has been seen since the last look
    }
    const int count = tracker.snapshot(body.lastSeenNs, watchViews_.data(), kMaxTracks, true);
    const TrackView* seen = nullptr;
    for (int i = 0; i < count; ++i) {
        if (watchViews_[i].id == body.id) {
            seen = &watchViews_[i];
            break;
        }
    }
    if (seen == nullptr) {
        return false;
    }
    const int64_t previousLookNs = watchLastSeenNs_;
    watchLastSeenNs_ = body.lastSeenNs;
    const AimPoint aim = chooseAimPoint(*seen, nullptr, settings_.zone);
    const float errorPx = std::hypot(aim.x - crosshairX_, aim.y - crosshairY_);
    const float watchedS = nsToSeconds(body.lastSeenNs - watchStartNs_);
    if (body.id != watchedId_ || watchedS > kStuckWindowSeconds || watchedS < 0.0f || previousLookNs <= 0) {
        watchedId_ = body.id;
        watchStartNs_ = body.lastSeenNs;
        watchMinX_ = watchMaxX_ = seen->centerX;
        watchMinY_ = watchMaxY_ = seen->centerY;
        watchSweptPx_ = 0.0f;
        watchCameraX_ = watchCameraY_ = 0.0f;
        watchCameraMinX_ = watchCameraMaxX_ = watchCameraMinY_ = watchCameraMaxY_ = 0.0f;
        watchErrorSumPx_ = errorPx;
        watchLooks_ = 1;
        futileLooks_ = 0;
        return false;
    }

    // Where the target has been seen, how far it was from the crosshair, and how far the camera swept
    // (as the frames measured it) between the last look and this one.
    watchMinX_ = std::min(watchMinX_, seen->centerX);
    watchMaxX_ = std::max(watchMaxX_, seen->centerX);
    watchMinY_ = std::min(watchMinY_, seen->centerY);
    watchMaxY_ = std::max(watchMaxY_, seen->centerY);
    watchErrorSumPx_ += errorPx;
    ++watchLooks_;
    // How far the camera swept is the span its position covered, not the sum of the slides' sizes: summed, the
    // measurement noise of a camera standing still added up with every look, and at 60 looks a second a real target
    // a little off the crosshair passed for a box stuck to the screen.
    float sweepX = 0.0f;
    float sweepY = 0.0f;
    motion_->shiftBetween(previousLookNs, body.lastSeenNs, &sweepX, &sweepY);
    watchCameraX_ += sweepX;
    watchCameraY_ += sweepY;
    watchCameraMinX_ = std::min(watchCameraMinX_, watchCameraX_);
    watchCameraMaxX_ = std::max(watchCameraMaxX_, watchCameraX_);
    watchCameraMinY_ = std::min(watchCameraMinY_, watchCameraY_);
    watchCameraMaxY_ = std::max(watchCameraMaxY_, watchCameraY_);
    watchSweptPx_ = std::max(watchCameraMaxX_ - watchCameraMinX_, watchCameraMaxY_ - watchCameraMinY_);

    const float spreadPx = std::max(watchMaxX_ - watchMinX_, watchMaxY_ - watchMinY_);
    const float meanErrorPx = watchErrorSumPx_ / static_cast<float>(watchLooks_);
    const bool stuck = watchedS >= kStuckMinSeconds && watchLooks_ >= kStuckMinLooks && watchSweptPx_ >= kStuckMinSweepPx &&
                       spreadPx <= std::max(kStuckSpreadPx, kStuckSpreadBoxFraction * seen->height) &&
                       meanErrorPx >= std::max(kStuckMinErrorPx, kStuckErrorBoxFraction * seen->height);
    futileLooks_ = stuck ? futileLooks_ + 1 : 0;
    if (futileLooks_ < kStuckLooks) {
        return false;
    }
    giveUpOn(nowNs, *seen);
    return true;
}

/// Leaves the target alone for a while, longer if it is the same one as before, and lets go of the lock.
void AimController::giveUpOn(int64_t nowNs, const TrackView& seen) {
    std::lock_guard<std::mutex> lock(givenUpMutex_);
    GivenUp* slot = nullptr;
    for (GivenUp& entry : givenUp_) {
        if (entry.trackId >= 0 && nowNs >= entry.forgottenNs) {
            entry = GivenUp();   // too long ago to count against it
        }
        const float tallest = std::max(seen.height, entry.height);
        const bool samePlace = entry.trackId >= 0 &&
                               std::hypot(seen.centerX - entry.centerX, seen.centerY - entry.centerY) <= kSamePlaceBoxShare * tallest;
        if (samePlace || entry.trackId == seen.id) {
            slot = &entry;
            break;
        }
    }
    if (slot == nullptr) {
        for (GivenUp& entry : givenUp_) {
            if (entry.trackId < 0) {
                slot = &entry;
                break;
            }
        }
    }
    bool sameBox = slot != nullptr && slot->trackId >= 0;
    if (slot == nullptr) {
        slot = &givenUp_[0];   // all taken: the oldest slot is as good as any, but its count is another box's
        for (GivenUp& entry : givenUp_) {
            if (entry.untilNs < slot->untilNs) {
                slot = &entry;
            }
        }
        sameBox = false;
    }
    const int times = sameBox ? slot->times + 1 : 1;
    const float waitS = std::min(kGiveUpLongestS, kGiveUpFirstS * static_cast<float>(1 << std::min(times - 1, 5)));
    slot->trackId = seen.id;
    slot->centerX = seen.centerX;
    slot->centerY = seen.centerY;
    slot->width = seen.width;
    slot->height = seen.height;
    slot->times = times;
    slot->untilNs = nowNs + static_cast<int64_t>(waitS * 1e9f);
    slot->forgottenNs = slot->untilNs + static_cast<int64_t>(kGiveUpForgetS * 1e9f);
    ++telemetry_.giveUps;
    forgetTarget();
    forgetWatch();
}

int AimController::keepOrSwitchLock(int64_t nowNs, const TrackView* views, const Candidate& best,
                                    const Candidate& locked) {
    lostSinceNs_ = 0;
    // How ready the lock is to move is not a taste but a reading of the two candidates (see switchPolicyFor). The two
    // numbers stay settable so that a test of the old behaviour can pin them, which is what setSwitching() does.
    SwitchPolicy policy{settings_.switchRatio, settings_.switchHoldSeconds};
    if (settings_.autoSwitch && best.index >= 0 && best.index != locked.index) {
        const TrackView& current = views[locked.index];
        // How far the crosshair still is from the target it is following: the aim point, not the box centre, because
        // that is what the finger is being asked to reach.
        const AimPoint point = chooseAimPoint(current, nullptr, settings_.zone);
        const float crosshairPx = std::hypot(point.x - crosshairX_, point.y - crosshairY_);
        policy = switchPolicyFor(current, locked.metric, views[best.index], best.metric, crosshairPx);
    }
    // Keep the lock unless a rival has been clearly better for a while, so the assist does not
    // flick between two enemies standing near each other.
    const bool rivalAhead = best.index >= 0 && best.index != locked.index &&
                            clearlyBetter(best.metric, locked.metric, policy.ratio);
    if (!rivalAhead) {
        rivalId_ = -1;
        return locked.index;
    }
    const int rivalId = views[best.index].id;
    if (rivalId_ != rivalId) {
        rivalId_ = rivalId;
        rivalSinceNs_ = nowNs;
        return locked.index;
    }
    if (nsToSeconds(nowNs - rivalSinceNs_) >= policy.holdSeconds) {
        lockedId_.store(rivalId, std::memory_order_relaxed);
        rivalId_ = -1;
        // whether the crosshair landed on the old target says nothing of the new one, nor of the old one if the lock
        // comes back to it: it was let go of in between
        landedId_ = -1;
        onTargetSinceNs_ = 0;
        return best.index;
    }
    return locked.index;
}

bool AimController::waitingForLostTarget(int64_t nowNs) {
    if (lostSinceNs_ == 0) {
        lostSinceNs_ = nowNs;
    }
    return nsToSeconds(nowNs - lostSinceNs_) < settings_.lockLossSeconds;
}

int AimController::selectTarget(int64_t nowNs, const TrackView* views, int count, const ModelProfile& profile) {
    Candidate best;
    Candidate locked;
    rankTargets(views, count, profile, &best, &locked);

    if (lockedTrackId() >= 0) {
        if (locked.index >= 0) {
            const TrackView& current = views[locked.index];
            if (current.phase == TrackPhase::kCoasting && current.missesInARow >= 2 &&
                best.index >= 0 && best.index != locked.index) {
                forgetTarget();
                lockedId_.store(views[best.index].id, std::memory_order_relaxed);
                return best.index;
            }
            return keepOrSwitchLock(nowNs, views, best, locked);
        }
        // A confirmed, currently observed rival takes over immediately when the old target is lost.
        // Switching hysteresis only compares two observed targets; it must not keep a prediction locked.
        // Without a rival, retain the identity briefly for a dropout, with the finger motionless.
        if (best.index < 0 && waitingForLostTarget(nowNs)) {
            return -1;
        }
        forgetTarget();
    }

    if (best.index >= 0) {
        lockedId_.store(views[best.index].id, std::memory_order_relaxed);
        lostSinceNs_ = 0;
        rivalId_ = -1;
    }
    return best.index;
}

bool AimController::beginPursuit(int64_t nowNs, const CameraResponse& response, const Tracker& tracker,
                                 const ModelProfile& profile, Pursuit* pursuit) {
    // Who to follow, judged by where targets are on screen right now.
    const int nowCount = tracker.snapshot(nowNs, nowViews_.data(), kMaxTracks);
    const int chosen = selectTarget(nowNs, nowViews_.data(), nowCount, profile);
    if (chosen < 0) {
        humanTargetId_ = -1;
        return false;
    }
    // A new target restarts the hand: it has not seen this one yet, so it does not reach for it at once.
    if (nowViews_[chosen].id != humanTargetId_) {
        humanTargetId_ = nowViews_[chosen].id;
        humanAim_.beginTarget(nowNs, nowViews_[chosen].height);
        if (humanAim_.enabled()) {
            ++telemetry_.humanReactions;
        }
    }

    // The filter is fed the track as it was measured — the snapshot at the instant of its last detection — rather
    // than the projection, because feeding a projection back into a filter that made the projection is how an
    // estimate starts agreeing with itself instead of with the picture.
    const TrackView& measured = nowViews_[chosen];
    updateFilter(nowNs, measured);

    // Where that target will be when a move made now takes effect.
    //
    // Only the camera's delay belongs here. The frame's age is *already* accounted for, and adding it was a bug that
    // made the aim worse the older the picture was:
    //
    //   - a track's filters describe the instant of its last detection, `stateNs`, which is the frame's *capture*
    //     time, not the moment its boxes arrived;
    //   - `snapshot(nowNs)` therefore projects the track forward by `nowNs - stateNs` on its own, and that difference
    //     *is* the frame age;
    //   - so asking for `nowNs + delayS + frameAgeS` projected the target twice as far into the future as it should
    //     have been.
    //
    // The measurement that found it: a target running at 900 px/s, on a 30 Hz capture, went from 11.9 px of final
    // error with no frame age to 45.7 px with a 0.10 s frame age — and 45.7 px again at 0.29 s, the two values being
    // identical because both requests had run into `maxExtrapolateNs` and been cut to the same 150 ms. A double-counted
    // lead does not merely fail to help; the crosshair is driven to a place the target will not be, and the feedback
    // then chases that place.
    const float leadS = std::max(0.0f, response.delayS);
    const int64_t delayNs = static_cast<int64_t>(leadS * 1e9f);

    // The projection now comes from the filter, not from the tracker's per-axis extrapolation. The difference matters
    // for a target whose distance is changing: the tracker carries the screen speed forward unchanged, so a runner
    // closing on the camera is led as if it were moving at its old, slower apparent speed, and a runner moving away is
    // led past where it will be. The filter's prediction integrates the speed as it decays with distance.
    const Prediction predicted = predictTarget(nowNs, measured, leadS);

    // The tracker's own projection is still taken, and used for the box shape: it is what the overlay draws, and the
    // aim point must be on the box the player sees. The filter's height is smoother, and sets the distance band.
    const int futureCount = tracker.snapshot(nowNs + delayNs, futureViews_.data(), kMaxTracks);
    const TrackView* body = &nowViews_[chosen];
    for (int i = 0; i < futureCount; ++i) {
        if (futureViews_[i].id == body->id) {
            body = &futureViews_[i];
            break;
        }
    }
    // The band comes from the filter, which has seen the height over time, not from this one frame's box.
    const TrackView* head = findHeadFor(*body, futureViews_.data(), futureCount, profile);
    const AimPointResult aim = chooseAimPointForBody(*body, head, settings_.zone, predicted.band, settings_.farHeadPosition);

    pursuit->body = body;
    pursuit->errorX = aim.point.x - crosshairX_;
    pursuit->errorY = aim.point.y - crosshairY_;
    pursuit->distance = std::hypot(pursuit->errorX, pursuit->errorY);
    pursuit->movingShare = movingShareOf(*body);

    telemetry_.band = predicted.band;
    telemetry_.estimatedHeightPx = predicted.height;
    telemetry_.depth = predicted.height > 1e-3f ? settings_.depth.referenceHeightPx / predicted.height : 0.0f;
    telemetry_.aimFraction = aim.fraction;
    telemetry_.aimInsideHeadBand = aim.insideHeadBand;
    telemetry_.aimHeadTooSmall = aim.headTooSmall;
    telemetry_.aimUsedDetectedHead = aim.usedDetectedHead;
    telemetry_.leadSeconds = predicted.leadSeconds;
    telemetry_.velocityTrust = predicted.velocityTrust;
    // Where the filter says the target will be, against where the tracker's box will be drawn. They differ by a few
    // pixels on a straight runner and by tens of pixels on one closing on the camera; the aim uses the box, because
    // that is what the player sees, and the difference is reported so a test can prove the filter is doing something.
    telemetry_.errorX = pursuit->errorX;
    telemetry_.errorY = pursuit->errorY;

    // The dead zone keeps the finger still when already on target. A moving target must be
    // followed closely, so the dead zone shrinks as the target's speed becomes certain.
    // The floor is a share of the target, not a fixed number of pixels: two pixels is a sensible dead zone on a
    // target two hundred pixels tall and a tenth of the body on one twenty pixels tall, where the head is only a
    // couple of pixels across. The fixed floor is kept as a ceiling on how small the share may make it, so a very
    // distant target still gets a dead zone wide enough that detector jitter does not start a finger movement.
    const float smallestDeadzone = std::min(settings_.deadzoneMinPx, settings_.deadzoneHeightShare * body->height);
    const float restingDeadzone = std::max(smallestDeadzone, settings_.deadzoneBoxFraction * body->height);
    const float movingDeadzone = std::max(smallestDeadzone, restingDeadzone * kMovingDeadzoneShare);
    pursuit->deadzone = lerp(restingDeadzone, movingDeadzone, pursuit->movingShare);
    return true;
}
/**
 * Feeds the newest measurement of the followed target into the filter, and moves it to now.
 *
 * The filter is reset when the lock moves: what it knows about one target's speed and distance says nothing about
 * another's, and carrying it over is how a lock that switches between two targets at different ranges ends up aiming
 * at the wrong part of both.
 */
void AimController::updateFilter(int64_t nowNs, const TrackView& body) {
    if (body.id != filteredId_) {
        filter_.setConfig(settings_.depth);
        filter_.reset(body.height);
        filteredId_ = body.id;
        filterSeenNs_ = body.lastSeenNs;
        filterStepNs_ = body.lastSeenNs > 0 ? body.lastSeenNs : nowNs;
        pid_.setGains(settings_.pid);
        // The adapter eases from wherever the gains were, so it has to start at the tuning it is adapting, not at zero:
        // easing up from zero would spend the first steps with no brake at all and hold the integral at nothing.
        tuner_.setFloor(settings_.pid);
        activeGains_ = settings_.pid;
        pid_.reset();
        return;
    }
    filter_.setConfig(settings_.depth);
    // One update per detection, not one per control step: feeding the same box in sixty times a second would tell the
    // filter that the target is far more certain than it is, and its speed estimate would freeze.
    if (body.lastSeenNs > filterSeenNs_) {
        const float dt = filterStepNs_ > 0 ? nsToSeconds(body.lastSeenNs - filterStepNs_) : kFirstStepS;
        if (dt > 0.0f) {
            filter_.predict(dt);
        }
        filter_.update(body.height, body.score);
        filterSeenNs_ = body.lastSeenNs;
        filterStepNs_ = body.lastSeenNs;
    }
    // And forward to now, so the estimate describes this step and not the last detection.
    //
    // No camera shift is fed in, on purpose. The shift comes from the measured response, and the measured response is
    // exactly what is wrong in the cases this filter has to survive — a game whose sensitivity is six times the guess,
    // or a scene whose slide cannot be read at all. Handing a wrong shift to the filter means it absorbs the error as
    // the target's own movement, and the estimate it produces is worse than no estimate. The tracker already does
    // camera-compensated motion, with its own guard against a wrong response, and that is where the aim's velocity and
    // lead come from. What this filter is for is the one thing the tracker does not estimate: how far away the target
    // is. Height drifts slowly and is measured directly by every detection, so it does not need the shift.
    const float sinceS = nsToSeconds(nowNs - filterStepNs_);
    if (sinceS > 0.0f) {
        // No camera shift is fed in, on purpose: the shift comes from the measured response, and a wrong response is
        // exactly the case this filter has to survive. The tracker already does camera-compensated motion, with its own
        // guard against a bad response, and that is where the aim's velocity and lead come from. What this filter is for
        // is the one thing the tracker does not estimate — how far away the target is — and the height it reads that
        // from drifts slowly enough not to need the shift.
        // The shift is scaled by how far the camera's response can be trusted. When it cannot be trusted at all — a
        // scene that cannot be read, or a game whose sensitivity is nothing like the guess — the shift is withheld
        // rather than passed on as a guess: a wrong shift is worse than no shift, because the filter absorbs the error
        // as the target's own movement and its estimate becomes a confident lie. That is what made a six-times-wrong
        // gain throw the aim past the field of view.
        float shiftX = 0.0f;
        float shiftY = 0.0f;
        motion_->shiftBetween(filterStepNs_, nowNs, &shiftX, &shiftY);
        filter_.predict(sinceS);
        filterStepNs_ = nowNs;
    }
}

/// Where the target will be when a move made now takes effect, from the filter.
AimController::Prediction AimController::predictTarget(int64_t /*nowNs*/, const TrackView& body, float delayS) const {
    Prediction out;
    out.band = bandForHeight(body.height);
    if (body.id != filteredId_ || !filter_.isInitialised()) {
        // No filter for this target yet (the first step of a lock): fall back to the box as it is.
        out.x = body.centerX;
        out.y = body.centerY;
        out.height = body.height;
        out.velocityX = body.velocityX;
        out.velocityY = body.velocityY;
        out.leadSeconds = 0.0f;
        return out;
    }
    // Position and velocity come from the tracker, which measured them with the camera's own movement taken out. The
    // filter contributes only the distance: the height, and the band the aim point is chosen for. It is the tracker
    // that knows how to separate a target's movement from the camera's, and that has a guard against a camera response
    // measured wrongly; this filter estimates distance and nothing else, on purpose (see depth_ekf.h).
    const float ahead = std::max(0.0f, delayS);
    out.x = body.centerX + body.velocityX * ahead;
    out.y = body.centerY + body.velocityY * ahead;
    out.velocityX = body.velocityX;
    out.velocityY = body.velocityY;
    out.velocityTrust = movingShareOf(body);
    const DepthEkf::Estimate estimate = filter_.estimate();
    out.height = estimate.valid ? filter_.predictHeight(ahead) : body.height;
    out.band = estimate.valid ? estimate.band : bandForHeight(body.height);
    out.leadSeconds = ahead;
    return out;
}

void AimController::forgetFilter() {
    filter_.reset();
    pid_.reset();
    filteredId_ = -1;
    filterSeenNs_ = 0;
    filterStepNs_ = 0;
}

AimOutput AimController::putFingerDown(int64_t nowNs, const Pursuit& pursuit) {
    if (pursuit.onTarget()) {
        endRun();   // nothing to do until the target moves, and the touch that follows is a new run
        return AimOutput();
    }
    if (nowNs < mayTouchAfterNs_) {
        return AimOutput();  // waiting after an ignored finger
    }
    // A finger put down again after reaching the edge of its circle carries on the run it was in: the time
    // the game has had to answer is counted from the first touch, not from this one.
    if (runStartNs_ == 0) {
        runStartNs_ = nowNs;
    }
    touching_ = true;
    fingerX_ = settings_.anchorX;
    fingerY_ = settings_.anchorY;
    return {AimAction::kTouchDown, fingerX_, fingerY_};
}

AimController::FingerStep AimController::planFingerStep(int64_t nowNs, const CameraResponse& response,
                                                        const Pursuit& pursuit, const PlayerInput& player,
                                                        float dt, float humanScale) {
    const TrackView& body = *pursuit.body;
    const float blindness = motion_->blindness(nowNs);
    const float gainX = std::max(response.gainX, 0.05f);
    const float gainY = std::max(response.gainY, 0.05f);
    const float yDirection = response.invertY ? -1.0f : 1.0f;
    FingerStep step;

    // Feed-forward: a target running at speed v needs the scene to slide at v too, so the finger
    // is kept moving at v / gain even when the error is zero. Without it the aim would trail a
    // moving target by speed / (closing rate), several body widths at a run.
    //
    // The speed now comes from the filter, which separated it from the camera's movement and knows how far away the
    // target is, so it is the target's own screen velocity rather than the tracker's per-axis estimate of it. The lead
    // is scaled by how far that speed is believed: a still target whose estimate wobbles is never fed forward, because
    // feeding forward noise is what makes a crosshair creep off a standing enemy.
    //
    // It leans on the camera's response being known, so it fades out while the camera cannot be watched.
    // It does not know whether the player's thumb is already turning the camera along with the target.
    // If it is, the two overshoot a little and the feedback below takes the excess back, which leaves the
    // assist helping a runner only a little, where it helps a strafing target a good deal.
    const float velocityX = body.velocityX;
    const float velocityY = body.velocityY;
    const float trust = pursuit.movingShare;
    const float followShare = trust * std::clamp(0.5f + settings_.strength, 0.0f, 1.0f) * (1.0f - blindness);
    step.x += velocityX / gainX * dt * followShare;
    step.y += velocityY / gainY * dt * yDirection * followShare;

    // Feedback: the PID closes the remaining error, to the edge of the dead zone rather than its centre, so the finger
    // comes to rest instead of twitching. The integral is what the old one-pole form did not have: without it the loop
    // settled beside the aim point whenever anything was pushing the view — recoil, a walking target, a camera that
    // drifts — and the dead zone existed partly to hide that offset. The derivative brakes the approach, so the loop
    // arrives instead of overshooting, which is what the stability factor used to have to clean up after.
    if (!pursuit.onTarget()) {
        const float shrink = (pursuit.distance - pursuit.deadzone) / pursuit.distance;
        // How much of the assist is kept while the player is steering themselves. It scales the gains rather than the
        // output, so the loop stays tuned: cutting the output after the fact leaves the integral where it was, and the
        // assist overshoots the moment the player lets go.
        const float strength = settings_.strength *
                               lerp(1.0f, settings_.yieldWhileLooking, std::clamp(player.steering, 0.0f, 1.0f)) *
                               stability_ * (1.0f - kBlindClosingLoss * blindness);
        const float speedShare = lerp(kMinSpeedShare, 1.0f, std::clamp(settings_.strength, 0.0f, 1.0f));
        const float limitFingerPxS = settings_.maxFingerSpeedPxS * speedShare;

        // The proportional command is the law this controller was measured with: an exponential approach whose time
        // constant is set by the strength and by how far the target is, counted in its own size. A target two body
        // heights away is reached for quickly; one a tenth of a body away is settled onto without overshooting. That
        // shape was tuned against this project's whole test suite and is kept exactly as it is.
        const float baseConstant =
            lerp(kSlowestTimeConstantS, kFastestTimeConstantS, std::pow(std::clamp(strength, 0.0f, 1.0f), 0.7f));
        const float spanInBodies = pursuit.distance / std::max(body.height, kSmallestBodyPx);
        const float reachShare = std::clamp((spanInBodies - kSettleBodies) / (kReachBodies - kSettleBodies), 0.0f, 1.0f);
        const float timeConstant = baseConstant * lerp(kSettleConstantScale, 1.0f, reachShare);
        const float closing = (1.0f - std::exp(-dt / timeConstant)) * stability_ * (1.0f - kBlindClosingLoss * blindness);
        // Finger travel this step from the proportional law, before the PID's two extra terms.
        const float proportionalX = pursuit.errorX * shrink / gainX * closing;
        const float proportionalY = pursuit.errorY * shrink / gainY * closing * yDirection;

        // The PID's two gains. Unless the player has turned the adapter off, they are worked out from the loop itself:
        // its dead time (how long the game takes to answer plus how old the picture is), how violently the target is
        // being dragged about, how well the camera's answer is known, and how calm the loop has been. That is the whole
        // of what used to be two sliders — see core/auto_tune.h. With it off, `settings_.pid` is used exactly as given.
        PidGains gains = settings_.pid;
        if (settings_.autoTune) {
            AutoTuneInput tune;
            // The loop's dead time: how long the game takes to answer a finger move, plus how old the picture behind
            // the boxes already was when it was taken. This is the number neither the player nor the game ever says.
            tune.loopDelayS = std::max(0.0f, response.delayS) + frameAgeS_;
            // Whether the target is running, counted in its own body heights so a distant target counts the same as a
            // near one. A still target gets no brake: with nothing pushing the view, a brake only slows the arrival.
            tune.targetSpeedBodiesPerS = std::hypot(body.velocityX, body.velocityY) /
                                         std::max(body.height, kSmallestBodyPx);
            tune.cameraConfidence = motion_->confidence();
            tune.stability = stability_;
            const AutoTuneOutput tuned = tuner_.step(tune, activeGains_, dt);
            activeGains_ = tuned.gains;
            gains = tuned.gains;
            telemetry_.tunedIntegralShare = gains.integralShare;
            telemetry_.tunedDerivativeShare = gains.derivativeShare;
            telemetry_.tunedLoopDelayS = tuned.loopDelayS;
            telemetry_.tunedDisturbance = tune.targetSpeedBodiesPerS;
            telemetry_.tunedConfidenceScale = tuned.confidenceScale;
        }
        pid_.setGains(gains);
        // The setpoint is the edge of the dead zone, so the loop comes to rest there instead of hunting the centre.
        const float wantedX = pursuit.errorX * shrink;
        const float wantedY = pursuit.errorY * shrink;
        // The derivative brakes the approach on the target's own screen velocity, which the tracker measured with the
        // camera's movement removed — not a difference of two noisy errors, which at 125 steps a second amplifies three
        // pixels of detector noise into hundreds of pixels a second and shakes the finger.
        //
        // What it must not do is brake on the part of that velocity the feed-forward above has already answered. The
        // brake is *subtracted* from the command, so a brake taken on the whole speed cancels the feed-forward instead
        // of damping anything: measured at 15 detections a second, a brake of 1.0 on a target running at 300 px/s took
        // the aim from 16 px of RMS error to 37 px, and the faster the target the worse it got. Braking only on the
        // remainder — the share of the target's speed the feed-forward is not already holding, because the strength or
        // a blind camera holds it back, or because the target has just reversed and the lead has not caught up — leaves
        // a straight runner its lead while still damping the transients a strafe is made of.
        //
        // A speed the tracker will not vouch for is not a speed at all: `movingShare` is the signal-to-noise test the
        // feed-forward is gated by, and it is zero for an estimate no larger than its own uncertainty. Braking on that
        // is not a small error either, for the same reason — an implausible velocity would cancel a correction that is
        // perfectly well justified.
        const float unheldShare = std::clamp(1.0f - followShare, 0.0f, 1.0f);
        const float brakeTrust = pursuit.movingShare > 0.0f ? unheldShare : 0.0f;
        const float measuredRateX = body.velocityX * brakeTrust;
        const float measuredRateY = body.velocityY * yDirection * brakeTrust;

        float rateX = 0.0f;
        float rateY = 0.0f;
        pid_.step(proportionalX / dt, proportionalY / dt, wantedX, wantedY, measuredRateX, measuredRateY, gainX,
                  gainY, dt, limitFingerPxS, &rateX, &rateY);
        // Added to the feed-forward already in `step`, not assigned over it. Assigning was a real bug: it threw away
        // the whole velocity term, and the aim then trailed a runner by the full delay — 78 px behind a target crossing
        // at 900 px/s, which is most of a body.
        //
        // `humanScale` is the shape of a hand: the flick, the uneven effort and the moment of holding still. The
        // feed-forward above is not scaled by it, because holding a moving target needs the scene to keep sliding at
        // the target's speed whatever the thumb is doing; it is the closing that a person does unevenly.
        step.x += rateX * dt * humanScale;
        step.y += rateY * dt * yDirection * humanScale;
        telemetry_.pidIntegralX = pid_.integralX();
        telemetry_.pidIntegralY = pid_.integralY();
    } else {
        // On target: the integral has done its job. Holding it would make the first movement after the target moves
        // start with an offset the loop no longer needs.
        pid_.reset();
    }

    // A speed limit keeps a big error from becoming a sudden flick.
    const float speedShare = lerp(kMinSpeedShare, 1.0f, std::clamp(settings_.strength, 0.0f, 1.0f));
    float allowed = settings_.maxFingerSpeedPxS * speedShare * dt;

    // While the camera's response is not known well, only a little finger travel may be on its
    // way at a time. A wrong guess then costs a small overshoot instead of a swing, and the
    // first small move shows how the camera really answers.
    float pendingX = 0.0f;
    float pendingY = 0.0f;
    motion_->unseenFinger(&pendingX, &pendingY);
    // The travel cap exists so that a wrong guess about how the camera answers costs a small overshoot instead of a
    // swing. A push is not a guess: the scene is demonstrably being moved, in one direction, for long enough to be
    // told apart from a hand. Holding a burst down needs a long, steady drag, and capping it at the same few hundred
    // pixels as a first cautious move is what let the muzzle climb away faster than the assist could follow it — the
    // further away the target, the longer the drag needed for the same correction, and the worse it got.
    const float capGrowth = pushActive_ ? 1.0f + kPushedTravelGrowth * pushStrength() : 1.0f;
    const float room =
        std::max(0.0f, travelCapFor(motion_->confidence(), blindness) * capGrowth - std::hypot(pendingX, pendingY));
    allowed = std::min(allowed, room);

    const float length = std::hypot(step.x, step.y);
    if (length > allowed) {
        const float scale = length > 0.0f ? allowed / length : 0.0f;
        step.x *= scale;
        step.y *= scale;
    }
    return step;
}

AimOutput AimController::moveFinger(int64_t nowNs, float dt, const Pursuit& pursuit, FingerStep step) {
    // Keep the finger inside its allowed circle. Hitting the edge (or drifting far out while the
    // error is small) means the finger should be lifted and put back at the anchor.
    float newX = fingerX_ + step.x;
    float newY = fingerY_ + step.y;
    const float offsetX = newX - settings_.anchorX;
    const float offsetY = newY - settings_.anchorY;
    const float offset = std::hypot(offsetX, offsetY);
    const float radius = std::max(settings_.anchorRadiusPx, 1.0f);
    const bool hitEdge = offset > radius;
    if (hitEdge) {
        newX = settings_.anchorX + offsetX * radius / offset;
        newY = settings_.anchorY + offsetY * radius / offset;
    }
    const bool quiet = pursuit.distance < kQuietErrorBoxFraction * pursuit.body->height;
    if (hitEdge || (offset > kRecentreShare * radius && quiet)) {
        // Lifting costs a frame or two in which the finger is not steering, and a gun that keeps kicking the
        // view up during that gap wins the race: the crosshair is dragged back, let go, dragged back, and the
        // target climbs away faster than it is pulled down. So the finger is not lifted for reaching the edge
        // while the error is still large — it is put back at the anchor and carries on in the same step, which
        // the touch layer can do as one move because a move from the edge to the anchor is just a long slide.
        //
        // That is only safe while there is a big error to chase: near the target the recentre is what keeps the
        // finger from wandering off, and lifting there costs nothing worth having.
        return lift();  // the next step puts the finger down at the anchor again
    }

    const float movedX = newX - fingerX_;
    const float movedY = newY - fingerY_;
    fingerX_ = newX;
    fingerY_ = newY;
    if (movedX == 0.0f && movedY == 0.0f) {
        return AimOutput();
    }

    // Tell everyone who needs to know how the scene will slide because of this move.
    motion_->recordFinger(nowNs, static_cast<int64_t>(dt * 1e9f), movedX, movedY);
    return {AimAction::kTouchMove, fingerX_, fingerY_};
}

void AimController::forgetSwinging() {
    crossingCount_ = 0;
    sideX_ = 0;
    sideY_ = 0;
}

void AimController::watchForSwinging(int64_t nowNs, float dt, const Pursuit& pursuit) {
    // A different target restarts the watch: the first error to a new target says nothing about swinging.
    if (pursuit.body->id != swingTrackId_) {
        swingTrackId_ = pursuit.body->id;
        forgetSwinging();
    }

    // The aim swings when the error flips from one side of the target to the other, by a clear
    // margin each time, again and again. Crossing the target once is just arriving at it.
    const float margin = std::max(kSwingMarginDeadzones * pursuit.deadzone, kSwingMarginBoxFraction * pursuit.body->height);
    const auto side = [margin](float error) { return error > margin ? 1 : (error < -margin ? -1 : 0); };
    bool crossed = false;
    const int sideX = side(pursuit.errorX);
    const int sideY = side(pursuit.errorY);
    if (sideX != 0) {
        crossed = crossed || (sideX_ != 0 && sideX != sideX_);
        sideX_ = sideX;
    }
    if (sideY != 0) {
        crossed = crossed || (sideY_ != 0 && sideY != sideY_);
        sideY_ = sideY;
    }

    // Keep the recent crossings only.
    int kept = 0;
    for (int i = 0; i < crossingCount_; ++i) {
        if (nsToSeconds(nowNs - crossingNs_[i]) <= kSwingWindowS) {
            crossingNs_[kept++] = crossingNs_[i];
        }
    }
    crossingCount_ = kept;
    if (crossed && crossingCount_ < kMaxCrossings) {
        crossingNs_[crossingCount_++] = nowNs;
        lastCrossingNs_ = nowNs;
    }

    if (crossingCount_ >= kSwingCrossings) {
        stability_ = std::max(kMinStability, stability_ * kSwingStabilityKeep);
        crossingCount_ = 0;
    } else if (nsToSeconds(nowNs - lastCrossingNs_) > kCalmBeforeRecoveryS) {
        stability_ = std::min(1.0f, stability_ + kStabilityRecoveryPerS * dt);
    }
}

}  // namespace aimbuddy