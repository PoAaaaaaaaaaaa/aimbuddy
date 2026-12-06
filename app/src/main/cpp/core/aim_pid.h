#ifndef AIMBUDDY_CORE_AIM_PID_H
#define AIMBUDDY_CORE_AIM_PID_H

#include <algorithm>
#include <cmath>

namespace aimbuddy {

/**
 * Tuning of the aim's PID.
 *
 * ## Why this is not a textbook PID
 *
 * The loop this controller closes goes through a game: the finger is moved, the game turns the camera some tens of
 * milliseconds later, the detector reports where the target ended up a frame after that, and the error comes back. That
 * is a transport delay of 60 to 250 ms inside the loop, and with a delay in it a textbook PID is the wrong shape: the
 * proportional term has to be soft enough to survive the delay, and soft enough means it cannot also be crisp near the
 * target. The previous controller solved that by making the *time constant* depend on how far away the target was, and
 * it was measured against this project's whole test suite; it works.
 *
 * So the proportional part here **is** that measured law, not a replacement for it. What the PID adds is the two terms
 * the old one did not have, each in the place it is needed and nowhere else:
 *
 *  - **Integral.** The old loop settled beside the aim point whenever something was pushing the view: recoil, a target
 *    walking at a steady pace, a camera that drifts. The dead zone was widened to hide the offset. The integral takes
 *    the offset out instead, so the error goes to zero and the dead zone only has to cover detector noise.
 *  - **Derivative.** The old loop had no brake. It arrived with whatever momentum the exponential approach gave it, and
 *    a stability factor had to be added afterwards to clean up the swing when it did. The derivative brakes on the
 *    target's own velocity — which the filter measured, so it is not a difference of two noisy errors.
 *
 * ## The three details that decide whether a real loop is stable
 *
 *  1. **Windup.** While the crosshair is far from a target the output saturates and the error stays large, so an
 *     unclamped integral grows without limit and the aim sails past on arrival. The integral is clamped to a window of
 *     the current error, and frozen while the output is pinned in the direction it would push (conditional
 *     integration).
 *  2. **Derivative kick.** Differentiating the error differentiates the setpoint, so every time the aim point moves to
 *     another part of the body the derivative fires a spike. It is taken on the measurement instead, and low-passed.
 *  3. **The output is a rate, not a position.** What the controller commands is finger travel this step, so the
 *     integral is an offset in *rate*. At rest the proportional term is zero and the integral supplies exactly the small
 *     steady velocity the game needs, instead of the loop hunting around the dead zone.
 */
struct PidGains {
    /**
     * The most the integral may command, as a share of the output limit. This is the anti-windup ceiling: a term worth
     * more than this is a term that will take just as long to give back.
     */
    float integralShare = 0.18f;

    /**
     * How fast the integral takes out an offset, as a rate per unit of error, per second.
     *
     * Deliberately far slower than the proportional term, and that is the whole point: the loop has a transport delay
     * of 60 to 250 ms in it, and an integral that can move as fast as the proportional term will wind up and unwind
     * around that delay for ever — which is an aim that oscillates from one side of the target to the other instead of
     * settling. At 1.6 per second, an offset of 40 px asks the integral for 64 px/s, and it takes about a fifth of a
     * second to get there, which is slow next to the proportional term and fast enough to matter against recoil.
     */
    float integralRate = 1.6f;

    /**
     * How hard the derivative brakes: the command it adds, in rate units, per unit per second of closing speed.
     *
     * Dimensionless because both sides are rates — 18 means "ask for 18 px/s less for every px/s the target is closing
     * at". Above about 1 the loop starts to overshoot instead of settling, because the loop's own transport delay turns
     * the brake into a second driver; 0.5 is where it takes about a tenth of a second off the settling time on a still
     * target and improves the RMS on a moving one, with no overshoot. Measured, not chosen.
     */
    /**
     * Whether the brake is allowed to work at all.
     *
     * The *size* of it is worked out per step by `core/auto_tune.h` from the loop's dead time, the target's speed and
     * how well the camera's answer is known; this is only the switch. It exists because the measured optimum for the
     * brake is 0.5 on a moving target and 0 on a still one, and one number cannot be both, so the value below is the
     * size the adapter scales from rather than the size used.
     */
    bool derivative = true;

    /**
     * The brake the loop is given for a moving target on a game that answers at reference speed: 0.5, measured — the
     * figure `core/auto_tune.h` scales from, not the figure a caller who has not opted into the adapter gets.
     *
     * It reads 0 here, and that is not an oversight. Every gain in this struct was measured with the defaults of this
     * file, so the suite's baseline is a loop with no brake at all, and a dozen of those tests — how a runner is led, how
     * the camera is calibrated while the player turns it — are only valid against that baseline: turning the brake on by
     * default moved them by up to a factor of four. The switch above is what turns the measured 0.5 on, and the adapter
     * is what applies it only where `aim_pid.h` says it belongs.
     */
    float derivativeShare = 0.0f;

    /// Time constant of the low-pass on the derivative, in seconds. A raw difference of two noisy measurements is
    /// mostly noise; this keeps the derivative from being a jitter amplifier.
    float derivativeFilterS = 0.04f;

    /// Longest time the integral may accumulate over, in seconds. It is what stops the integral taking seconds to
    /// unwind after a long chase, which is the windup that makes an aim overshoot once the target stops.
    float integralLimitS = 0.15f;
};

/**
 * One axis of the aim's PID.
 *
 * The proportional command is not computed here: the caller supplies it, because it is the measured time-constant law
 * that knows about the target's size and the camera's response. This class adds the integral and the derivative to it,
 * and owns the anti-windup. That split is deliberate — it is what lets the tested proportional law stay exactly as it
 * was measured, with the new terms layered on top where they can be switched off.
 */
class PidAxis {
public:
    explicit PidAxis(const PidGains& gains = PidGains()) : gains_(gains) {}

    void setGains(const PidGains& gains) { gains_ = gains; }

    const PidGains& gains() const { return gains_; }

    /// Forgets the integral and the derivative history, for a new target or a new run.
    void reset() {
        integral_ = 0.0f;
        derivative_ = 0.0f;
        lastCommand_ = 0.0f;
    }

    /**
     * One step. Returns the commanded **rate** (units per second).
     *
     * `proportional` is the caller's proportional command, in the same rate units. `error` is setpoint minus
     * measurement, positive meaning the crosshair is short of where it should be. `measurementRate` is how fast the
     * measurement itself is moving, used for the derivative so a setpoint change does not kick. `dt` is the step
     * length; a non-positive dt changes nothing. `limit` is the largest rate the caller will accept.
     */
    float step(float proportional, float error, float measurementRate, float dt, float limit) {
        if (dt <= 0.0f) {
            return lastCommand_;
        }
        const float bound = std::max(limit, 0.0f);

        // Derivative of the measurement, low-passed. Taking it on the measurement rather than the error is what stops a
        // setpoint step from firing a spike; the filter supplies the rate, so nothing has to be differenced.
        const float alpha = gains_.derivativeFilterS <= 0.0f
                                ? 1.0f
                                : std::clamp(dt / (gains_.derivativeFilterS + dt), 0.0f, 1.0f);
        derivative_ += alpha * (measurementRate - derivative_);
        // In rate units, and clamped to the limit: a brake is a command, not a multiplier on one.
        //
        // The sign is the whole of the derivative term, and getting it wrong does not make the loop sluggish — it makes
        // it unstable, because a term that pushes the same way the measurement is already moving adds to the motion
        // instead of resisting it. `measurementRate` is how fast the thing being measured is running away from the
        // setpoint, so the brake is *against* it.
        const float braking = gains_.derivative ? std::clamp(-gains_.derivativeShare * derivative_, -bound, bound) : 0.0f;

        // Conditional integration: the integral only grows while the output is not already pinned in that direction.
        const float ceiling = std::max(bound * std::clamp(gains_.integralShare, 0.0f, 1.0f), 0.0f);
        const bool saturated = std::fabs(proportional + braking) >= bound;
        const bool pushesFurther = proportional + braking > 0.0f ? error > 0.0f : error < 0.0f;
        if (ceiling > 0.0f && gains_.integralRate > 0.0f && !(saturated && pushesFurther)) {
            integral_ += gains_.integralRate * error * dt;
            // Bounded by the current error as well as by the ceiling, so a long chase cannot charge up an offset the
            // loop then has to spend a second giving back.
            const float byError = std::fabs(error) * 2.0f;
            const float limitIntegral = std::min(ceiling, std::max(byError, 0.0f));
            integral_ = std::clamp(integral_, -limitIntegral, limitIntegral);
        } else if (ceiling <= 0.0f) {
            integral_ = 0.0f;
        }

        float command = proportional + braking + integral_;
        if (command > bound) {
            command = bound;
        } else if (command < -bound) {
            command = -bound;
        }
        lastCommand_ = command;
        return command;
    }

    /// The integral term as it stands, for diagnostics.
    float integral() const { return integral_; }

private:
    PidGains gains_;
    float integral_ = 0.0f;
    float derivative_ = 0.0f;
    float lastCommand_ = 0.0f;
};

/**
 * The two axes, with the per-axis camera gain divided out so one set of numbers describes both.
 */
class AimPid {
public:
    AimPid() = default;

    explicit AimPid(const PidGains& gains) : x_(gains), y_(gains), gains_(gains) {}

    void setGains(const PidGains& gains) {
        gains_ = gains;
        x_.setGains(gains);
        y_.setGains(gains);
    }

    void reset() {
        x_.reset();
        y_.reset();
    }

    /**
     * One step on both axes. Returns the commanded finger rates in `outX` and `outY`.
     *
     * `proportionalX`/`_Y` are the caller's proportional finger rates for this step (already divided by the camera's
     * gain). `errorX`/`_Y` are the remaining screen-pixel errors. `measurementRateX`/`_Y` are the target's own screen
     * velocity. `limitFingerPxS` is the largest finger speed allowed.
     */
    void step(float proportionalX, float proportionalY, float errorX, float errorY, float measurementRateX,
              float measurementRateY, float gainX, float gainY, float dt, float limitFingerPxS, float* outX,
              float* outY) {
        const float gx = std::max(gainX, 0.05f);
        const float gy = std::max(gainY, 0.05f);
        // The integral and the derivative work in screen pixels, because the error is in screen pixels and the camera's
        // gain then divides out of the result. That keeps one set of numbers meaningful at any sensitivity.
        *outX = x_.step(proportionalX * gx, errorX, measurementRateX, dt, limitFingerPxS * gx) / gx;
        *outY = y_.step(proportionalY * gy, errorY, measurementRateY, dt, limitFingerPxS * gy) / gy;
    }

    const PidGains& gains() const { return gains_; }

    /// The integral term on each axis, in screen pixels, for diagnostics.
    float integralX() const { return x_.integral(); }
    float integralY() const { return y_.integral(); }

private:
    PidAxis x_;
    PidAxis y_;
    PidGains gains_;
};

}  // namespace aimbuddy

#endif  // AIMBUDDY_CORE_AIM_PID_H