#include <cmath>

#include "core/overlay_lean.h"
#include "test_harness.h"

using namespace aimbuddy;

namespace {

BubbleLean level() {
    BubbleLean lean;
    lean.areaWidth = 2400.0f;
    lean.areaHeight = 1080.0f;
    lean.bubbleSize = 180.0f;
    lean.restX = 1200.0f;
    lean.restY = 540.0f;
    return lean;
}

}  // namespace

TEST(overlay_lean_leaves_a_level_device_alone) {
    const BubblePlacement place = leanBubble(level());
    CHECK_NEAR(place.x, 1200.0, 1e-3);
    CHECK_NEAR(place.y, 540.0, 1e-3);
    CHECK_NEAR(place.rotationDegrees, 0.0, 1e-3);
}

TEST(overlay_lean_ignores_a_hand_held_a_little_askew) {
    // Five degrees is how differently two people hold the same phone. Correcting that would be a twitch, not a help.
    BubbleLean lean = level();
    lean.rollDegrees = 5.0f;
    const BubblePlacement place = leanBubble(lean);
    CHECK_NEAR(place.x, lean.restX, 1e-3);
    CHECK_NEAR(place.rotationDegrees, 0.0, 1e-3);
}

TEST(overlay_lean_turns_towards_the_eye_and_slides_from_the_lowered_side) {
    BubbleLean lean = level();
    lean.rollDegrees = 30.0f;   // the right side is lower, so the right hand is holding the phone
    const BubblePlacement place = leanBubble(lean);
    // Turned back towards the player, against the roll, and never past the cap.
    CHECK(place.rotationDegrees < 0.0f);
    CHECK(place.rotationDegrees > -kBubbleLeanMaxTurnDegrees - 1e-3f);
    // Slid to the left, away from the hand that lowered that side, towards the middle of the screen.
    CHECK(place.x < lean.restX);
    // And still inside the area, whole.
    CHECK(place.x >= lean.bubbleSize * 0.5f);
}

TEST(overlay_lean_mirrors_for_the_other_hand) {
    BubbleLean right = level();
    right.rollDegrees = 30.0f;
    BubbleLean left = level();
    left.rollDegrees = -30.0f;
    const BubblePlacement a = leanBubble(right);
    const BubblePlacement b = leanBubble(left);
    CHECK_NEAR(a.x - right.restX, -(b.x - left.restX), 1e-3);
    CHECK_NEAR(a.rotationDegrees, -b.rotationDegrees, 1e-3);
}

TEST(overlay_lean_fades_in_between_the_two_angles) {
    BubbleLean small = level();
    small.rollDegrees = 10.0f;
    BubbleLean large = level();
    large.rollDegrees = 22.0f;
    const BubblePlacement a = leanBubble(small);
    const BubblePlacement b = leanBubble(large);
    CHECK(std::fabs(a.rotationDegrees) > 0.0f);
    CHECK(std::fabs(b.rotationDegrees) > std::fabs(a.rotationDegrees));
    CHECK(std::fabs(b.x - large.restX) > std::fabs(a.x - small.restX));
    // The correction is capped: a phone held almost sideways does not turn the button through the window.
    BubbleLean extreme = level();
    extreme.rollDegrees = 85.0f;
    CHECK(std::fabs(leanBubble(extreme).rotationDegrees) <= kBubbleLeanMaxTurnDegrees + 1e-3f);
}

TEST(overlay_lean_keeps_the_button_inside_a_small_screen) {
    // A button that already sits against the edge can only lose the part of the travel that would take it off.
    BubbleLean lean = level();
    lean.areaWidth = 480.0f;
    lean.areaHeight = 320.0f;
    lean.bubbleSize = 150.0f;
    lean.restX = 60.0f;
    lean.restY = 160.0f;
    lean.rollDegrees = 60.0f;
    const BubblePlacement place = leanBubble(lean);
    CHECK(place.x - lean.bubbleSize * 0.5f >= -1e-3f);
    CHECK(place.x + lean.bubbleSize * 0.5f <= lean.areaWidth + 1e-3f);
    CHECK(place.y - lean.bubbleSize * 0.5f >= -1e-3f);
    CHECK(place.y + lean.bubbleSize * 0.5f <= lean.areaHeight + 1e-3f);
}

TEST(overlay_lean_says_nothing_about_a_window_with_no_size) {
    BubbleLean lean = level();
    lean.areaWidth = 0.0f;
    lean.areaHeight = 0.0f;
    lean.rollDegrees = 40.0f;
    const BubblePlacement place = leanBubble(lean);
    CHECK_NEAR(place.x, lean.restX, 1e-3);
    CHECK_NEAR(place.y, lean.restY, 1e-3);
    CHECK_NEAR(place.rotationDegrees, 0.0, 1e-3);
}

TEST(overlay_lean_answers_a_tip_by_moving_up_or_down_a_little) {
    BubbleLean up = level();
    up.pitchDegrees = 30.0f;
    BubbleLean down = level();
    down.pitchDegrees = -30.0f;
    // The tip only counts once the device is also rolled: with nothing to correct, nothing moves.
    CHECK_NEAR(leanBubble(up).y, up.restY, 1e-3);
    up.rollDegrees = 30.0f;
    down.rollDegrees = 30.0f;
    CHECK(std::fabs(leanBubble(up).y - up.restY) > 0.0f);
    CHECK(leanBubble(up).y != leanBubble(down).y);
}