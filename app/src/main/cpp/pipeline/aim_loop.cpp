#include "aim_loop.h"

#include <sys/resource.h>
#include <time.h>

#include <algorithm>
#include <chrono>
#include <cstdio>

#include "../utils/logger.h"

namespace aimbuddy {

namespace {

/// How often the controller steps while the assist is working: 125 times a second.
constexpr int64_t kActivePeriodNs = 8'000'000;

/// How often the loop looks around while the assist is off: just often enough to notice the switch.
constexpr int64_t kIdlePeriodNs = 20'000'000;

/// How often the player's wishes are read.
constexpr int64_t kConfigRefreshNs = 100'000'000;

/// How often what was learned about the camera is passed on to be kept.
constexpr int64_t kLearnedReportNs = 5'000'000'000;

/// Wait before asking the helper again to take the touchscreen over.
constexpr int64_t kEngageRetryNs = 500'000'000;
constexpr int64_t kEngageRetryAfterRefusalNs = 2'000'000'000;

/// Longest silence towards the helper while it holds the touchscreen, and while it only waits.
constexpr int64_t kHeartbeatNs = 100'000'000;
constexpr int64_t kIdleHeartbeatNs = 1'000'000'000;

/// Time the system is given to settle on its touchscreen, after the helper takes it over and
/// after the screen turns, before the assist's finger goes down. A touch that begins sooner can be
/// lost without a trace, and a finger that went down before the screen turned is lost with it.
constexpr int64_t kSettleNs = 700'000'000;

/// Priority of the loop thread; a late step is a late correction. The system may refuse a value this low.
constexpr int kThreadNice = -8;

/// How much steering (0 to 1) the log calls the player steering; it calls them stopped well below that.
constexpr float kLoggedSteering = 0.5f;

/// How many pictures are timed before the first pacing line, and how often it is written after that.
constexpr int kFrameLagSamples = 30;
constexpr int64_t kFrameLagLogNs = 5'000'000'000;

#ifdef AIMBUDDY_DEBUG_HOOKS
/// Rows reserved for a trace: two minutes of steps.
constexpr size_t kTraceReserve = 15000;
#endif

int64_t steadyNowNs() {
    timespec now{};
    clock_gettime(CLOCK_MONOTONIC, &now);
    return static_cast<int64_t>(now.tv_sec) * 1'000'000'000LL + now.tv_nsec;
}

}  // namespace

AimLoop::AimLoop(Tracker* tracker, const ModelProfile* profile, touch::TouchLink* link, CameraMotion* motion)
    : tracker_(tracker), profile_(profile), link_(link), motion_(motion), controller_(AimSettings(), motion) {}

void AimLoop::setDisplay(int width, int height, int rotation, int panelWidth, int panelHeight) {
    displayChangedNs_.store(steadyNowNs(), std::memory_order_release);
    std::lock_guard<std::mutex> lock(displayMutex_);
    display_.width = width;
    display_.height = height;
    display_.rotation = rotation;
    display_.panelWidth = panelWidth;
    display_.panelHeight = panelHeight;
    ++display_.version;
}

AimLoop::Display AimLoop::currentDisplay() const {
    std::lock_guard<std::mutex> lock(displayMutex_);
    return display_;
}

void AimLoop::start() {
    if (running_.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    // A new run talks to a helper that has been told nothing yet, whatever the last run's helper knew.
    keysConfig_.forget();    // And a new run's first picture is new whatever the pipeline's counter says, so the loop answers it at once.
    {
        std::lock_guard<std::mutex> lock(wakeMutex_);
        frameSync_.reset();
    }
    thread_ = std::thread([this] { run(); });
}

void AimLoop::stop() {
    if (!running_.exchange(false, std::memory_order_acq_rel) && !thread_.joinable()) {
        return;
    }
    if (thread_.joinable()) {
        thread_.join();
    }
    {
        std::lock_guard<std::mutex> lock(wakeMutex_);
        frameSync_.reset();
    }
}

AimLoop::Stats AimLoop::stats() const {
    Stats stats;
    stats.helperConnected = link_->isConnected();
    stats.helperState = link_->state();
    stats.helperReason = link_->reason();
    stats.fingerDown = fingerDown_.load(std::memory_order_relaxed);
    stats.lockedTrack = lockedTrack_.load(std::memory_order_relaxed);
    stats.frameLagMs = static_cast<float>(frameSync_.lastLagNs() / 1'000) * 0.001f;
    stats.frameSteps = frameSteps_.load(std::memory_order_relaxed);
    return stats;
}

void AimLoop::noteFrame(uint32_t sequence, int64_t readyNs) {
    {
        std::lock_guard<std::mutex> lock(wakeMutex_);
        frameSync_.noteFrame(sequence, readyNs);
    }
    wake_.notify_one();
}

void AimLoop::run() {
    LOGI("Aim loop started");
    setpriority(PRIO_PROCESS, 0, kThreadNice);
    // The tracker numbers its targets from 1 again in a new run, so a box given up on in the last run would match a
    // target of this one by its number.
    controller_.forgetScene();

    // Start from what an earlier run measured, so the first move is already close to right.
    if (source_) {
        const AimLoopConfig first = source_();
        motion_->setPrior(first.cameraGuess, first.learnCamera);
        if (first.learnCamera && first.hasLearned) {
            motion_->seed(first.learned, first.learnedConfidence);
        }
    }

    int64_t nextNs = steadyNowNs();
    while (running_.load(std::memory_order_acquire)) {
        const int64_t nowNs = steadyNowNs();
        refreshConfig(nowNs);
        const auto overlayCommand = link_->pollReports();
        if (link_->isConnected()) {
            syncKeysConfig();
        }
        // Repeated volume-up can reopen a menu closed on screen, so compare no cached visibility here.
        if (config_.overlayVolumeSwitch && overlayCommand.has_value() && overlaySink_) {
            overlaySink_(*overlayCommand);
        }

        const bool active = config_.enabled && link_->isConnected();
        bool answeredFrame = false;
        if (active) {
            syncDisplayWithHelper();
            // A picture that has just finished is acted on now rather than at the next tick: that is the difference
            // between the aim being one control period behind the screen and being up to date with it.
            bool due = false;
            {
                std::lock_guard<std::mutex> lock(wakeMutex_);
                due = frameSync_.due(nowNs);
            }
            stepWhileActive(nowNs, due);
            answeredFrame = due;
        } else {
            standDown(nowNs);
            std::lock_guard<std::mutex> lock(wakeMutex_);
            frameSync_.discard();   // nothing to answer while the assist is off; the next run starts afresh
        }
        if (answeredFrame) {
            frameSteps_.fetch_add(1, std::memory_order_relaxed);
        }

        // Sleep to the next step on an absolute clock so the rate does not drift; after a long
        // stall start afresh rather than trying to catch up with a burst of steps.
        nextNs += active ? kActivePeriodNs : kIdlePeriodNs;
        const int64_t afterNs = steadyNowNs();
        if (nextNs < afterNs) {
            nextNs = afterNs;
        }
        // The wait ends on the next step's time, or at once if a picture finishes before it. Waking early does not
        // move `nextNs`, so a frame that arrives in between is answered without shifting the regular cadence.
        std::unique_lock<std::mutex> lock(wakeMutex_);
        wake_.wait_until(lock, std::chrono::steady_clock::time_point(std::chrono::nanoseconds(nextNs)),
                         [this] { return !running_.load(std::memory_order_acquire) || frameSync_.pending(); });
    }

    // Leaving: whatever the settings say, the finger comes off and the touchscreen goes back.
    config_.enabled = false;
    standDown(steadyNowNs());
    LOGI("Aim loop stopped");
}

void AimLoop::refreshConfig(int64_t nowNs) {
    if (!source_ || nowNs - lastConfigNs_ < kConfigRefreshNs) {
        return;
    }
    lastConfigNs_ = nowNs;
    config_ = source_();
    controller_.setSettings(config_.aim);
    motion_->setPrior(config_.cameraGuess, config_.learnCamera);
    reportLearned(nowNs);
}

void AimLoop::reportLearned(int64_t nowNs) {
    if (!learnedSink_ || !motion_->hasLearned() || nowNs - lastLearnedReportNs_ < kLearnedReportNs) {
        return;
    }
    lastLearnedReportNs_ = nowNs;
    learnedSink_(motion_->response(), motion_->confidence());
}

void AimLoop::syncDisplayWithHelper() {
    const Display display = currentDisplay();
    const uint32_t session = link_->session();
    if (display.width <= 0 || display.height <= 0) {
        return;
    }
    if (session == configuredSession_ && display.version == configuredDisplayVersion_) {
        return;
    }
    link_->configure(display.width, display.height, display.rotation, display.panelWidth, display.panelHeight);
    controller_.setCrosshair(static_cast<float>(display.width) * 0.5f, static_cast<float>(display.height) * 0.5f);
    if (display.version != configuredDisplayVersion_) {
        controller_.forgetScene();   // the screen turned: the places of the boxes given up on are not the same places now
    }
    configuredSession_ = session;
    configuredDisplayVersion_ = display.version;
}

void AimLoop::keepHeartbeat(int64_t nowNs, int64_t maxSilenceNs) {
    if (nowNs - link_->lastSendNs() >= maxSilenceNs) {
        link_->ping();
    }
}

/// Tells the helper what the volume keys should do, on every connection, and again whenever the player changes it.
///
/// This is not a once-per-connection job: the switch and the press/release choice are live settings, edited in the app
/// and in the in-game menu, and the helper is the only one holding the key devices. Sending them once meant a player who
/// turned the keys off and on again mid-run got nothing back until the next run, because the helper had been told, on
/// that connection, that it should listen — or not — and nothing ever contradicted it.
void AimLoop::syncKeysConfig() {
    const touch::KeysConfigSync::Wish wish{config_.overlayVolumeSwitch, config_.overlayVolumeEdge};
    const uint32_t session = link_->session();
    const touch::KeysConfigSync::Send send = keysConfig_.decide(wish, session);
    if (send == touch::KeysConfigSync::kNothing) {
        return;
    }
    const touch::KeysConfigSync::Wish previous = keysConfig_.lastSent();
    const bool hadSent = keysConfig_.hasSent();
    // A request the socket would not take is not recorded as sent: the next step, 8 ms later, tries again. Recording it
    // before the send was how a refused request used to be lost for the whole connection.
    if (!link_->keys(wish.listening, wish.edge)) {
        return;
    }
    keysConfig_.sent(wish, session);

    if (!wish.listening) {
        LOGI(hadSent && !previous.listening ? "The floating window's volume keys stay off"
                                            : "The floating window's volume keys are now off");
    } else if (!hadSent || !previous.listening) {
        LOGI("Volume up opens the floating menu and volume down hides the overlay, on the %s",
             wish.edge == 0 ? "press" : "release");
    } else if (previous.edge != wish.edge) {
        LOGI("The floating window's volume keys now act on the %s", wish.edge == 0 ? "press" : "release");
    } else {
        LOGI("The floating window's volume keys are on, acting on the %s", wish.edge == 0 ? "press" : "release");
    }
}

/// What the player's own hands are doing, as far as the touch helper has said.
PlayerInput AimLoop::readPlayer(int64_t nowNs) {
    const touch::TouchLink::PlayerReport report = link_->playerReport();
    const Display display = currentDisplay();
    PlayerInput player;
    player.steering = lookWatch_.update(nowNs, report.activity, report.atNs, config_.aim.anchorX,
                                        static_cast<float>(display.width), static_cast<float>(display.height));
    // The boxes the tracker holds came from a picture that is already this old, so the aim is projected past it.
    player.frameAgeS = config_.frameAgeS;
    // The log says when the player starts and stops steering (with some slack, so it does not flicker).
    if (player.steering > kLoggedSteering && !loggedSteering_) {
        LOGI("The player is steering the camera");
        loggedSteering_ = true;
    } else if (player.steering < kLoggedSteering * 0.2f && loggedSteering_) {
        LOGI("The player stopped steering the camera");
        loggedSteering_ = false;
    }
    return player;
}

void AimLoop::sendOutput(const AimOutput& output) {
    switch (output.action) {
        case AimAction::kTouchDown:
            link_->aimDown(output.x, output.y);
            break;
        case AimAction::kTouchMove:
            link_->aimMove(output.x, output.y);
            break;
        case AimAction::kTouchUp:
            link_->aimUp();
            break;
        case AimAction::kNone:
            break;
    }
}

void AimLoop::stepWhileActive(int64_t nowNs, bool answerToFrame) {
    wasActive_ = true;
    // The picture this step acts on has now been dealt with, whether the step moved anything or not: keeping it pending
    // would have the loop ask again on every pass and answer the same picture twice.
    {
        std::lock_guard<std::mutex> lock(wakeMutex_);
        frameSync_.stepped(nowNs);
    }
    if (answerToFrame) {
        logFramePacing(nowNs);
    }
    const touch::protocol::State state = link_->state();
    if (state == touch::protocol::State::kMerging) {
        if (!wasMerging_) {
            mergingSinceNs_ = nowNs;
        }
        wasMerging_ = true;
        const int64_t displayChangedNs = displayChangedNs_.load(std::memory_order_acquire);
        if (displayChangedNs != handledDisplayChangeNs_) {
            handledDisplayChangeNs_ = displayChangedNs;
            controller_.release();   // a finger that went down before the screen turned may have been lost with it
            sendOutput(controller_.step(nowNs, *tracker_, *profile_, PlayerInput()));
        }
        if (nowNs - std::max(mergingSinceNs_, displayChangedNs) < kSettleNs) {
            keepHeartbeat(nowNs, kHeartbeatNs);
            return;
        }
        sendOutput(controller_.step(nowNs, *tracker_, *profile_, readPlayer(nowNs)));
#ifdef AIMBUDDY_DEBUG_HOOKS
        recordTrace(nowNs);
#endif
        keepHeartbeat(nowNs, kHeartbeatNs);
    } else {
        if (wasMerging_) {
            // The helper gave the screen back (heartbeat, volume keys, ...): the finger is gone with it.
            forgetFinger(nowNs);
            wasMerging_ = false;
        }
        if (state == touch::protocol::State::kReleased) {
            const bool refused = link_->reason() == touch::protocol::Reason::kGrabFailed;
            if (nowNs - lastEngageNs_ >= (refused ? kEngageRetryAfterRefusalNs : kEngageRetryNs)) {
                link_->engage();
                lastEngageNs_ = nowNs;
            }
        }
        keepHeartbeat(nowNs, state == touch::protocol::State::kWaitingForFingers ? kHeartbeatNs : kIdleHeartbeatNs);
    }
    logChanges(state);
    fingerDown_.store(controller_.isTouching(), std::memory_order_relaxed);
    const int lockedId = controller_.lockedTrackId();
    lockedTrack_.store(lockedId, std::memory_order_relaxed);
    // Tell whoever is interested which target is being followed. The pipeline's picture tracker watches it between
    // detections; without that it would keep a template for a target that has been let go of.
    if (lockSink_ != nullptr && lockedId != reportedLock_) {
        reportedLock_ = lockedId;
        lockSink_(lockedId);
    }
}

/**
 * Writes now and then how long a picture waited before it was acted on.
 *
 * This is the number the whole change is about: the aim used to wait for its own next tick, so every result was acted
 * on up to one control period late (8 ms), and it was paid on top of the detector's own latency at every frame. Seeing
 * it in the log is how a run on a phone says whether the loop is now keeping up with the screen or still falling in
 * behind it. Logged about once a second, never per step: a log line per frame at 30 Hz would cost more than it says.
 */
void AimLoop::logFramePacing(int64_t nowNs) {
    if (loggedFrameLags_ < kFrameLagSamples) {
        ++loggedFrameLags_;
        if (loggedFrameLags_ < kFrameLagSamples) {
            return;
        }
        LOGI("Aim steps follow the picture: %llu steps taken on a finished frame, %.2f ms behind it on average",
             static_cast<unsigned long long>(frameSteps_.load(std::memory_order_relaxed)),
             frameSync_.lastLagNs() * 1e-6f);
        return;
    }
    if (nowNs - lastFrameLagLogNs_ >= kFrameLagLogNs) {
        lastFrameLagLogNs_ = nowNs;
        LOGI("Aim is answering finished frames %.2f ms after they are ready (%llu steps on a frame so far)",
             frameSync_.lastLagNs() * 1e-6f, static_cast<unsigned long long>(frameSteps_.load(std::memory_order_relaxed)));
    }
}

/** Writes a log line when the helper changes state or the assist finger goes down or up. */
void AimLoop::logChanges(touch::protocol::State state) {    if (state != loggedState_) {
        LOGI("Touch helper state %d -> %d (reason %d)", static_cast<int>(loggedState_), static_cast<int>(state),
             static_cast<int>(link_->reason()));
        loggedState_ = state;
    }
    const int deadFingers = controller_.telemetry().deadFingers;
    if (deadFingers != loggedDeadFingers_) {
        LOGW("The game is not answering the assist finger (%d times; it moved %.0f px and the scene slid %.0f px): lifting it to try again",
             deadFingers, controller_.telemetry().deadFingerPx, controller_.telemetry().deadSlidePx);
        loggedDeadFingers_ = deadFingers;
    }
    const bool touching = controller_.isTouching();
    if (touching != loggedTouching_) {
        LOGI("Assist finger %s (target %d)", touching ? "down" : "up", controller_.lockedTrackId());
        loggedTouching_ = touching;
    }
}

void AimLoop::forgetFinger(int64_t nowNs) {
    lookWatch_.reset();
    controller_.release();
    (void)controller_.step(nowNs, *tracker_, *profile_, PlayerInput());   // the lift has nowhere to go; this clears the state
}

void AimLoop::standDown(int64_t nowNs) {
    if (!wasActive_) {
        if (link_->isConnected()) {
            keepHeartbeat(nowNs, kIdleHeartbeatNs);   // a helper that hears nothing for a few seconds shuts itself down
        }
        return;
    }
    if (link_->isConnected()) {
        if (controller_.isTouching()) {
            link_->aimUp();
        }
        link_->release();
    }
    forgetFinger(nowNs);
    wasActive_ = false;
    wasMerging_ = false;
    fingerDown_.store(false, std::memory_order_relaxed);
    lockedTrack_.store(-1, std::memory_order_relaxed);
}

#ifdef AIMBUDDY_DEBUG_HOOKS
void AimLoop::startTrace() {
    std::lock_guard<std::mutex> lock(traceMutex_);
    trace_.clear();
    trace_.reserve(kTraceReserve);
    tracing_.store(true, std::memory_order_release);
}

void AimLoop::recordTrace(int64_t nowNs) {
    if (!tracing_.load(std::memory_order_acquire)) {
        return;
    }
    TraceRow row;
    row.timeNs = nowNs;
    row.aim = controller_.telemetry();
    row.response = motion_->response();
    row.confidence = motion_->confidence();
    std::lock_guard<std::mutex> lock(traceMutex_);
    trace_.push_back(row);
}

bool AimLoop::writeTrace(const std::string& path) {
    tracing_.store(false, std::memory_order_release);
    std::lock_guard<std::mutex> lock(traceMutex_);
    FILE* file = std::fopen(path.c_str(), "w");
    if (file == nullptr) {
        return false;
    }
    // The last five columns are what the aim decided about its own tuning (see core/auto_tune.h): the two gains it gave
    // the PID, the dead time it worked them out for, the target's speed in its own body heights, and how far the camera's
    // answer was trusted. A session where these never move is a session where the adapter found nothing to adapt to.
    std::fprintf(file,
                 "t_ns,target,err_x,err_y,deadzone,moving,stability,finger_x,finger_y,touching,gain_x,gain_y,delay_ms,"
                 "confidence,tuned_integral,tuned_derivative,tuned_loop_delay_ms,tuned_target_speed,tuned_confidence\n");
    for (const TraceRow& row : trace_) {
        std::fprintf(file, "%lld,%d,%.2f,%.2f,%.2f,%.3f,%.3f,%.1f,%.1f,%d,%.3f,%.3f,%.1f,%.3f,%.4f,%.4f,%.1f,%.3f,%.3f\n",
                     static_cast<long long>(row.timeNs), row.aim.targetId, row.aim.errorX, row.aim.errorY, row.aim.deadzone,
                     row.aim.movingShare, row.aim.stability, row.aim.fingerX, row.aim.fingerY, row.aim.touching ? 1 : 0,
                     row.response.gainX, row.response.gainY, row.response.delayS * 1000.0f, row.confidence,
                     row.aim.tunedIntegralShare, row.aim.tunedDerivativeShare, row.aim.tunedLoopDelayS * 1000.0f,
                     row.aim.tunedDisturbance, row.aim.tunedConfidenceScale);
    }
    std::fclose(file);
    trace_.clear();
    return true;
}
#endif

}  // namespace aimbuddy
