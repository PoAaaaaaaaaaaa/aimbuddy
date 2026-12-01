#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <thread>
#include <vector>

#include "capture/frame_ring.h"
#include "test_harness.h"

using aimbuddy::RingReader;
using aimbuddy::RingWriter;

namespace {

/// A mapping of `slots` slots of `side` pixels, as the helper would create it.
struct Ring {
    explicit Ring(int slots, int side)
        : bytes(RingWriter::bytesFor(slots, side)), memory(bytes, 0xAB), side(side), slots(slots) {}

    bool format() { return writer.format(memory.data(), memory.size(), slots, side); }

    std::vector<uint8_t> bytes_vec() const { return memory; }

    size_t bytes;
    std::vector<uint8_t> memory;
    int side;
    int slots;
    RingWriter writer;
};

}  // namespace

TEST(ring_refuses_a_mapping_that_is_too_small) {
    std::vector<uint8_t> tiny(64, 0);
    RingWriter writer;
    CHECK(!writer.format(tiny.data(), tiny.size(), 3, 384));
}

TEST(ring_reader_refuses_an_unformatted_mapping) {
    std::vector<uint8_t> memory(RingWriter::bytesFor(3, 32), 0);
    RingReader reader;
    CHECK(!reader.attach(memory.data(), memory.size()));
}

TEST(ring_hands_a_published_frame_to_the_reader) {
    Ring ring(3, 32);
    CHECK(ring.format());
    RingReader reader;
    CHECK(reader.attach(ring.memory.data(), ring.memory.size()));

    int64_t stamp = 0;
    CHECK(reader.take(&stamp) == nullptr);   // nothing published yet

    uint8_t* slot = ring.writer.beginFrame(4242);
    CHECK(slot != nullptr);
    std::memset(slot, 0x5A, static_cast<size_t>(32) * 32 * 4);
    ring.writer.publish();

    const uint8_t* frame = reader.take(&stamp);
    CHECK(frame != nullptr);
    CHECK(stamp == 4242);
    CHECK(frame[0] == 0x5A);
    CHECK(frame[static_cast<size_t>(32) * 32 * 4 - 1] == 0x5A);
    reader.release();
}

TEST(ring_keeps_only_the_newest_frame) {
    Ring ring(3, 32);
    CHECK(ring.format());
    RingReader reader;
    CHECK(reader.attach(ring.memory.data(), ring.memory.size()));

    for (int i = 0; i < 5; ++i) {
        uint8_t* slot = ring.writer.beginFrame(1000 + i);
        std::memset(slot, static_cast<uint8_t>(0x20 + i), static_cast<size_t>(32) * 32 * 4);
        ring.writer.publish();
    }
    CHECK(ring.writer.publishedCount() == 5);

    int64_t stamp = 0;
    const uint8_t* frame = reader.take(&stamp);
    CHECK(frame != nullptr);
    CHECK(stamp == 1004);                    // the last one written
    CHECK(frame[0] == 0x24);                 // and its pixels, not an earlier frame's
    reader.release();
    CHECK(reader.take(&stamp) == nullptr);   // and nothing older behind it
}

TEST(ring_never_hands_out_a_half_written_frame) {
    Ring ring(3, 32);
    CHECK(ring.format());
    RingReader reader;
    CHECK(reader.attach(ring.memory.data(), ring.memory.size()));

    // beginFrame alone, with no publish, must leave the reader with nothing new.
    ring.writer.beginFrame(7777);
    int64_t stamp = 0;
    CHECK(reader.take(&stamp) == nullptr);
}

TEST(ring_carries_the_region_the_writer_cropped) {
    std::vector<uint8_t> memory(RingWriter::bytesFor(3, 32), 0);
    RingWriter writer;
    // The helper records where its square came from, so the app maps a box back with the same numbers.
    CHECK(writer.format(memory.data(), memory.size(), 3, 32, /*regionX=*/16, /*regionY=*/12,
                        /*displayWidth=*/64, /*displayHeight=*/48));

    RingReader reader;
    CHECK(reader.attach(memory.data(), memory.size()));
    CHECK(reader.regionX() == 16);
    CHECK(reader.regionY() == 12);
    CHECK(reader.displayWidth() == 64);
    CHECK(reader.displayHeight() == 48);
    CHECK(reader.side() == 32);
}

TEST(ring_adopt_keeps_the_header_it_finds) {
    // The helper formats the header, sends the descriptor, and only then starts writing. Taking the mapping over
    // must not reset what the app has already been told.
    std::vector<uint8_t> memory(RingWriter::bytesFor(3, 32), 0);
    RingWriter formatter;
    CHECK(formatter.format(memory.data(), memory.size(), 3, 32, 5, 6, 100, 200));

    RingWriter adopter;
    CHECK(adopter.adopt(memory.data(), memory.size()));
    RingReader reader;
    CHECK(reader.attach(memory.data(), memory.size()));
    CHECK(reader.regionX() == 5);
    CHECK(reader.regionY() == 6);
    CHECK(reader.displayWidth() == 100);
    CHECK(reader.displayHeight() == 200);

    uint8_t* slot = adopter.beginFrame(11);
    CHECK(slot != nullptr);
    adopter.publish();
    int64_t stamp = 0;
    CHECK(reader.take(&stamp) != nullptr);
    CHECK(stamp == 11);
    reader.release();
}

TEST(ring_never_tears_a_frame_between_two_threads) {
    // Every byte of a frame carries its sequence number's low byte, so a frame that mixes two writes shows it.
    const int side = 64;
    std::vector<uint8_t> memory(RingWriter::bytesFor(3, side), 0);
    RingWriter writer;
    RingReader reader;
    CHECK(writer.format(memory.data(), memory.size(), 3, side));
    CHECK(reader.attach(memory.data(), memory.size()));

    std::atomic<bool> stop{false};
    std::atomic<int> seen{0};
    std::atomic<int> torn{0};
    std::thread consumer([&] {
        while (!stop.load(std::memory_order_acquire)) {
            int64_t stamp = 0;
            const uint8_t* frame = reader.take(&stamp);
            if (frame == nullptr) {
                std::this_thread::yield();
                continue;
            }
            const uint8_t want = static_cast<uint8_t>(stamp & 0xFF);
            bool uniform = true;
            for (size_t i = 0; i < static_cast<size_t>(side) * side * 4; i += 997) {
                if (frame[i] != want) {
                    uniform = false;
                    break;
                }
            }
            if (!uniform) {
                torn.fetch_add(1);
            }
            seen.fetch_add(1);
            reader.release();
        }
    });
    std::atomic<int> droppedByWriter{0};
    std::thread producer([&] {
        for (int i = 1; i <= 20000; ++i) {
            uint8_t* frame = writer.beginFrame(i);
            if (frame == nullptr) {
                // Every slot is still in use. The ring's contract is that the frame is dropped rather than written
                // over one the consumer is reading — that is what keeps a frame from tearing — so a busy ring is a
                // reason to skip this frame, not a failure.
                droppedByWriter.fetch_add(1, std::memory_order_relaxed);
                std::this_thread::yield();
                continue;
            }
            std::memset(frame, static_cast<uint8_t>(i & 0xFF), static_cast<size_t>(side) * side * 4);
            writer.publish();
        }
        stop.store(true, std::memory_order_release);
    });
    producer.join();
    consumer.join();

    CHECK(torn.load() == 0);
    CHECK(seen.load() > 0);
    // Dropping is allowed and expected on a ring this busy; tearing is not. Both counters are reported so a run that
    // dropped everything cannot pass by having nothing to check.
    std::printf("    (%d frames dropped by the writer, %d read, %d torn)\n", droppedByWriter.load(), seen.load(),
                torn.load());
    CHECK(seen.load() + droppedByWriter.load() > 0);
}
