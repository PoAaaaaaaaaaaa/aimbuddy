#ifndef AIMBUDDY_SETTINGS_SETTINGS_H
#define AIMBUDDY_SETTINGS_SETTINGS_H

namespace aimbuddy {

/// Which route the app takes to the touchscreen. Automatic prefers Shizuku, then root.
enum class TouchBackend : int {
    kAuto = 0,
    kShizuku = 1,
    kRoot = 2,
};

/**
 * How the app gets its picture of the screen.
 *
 * `kProjection` is MediaProjection, the only route that needs no privilege and the one every phone can use.
 * `kRoot` has a helper read the display as root and crop the detector's square before it ever reaches the app,
 * which skips the system's second composite of the whole screen. `kAuto` tries root and falls back, saying why.
 */
enum class CaptureBackend : int {
    kAuto = 0,
    kProjection = 1,
    kRoot = 2,
};

/// The circle the assist's finger works in on one display, in display pixels.
struct TouchArea {
    float centerX = 0.0f;
    float centerY = 0.0f;
    float radiusPx = 0.0f;
};

/**
 * Everything the player can change.
 *
 * It is plain data: take a copy from the SettingsStore, change it, hand it back. The values
 * are always kept inside their allowed ranges by clamp(), so no other code has to check them.
 */
struct Settings {
    // --- Floating Origin UI (pure presentation; never changes inference settings) ---
    bool overlayDark = false;
    bool overlayLocked = false;
    float overlayScale = 1.0f;
    float overlayOpacity = 0.96f;
    float overlayX = -1.0f;  ///< -1 follows the floating button; otherwise normalized travel [0,1].
    float overlayY = -1.0f;

    // --- What is drawn ---
    bool showBoxes = true;
    float boxColor[3] = {1.0f, 0.2f, 0.2f};
    int boxThickness = 2;                 ///< Pixels, 1 to 6.
    bool showLabels = true;               ///< Confidence next to each box.
    bool showAimPoint = true;             ///< A marker where the assist aims.
    bool showSnapLine = false;            ///< A line to the nearest target...
    int snapLineFrom = 0;                 ///< ...from 0 the crosshair, 1 the middle of the top of the screen, 2 of its bottom.
    bool showCount = false;               ///< How many targets are in view.
    bool showPerformance = false;         ///< Detection rate and delay.
    bool showDetectionArea = true;        ///< A square around the area the detector looks at.
    bool showAimReach = true;             ///< A circle around the crosshair, as far as the assist reaches.

    // --- Detection ---
    /**
     * Lowest detector confidence that starts a target.
     *
     * 0.35 is where the shipped model (`robot-range-v6`) balances both of its classes near their best F1: enemy
     * precision and recall stay level and exactly one teammate in the validation set is misread as an enemy. The
     * model card has the table. A player who raises it to 0.45 removes that last error and loses about seven points
     * of enemy recall; lowering it to 0.25 buys about three points of enemy recall and doubles the stray boxes.
     */
    float confidence = 0.35f;
    float detectionZoneRadius = 200.0f;   ///< Pixels around the crosshair the detector looks at.
    int detector = 0;                     ///< What finds the targets: 0 the detection model, 1 a colour (experimental; needs no model). Read when the assist starts.
    bool colourLearned = false;           ///< A colour to look for has been learned, so the colour detector has something to find.
    float colourHue = 0.0f;               ///< The colour's hue in degrees, 0 to 360.
    float colourSaturation = 0.5f;        ///< The least saturated a pixel may be and still count, 0 to 1.
    float colourValue = 0.4f;             ///< The darkest a pixel may be and still count, 0 to 1.
    float colourTolerance = 14.0f;        ///< How far either side of the hue still counts, in degrees.
    float colourMinHeight = 40.0f;        ///< Patches of the colour shorter than this, in screen pixels, are not targets.

    // --- Aim assist ---
    bool assistEnabled = false;
    int aimZone = 0;                      ///< Part of a target to steer towards: 0 head, 1 chest, 2 centre.
    float aimStrength = 0.6f;             ///< 0 to 1: how quickly the aim closes on a target.
    float aimFovRadius = 220.0f;          ///< Targets further than this from the crosshair are left alone.
    int aimAfterLanding = 0;              ///< Once on a target: 0 keep following it, 1 one correction and then leave it to the player.
    /**
     * How readily the lock moves to another target.
     *
     * No longer a player setting. Which of two enemies to take is decided from how far each is from the crosshair, how
     * sure the detector is, how many times each has been seen and how large each is on screen — none of which the
     * player can see, so a choice between presets only let them pick the wrong one for the case in front of them. The
     * controller works the policy out from the two candidates themselves (see switchPolicyFor).
     *
     * The value is still read and written, and still means what it always did, so an old settings file loads and a
     * build that pins the old behaviour can say so.
     */
    int aimSwitching = 1;                 ///< Pinned switching policy: 0 sticky, 1 balanced, 2 quick. Not offered in the UI.
    bool autoCalibrate = true;            ///< Measure how the game answers the assist finger instead of trusting the two numbers below.
    float sceneGain = 1.5f;               ///< How far the scene slides per pixel the assist finger moves (the guess used until measured).
    float actuationDelayMs = 50.0f;       ///< How long the game takes to react to the finger (the guess used until measured).
    bool invertY = false;                 ///< The game looks up when the finger moves down.
    float learnedGainX = 0.0f;            ///< What was measured last time; 0 means nothing was. Keeps the next start close.
    float learnedGainY = 0.0f;
    float learnedDelayMs = 0.0f;
    float learnedConfidence = 0.0f;       ///< 0 to 1: how well that measurement was backed.
    float anchorX = 0.78f;                ///< Where the assist finger rests, as a fraction of the display width...
    float anchorY = 0.45f;                ///< ...and height.
    float anchorRadius = 250.0f;          ///< The finger never travels further than this from its resting place.
    bool showAnchor = true;               ///< Draw that resting area on screen.
    float anchorOpacity = 0.3f;

    // --- The controller's own tuning ---
    /**
     * How much of the PID's integral is allowed, as a share of the finger's speed limit.
     *
     * The integral is what takes out a steady offset the proportional term cannot: recoil, a target walking at a fixed
     * pace, a camera that drifts. Without it the aim settles beside the point it is steering at, and the dead zone has
     * to be widened to hide that. 0 turns it off and gives exactly the behaviour the assist had before.
     */
    float aimIntegralShare = 0.18f;

    /**
     * Whether the two gains below are worked out by the loop itself instead of taken from these two numbers.
     *
     * On by default, and it should stay on: the delay a game answers at is what decides whether an integral is stable
     * and how hard a brake may push, and no player can see that number. With it on, the two sliders below are ignored
     * and the aim tunes itself against whatever game it finds (see core/auto_tune.h). They are kept — and stay settable
     * — so that a player can pin the old behaviour, and so that the tests of that behaviour can keep using them.
     */
    bool aimAutoTune = true;

    /// How hard the PID's derivative brakes the approach, in rate units per unit per second of closing speed.
    float aimDerivativeShare = 0.5f;

    /**
     * How far down a distant target's head the aim point sits, as a share of the head band from its top.
     *
     * 0 is the top of the head, 1 the bottom of the head band. At long range the box's own top edge is uncertain by
     * about a pixel, so the lower part of the head is the part that is reliably measured; at short range the middle of
     * the head is stable and is where the anatomy puts it. The default aims at the middle near and low far.
     */
    float aimFarHeadPosition = 0.8f;

    /// Box height below which a target counts as far, and above which it counts as near. Between the two is mid.
    float aimFarHeightPx = 55.0f;
    float aimNearHeightPx = 110.0f;

    // --- App ---
    int touchBackend = static_cast<int>(TouchBackend::kAuto);
    int captureBackend = static_cast<int>(CaptureBackend::kAuto);   ///< How the screen is read; see [CaptureBackend].
    bool streamerMode = false;            ///< Hide the overlay from screenshots and recordings.
    int language = 0;                     ///< 0 English, 1 Chinese, 2 Russian.

    // --- Volume keys for the floating window ---
    /**
     * Whether the volume keys show and hide the floating overlay.
     *
     * The overlay is the one part of the app a player wants out of the way for a moment without ending the run: the
     * boxes are a distraction while looting, and the icon sits over the map. One key shows it and the other hides it,
     * so nothing is guessed from how the player presses: volume up brings the window back, volume down puts it away.
     * The keys are read by the touch helper, which already has their devices open, so it works while the game is in
     * front and needs no window of the app to be focused. Holding both keys together still takes the touchscreen
     * back, whatever this says.
     */
    bool overlayVolumeSwitch = true;
    /// Whether the keys act on press or on release. A press is the default: the player asks for the window now, and it
    /// appears now. A release is there for a phone whose keys chatter, since a release is seen once.
    int overlayVolumeEdge = 0;

    // --- Aiming like a hand rather than a machine ---
    /**
     * Whether the aim moves the way a hand does: it reacts after a human pause, drifts by a pixel or two, closes at
     * an uneven speed, and now and then holds still for a moment before correcting again.
     *
     * A perfect exponential approach, entered at exactly the same instant every time, is not what a thumb produces;
     * it is a straight line of equal steps at equal intervals, which is the one thing a game can look for. This is a
     * preference and not a different controller: the loop's law is unchanged, and with the amount at zero the aim is
     * bit for bit the aim the measurements were taken on.
     */
    bool humanAim = true;
    float humanAimAmount = 0.6f;          ///< 0 to 1: how pronounced the human traits are. 0 is the plain loop.

    /// Brings every value into its allowed range.
    void clamp();

    /// The settings a fresh install starts with. The language is kept so the screen stays readable.
    Settings resetKeepingLanguage() const;

    /**
     * Where the assist's finger really works on a display of this size: the resting place and radius set,
     * with the radius brought down to the nearest edge of the display. A finger sent past an edge stays on it
     * while the controller counts the whole move, and the camera is credited with a turn the game never saw.
     * A display of no size gives the settings as they are.
     */
    TouchArea touchAreaOn(float displayWidth, float displayHeight) const;
};

}  // namespace aimbuddy

#endif  // AIMBUDDY_SETTINGS_SETTINGS_H