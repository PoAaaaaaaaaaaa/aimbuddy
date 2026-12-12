#ifndef AIMBUDDY_CORE_AIM_CONTROLLER_H
#define AIMBUDDY_CORE_AIM_CONTROLLER_H

#include <array>
#include <atomic>
#include <cstdint>
#include <mutex>

#include "aim_pid.h"
#include "aim_point.h"
#include "auto_tune.h"
#include "camera_motion.h"
#include "depth_ekf.h"
#include "human_aim.h"
#include "model_profile.h"
#include "tracker.h"

namespace aimbuddy {

/// What the assist does once the crosshair is on a target.
enum class AfterLanding : uint8_t {
    kKeepFollowing,  ///< Stay with the target: follow it as it moves, and bring the crosshair back if it drifts off.
    kHandsOff,       ///< One correction per target: lift the finger once the crosshair is on it, and leave the rest to the player.
};

/// How readily the lock moves from the target being followed to another one that has come closer to the crosshair.
enum class Switching : uint8_t {
    kSticky,    ///< Stays with the target unless a rival is far closer, and has been for a while.
    kBalanced,  ///< Moves to a rival that is clearly closer once it has stayed so for a moment.
    kQuick,     ///< Moves to a rival that is only a little closer, almost at once.
};

/// How the assist behaves. Every field is either a player preference or a property of the screen.
struct AimSettings {
    // --- Player preferences ---
    AimZone zone = AimZone::kHead;      ///< Which part of a target to steer towards.
    float strength = 0.6f;              ///< 0 to 1: how quickly the aim closes on a target.
    float fovRadiusPx = 220.0f;         ///< Targets further than this from the crosshair are left alone.
    float yieldWhileLooking = 0.4f;     ///< Fraction of the assist kept while the player is steering themselves (at full steering).
    AfterLanding afterLanding = AfterLanding::kKeepFollowing;

    /**
     * How readily the lock moves to another target.
     *
     * There is no player setting for this any more, and there should not be: which of two enemies to take is decided
     * from quantities the player cannot see — how far each is from the crosshair, how sure the detector is of it, how
     * many times it has been seen, how large it is on screen. Left to a choice between "sticky", "balanced" and
     * "quick", a player picks one and lives with the cases where it was the wrong one, and cannot tell that a rival
     * was passed over because of the preset rather than because of the game.
     *
     * `autoSwitch` therefore works the policy out from the two candidates themselves (see switchPolicyFor). The two
     * numbers below stay — and still work exactly as they did when set — so that a test, or a build pinning the old
     * behaviour, can say what the policy is instead of having it derived.
     */
    bool autoSwitch = true;
    float switchRatio = 0.7f;           ///< A rival must be this much closer to take over the lock...
    float switchHoldSeconds = 0.15f;    ///< ...for this long. (Set both together with setSwitching.)

    /// Sets how readily the lock moves to another target, and turns the derived policy off so this is what is used.
    void setSwitching(Switching switching);

    // --- Where the assist's finger rests ---
    float anchorX = 1800.0f;            ///< Display pixels. Should be in the game's look area, away from the player's thumb.
    float anchorY = 400.0f;
    float anchorRadiusPx = 250.0f;      ///< The finger never travels further than this from its anchor.

    // --- Fine tuning ---
    float maxFingerSpeedPxS = 3200.0f;  ///< Ceiling on finger speed at full strength.
    float deadzoneMinPx = 2.0f;         ///< No movement when this close to the aim point...
    float deadzoneBoxFraction = 0.04f;  ///< ...or this fraction of the target's height, whichever is larger.
    /**
     * The smallest a dead zone may become, as a fraction of the target's height.
     *
     * A dead zone in fixed pixels is a fine thing on a target that fills a quarter of the screen and a bad one on a
     * target twenty pixels tall: two pixels there is a tenth of the whole body, and the head is only two or three
     * pixels across, so the crosshair settled beside the part it was aiming at and stayed there. The floor is now a
     * share of the target instead, which keeps a distant target as precisely aimed at as a near one.
     */
    float deadzoneHeightShare = 0.03f;
    float lockLossSeconds = 0.15f;      ///< Remember a missing identity, finger still, for this long; an observed rival takes over at once.

    // --- The controller's own tuning ---
    /**
     * The PID that closes the gap, replacing the one-pole exponential approach the controller used to have.
     *
     * The old form was a proportional term and nothing else: it settled with a steady offset whenever anything was
     * pushing the aim (recoil, a target walking, a camera that drifts), and the dead zone existed partly to hide that
     * offset. The integral takes the offset out; the derivative brakes the approach so the loop arrives instead of
     * overshooting. See aim_pid.h for why the gains are per second and what the anti-windup does.
     */
    PidGains pid{};

    /// Tuning of the extended Kalman filter that estimates distance from the box height (see depth_ekf.h).
    DepthEkfConfig depth{};

    /// How far down a distant target's head the aim point sits, from 0 at the band's top to 1 at its bottom.
    float farHeadPosition = 0.8f;

    /// Whether the PID's integral is allowed to work. Off makes the loop the pure proportional approach it was, which
    /// is useful for comparing the two in a test.
    bool pidIntegral = true;

    /**
     * Whether the loop's two gains are worked out from what it measures instead of taken from `pid`.
     *
     * On by default: the delay a game answers at decides what integral and what brake are stable, and the player cannot
     * see that number, let alone tune for it. See `core/auto_tune.h` for the rule and why it agrees with the defaults
     * where they were measured. Off leaves `pid` exactly as it is, which is what the tests of the fixed behaviour run
     * with, and what the old two sliders still do.
     */
    bool autoTune = true;

    /**
     * Whether the aim moves the way a hand does, and how pronounced that is (0 to 1).
     *
     * The law below is unchanged either way; what this adds is the shape of a thumb: a short reaction before the
     * first move, a flick that comes in a little too hard and is corrected, an uneven closing speed, a slow wander,
     * and pauses while the hand re-reads the screen. See core/human_aim.h for what each of them is for and how far
     * it is allowed to go. With this off the aim is exactly the aim the loop was measured on.
     */
    bool humanAim = false;
    float humanAimAmount = 0.0f;

};

/// What the controller wants done with the assist's finger this step.
enum class AimAction : uint8_t {
    kNone,       ///< Nothing to do.
    kTouchDown,  ///< Put the finger down at (x, y).
    kTouchMove,  ///< Slide the finger to (x, y).
    kTouchUp,    ///< Lift the finger.
};

struct AimOutput {
    AimAction action = AimAction::kNone;
    float x = 0.0f;
    float y = 0.0f;
};

/// What the player is doing with their own hands, when it is known.
struct PlayerInput {
    float steering = 0.0f;  ///< 0 to 1: how much the player's own finger is steering the camera (0 when it is still, or not known).
    /**
     * How old the picture behind the newest targets is, in seconds: from the frame being on screen to its boxes
     * reaching the tracker.
     *
     * The assist has to aim where the target will be when a finger it moves now has taken effect, and that is not
     * only the camera's own delay. A capture that costs a hundred milliseconds a frame — which the per-picture root
     * route does — adds that to every target's age, and a runner covers a third of a body in it. Aiming at where the
     * picture shows the target, when the picture is a tenth of a second old, is aiming a tenth of a second behind.
     */
    float frameAgeS = 0.0f;
};

/// What the controller saw and did on its latest step. For diagnostics, tests and the overlay.
struct AimTelemetry {
    int targetId = -1;          ///< The target being followed, or -1.
    float errorX = 0.0f;        ///< From the crosshair to the aim point, screen pixels, as the controller judged it.
    float errorY = 0.0f;
    float deadzone = 0.0f;
    float movingShare = 0.0f;   ///< 0 for a target standing still, 1 for one clearly running.
    float stability = 1.0f;
    float fingerX = 0.0f;       ///< Where the assist's finger is, display pixels.
    float fingerY = 0.0f;
    bool touching = false;
    int deadFingers = 0;        ///< Times the finger was lifted and put down again because the game did not answer it.
    float deadFingerPx = 0.0f;  ///< For the latest such time: how far the finger had moved (net, along its main axis)...
    float deadSlidePx = 0.0f;   ///< ...and how far the scene had slid along it.
    int giveUps = 0;            ///< Times a target was given up on because it did not come closer however the camera turned.

    // --- Distance, and what the filter made of it ---
    DistanceBand band = DistanceBand::kMid;  ///< Which distance band the aim point was chosen for.
    float estimatedHeightPx = 0.0f;          ///< The box height the filter believes, which sets the band.
    float depth = 0.0f;                      ///< referenceHeight / estimated height; 1.0 at the reference size.
    float aimFraction = 0.0f;                ///< Where the aim point sits, as a share of the box height from its top.
    bool aimInsideHeadBand = false;          ///< The head zone put the point inside the head, not on the neck.
    bool aimHeadTooSmall = false;            ///< The head was smaller than the detector's jitter.
    bool aimUsedDetectedHead = false;        ///< The point came from a detected head box.
    float leadSeconds = 0.0f;                ///< How far ahead the aim was projected, in seconds.
    float velocityTrust = 0.0f;              ///< 0 to 1: how far the target's speed was believed for the lead.
    float pidIntegralX = 0.0f;               ///< The PID's integral term on each axis, for diagnosing a steady offset.
    float pidIntegralY = 0.0f;

    // --- The tuning the loop settled on (see core/auto_tune.h) ---
    float tunedIntegralShare = 0.0f;     ///< The integral ceiling in force, as a share of the finger's speed limit.
    float tunedDerivativeShare = 0.0f;   ///< The brake in force, in rate units per unit per second of closing speed.
    float tunedLoopDelayS = 0.0f;        ///< The dead time the two were worked out for: the camera's delay plus the picture's age.
    float tunedDisturbance = 0.0f;       ///< How fast the tracked target was being dragged about, in its own body heights a second.
    float tunedConfidenceScale = 0.0f;   ///< < 1 while the camera's answer was still a guess.

    // --- How the aim moved, when it is set to move like a hand (see core/human_aim.h) ---
    float humanScale = 1.0f;     ///< How much of the loop's step this step used, 0 while reacting or paused...
    bool humanPaused = false;    ///< ...and whether the hand was holding still on purpose.
    int humanReactions = 0;      ///< Targets taken up, which is how many times the reaction was paid.
};

/**
 * Decides, many times a second, how far to drag the assist's finger.
 *
 * It is a feedback controller built on four ideas that make the aim settle quickly and stay still:
 *
 *  1. Delay compensation. A finger move shows up on screen only after the game has turned the
 *     camera, one or two frames later. Judging by what the screen shows now would keep ordering
 *     the same correction again and again, and the aim would circle the target. Every move is
 *     recorded in the CameraMotion, which tells the tracker how far the scene has slid and will
 *     slide, and the controller aims where the target will be when this step's move takes effect.
 *  2. Lead. The tracker's speed estimate, free of the camera's own movement, is used to predict
 *     where a moving target will be at that moment.
 *  3. Closing, not chasing. The error is reduced by a fraction each step (an exponential
 *     approach), capped by a finger speed limit, with a dead zone around the aim point so
 *     detector noise does not make the finger twitch.
 *  4. Caution while the camera is unknown. How far the scene slides per finger pixel differs
 *     between games and sensitivity settings by a factor of ten or more, and a controller that
 *     assumes the wrong figure overshoots and swings. Until the camera's response has been
 *     measured (see CameraMotion), only a small amount of finger travel is allowed to be on its
 *     way at a time, so the first move is small and its effect teaches the real figure. If the
 *     aim swings anyway, a stability factor takes the strength down until it stops.
 *
 * A finger the game does not answer (the touch started while the screen was turning, or landed
 * where the game does not look around) would be moved for ever for nothing. When the finger has
 * been moved a good way and the scene has not slid with it, the finger is lifted and put down
 * again, waiting a little longer each time it happens again.
 *
 * A target that is not part of the scene would be chased for ever too: the player's own weapon
 * or character, which the detector sometimes takes for an enemy, stays where it is on the screen
 * however the camera turns, so the aim never gets nearer. When the camera has swept a good way and
 * the target has stayed put on the screen, well away from the crosshair, it is given up on for a
 * while, longer each time it happens again at the same place.
 *
 * With AfterLanding::kHandsOff the assist makes one correction for each target it takes up: once the
 * crosshair has stayed on the target for a moment the finger is lifted, and nothing more is done
 * for that target until the lock moves to another (or is let go of and taken up again), however
 * the target moves afterwards.
 *
 * The class holds no threads or platform calls: call step() at a steady rate and carry out the
 * returned action. That keeps it testable against a simulated game.
 */
class AimController {
public:
    /// `motion` is where moves are recorded and the camera's response is read from; it outlives the controller.
    AimController(const AimSettings& settings, CameraMotion* motion);

    /// Replaces the settings. Call from the same thread as step().
    void setSettings(const AimSettings& settings);
    const AimSettings& settings() const { return settings_; }

    /// Where the in-game crosshair is, in display pixels.
    void setCrosshair(float x, float y) {
        crosshairX_ = x;
        crosshairY_ = y;
    }

    /**
     * Runs one control step at time `nowNs` (steady clock) and says what to do with the finger.
     * Reads targets from `tracker`; `profile` says which classes are bodies and heads.
     */
    AimOutput step(int64_t nowNs, const Tracker& tracker, const ModelProfile& profile, const PlayerInput& player);

    /// Lifts the finger at the next step and forgets the current target.
    void release() { releaseRequested_ = true; }

    /**
     * Forgets the boxes that were given up on, and the one being watched, and lets go of the target. Where they
     * were on the screen means nothing once the screen has turned. Call from the same thread as step().
     */
    void forgetScene();

    bool isTouching() const { return touching_; }

    /// Id of the target being followed, or -1. Safe to read from other threads.
    int lockedTrackId() const { return lockedId_.load(std::memory_order_relaxed); }

    /// 0 to 1: how much of its strength the controller currently allows itself (below 1 after swinging).
    float stability() const { return stability_; }

    /// What the latest step saw and did. Read from the thread that calls step().
    const AimTelemetry& telemetry() const { return telemetry_; }

    /**
     * True for a box that was given up on because it stays put on the screen however the camera turns,
     * and for as long as it is likely to be there still: the player's own weapon or character taken
     * for an enemy. Not drawn, not aimed at. Safe to call from any thread, unlike the rest.
     */
    bool isDecoy(const TrackView& view, int64_t nowNs) const;

private:
    /// The target being followed, as it will be when a move made now takes effect.
    struct Pursuit {
        const TrackView* body = nullptr;
        float errorX = 0.0f;       ///< From the crosshair to the aim point, screen pixels.
        float errorY = 0.0f;
        float distance = 0.0f;
        float movingShare = 0.0f;  ///< 0 for a target standing still, 1 for one clearly running.
        float deadzone = 0.0f;     ///< Errors smaller than this are left alone.
        bool onTarget() const { return distance <= deadzone; }
    };

    /// How far to slide the finger this step, in display pixels.
    struct FingerStep {
        float x = 0.0f;
        float y = 0.0f;
    };

    /// A target that could be followed: its place in a snapshot and how it ranks (lower is better).
    struct Candidate {
        int index = -1;
        float metric = 0.0f;
    };

    /// A target that was given up on, and where it was, so that it is not taken up again at once when it is found again.
    struct GivenUp {
        int trackId = -1;
        float centerX = 0.0f;
        float centerY = 0.0f;
        float width = 0.0f;
        float height = 0.0f;
        int64_t untilNs = 0;     ///< Left alone until then.
        int64_t forgottenNs = 0; ///< Forgotten altogether after that, so a later giving up starts from the shortest wait again.
        int times = 0;
    };

    // Target choice.
    int selectTarget(int64_t nowNs, const TrackView* views, int count, const ModelProfile& profile);
    bool isGivenUp(const TrackView& view, int64_t nowNs) const;
    static bool matchesGivenUp(const GivenUp& entry, const TrackView& view);
    bool cannotCloseOn(int64_t nowNs, const Tracker& tracker, const TrackView& body);
    void giveUpOn(int64_t nowNs, const TrackView& seen);
    void forgetWatch();
    void rankTargets(const TrackView* views, int count, const ModelProfile& profile, Candidate* best,
                     Candidate* locked) const;
    int keepOrSwitchLock(int64_t nowNs, const TrackView* views, const Candidate& best, const Candidate& locked);
    bool waitingForLostTarget(int64_t nowNs);
    void forgetTarget();

    // One control step.
    float advanceClock(int64_t nowNs);
    bool beginPursuit(int64_t nowNs, const CameraResponse& response, const Tracker& tracker,
                      const ModelProfile& profile, Pursuit* pursuit);
    AimOutput putFingerDown(int64_t nowNs, const Pursuit& pursuit);
    bool fingerSeemsDead(int64_t nowNs);
    bool hasLanded(int64_t nowNs, const Pursuit& pursuit);
    void endRun();
    void forgetFinger();
    FingerStep planFingerStep(int64_t nowNs, const CameraResponse& response, const Pursuit& pursuit,
                              const PlayerInput& player, float dt, float humanScale);
    AimOutput moveFinger(int64_t nowNs, float dt, const Pursuit& pursuit, FingerStep step);
    AimOutput lift();
    void noteFinger();

    /// Feeds the newest box of the target being followed into the filter, and reads the distance and lead from it.
    void updateFilter(int64_t nowNs, const TrackView& body);

    /// Where the target will be when a move made now takes effect, and the band the aim point is chosen for.
    struct Prediction {
        float x = 0.0f;
        float y = 0.0f;
        float height = 0.0f;
        float velocityX = 0.0f;
        float velocityY = 0.0f;
        float velocityTrust = 0.0f;
        DistanceBand band = DistanceBand::kMid;
        float leadSeconds = 0.0f;
    };
    Prediction predictTarget(int64_t nowNs, const TrackView& body, float delayS) const;
    void forgetFilter();

    // Keeping the aim from swinging.
    void watchForSwinging(int64_t nowNs, float dt, const Pursuit& pursuit);

    // How long the scene has been pushed the same way by something other than the assist, and which way.
    // A recoil is sustained; a hand-held correction is not, and only the former is cancelled directly.
    void updatePush(int64_t nowNs, float dt);
    int64_t pushRunNs_ = 0;
    float pushDirX_ = 0.0f;
    float pushDirY_ = 0.0f;
    bool pushActive_ = false;   ///< True while the push has lasted long enough to be cancelled directly.
    float pushX_ = 0.0f;        ///< The push's speed along each axis, screen pixels per second...
    float pushY_ = 0.0f;
    float pushSpeedPx_ = 0.0f;  ///< ...and its magnitude.

    /**
     * How violent the current push is, from 0 to 1, measured in the target's own size rather than in pixels.
     *
     * A distant target is small on screen, so the same recoil moves the scene far fewer pixels a second; measured in
     * pixels, a distant kick looks like a gentle drift and earns almost none of the extra reach and finger travel that
     * a close kick earns. Measured in body heights it looks like the kick it is, which is what makes sustained fire
     * holdable at any distance. Zero when there is no push.
     */
    float pushStrength() const;
    /// Height of the target being followed, which sets how small a push still counts as one: a distant target is a
    /// few tens of pixels tall, and the same recoil moves the scene by a correspondingly small number of pixels.
    float pushTargetHeightPx_ = 0.0f;
    /// How old the picture behind the newest targets is, in seconds; set from PlayerInput each step.
    float frameAgeS_ = 0.0f;
    void forgetSwinging();

    AimSettings settings_;
    CameraMotion* motion_;
    float crosshairX_ = 0.0f;
    float crosshairY_ = 0.0f;

    // The distance filter for the target being followed, and the PID that closes the gap on it. Both are reset when
    // the lock moves, because what they know is about one target.
    DepthEkf filter_;
    AimPid pid_;
    /// Works out the PID's two gains from the loop's own dead time, the disturbance and its calm (see auto_tune.h).
    AutoTuner tuner_;
    /// The shape of a hand: the reaction, the flick, the wander and the pauses (see human_aim.h).
    HumanAim humanAim_;
    int humanTargetId_ = -1;     ///< The target the reaction was paid for, so it is paid once per target.
    PidGains activeGains_{};     ///< The gains the PID was last given, eased rather than stepped by the tuner.
    int filteredId_ = -1;        ///< The target filter_ describes, or -1.
    int64_t filterSeenNs_ = 0;   ///< The capture time of the last detection fed to filter_...
    int64_t filterStepNs_ = 0;   ///< ...and the instant its state describes.

    // Snapshots of the tracker, kept as members so a step allocates nothing. Pursuit::body points into them.
    std::array<TrackView, kMaxTracks> nowViews_{};
    std::array<TrackView, kMaxTracks> futureViews_{};

    std::atomic<int> lockedId_{-1};
    int64_t lostSinceNs_ = 0;
    int rivalId_ = -1;
    int64_t rivalSinceNs_ = 0;

    AimTelemetry telemetry_;

    // Watching the target being followed for one that stays put on the screen: when the watch began and
    // when the target was last looked at, where it was then, how far apart its places have been, how far
    // the camera has swept, and how many looks in a row have said it is stuck.
    static constexpr int kMaxGivenUp = 6;
    mutable std::mutex givenUpMutex_;   ///< The list is written by the aim thread and read by the overlay's.
    std::array<GivenUp, kMaxGivenUp> givenUp_{};
    std::array<TrackView, kMaxTracks> watchViews_{};
    int watchedId_ = -1;
    int64_t watchStartNs_ = 0;
    int64_t watchLastSeenNs_ = 0;
    float watchMinX_ = 0.0f;
    float watchMaxX_ = 0.0f;
    float watchMinY_ = 0.0f;
    float watchMaxY_ = 0.0f;
    float watchSweptPx_ = 0.0f;
    float watchCameraX_ = 0.0f;       ///< Where the camera has gone since the watch began (sum of the slides), screen px...
    float watchCameraY_ = 0.0f;
    float watchCameraMinX_ = 0.0f;    ///< ...and the span of those places.
    float watchCameraMaxX_ = 0.0f;
    float watchCameraMinY_ = 0.0f;
    float watchCameraMaxY_ = 0.0f;
    float watchErrorSumPx_ = 0.0f;
    int watchLooks_ = 0;
    int futileLooks_ = 0;

    // Hands off: the target the one correction was made for, and since when the crosshair has been on the target being followed.
    int landedId_ = -1;
    int64_t onTargetSinceNs_ = 0;

    // Is the finger being answered? A run is the touches made one after another for the same pursuit: a
    // finger lifted at the edge of its circle and put down again at the anchor belongs to the same run,
    // so a game that ignores every touch is judged over the whole run and not over each touch alone.
    int64_t runStartNs_ = 0;       ///< When the run began; 0 when no finger has been down since the last one ended.
    int64_t ignoredSinceNs_ = 0;   ///< Since when the game has looked to be ignoring the finger; 0 when it has not.
    int64_t mayTouchAfterNs_ = 0;  ///< The wait before the finger may go down again after the game ignored it.
    int deadStreak_ = 0;           ///< Times in a row the game ignored the finger; sets how long the wait is.

    bool touching_ = false;
    bool releaseRequested_ = false;
    float fingerX_ = 0.0f;
    float fingerY_ = 0.0f;
    int64_t lastStepNs_ = 0;

    // Swing detection: times the error crossed zero by a clear margin, and the side it was last on.
    static constexpr int kMaxCrossings = 8;
    std::array<int64_t, kMaxCrossings> crossingNs_{};
    int crossingCount_ = 0;
    int sideX_ = 0;
    int sideY_ = 0;
    int swingTrackId_ = -1;
    float stability_ = 1.0f;
    int64_t lastCrossingNs_ = 0;
};

}  // namespace aimbuddy

#endif  // AIMBUDDY_CORE_AIM_CONTROLLER_H