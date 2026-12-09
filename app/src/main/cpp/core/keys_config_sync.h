#ifndef AIMBUDDY_CORE_KEYS_CONFIG_SYNC_H
#define AIMBUDDY_CORE_KEYS_CONFIG_SYNC_H

#include <cstdint>

namespace aimbuddy::touch {

/**
 * Decides when the app has to tell the touch helper what the volume keys should do.
 *
 * The helper is a separate process, and it is the one holding the key devices open, so the player's wish has to travel
 * to it. Two things make what it knows stale:
 *
 *  - the player changes the setting while the assist runs. The switch and the press/release choice are edited in the
 *    app and in the in-game menu, and neither says "next start": they are meant to apply at once, so the helper has to
 *    hear of them;
 *  - a new connection. A helper that has just started has never been told anything, and it has to be told even when the
 *    wish has not changed since the last one.
 *
 * The decision is kept apart from the sockets that carry it so it can be tested on its own, as the rest of the touch
 * logic is. Not thread safe; everything is called from the aim loop's thread.
 */
class KeysConfigSync {
public:
    /// What the player wants of the volume keys: whether they move the window, and on which edge of the press.
    struct Wish {
        bool listening = true;
        int edge = 0;   ///< 0 the press, 1 the release. Anything else is the helper's to normalise.

        bool operator==(const Wish& other) const { return listening == other.listening && edge == other.edge; }
        bool operator!=(const Wish& other) const { return !(*this == other); }
    };

    /// What a step of the aim loop should do about it.
    enum Send : int {
        kNothing = 0,   ///< The helper already knows this wish, on this connection.
        kFirst = 1,     ///< The helper has not been told anything on this connection yet.
        kChanged = 2,   ///< The player changed the wish; the helper is behind.
    };

    /// What to send for `wish`, on the connection numbered `session`, without recording that it was sent.
    Send decide(const Wish& wish, uint32_t session) const {
        if (!known_ || session != session_) {
            return kFirst;
        }
        return wish != sent_ ? kChanged : kNothing;
    }

    /// Records that `wish` reached the helper on the connection numbered `session`.
    void sent(const Wish& wish, uint32_t session) {
        known_ = true;
        sent_ = wish;
        session_ = session;
    }

    /// Starts from nothing: a new run, whose helper has been told nothing.
    void forget() {
        known_ = false;
        sent_ = Wish();
        session_ = 0;
    }

    /// What the helper was last told, so a caller can log the change rather than the wish.
    const Wish& lastSent() const { return sent_; }
    bool hasSent() const { return known_; }
    uint32_t session() const { return session_; }

private:
    bool known_ = false;
    Wish sent_;
    uint32_t session_ = 0;
};

}  // namespace aimbuddy::touch

#endif  // AIMBUDDY_CORE_KEYS_CONFIG_SYNC_H
