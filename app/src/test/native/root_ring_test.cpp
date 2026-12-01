#include <fcntl.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "capture/frame_ring.h"
#include "test_harness.h"

using namespace aimbuddy;

// The root capture route shares its frames through a file, not through a socket. The socket version was removed
// because SELinux forbids an app from connecting to the su domain, so the handshake never happened on a real phone;
// these tests cover what replaced it, and they do it with two real processes, because that is the only way the
// question "does one process see what the other wrote" has a real answer.

namespace {

/// A file path in the temporary directory, unique per test and removed by the caller.
std::string uniquePath(const char* tag) {
    char buffer[256];
    std::snprintf(buffer, sizeof(buffer), "/tmp/aimbuddy-ring-%s-%d", tag, static_cast<int>(::getpid()));
    return buffer;
}

}  // namespace

TEST(root_ring_file_carries_a_frame_between_two_processes) {
    // The child formats the ring and writes a frame; the parent maps the same file and reads it. This is the shape
    // of the real route: the app makes the file, the helper fills it, the app reads it.
    const std::string path = uniquePath("share");
    const int side = 48;
    const int slots = 3;
    const size_t bytes = RingWriter::bytesFor(slots, side);

    const int fd = ::open(path.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0600);
    CHECK(fd >= 0);
    if (fd < 0) {
        return;
    }
    CHECK(::ftruncate(fd, static_cast<off_t>(bytes)) == 0);

    const pid_t child = ::fork();
    CHECK(child >= 0);
    if (child == 0) {
        // The helper's side: map the file the app made, format the ring, publish one frame.
        void* mapping = ::mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (mapping == MAP_FAILED) {
            ::_exit(10);
        }
        RingWriter writer;
        if (!writer.format(mapping, bytes, slots, side, 11, 13, 1080, 2400)) {
            ::_exit(11);
        }
        uint8_t* frame = writer.beginFrame(4242);
        if (frame == nullptr) {
            ::_exit(12);
        }
        std::memset(frame, 0x5A, static_cast<size_t>(side) * side * 4);
        writer.publish();
        ::sleep(1);   // hold the mapping so the parent can read what was written
        ::munmap(mapping, bytes);
        ::_exit(0);
    }

    // The app's side: wait for the helper to format the ring, then read the frame out of it.
    void* mapping = ::mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    CHECK(mapping != MAP_FAILED);
    if (mapping != MAP_FAILED) {
        RingReader reader;
        bool attached = false;
        for (int attempt = 0; attempt < 500 && !attached; ++attempt) {
            attached = reader.attach(mapping, bytes);
            if (!attached) {
                ::usleep(2000);
            }
        }
        CHECK(attached);
        if (attached) {
            CHECK(reader.side() == side);
            CHECK(reader.regionX() == 11);
            CHECK(reader.regionY() == 13);
            CHECK(reader.displayWidth() == 1080);
            CHECK(reader.displayHeight() == 2400);
            int64_t stamp = 0;
            const uint8_t* frame = nullptr;
            for (int attempt = 0; attempt < 500 && frame == nullptr; ++attempt) {
                frame = reader.take(&stamp);
                if (frame == nullptr) {
                    ::usleep(2000);
                }
            }
            CHECK(frame != nullptr);
            CHECK(stamp == 4242);
            CHECK(frame != nullptr && frame[0] == 0x5A);
            if (frame != nullptr) {
                reader.release();
            }
        }
        ::munmap(mapping, bytes);
    }

    int status = 0;
    ::waitpid(child, &status, 0);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    ::close(fd);
    ::unlink(path.c_str());
}

TEST(root_ring_file_too_small_is_refused_rather_than_overrun) {
    // The helper must not write past the file the app made: a square that does not fit is a failed start, not a
    // corrupt mapping.
    const std::string path = uniquePath("small");
    const int side = 64;
    const size_t needed = RingWriter::bytesFor(3, side);
    const int fd = ::open(path.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0600);
    CHECK(fd >= 0);
    if (fd < 0) {
        return;
    }
    CHECK(::ftruncate(fd, static_cast<off_t>(needed - 1)) == 0);   // one byte short
    void* mapping = ::mmap(nullptr, needed - 1, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    CHECK(mapping != MAP_FAILED);
    if (mapping != MAP_FAILED) {
        RingWriter writer;
        CHECK(!writer.format(mapping, needed - 1, 3, side, 0, 0, side, side));
        ::munmap(mapping, needed - 1);
    }
    ::close(fd);
    ::unlink(path.c_str());
}

TEST(root_ring_unformatted_file_reads_as_no_ring) {
    // A file that has been created and sized but not yet formatted by the helper must read as "not ready", so the
    // app waits instead of trusting an empty header.
    const std::string path = uniquePath("empty");
    const int side = 32;
    const size_t bytes = RingWriter::bytesFor(3, side);
    const int fd = ::open(path.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0600);
    CHECK(fd >= 0);
    if (fd < 0) {
        return;
    }
    CHECK(::ftruncate(fd, static_cast<off_t>(bytes)) == 0);
    void* mapping = ::mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    CHECK(mapping != MAP_FAILED);
    if (mapping != MAP_FAILED) {
        RingReader reader;
        CHECK(!reader.attach(mapping, bytes));
        ::munmap(mapping, bytes);
    }
    ::close(fd);
    ::unlink(path.c_str());
}
