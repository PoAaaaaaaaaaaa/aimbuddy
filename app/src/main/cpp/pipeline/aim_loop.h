#ifndef AIMBUDDY_PIPELINE_AIM_LOOP_H
#define AIMBUDDY_PIPELINE_AIM_LOOP_H

#include <atomic>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "../core/aim_controller.h"
#include "../core/camera_motion.h"
#include "../core/look_watch.h"
#include "../core/model_profile.h"
#include "../core/tracker.h"
#include "../touch/touch_link.h"

namespace aimbuddy {

/// What the app wants from the assist at this moment.
struct AimLoopConfig {
    bool enabled = false;          ///< The player's switch for the assist.
    AimSettings aim;
    CameraResponse cameraGuess;    ///< How the camera is believed to answer the finger until it has been measured.
    bool learnCamera = true;       ///< Measure the camera's answer instead of trusting the guess.
    bool hasLearned = false;       ///< An earlier run measured the camera: the two fields below say what it found.
    CameraResponse learned;
    float learnedConfidence = 0.0f;
    /// How old the picture behind the newest targets is, in seconds. The aim is projected this far ahead as well as
    /// by the camera's own delay, so a slow capture does not put the crosshair behind the target.
    float frameAgeS = 0.0f;
    /// Whether the touch helper should read the volume keys for the floating window, and whether on the press or the
    /// release. Volume up shows the window and volume down hides it; the helper keeps the window's state and reports it
    /// back, so the two never disagree.
    bool overlayVolumeSwitch = true;
    int overlayVolumeEdge = 0;
};

/**
 * Runs the aim controller at a steady rate and carries out what it decides through the touch helper.
 *
 * Each step it reads the targets from the tracker, lets the controller decide how to move the
 * extra finger, and sends that to the helper. It also looks after the connection's manners:
 * asking the helper to take the touchscreen over when the assist is switched on, giving it back
 * when the assist is switched off or anything goes wrong, and keeping the heartbeat going, which
 * the helper requires before it lets an extra finger stay on the screen.
 *
 * It does nothing at all while the assist is off or the helper is not connected.
 */
class AimLoop {
public:
    /// Asked for the current wishes a few times a second; must be cheap and safe to call from this loop's thread.
    using ConfigSource = std::function<AimLoopConfig()>;

    /// Told now and then what the camera's answer to the finger turned out to be, so it can be kept for next time.
    using LearnedSink = std::function<void(const CameraResponse& response, float confidence)>;

    /**
     * Told when the target being followed changes, with its track id or -1 for none.
     *
     * The pipeline uses this to know what its picture tracker should watch between detections. It is a callback rather
     * than a direct call so that this loop keeps knowing nothing about the pipeline: it decides what to follow, and
     * whoever is interested is told.
     */
    using LockSink = std::function<void(int trackId)>;

    /**
     * Told when the player asks for the floating window to be shown or hidden with the volume keys. True is shown.
     *
     * It is a callback rather than a direct call for the same reason the lock is: this loop knows about the touch
     * helper, not about the windows on the screen.
     */
    using OverlaySink = std::function<void(bool shown)>;

    /// Sets where overlay changes are reported. Call before start(); it is read from the loop's thread.
    void setOverlaySink(OverlaySink sink) { overlaySink_ = std::move(sink); }

    /// Sets where lock changes are reported. Call before start(); it is read from the loop's thread.
    void setLockSink(LockSink sink) { lockSink_ = std::move(sink); }

    /// What the loop is doing, for the app to show.
    struct Stats {
        bool helperConnected = false;
        touch::protocol::State helperState = touch::protocol::State::kStopped;
        touch::protocol::Reason helperReason = touch::protocol::Reason::kNone;
        bool fingerDown = false;
        int lockedTrack = -1;
        /// What the helper says about the floating window, and whether it has said anything yet.
        bool overlayShown = true;
        bool overlayKnown = false;
    };

    AimLoop(Tracker* tracker, const ModelProfile* profile, touch::TouchLink* link, CameraMotion* motion);
    ~AimLoop() { stop(); }
    AimLoop(const AimLoop&) = delete;
    AimLoop& operator=(const AimLoop&) = delete;

    /// Sets where the loop reads the player's wishes from. Call while stopped.
    void setConfigSource(ConfigSource source) { source_ = std::move(source); }

    /// Sets where the measured camera response is reported. Call while stopped.
    void setLearnedSink(LearnedSink sink) { learnedSink_ = std::move(sink); }

    /// Tells the loop the display's size in pixels and rotation (0 to 3, as Android numbers them), and the size of the
    /// panel as it was built, which is larger than the display after `wm size`. Thread safe.
    void setDisplay(int width, int height, int rotation, int panelWidth, int panelHeight);

    /// Starts the loop thread. Does nothing if it is running.
    void start();

    /// Stops the loop thread, lifts the extra finger and gives the touchscreen back. Safe to call when stopped.
    void stop();

    bool isRunning() const { return running_.load(std::memory_order_acquire); }
    Stats stats() const;

    /// True for a box that stays put on the screen however the camera turns (see AimController::isDecoy). Thread safe.
    bool isDecoy(const TrackView& view, int64_t nowNs) const { return controller_.isDecoy(view, nowNs); }

#ifdef AIMBUDDY_DEBUG_HOOKS
    /// Testing only: starts keeping a row for every step, with what the controller saw and did.
    void startTrace();

    /// Testing only: writes the rows kept since startTrace to `path` as CSV and stops keeping them.
    bool writeTrace(const std::string& path);
#endif

private:
    struct Display {
        int width = 0;
        int height = 0;
        int rotation = 0;
        int panelWidth = 0;
        int panelHeight = 0;
        uint32_t version = 0;   ///< Counts up with every change, so the loop knows to resend it.
    };

    void run();
    void refreshConfig(int64_t nowNs);
    void reportLearned(int64_t nowNs);
    void syncDisplayWithHelper();
    void stepWhileActive(int64_t nowNs);
    void logChanges(touch::protocol::State state);
    void standDown(int64_t nowNs);
    void forgetFinger(int64_t nowNs);
    void sendOutput(const AimOutput& output);
    void keepHeartbeat(int64_t nowNs, int64_t maxSilenceNs);
    void syncKeysConfig();
    void reportOverlay();
    PlayerInput readPlayer(int64_t nowNs);
    Display currentDisplay() const;
#ifdef AIMBUDDY_DEBUG_HOOKS
    void recordTrace(int64_t nowNs);
#endif

    Tracker* tracker_;
    const ModelProfile* profile_;
    touch::TouchLink* link_;
    CameraMotion* motion_;
    ConfigSource source_;
    LearnedSink learnedSink_;
    LockSink lockSink_;
    OverlaySink overlaySink_;
    bool reportedOverlay_ = true;      ///< The last state handed to [overlaySink_], so it is told once per change.
    bool sentKeysConfig_ = false;      ///< Whether this helper has been told what to listen for...
    uint32_t keysConfigSession_ = 0;   ///< ...and to which connection.
    int reportedLock_ = -1;   ///< The last id handed to [lockSink_], so it is told once per change.

    AimController controller_;
    LookWatch lookWatch_;        ///< Tells from the helper's reports whether the player is steering the camera.
    AimLoopConfig config_;
    std::thread thread_;
    std::atomic<bool> running_{false};

    mutable std::mutex displayMutex_;
    Display display_;

    // State owned by the loop thread.
    int64_t lastConfigNs_ = 0;
    int64_t lastLearnedReportNs_ = 0;
    int64_t lastEngageNs_ = 0;
    uint32_t configuredSession_ = 0;
    uint32_t configuredDisplayVersion_ = 0;
    bool wasActive_ = false;    ///< The assist was working on the previous step, so there is something to undo.
    bool wasMerging_ = false;
    int64_t mergingSinceNs_ = 0;           ///< When the helper took the touchscreen over.
    int64_t handledDisplayChangeNs_ = 0;   ///< The display change the loop has acted on.
    touch::protocol::State loggedState_ = touch::protocol::State::kStarting;   ///< What the log last said about the helper...
    bool loggedTouching_ = false;                                              ///< ...and about the assist finger...
    int loggedDeadFingers_ = 0;                                                ///< ...and about fingers the game ignored...
    bool loggedSteering_ = false;                                              ///< ...and about the player steering the camera.

    std::atomic<int64_t> displayChangedNs_{0};   ///< When the display last changed shape (steady clock).
    std::atomic<bool> fingerDown_{false};
    std::atomic<int> lockedTrack_{-1};

#ifdef AIMBUDDY_DEBUG_HOOKS
    /// One step of the controller as it was seen and done, with what was known of the camera at that moment.
    struct TraceRow {
        int64_t timeNs = 0;
        AimTelemetry aim;
        CameraResponse response;
        float confidence = 0.0f;
    };
    std::mutex traceMutex_;
    std::vector<TraceRow> trace_;
    std::atomic<bool> tracing_{false};
#endif
};

}  // namespace aimbuddy

#endif  // AIMBUDDY_PIPELINE_AIM_LOOP_H
