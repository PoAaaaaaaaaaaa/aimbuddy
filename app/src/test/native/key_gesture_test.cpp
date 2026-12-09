#include "touch/key_gesture.h"
#include "test_harness.h"

using namespace aimbuddy::touch;

namespace {

constexpr bool kUp = true;
constexpr bool kDown = false;
constexpr int kNone = KeyGesture::kNone;
constexpr int kShow = KeyGesture::kShow;
constexpr int kHide = KeyGesture::kHide;

/// The gesture the helper runs with by default: listening, and acting on the press.
KeyGesture listening() {
    KeyGesture gesture;
    gesture.configure(true, KeyGesture::kOnPress);
    return gesture;
}

}  // namespace

TEST(volume_up_shows_the_window_and_volume_down_hides_it) {
    KeyGesture gesture = listening();
    CHECK(gesture.key(kUp, true) == kShow);
    CHECK(gesture.key(kUp, false) == kNone);
    CHECK(gesture.key(kDown, true) == kHide);
    CHECK(gesture.key(kDown, false) == kNone);
}

TEST(the_keys_can_act_on_the_release_instead) {
    // A phone whose keys chatter can be set to act on the release, which is seen once however long the key is held.
    KeyGesture gesture;
    gesture.configure(true, KeyGesture::kOnRelease);
    CHECK(gesture.key(kUp, true) == kNone);
    CHECK(gesture.key(kUp, false) == kShow);
    CHECK(gesture.key(kDown, true) == kNone);
    CHECK(gesture.key(kDown, false) == kHide);
}

TEST(a_burst_of_events_for_one_press_counts_once) {
    // A key held down repeats. Only the first edge of each press may count, or one press would flick the window
    // several times.
    KeyGesture gesture = listening();
    CHECK(gesture.key(kDown, true) == kHide);
    CHECK(gesture.key(kDown, true) == kNone);
    CHECK(gesture.key(kDown, true) == kNone);
    CHECK(gesture.key(kDown, false) == kNone);
}

TEST(a_release_with_no_press_seen_does_nothing) {
    // A device added mid-press, or an event lost on the way, must not make the window jump.
    KeyGesture gesture = listening();
    CHECK(gesture.key(kUp, false) == kNone);
    CHECK(gesture.key(kDown, false) == kNone);
}

TEST(nothing_happens_while_the_keys_are_off) {
    // The switch is off, so the volume keys belong to the game and the phone alone.
    KeyGesture gesture;
    gesture.configure(false, KeyGesture::kOnPress);
    CHECK(gesture.key(kUp, true) == kNone);
    CHECK(gesture.key(kUp, false) == kNone);
    CHECK(gesture.key(kDown, true) == kNone);
    CHECK(gesture.key(kDown, false) == kNone);
    CHECK(!gesture.listening());
}

TEST(holding_both_keys_is_the_way_out_and_its_second_key_moves_no_window) {
    // Both keys together give the touchscreen back. Whichever key comes second is part of that, so it must not also
    // flick the window — the player was asking for the screen, not for the boxes.
    KeyGesture gesture = listening();
    CHECK(gesture.key(kUp, true) == kShow);      // the first key still does what it says
    CHECK(gesture.key(kDown, true) == kNone);    // the second one is the escape, not a request
    CHECK(gesture.key(kDown, false) == kNone);
    CHECK(gesture.key(kUp, false) == kNone);
    // Both keys are up again, so the next press is a request as usual.
    CHECK(gesture.key(kDown, true) == kHide);

    KeyGesture other = listening();
    CHECK(other.key(kDown, true) == kHide);
    CHECK(other.key(kUp, true) == kNone);
    CHECK(other.key(kUp, false) == kNone);
    CHECK(other.key(kDown, false) == kNone);
}

TEST(the_escape_is_forgotten_once_both_keys_are_up) {
    // A player who pressed both keys, let go, and then presses one of them again must get the window: the escape is
    // over, and nothing may stay blocked from it.
    KeyGesture gesture = listening();
    gesture.key(kDown, true);
    gesture.key(kUp, true);
    gesture.key(kUp, false);
    gesture.key(kDown, false);
    CHECK(gesture.key(kUp, true) == kShow);
    CHECK(gesture.key(kUp, false) == kNone);
}

TEST(configuring_forgets_any_press_in_progress) {
    // A new connection or a change of setting starts from nothing: a key that was down is not ours to finish.
    KeyGesture gesture = listening();
    gesture.key(kUp, true);
    gesture.configure(true, KeyGesture::kOnPress);
    CHECK(gesture.key(kUp, false) == kNone);
    CHECK(gesture.key(kUp, true) == kShow);
}