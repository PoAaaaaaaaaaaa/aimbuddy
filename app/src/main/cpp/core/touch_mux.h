#ifndef AIMBUDDY_TOUCH_TOUCH_MUX_H
#define AIMBUDDY_TOUCH_TOUCH_MUX_H

#include <array>
#include <cstdint>

#include "evdev_codes.h"

namespace aimbuddy::touch {

/// Most contacts a touchscreen can report. Android itself stops at 16 pointers.
constexpr int kMaxRealSlots = 32;

/// Largest contact id on the merged screen, which declares ids 0 to this whatever the real screen declares: some
/// drivers give the id no range at all, or one too small for all their fingers and the extra one.
constexpr int32_t kMaxContactId = 65535;

/// Value range of one axis of the touchscreen.
struct AxisRange {
    bool present = false;
    int32_t minimum = 0;
    int32_t maximum = 0;
};

/// What the multiplexer needs to know about the physical touchscreen.
struct TouchDeviceInfo {
    int slotCount = 0;                                    ///< Contacts the real screen can report at once.
    std::array<AxisRange, evdev::kMtAxisCount> axes{};    ///< Indexed with evdev::axisIndex().

    const AxisRange& axis(uint16_t code) const { return axes[evdev::axisIndex(code)]; }
    AxisRange& axis(uint16_t code) { return axes[evdev::axisIndex(code)]; }

    /// True for a protocol B touchscreen the multiplexer can work with.
    bool isUsable() const {
        return slotCount > 0 && slotCount <= kMaxRealSlots && axis(evdev::kAbsMtPositionX).present &&
               axis(evdev::kAbsMtPositionY).present && axis(evdev::kAbsMtTrackingId).present;
    }
};

/// Where the multiplexer writes the events of the merged touchscreen.
class EventSink {
public:
    virtual ~EventSink() = default;

    /// One input event. A group of events ends with EV_SYN / SYN_REPORT, which is the moment to flush.
    virtual void emit(uint16_t type, uint16_t code, int32_t value) = 0;
};

/// The touchscreen's contacts as the kernel reports them, used to catch up after events were lost.
struct ContactSnapshot {
    struct Slot {
        int32_t trackingId = -1;                           ///< -1 when no finger is in this slot.
        std::array<int32_t, evdev::kMtAxisCount> values{}; ///< Indexed with evdev::axisIndex().
    };
    std::array<Slot, kMaxRealSlots> slots{};
    int currentSlot = 0;   ///< Slot the real screen will report next, if it does not name one.
};

/**
 * Merges the player's fingers and the assist's finger into one touchscreen.
 *
 * Android's input dispatcher follows one input device at a time per window: when a second device
 * starts a touch while the first has a finger down, the first one's moves are dropped. So the
 * assist cannot simply be a second virtual screen next to the real one. Instead the real
 * touchscreen is taken over, every event it reports is passed on to a single virtual copy of it,
 * and the assist's finger is added to that copy as one extra contact. The game sees one screen with
 * the player's fingers plus one more.
 *
 * This class is only the bookkeeping. It reads events from the real screen (onRealEvent), takes
 * commands for the extra finger (aimDown / aimMove / aimUp) and writes the combined stream to an
 * EventSink. It does no input or output itself, which is why it can be tested on any machine.
 *
 * The output follows the multi-touch "protocol B" the real screen uses: contacts live in slots,
 * and a slot is selected before its values are written. The extra finger gets the slot after the
 * real ones. Three details are easy to get wrong and are handled here:
 *  - After the extra finger's events, the next slot-specific event from the real screen needs its
 *    slot selected again, because the real screen skips the selection when the slot is unchanged.
 *  - BTN_TOUCH must be on while any contact is down, whoever's it is. Android treats contacts as
 *    hovering otherwise, so the button is derived here, never copied.
 *  - The extra finger's events must not cut into the middle of a group of events from the real
 *    screen, so they wait for its next SYN_REPORT, or for resync() when the group was lost.
 *  - No two contacts on the merged screen may share a tracking id: Android takes them for one pointer
 *    and one of the fingers vanishes. The extra finger takes an id no contact has, and a real finger is
 *    passed on with its own id unless that id is taken there (a screen that numbers its fingers 0 to 9
 *    can give a new finger the id the extra finger holds), in which case it gets a free one.
 *
 * Not thread safe: call everything from one thread.
 */
class TouchMux {
public:
    TouchMux(const TouchDeviceInfo& info, EventSink* sink);

    /**
     * How much the assist's finger is allowed to differ from the path it is told to take.
     *
     * The finger the assist adds is otherwise perfectly regular: the same coordinates rounded the same way, a
     * pressure and a contact size identical to the last one, and a new contact landing on exactly the same pixel
     * every time. None of that happens with a thumb. The differences are small enough to be invisible in play — a
     * few raw units on an axis that spans thousands — but they are what separates a finger from a script.
     */
    struct Humanisation {
        /// Random offset added to the position, in raw units of the touchscreen axis.
        int32_t positionJitter = 2;
        /// How far the pressure and the contact size may differ from the player's own, as a share of the axis range.
        float styleJitter = 0.04f;
    };

    /// Sets the humanisation. The default is mild and suits a phone whose axis spans a few thousand units.
    void setHumanisation(const Humanisation& humanisation) { humanisation_ = humanisation; }

    /// Number of slots the merged screen needs to declare: the real ones plus one.
    int mergedSlotCount() const { return info_.slotCount + 1; }

    /// Feeds one event read from the real touchscreen.
    void onRealEvent(uint16_t type, uint16_t code, int32_t value);

    /// True when the kernel reported dropped events; call resync() before feeding more.
    bool needsResync() const { return needsResync_; }

    /// Catches up with the real screen's current contacts after events were dropped.
    void resync(const ContactSnapshot& snapshot);

    /// Puts the extra finger down at a position given in the real screen's units.
    void aimDown(int32_t x, int32_t y);
    /// Slides the extra finger to a new position; puts it down first if it is up.
    void aimMove(int32_t x, int32_t y);
    /// Lifts the extra finger.
    void aimUp();

    /**
     * Re-reports the extra finger at a neighbouring pixel, for a touch that is not moving.
     *
     * A finger held on glass is never still: the pad rolls, the phone is held in a hand, the panel reports a unit of
     * movement now and then. A program that stops writing coordinates the instant it is "on target" produces a stream
     * of identical reports, which is one of the plainest things a game can look for. This nudges the reported position
     * a raw unit or two around the place the app asked for, so the stream keeps moving the way a thumb does. It is
     * bounded by the humanisation's position jitter and does nothing when that is off, so the bookkeeping the tests
     * compare exactly is untouched.
     *
     * Does nothing while the finger is up. Returns true when it wrote a new position.
     */
    bool nudgeAim();

    /// Forgets the position the extra finger was last asked to go to.
    void forgetAimPlace();

    /// Lifts every contact on the merged screen and forgets them. Used when taking leave of the screen.
    void releaseAll();

    bool isAimDown() const { return contacts_[aimSlot()].active; }
    int realContactCount() const;

    /// A finger the player has on the screen, as the real touchscreen last reported it.
    struct RealContact {
        int32_t trackingId = -1;
        int32_t x = 0;   ///< Raw units of the touchscreen.
        int32_t y = 0;
    };

    /// Copies the player's fingers that are down and whose position is known, up to `capacity` of them. Returns how many.
    int copyRealContacts(RealContact* out, int capacity) const;

private:
    struct Contact {
        bool active = false;
        int32_t trackingId = -1;   ///< The id the real screen gave the contact; not used for the extra finger.
        int32_t outputId = -1;     ///< The id it has on the merged screen, which no other contact there has.
        std::array<int32_t, evdev::kMtAxisCount> values{};
        std::array<bool, evdev::kMtAxisCount> known{};   ///< Whether the value has been written for this contact.
    };

    enum class AimKind : uint8_t { kDown, kMove, kUp };
    struct AimCommand {
        AimKind kind = AimKind::kMove;
        int32_t x = 0;
        int32_t y = 0;
    };

    int aimSlot() const { return info_.slotCount; }

    // Output helpers.
    void emit(uint16_t type, uint16_t code, int32_t value) { sink_->emit(type, code, value); }
    void selectSlot(int slot);
    void writeAxis(int slot, uint16_t code, int32_t value);
    /// Starts a contact in `slot` (a real one with the id the real screen gave it) and writes the id it gets on the merged screen.
    void startContact(int slot, int32_t realId);
    /// Lifts the contact in `slot` on the merged screen.
    void endContact(int slot);
    bool outputIdInUse(int32_t id) const;
    int32_t nextFreeOutputId(int32_t avoid);
    /// Starts the extra finger's ids from a random place, so they look like the kernel's own rather than a counter.
    void randomiseIdOrigin();
    void finishFrame();
    int activeContactCount() const;

    // Real screen handling.
    void endRealFrame();
    void applyRealAxis(uint16_t code, int32_t value);
    void learnContactStyle(uint16_t code, int32_t value);

    // Extra finger handling.
    void submitAim(const AimCommand& command);
    void flushQueuedAim();
    void applyAim(const AimCommand& command);
    void applyAimDown(int32_t x, int32_t y);
    void applyAimMove(int32_t x, int32_t y);
    void applyAimUp();
    int32_t clampToAxis(uint16_t code, int32_t value) const;

    /// Where the app has asked the extra finger to be, in raw units, which the drift wanders around.
    int32_t aimX_ = 0;
    int32_t aimY_ = 0;

    /// A random number in [-bound, bound], from the generator below.
    int32_t jitter(int32_t bound);
    /// A fresh contact size and pressure for one touch-down, near the player's own.
    int32_t styleValue(uint16_t code);

    TouchDeviceInfo info_;
    EventSink* sink_;
    Humanisation humanisation_;
    /// xorshift32: small, fast, and identical on every machine, so a test can pin its behaviour.
    uint32_t random_ = 0x9E3779B9u;
    /// The style values this touch-down is using, so one contact keeps them from the moment it lands.
    std::array<int32_t, evdev::kMtAxisCount> aimStyle_{};

    std::array<Contact, kMaxRealSlots + 1> contacts_{};
    /// What each slot of the real screen holds, axis by axis. The kernel sends a new finger only the values that differ
    /// from the last finger in its slot, which may have touched before the screen was taken over.
    std::array<std::array<int32_t, evdev::kMtAxisCount>, kMaxRealSlots> realValues_{};
    std::array<std::array<bool, evdev::kMtAxisCount>, kMaxRealSlots> realKnown_{};
    std::array<int32_t, evdev::kMtAxisCount> contactStyle_{};   ///< Typical size and pressure of a real finger.

    int currentRealSlot_ = 0;      ///< Slot the real screen's next values belong to (-1 when out of range).
    int outputSlot_ = -1;          ///< Slot last selected on the merged screen (-1 when unknown).
    bool outputTouching_ = false;  ///< BTN_TOUCH as last written.
    bool inRealFrame_ = false;     ///< Part of a group of real events has been seen but not its SYN_REPORT.
    bool realFrameCut_ = false;    ///< Lost events cut a group short after part of it was passed on.
    bool needsResync_ = false;
    int32_t lastPickedId_ = 0;     ///< The last id given out by nextFreeOutputId(); the next search starts after it.

    static constexpr int kMaxQueuedAim = 16;
    std::array<AimCommand, kMaxQueuedAim> queuedAim_{};
    int queuedAimCount_ = 0;
};

}  // namespace aimbuddy::touch

#endif  // AIMBUDDY_TOUCH_TOUCH_MUX_H
