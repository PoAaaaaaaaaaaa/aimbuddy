#ifndef AIMBUDDY_TOUCH_KEY_GESTURE_H
#define AIMBUDDY_TOUCH_KEY_GESTURE_H

#include <cstdint>

namespace aimbuddy::touch {

/**
 * Turns the volume keys into "show the floating window" and "hide it".
 *
 * The overlay is the one part of the app a player wants out of the way for a moment without ending the run: the boxes
 * are a distraction while looting and the icon sits over the map. One key shows it and the other hides it —
 * volume up brings the window back, volume down puts it away — so there is nothing to guess from how the player
 * presses, and no gesture to remember. Pressing either key also changes the game's volume, which is what those keys
 * are for; that is accepted, because the alternative is a gesture that has to be timed.
 *
 * Both keys held together is the touch helper's way out, and it must never depend on a setting. A key pressed while the
 * other one is down therefore does not act, and neither does its release: by then it is known that the player was asking
 * for the touchscreen back rather than for the window. What that costs is the case where a player presses both keys at
 * once — the first of the two may still have shown or hidden the window — and the escape itself is unaffected either
 * way, which is the part that has to hold.
 *
 * The class touches nothing but its own state, so it is tested on its own. Not thread safe; everything is called from
 * the helper's single thread.
 */
class KeyGesture {
public:
    enum Edge : int {
        kOnPress = 0,
        kOnRelease = 1,
    };

    void configure(bool listening, int edge) {
        listening_ = listening;
        edge_ = edge == kOnPress ? kOnPress : kOnRelease;
        forget();
    }

    bool listening() const { return listening_; }
    int edge() const { return edge_; }

    /**
     * A key's press or release edge. `up` is true for the volume-up key, false for volume-down; `down` is true for a
     * press. Returns what the player asked for, if anything:
     *  - kNone: nothing;
     *  - kShow: show the floating window;
     *  - kHide: hide it.
     */
    enum Ask : int { kNone = 0, kShow = 1, kHide = 2 };

    Ask key(bool up, bool down) {
        if (!listening_) {
            return kNone;
        }
        bool& held = up ? upHeld_ : downHeld_;
        const bool other = up ? downHeld_ : upHeld_;
        if (down) {
            if (held) {
                return kNone;   // a burst of key events for one press
            }
            held = true;
            if (other) {
                bothDown_ = true;   // the way out is being asked for: neither key may act
            }
            return edge_ == kOnPress && !bothDown_ ? ask(up) : kNone;
        }
        if (!held) {
            return kNone;
        }
        held = false;
        const bool blocked = bothDown_;
        if (!upHeld_ && !downHeld_) {
            bothDown_ = false;   // both keys are up again: the next press starts afresh
        }
        if (blocked) {
            return kNone;
        }
        return edge_ == kOnRelease ? ask(up) : kNone;
    }

    /// Forgets any press in progress, for a fresh connection or a change of setting.
    void forget() {
        upHeld_ = false;
        downHeld_ = false;
        bothDown_ = false;
    }

private:
    static Ask ask(bool up) { return up ? kShow : kHide; }

    bool listening_ = false;
    int edge_ = kOnPress;
    bool upHeld_ = false;
    bool downHeld_ = false;
    bool bothDown_ = false;   ///< Both keys have been down together since the last release, so this press is the escape.
};

}  // namespace aimbuddy::touch

#endif  // AIMBUDDY_TOUCH_KEY_GESTURE_H