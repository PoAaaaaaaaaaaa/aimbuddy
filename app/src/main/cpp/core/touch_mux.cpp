#include "touch_mux.h"

#include <algorithm>

namespace aimbuddy::touch {

using namespace evdev;

namespace {

/// Axes that describe a finger's size and pressure, which the extra finger gets typical values for.
constexpr uint16_t kStyleAxes[] = {kAbsMtTouchMajor, kAbsMtTouchMinor, kAbsMtWidthMajor,
                                   kAbsMtWidthMinor, kAbsMtPressure};

bool isStyleAxis(uint16_t code) {
    return std::find(std::begin(kStyleAxes), std::end(kStyleAxes), code) != std::end(kStyleAxes);
}

}  // namespace

TouchMux::TouchMux(const TouchDeviceInfo& info, EventSink* sink) : info_(info), sink_(sink) {
    // Until a real finger shows what its size and pressure look like, use a sixth of each range.
    for (const uint16_t code : kStyleAxes) {
        const AxisRange& range = info_.axis(code);
        if (range.present) {
            contactStyle_[axisIndex(code)] = range.minimum + (range.maximum - range.minimum) / 6;
        }
    }
    // The extra finger's ids start somewhere a driver could plausibly have started them, not at one.
    randomiseIdOrigin();
}

// ---------------------------------------------------------------------------------------------
// Output helpers
// ---------------------------------------------------------------------------------------------

void TouchMux::selectSlot(int slot) {
    if (outputSlot_ != slot) {
        emit(kEvAbs, kAbsMtSlot, slot);
        outputSlot_ = slot;
    }
}

void TouchMux::writeAxis(int slot, uint16_t code, int32_t value) {
    selectSlot(slot);
    emit(kEvAbs, code, value);
    Contact& contact = contacts_[slot];
    contact.values[axisIndex(code)] = value;
    contact.known[axisIndex(code)] = true;
}

void TouchMux::startContact(int slot, int32_t realId) {
    Contact& contact = contacts_[slot];
    // A new contact in a slot that held one is a new pointer, so it never keeps the id the slot had.
    const int32_t previous = contact.active ? contact.outputId : -1;
    contact.active = false;
    const bool ownIdFree = slot != aimSlot() && realId != previous && !outputIdInUse(realId);
    contact.outputId = ownIdFree ? realId : nextFreeOutputId(previous);
    contact.active = true;
    contact.trackingId = realId;
    selectSlot(slot);
    emit(kEvAbs, kAbsMtTrackingId, contact.outputId);
    if (slot == aimSlot()) {
        return;
    }
    // The values the real screen will not repeat for this finger: those its slot already holds.
    for (uint16_t code = kMtAxisFirst; code <= kMtAxisLast; ++code) {
        const int index = axisIndex(code);
        if (code == kAbsMtTrackingId || !info_.axis(code).present || !realKnown_[slot][index]) {
            continue;
        }
        if (!contact.known[index] || contact.values[index] != realValues_[slot][index]) {
            writeAxis(slot, code, realValues_[slot][index]);
        }
    }
}

void TouchMux::endContact(int slot) {
    selectSlot(slot);
    emit(kEvAbs, kAbsMtTrackingId, -1);
    Contact& contact = contacts_[slot];
    contact.active = false;
    contact.trackingId = -1;
    contact.outputId = -1;
}

bool TouchMux::outputIdInUse(int32_t id) const {
    for (int slot = 0; slot <= info_.slotCount; ++slot) {
        if (contacts_[slot].active && contacts_[slot].outputId == id) {
            return true;
        }
    }
    return false;
}

int32_t TouchMux::nextFreeOutputId(int32_t avoid) {
    for (int attempt = 0; attempt <= kMaxRealSlots + 1; ++attempt) {
        lastPickedId_ = (lastPickedId_ + 1) % (kMaxContactId + 1);
        if (lastPickedId_ != avoid && !outputIdInUse(lastPickedId_)) {
            break;
        }
    }
    return lastPickedId_;
}

/**
 * Gives the extra finger an id that looks like one the kernel handed out.
 *
 * A touchscreen numbers its fingers itself, and the numbers are arbitrary: a driver may give the first finger 3, the
 * next 17, the next 0. A program that numbered them 0, 1, 2 in order would be the only device on the phone doing so.
 * The extra finger therefore starts from a random place in the id range and counts up from there.
 */
void TouchMux::randomiseIdOrigin() {
    random_ ^= random_ << 13;
    random_ ^= random_ >> 17;
    random_ ^= random_ << 5;
    lastPickedId_ = static_cast<int32_t>(random_ % 4096u) + 64;   // away from the low ids a driver may use for itself
}

int TouchMux::activeContactCount() const {
    int count = 0;
    for (const Contact& contact : contacts_) {
        count += contact.active ? 1 : 0;
    }
    return count;
}

void TouchMux::finishFrame() {
    // BTN_TOUCH follows the number of contacts on the merged screen. Android reads a contact as
    // hovering while the button is off, so the real screen's own button must never be passed on:
    // it goes off when the player's last finger lifts even if the extra finger is still down.
    const bool touching = activeContactCount() > 0;
    if (touching != outputTouching_) {
        emit(kEvKey, kBtnTouch, touching ? 1 : 0);
        outputTouching_ = touching;
    }
    emit(kEvSyn, kSynReport, 0);
}

int32_t TouchMux::clampToAxis(uint16_t code, int32_t value) const {
    const AxisRange& range = info_.axis(code);
    return range.present ? std::clamp(value, range.minimum, range.maximum) : value;
}

// ---------------------------------------------------------------------------------------------
// The real screen
// ---------------------------------------------------------------------------------------------

void TouchMux::onRealEvent(uint16_t type, uint16_t code, int32_t value) {
    if (type == kEvSyn) {
        if (code == kSynDropped) {
            // The kernel ran out of room and lost events. Everything up to the next report is
            // stale; resync() reads the screen's true state instead.
            needsResync_ = true;
            realFrameCut_ = realFrameCut_ || inRealFrame_;
            inRealFrame_ = false;
        } else if (code == kSynReport && !needsResync_) {
            endRealFrame();
        }
        return;
    }
    // Keys (the real BTN_TOUCH among them), timestamps and everything else are not passed on.
    if (needsResync_ || type != kEvAbs) {
        return;
    }
    if (code == kAbsMtSlot) {
        currentRealSlot_ = (value >= 0 && value < info_.slotCount) ? value : -1;
        return;
    }
    if (!isContactAxis(code) || !info_.axis(code).present || currentRealSlot_ < 0) {
        return;
    }
    inRealFrame_ = true;
    applyRealAxis(code, value);
}

void TouchMux::applyRealAxis(uint16_t code, int32_t value) {
    const int slot = currentRealSlot_;
    if (code == kAbsMtTrackingId) {
        const Contact& contact = contacts_[slot];
        const bool lifting = value < 0;
        if ((lifting && !contact.active) || (!lifting && contact.active && contact.trackingId == value)) {
            return;  // nothing changes: the same fact reported twice
        }
        if (lifting) {
            endContact(slot);
        } else {
            startContact(slot, value);
        }
        return;
    }
    learnContactStyle(code, value);
    realValues_[slot][axisIndex(code)] = value;
    realKnown_[slot][axisIndex(code)] = true;
    writeAxis(slot, code, value);
}

void TouchMux::learnContactStyle(uint16_t code, int32_t value) {
    if (isStyleAxis(code) && value > info_.axis(code).minimum) {
        contactStyle_[axisIndex(code)] = value;
    }
}

void TouchMux::endRealFrame() {
    if (inRealFrame_) {
        finishFrame();
        inRealFrame_ = false;
    }
    // Commands for the extra finger that arrived in the middle of the group go out now, each as its own group.
    flushQueuedAim();
}

void TouchMux::flushQueuedAim() {
    for (int i = 0; i < queuedAimCount_; ++i) {
        applyAim(queuedAim_[i]);
    }
    queuedAimCount_ = 0;
}

void TouchMux::resync(const ContactSnapshot& snapshot) {
    needsResync_ = false;
    inRealFrame_ = false;
    // Part of a group that was passed on before events were lost waits for a report: a finger lifting, perhaps.
    const bool frameCut = realFrameCut_;
    realFrameCut_ = false;
    currentRealSlot_ = (snapshot.currentSlot >= 0 && snapshot.currentSlot < info_.slotCount) ? snapshot.currentSlot : -1;
    for (int slot = 0; slot < info_.slotCount; ++slot) {
        realValues_[slot] = snapshot.slots[slot].values;
        realKnown_[slot].fill(true);
    }

    // Fingers that are gone (or were replaced) are lifted in one group, new ones put down in the
    // next, so a replaced finger is never mistaken for the same one moving.
    bool lifted = false;
    for (int slot = 0; slot < info_.slotCount; ++slot) {
        const ContactSnapshot::Slot& now = snapshot.slots[slot];
        const Contact& known = contacts_[slot];
        const bool replaced = known.active && now.trackingId >= 0 && known.trackingId != now.trackingId;
        if (known.active && (now.trackingId < 0 || replaced)) {
            endContact(slot);
            lifted = true;
        }
    }
    if (lifted) {
        finishFrame();
    }

    bool changed = false;
    for (int slot = 0; slot < info_.slotCount; ++slot) {
        const ContactSnapshot::Slot& now = snapshot.slots[slot];
        if (now.trackingId < 0) {
            continue;
        }
        if (!contacts_[slot].active) {
            startContact(slot, now.trackingId);
            changed = true;
        }
        for (uint16_t code = kMtAxisFirst; code <= kMtAxisLast; ++code) {
            if (code == kAbsMtTrackingId || !info_.axis(code).present) {
                continue;
            }
            const int index = axisIndex(code);
            const Contact& contact = contacts_[slot];
            if (!contact.known[index] || contact.values[index] != now.values[index]) {
                writeAxis(slot, code, now.values[index]);
                changed = true;
            }
        }
    }
    if (changed || (frameCut && !lifted)) {
        finishFrame();
    }
    // The extra finger's commands that waited for the catch up go out now, in the order they came.
    flushQueuedAim();
}

int TouchMux::realContactCount() const {
    int count = 0;
    for (int slot = 0; slot < info_.slotCount; ++slot) {
        count += contacts_[slot].active ? 1 : 0;
    }
    return count;
}

int TouchMux::copyRealContacts(RealContact* out, int capacity) const {
    const int xIndex = axisIndex(kAbsMtPositionX);
    const int yIndex = axisIndex(kAbsMtPositionY);
    int count = 0;
    for (int slot = 0; slot < info_.slotCount && count < capacity; ++slot) {
        const Contact& contact = contacts_[slot];
        if (contact.active && contact.known[xIndex] && contact.known[yIndex]) {
            out[count++] = {contact.trackingId, contact.values[xIndex], contact.values[yIndex]};
        }
    }
    return count;
}

// ---------------------------------------------------------------------------------------------
// The extra finger
// ---------------------------------------------------------------------------------------------

void TouchMux::aimDown(int32_t x, int32_t y) { submitAim({AimKind::kDown, x, y}); }

void TouchMux::aimMove(int32_t x, int32_t y) { submitAim({AimKind::kMove, x, y}); }

void TouchMux::aimUp() { submitAim({AimKind::kUp, 0, 0}); }

void TouchMux::forgetAimPlace() {
    aimX_ = 0;
    aimY_ = 0;
}

bool TouchMux::nudgeAim() {
    if (!isAimDown() || humanisation_.positionJitter <= 0) {
        return false;
    }
    // The finger stays where the app put it; only the report wanders, and by at most the jitter the app already allows
    // a touch-down. A real thumb does exactly this: the contact patch moves, the intent does not.
    const int slot = aimSlot();
    const int32_t drift = std::max(1, humanisation_.positionJitter / 2);
    const int32_t newX = clampToAxis(kAbsMtPositionX, aimX_ + jitter(drift));
    const int32_t newY = clampToAxis(kAbsMtPositionY, aimY_ + jitter(drift));
    const Contact& contact = contacts_[slot];
    bool moved = false;
    if (contact.values[axisIndex(kAbsMtPositionX)] != newX) {
        writeAxis(slot, kAbsMtPositionX, newX);
        moved = true;
    }
    if (contact.values[axisIndex(kAbsMtPositionY)] != newY) {
        writeAxis(slot, kAbsMtPositionY, newY);
        moved = true;
    }
    if (moved) {
        finishFrame();
    }
    return moved;
}

void TouchMux::submitAim(const AimCommand& command) {
    // A command that is not behind an earlier one goes straight out, unless the real screen's events are in the way.
    if (!inRealFrame_ && !needsResync_) {
        applyAim(command);
        return;
    }
    // In the middle of a group of events from the real screen, or while lost events are made good: wait
    // for the end of the group, or for resync(). Only the newest position matters, so a move replaces a
    // move that is still waiting.
    if (command.kind == AimKind::kMove && queuedAimCount_ > 0 &&
        queuedAim_[queuedAimCount_ - 1].kind == AimKind::kMove) {
        queuedAim_[queuedAimCount_ - 1] = command;
        return;
    }
    if (queuedAimCount_ == kMaxQueuedAim) {
        // Far more commands than one group of real events can take in practice; give up on
        // keeping the group whole rather than lose a finger-up.
        flushQueuedAim();
    }
    queuedAim_[queuedAimCount_++] = command;
}

void TouchMux::applyAim(const AimCommand& command) {
    switch (command.kind) {
        case AimKind::kDown:
            applyAimDown(command.x, command.y);
            break;
        case AimKind::kMove:
            applyAimMove(command.x, command.y);
            break;
        case AimKind::kUp:
            applyAimUp();
            break;
    }
}

int32_t TouchMux::jitter(int32_t bound) {
    if (bound <= 0) {
        return 0;
    }
    // xorshift32. The state is never zero, which the shift keeps true from any non-zero seed.
    random_ ^= random_ << 13;
    random_ ^= random_ >> 17;
    random_ ^= random_ << 5;
    const int32_t span = 2 * bound + 1;
    return static_cast<int32_t>(random_ % static_cast<uint32_t>(span)) - bound;
}

int32_t TouchMux::styleValue(uint16_t code) {
    const AxisRange& range = info_.axis(code);
    if (!range.present) {
        return 0;
    }
    const int index = axisIndex(code);
    const int32_t base = contactStyle_[index];
    const int32_t spread = static_cast<int32_t>(static_cast<float>(range.maximum - range.minimum) * humanisation_.styleJitter);
    if (spread <= 0) {
        return base;
    }
    // The generator is advanced here rather than borrowed, because the position jitter does not run at all when it
    // is switched off: a borrowed state would then never change, and every contact would get the same size.
    random_ ^= random_ << 13;
    random_ ^= random_ >> 17;
    random_ ^= random_ << 5;
    const uint32_t state = random_ ^ (0x85EBCA6Bu * static_cast<uint32_t>(index + 1));
    const int32_t offset = static_cast<int32_t>(state % static_cast<uint32_t>(2 * spread + 1)) - spread;
    return std::clamp(base + offset, range.minimum, range.maximum);
}

void TouchMux::applyAimDown(int32_t x, int32_t y) {
    if (isAimDown()) {
        // The app only puts the finger down when it holds it up, so its lift was lost on the way (the link drops what
        // it cannot send at once). Sliding the finger to the new place would swing the camera across: it touches down
        // afresh, the lift in a group of its own so the two are not taken for one finger moving.
        applyAimUp();
    }
    const int slot = aimSlot();
    startContact(slot, 0);
    // A fresh pressure and contact size for this touch-down, so two contacts are never identical. They are held for
    // as long as the contact lasts: a real finger does not change size every frame, and a value that moved with the
    // position would be a signature of its own.
    for (const uint16_t code : kStyleAxes) {
        if (info_.axis(code).present) {
            aimStyle_[axisIndex(code)] = styleValue(code);
            writeAxis(slot, code, aimStyle_[axisIndex(code)]);
        }
    }
    if (info_.axis(kAbsMtToolType).present) {
        writeAxis(slot, kAbsMtToolType, 0);  // a finger
    }
    // A thumb never lands on the exact pixel it was aiming at.
    aimX_ = clampToAxis(kAbsMtPositionX, x + jitter(humanisation_.positionJitter));
    aimY_ = clampToAxis(kAbsMtPositionY, y + jitter(humanisation_.positionJitter));
    writeAxis(slot, kAbsMtPositionX, aimX_);
    writeAxis(slot, kAbsMtPositionY, aimY_);
    finishFrame();
}

void TouchMux::applyAimMove(int32_t x, int32_t y) {
    if (!isAimDown()) {
        applyAimDown(x, y);
        return;
    }
    const int slot = aimSlot();
    const Contact& contact = contacts_[slot];
    // The path is jittered too, but less than the touch-down: a finger that wobbles as much while sliding as when
    // it lands would look like a tremor, and this is meant to look like a hand.
    const int32_t drift = humanisation_.positionJitter > 0 ? std::max(1, humanisation_.positionJitter / 2) : 0;
    const int32_t newX = clampToAxis(kAbsMtPositionX, x + jitter(drift));
    const int32_t newY = clampToAxis(kAbsMtPositionY, y + jitter(drift));
    aimX_ = newX;
    aimY_ = newY;
    bool moved = false;
    if (contact.values[axisIndex(kAbsMtPositionX)] != newX) {
        writeAxis(slot, kAbsMtPositionX, newX);
        moved = true;
    }
    if (contact.values[axisIndex(kAbsMtPositionY)] != newY) {
        writeAxis(slot, kAbsMtPositionY, newY);
        moved = true;
    }
    if (moved) {
        finishFrame();
    }
}

void TouchMux::applyAimUp() {
    if (!isAimDown()) {
        return;
    }
    endContact(aimSlot());
    finishFrame();
}

// ---------------------------------------------------------------------------------------------
// Leaving
// ---------------------------------------------------------------------------------------------

void TouchMux::releaseAll() {
    queuedAimCount_ = 0;
    inRealFrame_ = false;
    bool lifted = false;
    for (int slot = 0; slot <= info_.slotCount; ++slot) {
        if (contacts_[slot].active) {
            endContact(slot);
            lifted = true;
        }
    }
    if (lifted) {
        finishFrame();
    }
}

}  // namespace aimbuddy::touch
