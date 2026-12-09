#include <cmath>

#include "core/human_aim.h"
#include "test_harness.h"

using namespace aimbuddy;

namespace {

constexpr int64_t kStepNs = 8'000'000;   // the aim loop's own step, 125 a second
constexpr float kStepS = 1e-9f * static_cast<float>(kStepNs);
constexpr float kDeadzone = 4.0f;
constexpr float kBody = 120.0f;

/// Runs the hand for `seconds`, asking for a step each 8 ms, and reports what it did.
struct Run {
    int steps = 0;
    int holds = 0;
    float maxScale = 0.0f;
    float minScale = 1.0f;
    float firstMoveAtS = -1.0f;
};

Run runFor(HumanAim& hand, float seconds, float errorPx, int64_t startNs) {
    Run run;
    int64_t now = startNs;
    const int64_t steps = static_cast<int64_t>(seconds / kStepS);
    for (int64_t i = 0; i < steps; ++i) {
        now += kStepNs;
        const HumanAim::Traits traits = hand.step(now, kStepS, errorPx, kDeadzone, kBody);
        ++run.steps;
        if (traits.holding) {
            ++run.holds;
        } else if (run.firstMoveAtS < 0.0f) {
            run.firstMoveAtS = static_cast<float>(i + 1) * kStepS;
        }
        run.maxScale = std::max(run.maxScale, traits.scale);
        run.minScale = std::min(run.minScale, traits.scale);
    }
    return run;
}

}  // namespace

TEST(human_aim_off_is_exactly_neutral) {
    HumanAim hand;
    hand.configure(false, 1.0f);
    hand.beginTarget(0);
    const HumanAim::Traits traits = hand.step(kStepNs, kStepS, 500.0f, kDeadzone, kBody);
    CHECK(!hand.enabled());
    CHECK(traits.ready);
    CHECK(!traits.holding);
    CHECK_NEAR(traits.scale, 1.0, 1e-6);
    // Nor does a target change start a reaction while it is off.
    const Run run = runFor(hand, 0.5f, 500.0f, 0);
    CHECK(run.holds == 0);
    CHECK_NEAR(run.minScale, 1.0, 1e-6);
    CHECK_NEAR(run.maxScale, 1.0, 1e-6);
}

TEST(human_aim_amount_zero_is_also_neutral) {
    // A player who leaves the switch on but drags the amount to zero gets the plain loop, not a tiny hesitation:
    // the law was measured without any of this, and every test of it must still describe what a run does.
    HumanAim hand;
    hand.configure(true, 0.0f);
    hand.beginTarget(0);
    const Run run = runFor(hand, 0.5f, 500.0f, 0);
    CHECK(!hand.enabled());
    CHECK(run.holds == 0);
    CHECK_NEAR(run.minScale, 1.0, 1e-6);
}

TEST(human_aim_reacts_before_it_moves) {
    HumanAim hand;
    hand.configure(true, 0.7f);
    hand.beginTarget(0);
    const Run run = runFor(hand, 1.0f, 400.0f, 0);
    // The finger does not move at the very first step: a hand needs a moment to see the target.
    CHECK(run.firstMoveAtS > 0.03f);
    CHECK(run.firstMoveAtS < 0.25f);
    CHECK(run.holds > 0);
    // But it does move, and it keeps moving once it has started.
    CHECK(run.maxScale > 0.5f);
}

TEST(human_aim_reaction_is_paid_once_per_target) {
    HumanAim hand;
    hand.configure(true, 1.0f);
    hand.beginTarget(0);
    const Run first = runFor(hand, 0.6f, 400.0f, 0);
    CHECK(first.holds > 0);
    // The same target, seen again later: no new reaction, because the hand has already seen it.
    const Run later = runFor(hand, 0.6f, 400.0f, 600'000'000LL);
    CHECK(later.holds < first.holds);
}

TEST(human_aim_flicks_past_one_and_settles_back) {
    HumanAim hand;
    hand.configure(true, 1.0f);
    hand.beginTarget(0);
    // Two phases, measured separately: the flick itself, and the cruising speed after it.
    int64_t now = 0;
    float highest = 0.0f;
    float lowestWhileCruising = 1.0f;
    float highestWhileCruising = 0.0f;
    for (int i = 0; i < 150; ++i) {
        now += kStepNs;
        const HumanAim::Traits traits = hand.step(now, kStepS, 400.0f, kDeadzone, kBody);
        highest = std::max(highest, traits.scale);
        if (static_cast<float>(now) * 1e-9f > 0.4f) {
            lowestWhileCruising = std::min(lowestWhileCruising, traits.scale);
            highestWhileCruising = std::max(highestWhileCruising, traits.scale);
        }
    }
    // The flick comes in slightly too hard, and then the loop's own correction brings it back to one: the scale is
    // never a large multiple, because a hand does not keep pushing harder.
    CHECK(highest > 1.0f);
    CHECK(highest < 1.2f);
    // At cruising speed it wanders around one, and never far enough to spend the loop's stability margin.
    CHECK(lowestWhileCruising > 0.6f);
    CHECK(highestWhileCruising < 1.2f);
}

TEST(human_aim_does_not_overshoot_when_already_on_target) {
    // A hand that is already on the target does not throw itself past it. With the error inside the dead zone the flick
    // is clamped to one, so a settled aim stays settled.
    HumanAim hand;
    hand.configure(true, 1.0f);
    hand.beginTarget(0);
    int64_t now = 0;
    float highest = 0.0f;
    for (int i = 0; i < 120; ++i) {
        now += kStepNs;
        const HumanAim::Traits traits = hand.step(now, kStepS, 1.0f, kDeadzone, kBody);
        highest = std::max(highest, traits.scale);
    }
    CHECK(highest <= 1.0f + 1e-4f);
}

TEST(human_aim_pauses_only_when_close) {
    // Far from the target the hand does not stop: stopping there would only make the assist slower. Close to it, the
    // occasional pause is what a person does while re-reading the screen.
    HumanAim far;
    far.configure(true, 1.0f);
    far.beginTarget(0);
    const Run farRun = runFor(far, 2.5f, 600.0f, 0);
    HumanAim near;
    near.configure(true, 1.0f);
    near.beginTarget(0);
    // Three body heights of error is outside the pause band, one dead zone inside it.
    const Run nearRun = runFor(near, 2.5f, kDeadzone * 1.5f, 0);
    CHECK(nearRun.holds > 0);
    CHECK(farRun.holds < nearRun.holds);
}

TEST(human_aim_is_reproducible) {
    // Two runs from the same seed must agree exactly, or a failing test cannot be reproduced.
    HumanAim a;
    a.configure(true, 0.5f);
    a.beginTarget(0);
    HumanAim b;
    b.configure(true, 0.5f);
    b.beginTarget(0);
    int64_t now = 0;
    for (int i = 0; i < 200; ++i) {
        now += kStepNs;
        const HumanAim::Traits ta = a.step(now, kStepS, 300.0f, kDeadzone, kBody);
        const HumanAim::Traits tb = b.step(now, kStepS, 300.0f, kDeadzone, kBody);
        CHECK_NEAR(ta.scale, tb.scale, 1e-6);
        CHECK(ta.holding == tb.holding);
    }
}

TEST(human_aim_reset_forgets_the_reaction) {
    HumanAim hand;
    hand.configure(true, 1.0f);
    hand.beginTarget(0);
    runFor(hand, 0.5f, 400.0f, 0);
    hand.reset();
    // After a reset, and a target begun a moment ago, the reaction is paid again.
    hand.beginTarget(1'000'000'000LL);
    const Run run = runFor(hand, 0.5f, 400.0f, 1'000'000'000LL);
    CHECK(run.firstMoveAtS > 0.03f);
}
