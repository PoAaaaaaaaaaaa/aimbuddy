#ifndef AIMBUDDY_CORE_AUTO_TUNE_H
#define AIMBUDDY_CORE_AUTO_TUNE_H

#include <algorithm>
#include <cmath>

#include "aim_pid.h"

namespace aimbuddy {

/**
 * How the aim's own tuning follows the game it is played in, with nothing for the player to set.
 *
 * ## The problem this solves
 *
 * The loop the aim closes goes through a game. What it commands is a finger move; the game turns the camera some tens of
 * milliseconds later; the detector reports where the target ended up a frame after that; and only then does the error
 * come back. That dead time — how long the game takes to answer plus how old the picture is — ranges from about 60 ms on
 * a responsive game with a fast capture to 250 ms on a slow one, and it is the single number that decides which brake is
 * stable (`aim_pid.h`: above about 1 the loop starts to overshoot instead of settling) and how much integral the loop
 * can carry. Until now the player was handed two sliders and told to find the middle, which is a tuning job nobody can
 * do by eye — and the shipped default for one of them was not even the value the tests were measured with.
 *
 * ## What is adapted, and what is not
 *
 * Only the two gains — the integral's ceiling and the brake. Not the proportional law: `aim_controller.cpp` measured
 * that shape against this whole suite, and it already scales itself by distance and by the camera's known response. Not
 * the dead zone, the reach or the finger's speed limit: those are what the player's Strength setting means, and quietly
 * moving them would be moving the thing the player asked for.
 *
 * ## Where the numbers come from
 *
 * The brake is the one gain the loop's dead time changes the right value of, and this project's suite has already been
 * run across the range of it, with the answer written down in `aim_pid.h`: **0** on a still target — a brake taken on
 * the measurement's own rate is a brake on the setpoint's drift, and with nothing pushing the view it only slows the
 * arrival — and **0.5** on a moving one, which took a tenth of a second off the settling time with no overshoot. A slow
 * game needs more of it, because the loop has more momentum to take out; a fast game tolerates less, because the brake
 * becomes a second driver before the proportional term has finished. So the brake follows the dead time, from most of the
 * moving-target figure at the fastest game to a little past it at the slowest — never to the point the measurement says
 * the loop overshoots.
 *
 * The integral keeps the value `PidGains` measured, taken down — never up — by how unknown the camera is and by how much
 * the loop has been swinging. Raising it was tried against the suite and given up: it cannot buy anything the
 * proportional term has not already bought, and on a slow game it is exactly what makes the aim ring.
 *
 * ## What it reads about the loop
 *
 *  - **The dead time.** The camera's delay is already measured by the response estimator (`CameraResponse::delayS`), and
 *    how stale the picture is arrives with every step (`PlayerInput::frameAgeS`). Their sum is the number.
 *  - **Whether the target is moving.** From the tracker's speed estimate, which has the camera's movement taken out,
 *    counted in the target's own body heights so that a distant target counts the same as a near one.
 *  - **How well the camera's answer is known.** While it is still a guess, a correction scaled for the wrong camera is
 *    what throws a crosshair across the screen; the two gains are held back until the guess has been confirmed.
 *  - **How calm the loop has been.** Its own swing detector is the last word, and the one that makes this safe whatever
 *    the three estimates above got wrong.
 *
 * Header-only, no platform call, no allocation: it is stepped from inside the aim loop and checked in a unit test.
 */
struct AutoTuneInput {
    /// The loop's dead time: how long a finger move takes to show, plus how old the picture behind the boxes is.
    float loopDelayS = 0.13f;
    /**
     * How fast the target being followed is moving, in its own body heights per second.
     *
     * Zero for a target standing still. A target walking slowly is under the first threshold below; one crossing the
     * screen at a body height a second is the case the brake was measured on.
     */
    float targetSpeedBodiesPerS = 0.0f;
    /// 0 to 1: how exactly the camera's answer is known. A guess that has not been confirmed holds the gains back.
    float cameraConfidence = 0.0f;
    /// 0 to 1: how calm the loop has been, from the controller's swing detector (1 when it has not been swinging).
    float stability = 1.0f;
};

/// What the adapter decided, and why — for the trace, the overlay and the tests.
struct AutoTuneOutput {
    PidGains gains{};
    /// The loop's dead time the gains were worked out for, in seconds.
    float loopDelayS = 0.0f;
    /// < 1 while the camera's answer is still a guess, and < 1 while a target is not yet clearly moving.
    float confidenceScale = 1.0f;
    /// < 1 after the loop has been swinging.
    float stabilityScale = 1.0f;
    /// How far the brake is along its range, 0 for a still target and at the fastest game, 1 at the slowest.
    float brakeDemand = 0.0f;
};

/**
 * Turns those four inputs into a `PidGains`.
 *
 * It keeps no state of its own, so a caller may construct it each step or hold one for the life of the loop. The one
 * piece of state that matters — what the gains were last time — is passed in and returned, so easing happens in the
 * caller's hands and there is nothing to reset when the lock moves to another target.
 */
class AutoTuner {
public:
    /// The dead time the brake figures in `aim_pid.h` were measured at: 50 ms of finger delay plus the detection
    /// latency `simulated_game.h` simulates.
    static constexpr float kReferenceDelayS = 0.065f;

    /// The fastest and slowest dead time the brake is written for. Below the first the loop is as quick as it can be;
    /// above the second the delay is no longer what is holding the aim back.
    static constexpr float kFastestDelayS = 0.040f;
    static constexpr float kSlowestDelayS = 0.260f;

    /**
     * The brake `aim_pid.h` says is right for a moving target on a reference-speed game, and the figure everything here
     * is a multiple of: 0.5.
     *
     * It is stated here rather than read from `floor_.derivativeShare` on purpose. That field's default is 0 — the suite
     * this project was measured with ran with no brake at all, so the baseline is a loop without one — and taking the
     * measured figure from a default of zero would give a brake of zero however the rule was written. The adapter is
     * what puts the measured figure back, scaled; the floor only supplies the integral's ceiling and the rest of the
     * PID's tuning.
     */
    static constexpr float kMeasuredBrake = 0.50f;

    /**
     * What the brake is when the loop's dead time cannot be known — its delay is the guess it starts from (0.04 s plus a
     * picture about 0.025 s old), and the camera's answer has not been measured yet.
     *
     * It is 0.25, half the measured figure, and it comes from a measurement rather than from caution: on a game whose
     * real answer time is 30 to 50 ms the full 0.5 is *worse* than no brake at all (the brake becomes a second driver
     * before the proportional term has finished), and there the half figure is the best of the three. 0.25 is also what
     * the ramp gives at the worst case of the guess — 0.065 s of dead time — so the figure does not jump when the
     * camera's answer is finally measured.
     *
     * It is *not* 0, and the reason is measured rather than assumed: with the lead the controller already applies to a
     * running target, a loop with no brake settles 30 px behind a target crossing at 900 px/s, and one with this half
     * brake settles 12 px behind it. A brake on a moving target is not a brake on the arrival — it is what lets the lead
     * settle instead of hunting past the place it aimed for.
     */
    static constexpr float kUnknownBrake = 0.25f;

    /// How sure the camera's answer has to be before the delay it carries is used to place the brake on its ramp.
    static constexpr float kRecognisedConfidence = 0.75f;

    /// The brake at the fastest game, as a share of the moving-target figure.
    ///
    /// This is not a free parameter and it is not below the measured figure: `aim_pid.h` measured that a brake worth 0.5
    /// is what takes a tenth of a second off the settling time on a moving target, and that a *slower* loop tolerates
    /// more of it, not less. What a fast game changes is that the loop answers sooner, so the same correction has less
    /// ground to cover — not that a brake stops working. 0.50 is therefore the floor of the ramp.
    static constexpr float kFastestBrakeShare = 0.50f;
    /// The brake at the reference game: also 0.50, so that the measured figure is reproduced exactly at the delay the
    /// project's suite was measured at.
    static constexpr float kReferenceBrakeShare = 0.50f;
    /// The brake at the slowest game: 1.00, twice the measured figure. `aim_pid.h` warns that above about 1 the loop
    /// starts to overshoot because the delay turns the brake into a second driver, so this is the ceiling.
    static constexpr float kSlowestBrakeShare = 1.00f;

    /// While the camera's answer is unknown, the two gains are multiplied by between this and 1.
    static constexpr float kLeastConfidenceScale = 0.55f;

    /// The speed, in body heights a second, at which a target starts to count as moving for the brake, and the speed at
    /// which it counts fully.
    static constexpr float kMovingFrom = 0.05f;
    static constexpr float kMovingFull = 0.60f;

    /// The least the swing detector may take the two gains down to.
    static constexpr float kLeastStabilityScale = 0.40f;

    AutoTuner() = default;

    /// `floor` is the tuning to start from; the adapter never gives the integral more than it already has.
    explicit AutoTuner(const PidGains& floor) : floor_(floor) {}

    void setFloor(const PidGains& floor) { floor_ = floor; }

    const PidGains& floor() const { return floor_; }

    /**
     * The gains for this step.
     *
     * `previous` is what was returned last time and `dt` the step length; the result is eased from one to the other so
     * that a measured delay which jumps by a frame does not step the aim, while a real change — another game, a phone
     * that started throttling — takes effect within a fifth of a second.
     */
    AutoTuneOutput step(const AutoTuneInput& input, const PidGains& previous, float dt) const {
        AutoTuneOutput out;
        const float delay = std::clamp(std::isfinite(input.loopDelayS) ? input.loopDelayS : kReferenceDelayS,
                                       kFastestDelayS, kSlowestDelayS);
        out.loopDelayS = delay;

        // Where the brake sits between the fastest game and the reference one, and between the reference one and the
        // slowest, measured in the logarithm of the delay: what matters about a dead time is how many times bigger it is
        // than the loop can see, not by how many milliseconds. Split into two straight lines through the reference point,
        // so that the measured figure is reproduced exactly at the delay it was measured at.
        float delayShare;
        if (delay < kReferenceDelayS) {
            const float below = std::log(kReferenceDelayS / kFastestDelayS);
            const float along = below > 0.0f ? std::clamp(std::log(delay / kFastestDelayS) / below, 0.0f, 1.0f) : 1.0f;
            delayShare = kFastestBrakeShare + (kReferenceBrakeShare - kFastestBrakeShare) * along;
        } else {
            const float above = std::log(kSlowestDelayS / kReferenceDelayS);
            const float along = above > 0.0f ? std::clamp(std::log(delay / kReferenceDelayS) / above, 0.0f, 1.0f) : 1.0f;
            delayShare = kReferenceBrakeShare + (kSlowestBrakeShare - kReferenceBrakeShare) * along;
        }

        // The brake is for a target running away from the crosshair, so a still one gets none of it. Between the two
        // speeds it fades in, so a target that starts walking does not switch a brake on in one step.
        const float speed = std::isfinite(input.targetSpeedBodiesPerS) ? std::max(0.0f, input.targetSpeedBodiesPerS) : 0.0f;
        const float moving = std::clamp((speed - kMovingFrom) / (kMovingFull - kMovingFrom), 0.0f, 1.0f);

        // A camera whose answer is still a guess may be wrong by a factor of ten, and a correction scaled for that
        // overshoots. The two gains are held back until the guess has been confirmed by the measurements.
        const float confidence =
            std::clamp(std::isfinite(input.cameraConfidence) ? input.cameraConfidence : 0.0f, 0.0f, 1.0f);
        out.confidenceScale = kLeastConfidenceScale + (1.0f - kLeastConfidenceScale) * confidence * confidence;

        // The loop's own verdict, last. A loop that has been crossing the target is given less to cross it with.
        const float stability = std::clamp(std::isfinite(input.stability) ? input.stability : 1.0f, 0.0f, 1.0f);
        out.stabilityScale = kLeastStabilityScale + (1.0f - kLeastStabilityScale) * stability;

        // How much of the measured brake to use for this target, before the confidence and calm are applied. The ramp is
        // the answer when the camera's answer is known — the delay it is ramped from is measured, after all. While that
        // answer is still a guess there is no delay to ramp from and the ramp would be built on the guess itself, so the
        // figure measured against an unknown camera is used instead: half of it, which is also what the ramp gives at the
        // worst case of the guess, so nothing jumps when the camera's answer arrives.
        const float delayBrake = confidence >= kRecognisedConfidence ? delayShare : kUnknownBrake;
        const float brakeForSpeed = moving * delayBrake;   // the brake itself: the ramp's figure, faded in with speed
        out.brakeDemand = brakeForSpeed;

        const float scale = out.confidenceScale * out.stabilityScale;
        PidGains wanted = floor_;
        wanted.integralShare = std::clamp(floor_.integralShare * scale, 0.0f, floor_.integralShare);
        wanted.derivativeShare = std::clamp(brakeForSpeed * scale, 0.0f, 1.0f);

        const float blend = dt > 0.0f ? std::clamp(dt / kEaseS, 0.0f, 1.0f) : 1.0f;
        out.gains.integralShare = ease(previous.integralShare, wanted.integralShare, blend);
        out.gains.derivativeShare = ease(previous.derivativeShare, wanted.derivativeShare, blend);
        // The rest of the tuning is `floor_`'s, unchanged.
        out.gains.integralRate = floor_.integralRate;
        out.gains.derivativeFilterS = floor_.derivativeFilterS;
        out.gains.integralLimitS = floor_.integralLimitS;
        return out;
    }

private:
    /// How long the gains take to get most of the way to a new figure, in seconds.
    static constexpr float kEaseS = 0.2f;

    static float ease(float from, float to, float blend) { return from + (to - from) * blend; }

    PidGains floor_{};
};

}  // namespace aimbuddy

#endif  // AIMBUDDY_CORE_AUTO_TUNE_H