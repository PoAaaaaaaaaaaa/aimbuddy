#ifndef AIMBUDDY_CORE_FRAME_SYNC_H
#define AIMBUDDY_CORE_FRAME_SYNC_H

#include <cstdint>

namespace aimbuddy {

/**
 * Keeps the aim's control steps in time with the picture.
 *
 * The loop used to step blindly at a fixed 8 ms period, so a new detection result was acted on up to a whole period
 * after it arrived, and — worse — the wait was paid again on top of the detector's own latency at every single frame.
 * At 30 detections a second that is a fifth of the interval between two pictures thrown away for nothing, on top of
 * the 33 ms the detector already costs. Locking on a target that has just appeared is exactly the moment this matters:
 * the reaction is paid from the instant the hand is told about the target, and every millisecond spent asleep before
 * that is a millisecond the crosshair is late.
 *
 * This decides when a pending result is worth an extra step outside the regular cadence. Three rules, each of them
 * measured rather than chosen by taste:
 *
 *  - **A new result, once.** The sequence number is what says a result is new. Two results of the same sequence are one
 *    picture, and stepping twice for it would double the PID's work on the same numbers.
 *  - **Not on top of the last step.** Two steps less than `kMinStepGapNs` apart make the derivative term see a step
 *    whose length is dominated by timing noise; at 125 steps a second the loop has never been asked to do that.
 *  - **Not late.** A result that could not be acted on while it was fresh (the loop was busy holding a screen, or a turn
 *    was settling) is not acted on now as if it were fresh; the next regular step will take it, with the age it really
 *    has. Acting on a stale picture *at once* is worse than acting on it at the next tick.
 *
 * Not thread safe; it belongs to the aim loop's own thread. The result being ready is signalled from another thread,
 * which is why the loop also keeps a condition variable — this class only decides.
 */
class FrameSync {
public:
    /**
     * A detection result with this sequence number is ready as of `readyNs`.
     *
     * Called for every result the pipeline finishes with; a result that is not newer than the last one is ignored, so a
     * repeated notification (or a late one from a superseded frame) cannot cause an extra step.
     */
    void noteFrame(uint32_t sequence, int64_t readyNs) {
        if (received_ && sequence == sequence_) {
            return;
        }
        received_ = true;
        sequence_ = sequence;
        readyNs_ = readyNs;
        pending_ = true;
    }

    /// True while the newest result has not been acted on.
    bool pending() const { return pending_; }

    /**
     * Whether a step should be taken now, outside the regular cadence.
     *
     * `nowNs` is the loop's clock at the moment it is asking. The answer is true once per new result at most, and never
     * within `kMinStepGapNs` of the step that last acted on one.
     */
    bool due(int64_t nowNs) const {
        if (!pending_) {
            return false;
        }
        if (stepped_ && nowNs - lastStepNs_ < kMinStepGapNs) {
            return false;
        }
        return nowNs - readyNs_ <= kFreshNs;
    }

    /// Notes that a step has been taken at `nowNs`, whether it was due to a new result or the regular cadence.
    void stepped(int64_t nowNs) {
        lastStepNs_ = nowNs;
        stepped_ = true;
        if (pending_ && nowNs >= readyNs_) {
            lastLagNs_ = nowNs - readyNs_;
            pending_ = false;
        }
    }

    /**
     * Throws away a result that is no longer worth acting on at once.
     *
     * A picture that arrived while the loop was busy elsewhere — settling the touchscreen after a turn, or with the
     * assist switched off — is older than `kFreshNs` by the time the loop looks at it. Keeping it pending would make
     * the loop ask for a step on every pass and never take one; the next regular step reads the tracker anyway, so
     * nothing is lost by dropping it.
     */
    void discard() { pending_ = false; }

    /// How long the last result waited between being ready and being acted on, in nanoseconds (0 before one has).
    int64_t lastLagNs() const { return lastLagNs_; }

    /// The sequence number of the newest result this has seen.
    uint32_t sequence() const { return sequence_; }

    /// Forgets everything, for a fresh run: the next result is new whatever its number.
    void reset() {
        received_ = false;
        pending_ = false;
        stepped_ = false;
        sequence_ = 0;
        readyNs_ = 0;
        lastStepNs_ = 0;
        lastLagNs_ = 0;
    }

    /// A step less than this after the last one is not the same picture being acted on twice, it is noise in the clock.
    static constexpr int64_t kMinStepGapNs = 2'000'000;
    /// A result this old is no longer acted on at once; the next regular step takes it.
    static constexpr int64_t kFreshNs = 40'000'000;

private:
    bool received_ = false;
    bool pending_ = false;
    bool stepped_ = false;
    uint32_t sequence_ = 0;
    int64_t readyNs_ = 0;
    int64_t lastStepNs_ = 0;
    int64_t lastLagNs_ = 0;
};

}  // namespace aimbuddy

#endif  // AIMBUDDY_CORE_FRAME_SYNC_H
