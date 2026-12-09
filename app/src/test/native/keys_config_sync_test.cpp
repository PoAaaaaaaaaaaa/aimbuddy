#include "core/keys_config_sync.h"

#include "test_harness.h"

using namespace aimbuddy::touch;

namespace {

/// The wish a fresh install has: the keys move the window, acting on the press.
KeysConfigSync::Wish listening() { return KeysConfigSync::Wish{true, 0}; }

}  // namespace

TEST(a_new_helper_is_told_the_wish_before_anything_else_happens) {
    // A helper that has just connected has never been told anything: it would sit with its own defaults otherwise.
    KeysConfigSync sync;
    CHECK(sync.decide(listening(), 1) == KeysConfigSync::kFirst);
}

TEST(the_wish_is_not_sent_again_on_every_step_of_the_loop) {
    // The loop runs 125 times a second. Repeating the same request would be a packet per step for nothing.
    KeysConfigSync sync;
    sync.sent(listening(), 1);
    CHECK(sync.decide(listening(), 1) == KeysConfigSync::kNothing);
    CHECK(sync.decide(listening(), 1) == KeysConfigSync::kNothing);
}

TEST(a_setting_changed_while_the_assist_runs_reaches_the_helper_at_once) {
    // The switch is not a "next start" setting: turning the keys off has to take the volume keys back from the helper
    // while the game is in front, and turning it on has to give them to it. The same holds for press against release.
    KeysConfigSync sync;
    sync.sent(listening(), 7);

    const KeysConfigSync::Wish off{false, 0};
    CHECK(sync.decide(off, 7) == KeysConfigSync::kChanged);
    sync.sent(off, 7);
    CHECK(sync.decide(off, 7) == KeysConfigSync::kNothing);

    // ...and on again, which is the case that would otherwise leave the keys dead until the next run.
    CHECK(sync.decide(listening(), 7) == KeysConfigSync::kChanged);
    sync.sent(listening(), 7);
    CHECK(sync.decide(listening(), 7) == KeysConfigSync::kNothing);
}

TEST(changing_only_the_edge_is_a_change_too) {
    // "On press" and "on release" are different instructions to the same helper, so one is not the other.
    KeysConfigSync sync;
    sync.sent(KeysConfigSync::Wish{true, 0}, 3);
    CHECK(sync.decide(KeysConfigSync::Wish{true, 1}, 3) == KeysConfigSync::kChanged);
    sync.sent(KeysConfigSync::Wish{true, 1}, 3);
    CHECK(sync.decide(KeysConfigSync::Wish{true, 0}, 3) == KeysConfigSync::kChanged);
}

TEST(a_reconnected_helper_is_told_again_even_when_nothing_changed) {
    // A helper that was restarted knows nothing, whatever the player's wish is. The connection is what makes the answer
    // stale, not the setting, so the same wish has to be sent again on the new one.
    KeysConfigSync sync;
    sync.sent(listening(), 11);
    CHECK(sync.decide(listening(), 12) == KeysConfigSync::kFirst);
    // A session number that goes back to an older one is just as unknown: counters restart with the app.
    CHECK(sync.decide(listening(), 1) == KeysConfigSync::kFirst);
}

TEST(forgetting_starts_a_new_run_from_nothing) {
    KeysConfigSync sync;
    sync.sent(KeysConfigSync::Wish{false, 1}, 4);
    CHECK(sync.hasSent());
    sync.forget();
    CHECK(!sync.hasSent());
    CHECK(sync.decide(listening(), 4) == KeysConfigSync::kFirst);
}

TEST(what_was_sent_is_kept_so_a_change_can_be_told_from_the_wish) {
    // The log says what changed, not what the wish is now: "on the release" after "on the press" is worth saying, and so
    // is the keys being switched off, which the helper must not hear as silence.
    KeysConfigSync sync;
    sync.sent(KeysConfigSync::Wish{true, 0}, 2);
    CHECK(sync.lastSent() == listening());
    const KeysConfigSync::Wish off{false, 0};
    sync.sent(off, 2);
    CHECK(sync.lastSent() == off);
    CHECK(sync.session() == 2);
}
