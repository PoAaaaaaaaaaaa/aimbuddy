#ifndef AIMBUDDY_CAPTURE_FRAME_RING_H
#define AIMBUDDY_CAPTURE_FRAME_RING_H

#include <atomic>
#include <cstdint>
#include <cstring>

namespace aimbuddy {

/**
 * A ring of picture slots in shared memory, written by one process and read by another.
 *
 * The root capture path needs the frames without MediaProjection in between: a helper running as
 * root reads the display, crops the region the detector looks at, and puts it here; the app maps
 * the same file and picks the newest frame up. A socket would mean copying a megabyte per frame
 * through the kernel and would put the helper's own scheduling on the critical path, so the two
 * processes share memory and pass only a sequence number through it.
 *
 * One producer, one consumer, no locks. The producer writes into a slot nobody is reading, bumps
 * the sequence, and moves on; if the consumer has not finished with the previous frame it simply
 * never sees it. That is the same rule the in-process LatestMailbox follows, for the same reason:
 * a slow consumer must cost frames, never freshness.
 *
 * Layout of the mapping, all offsets in bytes:
 *
 * ```
 *   0   RingHeader
 *   ..  slot 0: slotStride bytes
 *       slot 1: slotStride bytes
 *       ...
 * ```
 *
 * The header is fixed size and trivially copyable, so both processes agree on it without a
 * version negotiation beyond [kMagic] and [kVersion].
 */
/// How many times the writer re-reads `consumed` to get a consistent pair with `readingSlot`. See [RingWriter].
constexpr int kSnapshotAttempts = 4;

struct RingHeader {
    /// Set once by the producer when it has formatted the ring; a consumer that does not see it must wait.
    static constexpr uint32_t kMagic = 0x41424D52u;   // "ABMR"
    static constexpr uint32_t kVersion = 1u;

    /// The value of [readingSlot] when nothing is being read.
    static constexpr int32_t kNoSlot = -1;

    uint32_t magic = 0;
    uint32_t version = 0;
    uint32_t slotCount = 0;
    uint32_t slotStride = 0;   ///< Bytes per slot, header of the slot included.
    uint32_t side = 0;         ///< Width and height of the picture in a slot, in pixels.
    /// Where that square sits in the display, and how big the display is. Written by the helper, so the app maps a
    /// box in the square back to the screen with the same numbers the helper cropped with, rather than recomputing
    /// a region that could come out differently.
    int32_t regionX = 0;
    int32_t regionY = 0;
    int32_t displayWidth = 0;
    int32_t displayHeight = 0;

    /// Sequence of the newest complete frame; 0 means none yet. Bumped only after a slot is fully written.
    std::atomic<uint64_t> published{0};
    /// Sequence the consumer has finished with.
    std::atomic<uint64_t> consumed{0};
    /**
     * The slot the producer is writing right now, or [kNoSlot].
     *
     * Set when a slot is picked and cleared after its frame is published — cleared *last*, after `published` is
     * updated. The consumer checks it before handing pixels out, so a slot that is mid-write is never read even when
     * its sequence number already looks right.
     */
    std::atomic<int32_t> writingSlot{-1};
    /**
     * The slot the consumer is reading right now, or [kNoSlot]. The producer must not write it: with three slots
     * and a slow consumer, the slot after the newest one is exactly the one being read, and writing there would tear
     * the frame under the reader.
     */
    std::atomic<int32_t> readingSlot{-1};
    /// Frames the producer wrote over before the consumer read them.
    std::atomic<uint64_t> dropped{0};
    /// Steady-clock nanoseconds of the newest frame's first pixel, as the producer saw it.
    std::atomic<int64_t> captureNs{0};

    /**
     * How long the producer's `grabSquare` took on the newest frame, in nanoseconds.
     *
     * This is the number that says whether the capture or the detector is the bottleneck, and it is here rather than
     * only in the log because the log is a ring buffer that rolls: a player who reports "5 detections a second" has
     * usually played long enough that the lines explaining it are gone. The app reads this and can say what it is.
     *
     * It covers everything between asking for a frame and having its pixels: waiting for `screenrecord` to produce
     * one, reading it off the pipe, cutting the square out, converting it to RGBA.
     */
    std::atomic<int64_t> grabNs{0};
};

/// What a slot holds, ahead of its pixels.
struct RingSlotHeader {
    uint64_t sequence = 0;    ///< Matches the [RingHeader::published] value this frame was written under.
    int64_t captureNs = 0;    ///< Steady clock, when the picture was on screen.
    uint32_t side = 0;        ///< Pixels per side.
    uint32_t reserved = 0;
};

/**
 * The producer's half: picks a slot, hands out its pixel buffer, publishes it.
 *
 * Not thread safe: one producer process, one thread.
 */
class RingWriter {
public:
    /**
     * Formats `mapping` as a ring of `slotCount` slots of `side` by `side` RGBA pictures and marks it ready.
     * Returns false for a mapping too small for that, or for a side of zero.
     */
    bool format(void* mapping, size_t bytes, int slotCount, int side, int regionX = 0, int regionY = 0,
                int displayWidth = 0, int displayHeight = 0) {
        const size_t stride = slotStride(side);
        const size_t needed = sizeof(RingHeader) + stride * static_cast<size_t>(slotCount);
        if (mapping == nullptr || side <= 0 || slotCount < 2 || bytes < needed) {
            return false;
        }
        header_ = static_cast<RingHeader*>(mapping);
        // Field by field: the header holds atomics, which memset would not initialise correctly.
        header_->magic = 0;
        header_->version = RingHeader::kVersion;
        header_->slotCount = 0;
        header_->slotStride = 0;
        header_->side = 0;
        header_->regionX = 0;
        header_->regionY = 0;
        header_->displayWidth = 0;
        header_->displayHeight = 0;
        header_->published.store(0, std::memory_order_relaxed);
        header_->consumed.store(0, std::memory_order_relaxed);
        header_->dropped.store(0, std::memory_order_relaxed);
        header_->captureNs.store(0, std::memory_order_relaxed);
        header_->grabNs.store(0, std::memory_order_relaxed);
        header_->readingSlot.store(RingHeader::kNoSlot, std::memory_order_relaxed);
        header_->writingSlot.store(RingHeader::kNoSlot, std::memory_order_relaxed);
        header_->slotCount = static_cast<uint32_t>(slotCount);
        header_->slotStride = static_cast<uint32_t>(stride);
        header_->side = static_cast<uint32_t>(side);
        header_->regionX = regionX;
        header_->regionY = regionY;
        header_->displayWidth = displayWidth > 0 ? displayWidth : side;
        header_->displayHeight = displayHeight > 0 ? displayHeight : side;
        data_ = static_cast<uint8_t*>(mapping) + sizeof(RingHeader);
        // The magic goes last: a consumer that reads it sees a header it can trust.
        header_->magic = RingHeader::kMagic;
        return true;
    }

    /**
     * Takes over a mapping that is already formatted, without touching its header. Used by a producer that formatted
     * it earlier and handed the descriptor out in between: re-formatting would erase what the header says.
     */
    bool adopt(void* mapping, size_t bytes) {
        if (mapping == nullptr || bytes < sizeof(RingHeader)) {
            return false;
        }
        auto* header = static_cast<RingHeader*>(mapping);
        if (header->magic != RingHeader::kMagic || header->version != RingHeader::kVersion || header->side == 0 ||
            header->slotCount < 2 || bytes < sizeof(RingHeader) + static_cast<size_t>(header->slotStride) * header->slotCount) {
            return false;
        }
        header_ = header;
        data_ = static_cast<uint8_t*>(mapping) + sizeof(RingHeader);
        return true;
    }

    /// Bytes a mapping needs for `slotCount` slots of `side` pixels.
    static size_t bytesFor(int slotCount, int side) {
        return sizeof(RingHeader) + slotStride(side) * static_cast<size_t>(slotCount);
    }

    /**
     * The slot to write the next frame into, with its header filled in. The pixels are
     * `side * side * 4` bytes, tightly packed RGBA. Null before [format].
     */
    uint8_t* beginFrame(int64_t captureNs) {
        if (header_ == nullptr) {
            return nullptr;
        }
        const uint64_t published = header_->published.load(std::memory_order_relaxed);
        // `consumed` and `readingSlot` are read until they are seen together, consistently.
        //
        // They are two words and the reader updates both, so a single load of each can catch it between the two — the
        // reader has advanced `consumed` but not yet cleared `readingSlot`, or the reverse. Either way the writer can
        // conclude that a slot is free when it is not, and start writing pixels the reader is copying. Reading both,
        // then reading `consumed` again and retrying if it moved, is the usual two-word snapshot: it either sees a
        // pair that really existed, or it sees that something changed and tries again. The reader only advances
        // `consumed`, never rewinds it, so a pair that reads back the same is stable.
        uint64_t consumed = 0;
        int32_t reading = RingHeader::kNoSlot;
        for (int attempt = 0; attempt < kSnapshotAttempts; ++attempt) {
            consumed = header_->consumed.load(std::memory_order_acquire);
            reading = header_->readingSlot.load(std::memory_order_acquire);
            if (header_->consumed.load(std::memory_order_acquire) == consumed) {
                break;
            }
        }

        // Which slot may be written.
        //
        // A slot is free only if the frame it holds is one the consumer has finished with. Every frame numbered
        // `consumed + 1` to `published` is either being read or waiting to be read, so its slot is off limits. With
        // three slots that range is at most two wide, which is why the ring has three.
        //
        // Skipping only `newest` and `reading` was not enough, and the gap between them is what tore frames. The
        // consumer's `take()` reads `published` and then writes `readingSlot`; between those two statements the
        // producer can publish a newer frame and pick a slot. If it picks the one the consumer has just taken, it
        // writes pixels the consumer is reading — and the sequence check in `take()` does not save it, because that
        // check happens before the pixels are handed out.
        const uint32_t newest = published == 0 ? UINT32_MAX : static_cast<uint32_t>(published % header_->slotCount);
        int32_t free = -1;
        for (uint32_t attempt = 0; attempt < header_->slotCount; ++attempt) {
            const uint32_t candidate = static_cast<uint32_t>((published + 1 + attempt) % header_->slotCount);
            if (candidate == newest || static_cast<int32_t>(candidate) == reading) {
                continue;
            }
            bool holdsUnread = false;
            for (uint64_t frame = consumed + 1; frame <= published; ++frame) {
                if (static_cast<uint32_t>(frame % header_->slotCount) == candidate) {
                    holdsUnread = true;
                    break;
                }
            }
            if (!holdsUnread) {
                free = static_cast<int32_t>(candidate);
                break;
            }
        }
        if (free < 0) {
            // Every slot is in use, and the producer must still make progress: nothing tells the writer when a reader
            // that is inside a frame will finish, so waiting would stop the capture outright. The frame the consumer
            // has *not* taken yet is given up on instead — that slot is overwritten and that frame is never seen. The
            // one it is reading right now is never touched, which is the whole point.
            //
            // This is the same rule the app's mailbox follows: a slow consumer costs frames, never freshness, and
            // never the frame it is in the middle of reading.
            const uint32_t oldestUnread = static_cast<uint32_t>((consumed + 1) % header_->slotCount);
            const uint32_t next = static_cast<uint32_t>((published + 1) % header_->slotCount);
            // Whichever of the two candidates is not the slot being read. If both are — which would mean the ring is
            // smaller than two frames, a configuration format() refuses — the frame is refused rather than written
            // over the one in use.
            if (oldestUnread != static_cast<uint32_t>(reading) && oldestUnread != newest) {
                free = static_cast<int32_t>(oldestUnread);
            } else if (next != static_cast<uint32_t>(reading)) {
                free = static_cast<int32_t>(next);
            } else {
                header_->dropped.fetch_add(1, std::memory_order_relaxed);
                return nullptr;   // the only free-looking slot is the one being read: refuse rather than tear it
            }
            header_->dropped.fetch_add(1, std::memory_order_relaxed);
        }
        const uint32_t chosen = static_cast<uint32_t>(free);
        if (published > 0 && published - consumed >= header_->slotCount) {
            header_->dropped.fetch_add(1, std::memory_order_relaxed);
        }
        slot_ = chosen;
        sequence_ = published + 1;
        // Claim the slot for writing, then check the reader did not claim it in the meantime.
        //
        // The selection above read `readingSlot` and chose a slot it was not. Between that read and this store the
        // reader can claim that very slot — its `take()` sets `readingSlot` before validating — and then both sides
        // own it. Storing `writingSlot` first and reading `readingSlot` back settles the argument: whichever of the
        // two stores the other observes, the loser backs off. A reader that sees `writingSlot == this` gives the slot
        // back; a writer that sees `readingSlot == this` picks another slot. Only one of them can be last.
        header_->writingSlot.store(static_cast<int32_t>(slot_), std::memory_order_release);
        if (header_->readingSlot.load(std::memory_order_acquire) == static_cast<int32_t>(slot_)) {
            // The reader got there first. This frame is dropped rather than fought over: it is one update, and the
            // alternative is writing over pixels the reader is copying.
            header_->writingSlot.store(RingHeader::kNoSlot, std::memory_order_release);
            header_->dropped.fetch_add(1, std::memory_order_relaxed);
            return nullptr;
        }
        RingSlotHeader* slotHeader = slotHeaderAt(slot_);
        slotHeader->sequence = 0;   // a half-written frame must never look complete
        slotHeader->captureNs = captureNs;
        slotHeader->side = header_->side;
        pendingNs_ = captureNs;
        return pixelAt(slot_);
    }

    /// Marks the frame from [beginFrame] complete. Only after the pixels are written.
    void publish() { publish(pendingNs_); }

    /**
     * The same, for a producer that only learns when the picture was taken after it has it.
     *
     * A producer that reads the display straight into the slot cannot pass the stamp to [beginFrame], because the
     * stamp is taken as the last byte arrives. It names the frame with a placeholder and supplies the real time here.
     */
    void publish(int64_t captureNs) {
        if (header_ == nullptr) {
            return;
        }
        RingSlotHeader* slotHeader = slotHeaderAt(slot_);
        slotHeader->sequence = sequence_;
        slotHeader->captureNs = captureNs;
        header_->captureNs.store(captureNs, std::memory_order_relaxed);
        // Release: everything written above is visible to a consumer that reads `published`.
        header_->published.store(sequence_, std::memory_order_release);
        // Cleared last. A consumer that has already claimed this slot re-checks it before handing the pixels out, so
        // the frame only becomes readable once this store lands.
        header_->writingSlot.store(RingHeader::kNoSlot, std::memory_order_release);
    }

    /// Records how long the newest frame's pixels took to obtain. See [RingHeader::grabNs].
    void setGrabNs(int64_t ns) {
        if (header_ != nullptr) {
            header_->grabNs.store(ns, std::memory_order_relaxed);
        }
    }

    uint64_t publishedCount() const {
        return header_ != nullptr ? header_->published.load(std::memory_order_relaxed) : 0;
    }

    /// Frames this writer replaced before the reader reached them.
    uint64_t droppedCount() const {
        return header_ != nullptr ? header_->dropped.load(std::memory_order_relaxed) : 0;
    }

private:
    static size_t slotStride(int side) {
        return sizeof(RingSlotHeader) + static_cast<size_t>(side) * static_cast<size_t>(side) * 4;
    }

    RingSlotHeader* slotHeaderAt(uint32_t index) const {
        return reinterpret_cast<RingSlotHeader*>(data_ + static_cast<size_t>(index) * header_->slotStride);
    }

    uint8_t* pixelAt(uint32_t index) const {
        return data_ + static_cast<size_t>(index) * header_->slotStride + sizeof(RingSlotHeader);
    }

    RingHeader* header_ = nullptr;
    uint8_t* data_ = nullptr;
    uint32_t slot_ = 0;
    uint64_t sequence_ = 0;
    int64_t pendingNs_ = 0;
};

/**
 * The consumer's half: waits for a frame the writer has finished, hands out its pixels, releases it.
 *
 * Not thread safe: one consumer process, one thread.
 */
class RingReader {
public:
    /// Attaches to a ring the writer has formatted. False while the writer has not put its magic down yet.
    bool attach(void* mapping, size_t bytes) {
        if (mapping == nullptr || bytes < sizeof(RingHeader)) {
            return false;
        }
        header_ = static_cast<RingHeader*>(mapping);
        if (header_->magic != RingHeader::kMagic || header_->version != RingHeader::kVersion ||
            header_->slotCount < 2 || header_->side == 0) {
            header_ = nullptr;
            return false;
        }
        const size_t stride = sizeof(RingSlotHeader) + static_cast<size_t>(header_->side) * header_->side * 4;
        if (stride != header_->slotStride ||
            bytes < sizeof(RingHeader) + stride * static_cast<size_t>(header_->slotCount)) {
            header_ = nullptr;
            return false;
        }
        data_ = static_cast<uint8_t*>(mapping) + sizeof(RingHeader);
        return true;
    }

    bool attached() const { return header_ != nullptr; }

    /// Pixels per side of every frame in this ring.
    int side() const { return header_ != nullptr ? static_cast<int>(header_->side) : 0; }

    /**
     * The newest frame the writer has published, or null when there is none newer than the last one taken.
     * The caller must pass the result to [release] before taking another.
     */
    const uint8_t* take(int64_t* captureNs) {
        if (header_ == nullptr) {
            return nullptr;
        }
        const uint64_t published = header_->published.load(std::memory_order_acquire);
        if (published == 0 || published == taken_) {
            return nullptr;
        }
        const uint32_t index = static_cast<uint32_t>(published % header_->slotCount);
        // Claim the slot *before* looking at it, not after.
        //
        // The other order leaves a window: the writer reads `readingSlot`, finds it empty, and is free to pick this
        // slot while this thread is still deciding whether the frame is complete. Claiming first closes the window —
        // from the moment the index is known, the writer will not touch it — and a claim that turns out to be for a
        // frame the writer moved on from is simply released again below.
        header_->readingSlot.store(static_cast<int32_t>(index), std::memory_order_release);
        const RingSlotHeader* slotHeader = reinterpret_cast<const RingSlotHeader*>(
            data_ + static_cast<size_t>(index) * header_->slotStride);
        // Two things have to hold, and the sequence alone is not enough.
        //
        // `sequence == published` says the slot holds the frame that was published. `writingSlot` says the writer is
        // not inside this slot right now — it is set when a slot is picked and cleared only after the frame is
        // published. Checking the sequence alone left a window: the writer could have picked this slot for a newer
        // frame, written the pixels, and be part-way through publishing, with the sequence already correct.
        if (slotHeader->sequence != published ||
            header_->writingSlot.load(std::memory_order_acquire) == static_cast<int32_t>(index)) {
            // The writer moved on, or is still inside. Give the slot back and try again next frame.
            header_->readingSlot.store(RingHeader::kNoSlot, std::memory_order_release);
            return nullptr;
        }
        taken_ = published;
        index_ = index;
        if (captureNs != nullptr) {
            *captureNs = slotHeader->captureNs;
        }
        return data_ + static_cast<size_t>(index) * header_->slotStride + sizeof(RingSlotHeader);
    }

    /// Says the frame from [take] has been copied out, so the writer may reuse its slot.
    void release() {
        if (header_ == nullptr || taken_ == 0) {
            return;
        }
        // `consumed` first, then `readingSlot`. The other order is a race, and it is the one that kept tearing frames
        // even after the writer learned to avoid every frame between `consumed` and `published`:
        //
        //   reader: readingSlot = -1        (slot looks free to the writer)
        //   writer: reads consumed, still the old value -> thinks this slot holds an unread frame? No — it reads
        //           `readingSlot == -1` and `consumed` unchanged, so the frame it thinks is unread is the *previous*
        //           one, and this slot is free. It starts writing.
        //   reader: consumed = taken_       (too late; the pixels are already being overwritten)
        //
        // With `consumed` first, the writer that sees `readingSlot == -1` also sees `consumed == taken_`, so the slot
        // it just released is correctly treated as free only after the release is complete. The `readingSlot` clear
        // is then belt and braces: it says "nothing is being read", which stops the writer picking a slot that the
        // reader is between taking and releasing.
        header_->consumed.store(taken_, std::memory_order_release);
        header_->readingSlot.store(RingHeader::kNoSlot, std::memory_order_release);
    }

    /// Frames the writer replaced before this reader reached them.
    uint64_t droppedCount() const {
        return header_ != nullptr ? header_->dropped.load(std::memory_order_relaxed) : 0;
    }

    /// Where the writer crops its square from, in display pixels, and how big that display is.
    int regionX() const { return header_ != nullptr ? header_->regionX : 0; }
    int regionY() const { return header_ != nullptr ? header_->regionY : 0; }
    int displayWidth() const { return header_ != nullptr ? header_->displayWidth : 0; }
    int displayHeight() const { return header_ != nullptr ? header_->displayHeight : 0; }

private:
    RingHeader* header_ = nullptr;
    uint8_t* data_ = nullptr;
    uint64_t taken_ = 0;
    uint32_t index_ = 0;
};

}  // namespace aimbuddy

#endif  // AIMBUDDY_CAPTURE_FRAME_RING_H
