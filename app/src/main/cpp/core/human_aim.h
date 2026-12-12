#ifndef AIMBUDDY_CORE_HUMAN_AIM_H
#define AIMBUDDY_CORE_HUMAN_AIM_H

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace aimbuddy {

/**
 * The traits that separate a hand from a controller.
 *
 * The aim loop is a well-tuned feedback law, and that is exactly why it can look like a program: it leaves the moment
 * a target appears, always after the same delay, closes at a perfectly even pace, and then holds the finger absolutely
 * still. A thumb does none of those things. It reacts after a fifth of a second or so rather than at once; its first
 * movement is a quick flick that comes in slightly too hard, followed by a smaller correction; its closing speed
 * wanders while it travels; and now and then it stops for a moment while the player re-reads the screen.
 *
 * This class supplies the shape of that movement. It does not replace the loop's law: the controller still decides how
 * far the finger should go this step, and this scales that number — and sometimes holds it at zero. With the amount at
 * zero every trait is exactly neutral (scale one, no hold), so the behaviour the loop was measured on is what a player
 * who turns this off gets, bit for bit. That matters: the whole test suite was measured against that behaviour, and a
 * "human" multiplier in the middle of it would quietly invalidate every number.
 *
 * Two deliberate limits:
 *  - The multiplier is bounded (about 0.65 to 1.15), never a large factor, so the loop's stability margins are not
 *    spent on it. A hand that moved three times too fast is not a hand, it is a worse aim.
 *  - The pauses happen only when the crosshair is already close, so holding still costs nothing worth having.
 *
 * The other half of looking human — a touch that keeps reporting a pixel of movement while it is "still" — belongs to
 * the touch layer, where the coordinates are actually produced (see TouchMux::tick).
 *
 * Everything here is driven by a seeded xorshift, so a test can replay it exactly, and it allocates nothing. One
 * instance describes one target being followed: when the lock moves, beginTarget() restarts the reaction.
 *
 * Not thread safe; call it from the aim loop's own thread.
 */
class HumanAim {
public:
    /// What one step of the loop should do about it.
    struct Traits {
        /// How much of the loop's closing step to use, 0 to about 1.15. Zero while the reaction is pending or the
        /// hand is paused.
        float scale = 1.0f;
        /// True while the hand is holding still on purpose: the loop should not move the finger this step.
        bool holding = false;
        /// True once the reaction has passed, so a finger may touch down and start closing.
        bool ready = false;
    };

    /// Sets whether the traits are used at all, and how pronounced they are (0 to 1).
    void configure(bool enabled, float amount) {
        enabled_ = enabled;
        amount_ = std::clamp(amount, 0.0f, 1.0f);
        if (!enabled_ || amount_ <= 0.0f) {
            rest();
        }
    }

    bool enabled() const { return enabled_ && amount_ > 0.0f; }

    /// Forgets the reaction, the pause and the wander, for a fresh run or a screen that turned.
    void reset() { rest(); }

/**
     * A new target is being followed at `nowNs`: the hand has not seen it yet, so it does nothing for a moment.
     * Called at every lock change, including the first one after the assist is switched on.
     *
     * `bodyHeightPx` is the target's size on screen where it is being taken up. It scales the reaction, because a hand
     * does not read a box forty pixels tall as quickly as one filling a third of the screen: a small, distant target
     * has to be picked out of the scenery before anything can be done about it, and that costs a little longer. The
     * difference is small and one-sided — a distant target is never reacted to sooner — so the reaction can never be
     * shorter than a hand's, only longer.
     */
    void beginTarget(int64_t nowNs, float bodyHeightPx = 0.0f) {
        if (!enabled()) {
            return;
        }
        // Human visual reaction time is 180 to 250 ms for an unexpected event, and nearer 120 ms for one that is
        // watched for. The amount scales it, because a player who asks for a gentle assist should get a gentle one.
        //
        // The size of the target on screen is the one thing that reliably changes how long a person needs to find it:
        // searching for a figure the size of a thumbnail among scenery is a different task from seeing someone who
        // fills a quarter of the view. The share is capped so that a very distant target is still reached for.
        const float smallness = bodyHeightPx > 0.0f
                                    ? std::clamp((kComfortBodyPx - bodyHeightPx) / kComfortBodyPx, 0.0f, 1.0f)
                                    : 0.0f;
        const float reactionBase = kMinReactionS + (kMaxReactionS - kMinReactionS) * amount_ * randomUnit();
        const float reactionS = reactionBase * (1.0f + kSmallTargetReactionShare * smallness * amount_);
        reactionUntilNs_ = nowNs + static_cast<int64_t>(reactionS * 1e9f);
        rampStartNs_ = reactionUntilNs_;
        rampS_ = kMinRampS + (kMaxRampS - kMinRampS) * amount_;
        // A flick at something small is smaller in absolute terms: the hand would otherwise throw the crosshair past a
        // body a fifth of the screen's height. The share of the body's own size is what matters, so the travel allowed
        // past one is the overshoot time and the loop's own closing speed, not a fixed number of pixels.
        overshootS_ = (kMinOvershootS + (kMaxOvershootS - kMinOvershootS) * amount_) * (1.0f - kSmallTargetFlickShare * smallness);
        nextPauseNs_ = nowNs + static_cast<int64_t>((kPauseEveryMinS + kPauseEveryRangeS * randomUnit()) * 1e9f);
        pauseUntilNs_ = 0;
        effort_ = 1.0f;
    }

    /**
     * One step. `errorPx` is how far the crosshair still is from the aim point, `deadzonePx` the width of the band
     * around it that is left alone, and `bodyHeightPx` the target's size on screen, which is what "close" means.
     */
    Traits step(int64_t nowNs, float dt, float errorPx, float deadzonePx, float bodyHeightPx) {
        Traits traits;
        if (!enabled()) {
            traits.ready = true;
            return traits;
        }
        // A step long enough to be a stall of the whole phone is not a step of the hand.
        if (dt > 0.0f && dt < kLongestStepS) {
            wander(dt);
        }
        if (reactionUntilNs_ != 0 && nowNs < reactionUntilNs_) {
            traits.scale = 0.0f;
            traits.holding = true;
            return traits;
        }
        traits.ready = true;

        // The flick: the hand comes in over a tenth of a second or so, not in one step, and it comes in slightly too
        // hard — a thumb that has just thrown the view across always brakes a little late. The overshoot is left to
        // the loop to take out, which is the second, smaller correction a person makes.
        const float sinceStartS = static_cast<float>(nowNs - rampStartNs_) * 1e-9f;
        if (sinceStartS < 0.0f) {
            traits.scale = 0.0f;
            traits.holding = true;
            return traits;
        }
        if (sinceStartS < rampS_) {
            // Smoothstep: the hand accelerates out of the reaction and eases into the target.
            const float t = std::clamp(sinceStartS / std::max(rampS_, 1e-3f), 0.0f, 1.0f);
            traits.scale = t * t * (3.0f - 2.0f * t);
        } else if (sinceStartS < rampS_ + overshootS_) {
            const float t = std::clamp((sinceStartS - rampS_) / std::max(overshootS_, 1e-3f), 0.0f, 1.0f);
            traits.scale = 1.0f + kOvershootShare * amount_ * std::sin(3.14159265f * t);
        } else {
            // At cruising speed the hand is not a metronome: the effort wanders slowly around one.
            traits.scale = std::clamp(effort_, 1.0f - kEffortWander * amount_, 1.0f + kEffortWander * 0.4f * amount_);
        }
        // The initial flick only overshoots when there is a real way to go. A hand already on the target does not
        // throw itself past it.
        const float nearEnough = std::max(deadzonePx * 2.0f, kNearBodyShare * bodyHeightPx);
        if (errorPx < nearEnough) {
            traits.scale = std::min(traits.scale, 1.0f);
        }

        // Pauses: a person re-reads the screen now and then, and the finger stops while they do. Only while the
        // crosshair is close enough that stopping costs nothing worth having.
        if (pauseUntilNs_ != 0) {
            if (nowNs < pauseUntilNs_) {
                traits.scale = 0.0f;
                traits.holding = true;
                return traits;
            }
            pauseUntilNs_ = 0;
        }
        if (nextPauseNs_ != 0 && nowNs >= nextPauseNs_) {
            nextPauseNs_ = nowNs + static_cast<int64_t>((kPauseEveryMinS + kPauseEveryRangeS * randomUnit()) * 1e9f);
            if (errorPx < std::max(deadzonePx * 3.0f, kNearBodyShare * 2.0f * bodyHeightPx)) {
                pauseUntilNs_ = nowNs + static_cast<int64_t>((kPauseMinS + kPauseRangeS * randomUnit()) * 1e9f);
                traits.scale = 0.0f;
                traits.holding = true;
            }
        }
        return traits;
    }

private:
    /// Puts every state back to neutral without forgetting how it was configured.
    void rest() {
        reactionUntilNs_ = 0;
        rampStartNs_ = 0;
        pauseUntilNs_ = 0;
        nextPauseNs_ = 0;
        effort_ = 1.0f;
    }

    /// Moves the effort one step along a slow random walk around one.
    void wander(float dt) {
        // The same hand does not close every gap in the same time, and that unevenness is one of the things a cadence
        // check notices on a program. The walk is slow (a third of a second) and small, and it only scales the step.
        effort_ += (1.0f - effort_) * std::clamp(dt / kEffortTimeConstantS, 0.0f, 1.0f) * 0.25f +
                   randomSigned() * 0.10f * std::sqrt(std::max(dt, 0.0f)) * amount_;
        effort_ = std::clamp(effort_, 0.55f, 1.35f);
    }

    /// A random number in [0, 1) from the generator below.
    float randomUnit() {
        random_ ^= random_ << 13;
        random_ ^= random_ >> 17;
        random_ ^= random_ << 5;
        return static_cast<float>(random_ >> 8) / 16777216.0f;
    }

    /// A random number in [-1, 1).
    float randomSigned() { return randomUnit() * 2.0f - 1.0f; }

    static constexpr float kMinReactionS = 0.055f;
    static constexpr float kMaxReactionS = 0.21f;
    static constexpr float kMinRampS = 0.045f;
    static constexpr float kMaxRampS = 0.14f;
    static constexpr float kMinOvershootS = 0.03f;
    static constexpr float kMaxOvershootS = 0.07f;
    /// How far past one the brief overshoot goes at full amount. Small on purpose: the loop takes it back out, and a
    /// large one would be a worse aim rather than a more human one.
    static constexpr float kOvershootShare = 0.12f;
    /// Error, as a share of the target's height, under which the aim counts as being on the target already.
    static constexpr float kNearBodyShare = 0.05f;
    static constexpr float kEffortWander = 0.30f;
    static constexpr float kEffortTimeConstantS = 0.35f;
    static constexpr float kPauseMinS = 0.04f;
    static constexpr float kPauseRangeS = 0.08f;
    static constexpr float kPauseEveryMinS = 1.1f;
    static constexpr float kPauseEveryRangeS = 1.9f;
    static constexpr float kLongestStepS = 0.12f;

    /// A target at least this tall is taken in as quickly as any; below it the reaction grows a little.
    static constexpr float kComfortBodyPx = 140.0f;
    /// How much longer the reaction may be, at most, for a target far off, as a share of the base reaction.
    static constexpr float kSmallTargetReactionShare = 0.45f;
    /// How much of the flick's overshoot a very small target gives up, at most: a hand does not throw itself as far
    /// past something it can barely see.
    static constexpr float kSmallTargetFlickShare = 0.6f;
    bool enabled_ = false;
    float amount_ = 0.0f;
    /// xorshift32: small, fast and identical everywhere, so a test can pin what it does.
    uint32_t random_ = 0x1D2C3B4Au;

    int64_t reactionUntilNs_ = 0;
    int64_t rampStartNs_ = 0;
    float rampS_ = kMinRampS;
    float overshootS_ = kMinOvershootS;
    int64_t pauseUntilNs_ = 0;
    int64_t nextPauseNs_ = 0;
    float effort_ = 1.0f;
};

}  // namespace aimbuddy

#endif  // AIMBUDDY_CORE_HUMAN_AIM_H