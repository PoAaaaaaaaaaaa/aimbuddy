#ifndef AIMBUDDY_CORE_OVERLAY_LEAN_H
#define AIMBUDDY_CORE_OVERLAY_LEAN_H

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace aimbuddy {

/**
 * Where the floating button sits, and how it is turned, for the way the phone is held.
 *
 * The button is small and fixed to the screen, which is fine while the phone is upright and nothing is in front of it.
 * A player holding a phone in landscape with both thumbs on it does not have that: the corner the button sits in is
 * under a palm half the time, and the device is rolled a good ten degrees towards whichever thumb is doing the work.
 * The button then disappears behind the hand that is holding the device, exactly when it is wanted.
 *
 * So it follows the hand. Two things happen as the device rolls:
 *
 *  - It **turns towards the eye**. A window drawn on a tilted screen is read at an angle; turning it back by part of the
 *    roll keeps the picture the right way up for the person looking at it, which is what makes it readable at all while
 *    the phone is held at an angle.
 *  - It **slides away from the side the roll lowered**, which is the side under the holding hand, and towards the
 *    middle of the screen. A little is enough: the button has to stay where a thumb can reach it, so the travel is
 *    capped well below the size of the screen.
 *
 * The full correction is only applied once the roll is worth correcting: below a few degrees every hand holds a phone
 * differently and moving the button about would be a nervous twitch rather than a help. It fades in between the two
 * angles so there is no jump at the threshold, and it never leaves the area a thumb can reach.
 *
 * Pure arithmetic, so a test can pin the placement down: no sensors, no windows, no Android.
 */
struct BubbleLean {
    /// How far the device is rolled, in degrees: positive when its right side is lower, negative the other way.
    float rollDegrees = 0.0f;
    /// How far the device is tipped, in degrees: positive when its top is further away from the player.
    float pitchDegrees = 0.0f;
    /// The area the button may be placed in, in the window's pixels.
    float areaWidth = 0.0f;
    float areaHeight = 0.0f;
    /// The button's own size, in pixels, so it is kept whole inside the area.
    float bubbleSize = 0.0f;
    /// Where the button would sit with the device held level, its centre, in window pixels.
    float restX = 0.0f;
    float restY = 0.0f;
};

/// Where to put the button and how to turn it; the centre of the button and a rotation in degrees.
struct BubblePlacement {
    float x = 0.0f;
    float y = 0.0f;
    float rotationDegrees = 0.0f;
};

/// Roll below which nothing is corrected: every hand holds a phone a little differently.
constexpr float kBubbleLeanStartDegrees = 6.0f;
/// Roll at which the correction is at its full strength.
constexpr float kBubbleLeanFullDegrees = 26.0f;
/// How much of the roll is turned back, and the most that is ever turned.
constexpr float kBubbleLeanTurnShare = 0.55f;
constexpr float kBubbleLeanMaxTurnDegrees = 32.0f;
/// How far the button slides at full correction, as a share of the area's shorter side, and the most in pixels.
constexpr float kBubbleLeanTravelShare = 0.16f;
/// How much of the tip is answered by sliding the button up or down, as a share of the same travel.
constexpr float kBubbleLeanPitchShare = 0.35f;
/// The margin the button keeps from the edge of its area, in shares of its own size.
constexpr float kBubbleEdgeMarginShare = 0.15f;

/// 0 to 1: how much of the full correction a roll of this many degrees earns.
inline float bubbleLeanStrength(float rollDegrees) {
    const float roll = std::fabs(rollDegrees);
    if (roll <= kBubbleLeanStartDegrees) {
        return 0.0f;
    }
    return std::clamp((roll - kBubbleLeanStartDegrees) / (kBubbleLeanFullDegrees - kBubbleLeanStartDegrees), 0.0f, 1.0f);
}

/**
 * Where the button goes for a device rolled and tipped this way.
 *
 * The rest position is kept when the device is level. As it rolls, the button slides towards the middle of the screen —
 * the side the roll lowered is the side under the holding hand — and turns back towards the eye. The tip moves it a
 * little up or down along the same idea. It is always kept whole inside the area, so a small display or a button near
 * an edge can only lose the part of the travel that would have taken it off the screen.
 */
inline BubblePlacement leanBubble(const BubbleLean& lean) {
    BubblePlacement place;
    place.x = lean.restX;
    place.y = lean.restY;
    place.rotationDegrees = 0.0f;
    if (lean.areaWidth <= 0.0f || lean.areaHeight <= 0.0f) {
        return place;
    }
    const float strength = bubbleLeanStrength(lean.rollDegrees);
    // Turned back towards the eye, by part of the roll. A device rolled one way turns the picture the other way on
    // screen, so a negative roll (the left side lower) is answered by turning the button the other way.
    place.rotationDegrees = std::clamp(-lean.rollDegrees * kBubbleLeanTurnShare, -kBubbleLeanMaxTurnDegrees,
                                       kBubbleLeanMaxTurnDegrees) * strength;

    const float shorter = std::min(lean.areaWidth, lean.areaHeight);
    const float travel = shorter * kBubbleLeanTravelShare;
    // A rotation that would put the button past the edge counts for its own radius as well, so it never sticks out.
    const float half = std::max(lean.bubbleSize, 1.0f) * 0.5f;
    const float margin = std::max(half, half + lean.bubbleSize * kBubbleEdgeMarginShare);

    // Sliding towards the middle: the sign is the roll's, so the button moves away from the lowered side.
    const float direction = lean.rollDegrees > 0.0f ? -1.0f : 1.0f;
    const float slideX = direction * travel * strength;
    const float slideY = std::clamp(lean.pitchDegrees / 45.0f, -1.0f, 1.0f) * travel * kBubbleLeanPitchShare * strength;
    place.x = lean.restX + slideX;
    place.y = lean.restY + slideY;

    place.x = std::clamp(place.x, margin, std::max(margin, lean.areaWidth - margin));
    place.y = std::clamp(place.y, margin, std::max(margin, lean.areaHeight - margin));
    return place;
}

}  // namespace aimbuddy

#endif  // AIMBUDDY_CORE_OVERLAY_LEAN_H