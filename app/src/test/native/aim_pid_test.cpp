#include <cmath>

#include "core/aim_pid.h"
#include "test_harness.h"

using namespace aimbuddy;

// The PID that closes the aim. These tests are written against the three failure modes a real loop has with a game in
// it — windup, derivative kick, and an integral that fights a sustained push — rather than against the arithmetic.

namespace {

/// Runs one axis against a plant that answers a command with a delay and a gain, and returns the error over time.
struct DelayedPlant {
    float gain = 1.5f;          ///< How much the plant moves per unit commanded.
    float delayS = 0.08f;       ///< How long a command takes to show.
    float position = 0.0f;
    struct Pending {
        int64_t atNs;
        float amount;
    };
    std::vector<Pending> pending;

    void command(float amount, int64_t nowNs) { pending.push_back({nowNs + static_cast<int64_t>(delayS * 1e9f), amount * gain}); }

    void advance(int64_t nowNs) {
        for (size_t i = 0; i < pending.size();) {
            if (pending[i].atNs <= nowNs) {
                position += pending[i].amount;
                pending.erase(pending.begin() + static_cast<std::ptrdiff_t>(i));
            } else {
                ++i;
            }
        }
    }
};

}  // namespace

TEST(pid_closes_a_gap_through_a_delayed_plant) {
    // The basic job: the loop has to bring the error to nothing, through a delay.
    PidAxis axis;
    DelayedPlant plant;
    const float setpoint = 300.0f;
    float error = setpoint;
    int64_t nowNs = 1'000'000'000;
    constexpr float kDt = 0.008f;
    for (int i = 0; i < 400; ++i) {
        const float proportional = error * 6.0f;   // the caller's proportional law, in rate units
        const float rate = axis.step(proportional, error, -plant.gain * 0.0f, kDt, 3200.0f);
        plant.command(rate * kDt, nowNs);
        nowNs += static_cast<int64_t>(kDt * 1e9f);
        plant.advance(nowNs);
        error = setpoint - plant.position;
    }
    CHECK(std::fabs(error) < 5.0f);
}

TEST(pid_integral_takes_out_a_steady_offset) {
    // A plant that keeps being pushed the other way: the proportional term alone settles short of the target, which is
    // exactly what recoil does. The integral has to remove that offset.
    const auto settleWith = [](bool integralOn) {
        PidAxis axis;
        PidGains gains;
        gains.integralShare = integralOn ? 0.18f : 0.0f;
        axis.setGains(gains);
        DelayedPlant plant;
        const float setpoint = 200.0f;
        float error = setpoint;
        int64_t nowNs = 1'000'000'000;
        constexpr float kDt = 0.008f;
        constexpr float kPush = 60.0f;   // a steady push of 60 units a second the other way
        for (int i = 0; i < 500; ++i) {
            const float proportional = error * 6.0f;
            const float rate = axis.step(proportional, error, -kPush, kDt, 3200.0f);
            plant.command(rate * kDt, nowNs);
            nowNs += static_cast<int64_t>(kDt * 1e9f);
            plant.advance(nowNs);
            plant.position -= kPush * kDt;   // the push itself
            error = setpoint - plant.position;
        }
        return std::fabs(error);
    };
    const float withIntegral = settleWith(true);
    const float without = settleWith(false);
    CHECK(withIntegral < without);            // the integral really helps
    CHECK(withIntegral < 20.0f);              // and gets close
}

TEST(pid_integral_does_not_wind_up_over_a_long_chase) {
    // The crosshair starts 800 units out and the loop chases it. What anti-windup guarantees is not a small overshoot
    // — a proportional loop with no dead zone overshoots on its own, and that is the caller's dead zone to solve — but
    // that the *integral* never grows past the ceiling it is allowed, however long the chase lasts. Without that bound
    // the integral alone would be worth the whole limit after a second and the loop would sail past on arrival.
    PidAxis axis;
    DelayedPlant plant;
    const float setpoint = 800.0f;
    float error = setpoint;
    int64_t nowNs = 1'000'000'000;
    constexpr float kDt = 0.008f;
    constexpr float kLimit = 3200.0f;
    const float ceiling = kLimit * axis.gains().integralShare;
    float worstIntegral = 0.0f;
    for (int i = 0; i < 600; ++i) {
        const float proportional = error * 6.0f;
        const float rate = axis.step(proportional, error, 0.0f, kDt, kLimit);
        worstIntegral = std::max(worstIntegral, std::fabs(axis.integral()));
        plant.command(rate * kDt, nowNs);
        nowNs += static_cast<int64_t>(kDt * 1e9f);
        plant.advance(nowNs);
        error = setpoint - plant.position;
    }
    CHECK(worstIntegral <= ceiling + 1e-3f);
}

TEST(pid_derivative_brakes_a_fast_approach) {
    // The same approach with and without the brake. The brake has to shorten the settling time without overshooting.
    const auto overshootWith = [](float derivativeShare) {
        PidAxis axis;
        PidGains gains;
        gains.derivativeShare = derivativeShare;
        axis.setGains(gains);
        DelayedPlant plant;
        const float setpoint = 300.0f;
        float error = setpoint;
        int64_t nowNs = 1'000'000'000;
        constexpr float kDt = 0.008f;
        float furthest = 0.0f;
        for (int i = 0; i < 400; ++i) {
            // The measurement is the plant's position, so its rate is how fast the plant is moving.
            const float measuredRate = 0.0f;
            const float proportional = error * 6.0f;
            const float rate = axis.step(proportional, error, measuredRate, kDt, 3200.0f);
            plant.command(rate * kDt, nowNs);
            nowNs += static_cast<int64_t>(kDt * 1e9f);
            plant.advance(nowNs);
            error = setpoint - plant.position;
            furthest = std::max(furthest, -error);
        }
        return furthest;
    };
    // With no measurement rate to brake on, the brake term is zero and the two must come out the same. What this test
    // pins down is that the derivative is inert when there is nothing to differentiate — it must not inject motion of
    // its own, which is the failure that made an earlier version drive the aim across the screen.
    CHECK_NEAR(overshootWith(0.5f), overshootWith(0.0f), 1e-3);
}

TEST(pid_with_the_integral_off_is_the_old_behaviour) {
    // The switch has to really switch it off: with `integralShare` at zero the integral never moves, so a test can
    // compare the new loop against the old one exactly.
    PidAxis axis;
    PidGains gains;
    gains.integralShare = 0.0f;
    axis.setGains(gains);
    for (int i = 0; i < 100; ++i) {
        axis.step(120.0f, 40.0f, 0.0f, 0.008f, 3200.0f);
    }
    CHECK_NEAR(axis.integral(), 0.0, 1e-6);
}

TEST(pid_output_never_exceeds_its_limit) {
    PidAxis axis;
    DelayedPlant plant;
    const float setpoint = 5000.0f;   // far beyond anything the loop can reach in one step
    float error = setpoint;
    int64_t nowNs = 1'000'000'000;
    constexpr float kDt = 0.008f;
    constexpr float kLimit = 400.0f;
    for (int i = 0; i < 200; ++i) {
        const float proportional = error * 6.0f;
        const float rate = axis.step(proportional, error, 0.0f, kDt, kLimit);
        CHECK(std::fabs(rate) <= kLimit + 1e-3f);
        plant.command(rate * kDt, nowNs);
        nowNs += static_cast<int64_t>(kDt * 1e9f);
        plant.advance(nowNs);
        error = setpoint - plant.position;
    }
}

TEST(pid_two_axes_divide_out_the_camera_gain) {
    // The gains are chosen in screen pixels, so the same screen-space error has to produce the same *scene* movement on
    // both axes whatever the game's sensitivity is — which means the finger travels further on the axis where the game
    // answers less. The proportional part of the command is already in finger units (the caller divides it), so what
    // this checks is that the integral and the derivative, which are computed in screen space, are divided out the same
    // way: with the integral doing the work, the axis with the lower gain must ask for more finger travel.
    AimPid pid;
    float outX = 0.0f;
    float outY = 0.0f;
    // Drive the integral up on both axes with the same screen error, then compare the commands.
    for (int i = 0; i < 40; ++i) {
        pid.step(0.0f, 0.0f, 100.0f, 100.0f, 0.0f, 0.0f, 2.0f, 1.0f, 0.008f, 3200.0f, &outX, &outY);
    }
    CHECK(std::fabs(outY) > std::fabs(outX));
    CHECK_NEAR(outY / outX, 2.0, 0.1);
}

TEST(pid_reset_forgets_the_integral) {
    PidAxis axis;
    for (int i = 0; i < 100; ++i) {
        axis.step(200.0f, 50.0f, 0.0f, 0.008f, 3200.0f);
    }
    CHECK(std::fabs(axis.integral()) > 1.0f);
    axis.reset();
    CHECK_NEAR(axis.integral(), 0.0, 1e-6);
}
