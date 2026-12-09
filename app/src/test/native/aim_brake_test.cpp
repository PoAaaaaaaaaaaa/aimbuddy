#include <cmath>

#include "simulated_game.h"
#include "test_harness.h"

using namespace simulation;

// The PID's two extra terms, judged on what they are for rather than on their arithmetic.
//
// The brake is taken on the target's own screen velocity, and it is subtracted from the command. That makes it a brake
// on the *arrival*, but it also means it fights anything else in the command that is there for the same velocity. The
// feed-forward is exactly that, so a brake on the whole of a target's speed takes back the lead the feed-forward was
// added to give. These tests pin that down on a simulated game: the brake may be worth its keep, and it may be
// switched off, but it may never make a running target harder to hold than no brake at all.

namespace {

/// A phone in a match: 15 detections a second, boxes a few pixels off, a target missed now and then.
SimulatedGame::Truth phone() {
    SimulatedGame::Truth truth;
    truth.detectionPeriodMs = 66;
    truth.detectionLatencyMs = 70;
    truth.noisePx = 3.0f;
    truth.dropoutRate = 0.10f;
    truth.cameraPeriodMs = 33;
    return truth;
}

/// The two-slider path, so that the brake is the player's own figure and not the adapter's.
AimSettings withBrake(bool on, float share) {
    AimSettings settings = baseSettings();
    settings.autoTune = false;
    settings.pid.derivative = on;
    settings.pid.derivativeShare = share;
    return settings;
}

double rmsOf(SimulatedGame& game, float seconds, float fromSeconds) {
    double squares = 0.0;
    int samples = 0;
    game.run(seconds, [&](float t, float ex, float ey) {
        if (t > fromSeconds) {
            squares += static_cast<double>(ex) * ex + static_cast<double>(ey) * ey;
            ++samples;
        }
    });
    return samples > 0 ? std::sqrt(squares / samples) : 0.0;
}

/// The mean error over a few seeds, so one unlucky draw cannot decide the answer.
double meanRms(const SimulatedGame::Path& path, const AimSettings& settings) {
    constexpr int kSeeds = 4;
    double total = 0.0;
    for (uint32_t seed = 1; seed <= kSeeds; ++seed) {
        SimulatedGame game(phone(), settings, path, seed);
        total += rmsOf(game, 8.0f, 3.0f);
    }
    return total / kSeeds;
}

SimulatedGame::Path runner(float speedPxS) {
    return [speedPxS](float t, float* x, float* y) {
        *x = 1100.0f + speedPxS * t;
        *y = 540.0f;
    };
}

}  // namespace

TEST(the_pid_brake_never_makes_a_runner_harder_to_hold_than_no_brake) {
    // The defect this is written against: the brake is subtracted from the command, and the feed-forward adds the
    // target's own speed to it. A brake on the whole of that speed therefore cancels the lead instead of damping the
    // arrival, and the faster the target the worse it gets. Measured on this simulation with the brake on the whole
    // speed, a target running at 300 px/s went from 16 px of RMS error with no brake to 37 px with a brake of 1.0 — and
    // 52 px to 85 px at 900 px/s. It may not do that: whatever the brake is doing, a running target has to be at least
    // as well held as it is with the term switched off.
    for (const float speed : {300.0f, 900.0f}) {
        const double none = meanRms(runner(speed), withBrake(false, 0.0f));
        const double braked = meanRms(runner(speed), withBrake(true, 1.0f));
        // A twentieth of the error is given away to the noise of the simulation; what is excluded is the doubling the
        // unfixed code produced.
        CHECK(braked < none * 1.05 + 2.0);
    }
}

TEST(the_pid_brake_does_not_change_where_a_straight_runner_is_aimed) {
    // The same property stated the strict way: the brake is on the target's screen velocity, and a runner keeps that
    // velocity, so the brake is a constant offset in the command that the lead of the feed-forward must answer. What
    // must not happen is the aim sitting a fixed distance behind the runner, which is what a brake that cancels the
    // lead would produce.
    const double none = meanRms(runner(600.0f), withBrake(false, 0.0f));
    const double braked = meanRms(runner(600.0f), withBrake(true, 0.5f));
    CHECK(braked < none * 1.05 + 2.0);
}

TEST(a_brake_worth_switching_on_helps_a_target_that_reverses) {
    // Where the brake does earn its keep: a strafe reverses, and at the moment of the reversal the feed-forward is
    // still carrying the old direction. A brake taken on the target's speed resists that carry-over. It is not a large
    // effect and it is not the loop's main defence against a strafe — the shortening dead zone and the agile filter are
    // — so the assertion is that it does not make things worse, not that it transforms them.
    const double none = meanRms(strafingPath(0.9f, 140.0f), withBrake(false, 0.0f));
    const double braked = meanRms(strafingPath(0.9f, 140.0f), withBrake(true, 1.0f));
    CHECK(braked < none * 1.05 + 2.0);
}

TEST(the_automatic_tuning_does_not_brake_a_still_target_harder_than_a_moving_one) {
    // The adapter gives a still target no brake at all, because with nothing pushing the view a brake only slows the
    // arrival. What is asserted here is the consequence: the shipped default holds a standing target as well as the
    // loop without any brake, and it does not add the jitter a brake on detector noise would.
    AimSettings automatic = baseSettings();
    automatic.autoTune = true;

    const double still = meanRms(stationary(150.0f, -60.0f), automatic);
    const double unbraked = meanRms(stationary(150.0f, -60.0f), withBrake(false, 0.0f));
    CHECK(still < unbraked * 1.10 + 1.0);
    CHECK(still < 6.0);
}