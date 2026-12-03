#include <algorithm>
#include <cmath>

#include "simulated_game.h"
#include "test_harness.h"

using namespace simulation;

namespace {

/// A game whose view a gun's recoil lifts for `kickFor` seconds at `kickPxS`, and which does nothing else.
SimulatedGame::Truth recoilTruth(float kickPxS, float kickFor) {
    SimulatedGame::Truth truth;
    truth.gain = 1.5f;
    truth.delayS = 0.05f;
    truth.dropoutRate = 0.05f;
    truth.playerTurn = [=](float t, float* speedX, float* speedY) {
        *speedX = 0.0f;
        // Screen y grows downwards, so a rising muzzle slides the scene down the screen.
        *speedY = (t < kickFor) ? kickPxS : 0.0f;
    };
    return truth;
}

/// How far the aim point was from the crosshair at the end of a run, after `afterS` seconds.
float settledError(SimulatedGame& game, float seconds, float afterS) {
    float last = 0.0f;
    game.run(seconds, [&](float t, float ex, float ey) {
        if (t > afterS) {
            last = std::hypot(ex, ey);
        }
    });
    return last;
}

}  // namespace

TEST(aim_pulls_the_crosshair_back_down_after_a_burst_of_recoil) {
    // A target standing still, the trigger held for most of a second: the view is lifted the whole time, so the
    // target climbs away from the crosshair. Once the burst ends the aim must bring it back.
    for (const float kick : {600.0f, 900.0f, 1400.0f}) {
        SimulatedGame game(recoilTruth(kick, 0.8f), baseSettings(), stationary(0.0f, 0.0f));
        const float settled = settledError(game, 4.0f, 3.9f);
        CHECK(settled < 15.0f);
    }
}

TEST(recoil_is_held_the_same_at_every_distance) {
    // The same kick against targets of different sizes on screen, which is what distance changes.
    //
    // The number that matters turned out to be the absolute one, not the one in body heights. Measured across 180 px
    // down to 30 px targets, the trail at the end of a two-second burst is 262 to 278 px whatever the target's size:
    // the assist holds the crosshair the same distance off in pixels, so a distant target — which is fewer pixels
    // tall — is further off in its own terms. That is the correct behaviour for this controller and the reason the
    // push detection and the extra reach are both measured against the target's height: a distant target gets the
    // same *absolute* help, and it needs it, because the kick moves it by the same absolute distance.
    //
    // What is asserted here is that the trail does not grow with distance — a flat normalisation made the small
    // targets much worse — and that the aim converges once the burst stops, at every size.
    float worstTrail = 0.0f;
    float bestTrail = 1e9f;
    for (const float height : {180.0f, 80.0f, 40.0f}) {
        SimulatedGame::Truth truth = recoilTruth(1600.0f, 2.0f);
        truth.targetHeightPx = height;
        SimulatedGame game(truth, baseSettings(), stationary(0.0f, 0.0f));
        float atKickEnd = 0.0f;
        float afterBurst = 0.0f;
        game.run(5.0f, [&](float t, float ex, float ey) {
            if (std::fabs(t - 1.99f) < 0.004f) {
                atKickEnd = std::hypot(ex, ey);
            }
            if (t > 4.9f) {
                afterBurst = std::hypot(ex, ey);
            }
        });
        worstTrail = std::max(worstTrail, atKickEnd);
        bestTrail = std::min(bestTrail, atKickEnd);
        // Once the burst ends the aim must come back to the target, whatever its size on screen.
        CHECK(afterBurst < 8.0f);
    }
    // The trail is the same work at every distance: within a quarter of itself from the nearest target to the
    // furthest. Before the push reach was measured in body heights this ratio was several times over.
    CHECK(worstTrail < bestTrail * 1.25f + 20.0f);
}

TEST(aim_keeps_its_hold_through_a_whole_magazine_of_recoil) {
    // Sustained fire: the view is lifted for two seconds without pause. A feedback loop can only answer a push after
    // it has moved the crosshair, and a fast enough push throws the target past the field of view — at which point
    // the old code let go of it, stopped pulling, and never got it back. The assist must keep hold and keep pulling.
    for (const float kick : {900.0f, 1600.0f, 2400.0f}) {
        SimulatedGame game(recoilTruth(kick, 2.0f), baseSettings(), stationary(0.0f, 0.0f));
        float atKickEnd = 0.0f;
        float aSecondLater = 0.0f;
        float threeSecondsLater = 0.0f;
        game.run(5.0f, [&](float t, float ex, float ey) {
            const float error = std::hypot(ex, ey);
            if (std::fabs(t - 1.99f) < 0.004f) {
                atKickEnd = error;
            }
            if (std::fabs(t - 3.0f) < 0.004f) {
                aSecondLater = error;
            }
            if (std::fabs(t - 4.9f) < 0.004f) {
                threeSecondsLater = error;
            }
        });
        // While the gun climbs the target really is far off — that is the recoil, not a failure. What the assist owes
        // the player is that the error stops growing the moment the climb does, and is gone within a second after.
        CHECK(atKickEnd > 50.0f);          // the burst really did throw it off, so the test is about something
        CHECK(aSecondLater < 20.0f);
        CHECK(threeSecondsLater < 8.0f);
    }
}

TEST(a_target_thrown_past_the_field_of_view_by_recoil_is_not_dropped) {
    // The same point, stated directly: the target ends up further from the crosshair than the field of view, and the
    // assist must still be following it rather than having given up.
    SimulatedGame game(recoilTruth(2400.0f, 1.0f), baseSettings(), stationary(0.0f, 0.0f));
    int stillFollowed = 0;
    int looked = 0;
    game.run(1.2f, [&](float t, float, float) {
        if (t > 0.7f && t < 1.0f) {
            ++looked;
            if (game.controller().lockedTrackId() >= 0) {
                ++stillFollowed;
            }
        }
    });
    CHECK(looked > 0);
    // Most of the time in the middle of the burst, with the target far off, it is still the one being followed.
    CHECK(stillFollowed * 2 > looked);
}

TEST(recoil_does_not_make_the_assist_think_its_finger_is_ignored) {
    // Under sustained fire the scene is pushed one way while the assist pulls the other, so the net slide of the
    // scene is small next to the finger's travel. That read as "the game is ignoring the finger": the assist lifted
    // its finger and waited, and the muzzle climbed away during the wait. It must not draw that conclusion while
    // something else is clearly moving the picture.
    SimulatedGame game(recoilTruth(2400.0f, 2.0f), baseSettings(), stationary(0.0f, 0.0f));
    game.run(3.0f, [](float, float, float) {});
    CHECK(game.controller().telemetry().deadFingers == 0);
}
