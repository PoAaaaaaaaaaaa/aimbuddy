#include "root_capture_client.h"

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstring>
#include <thread>

namespace aimbuddy {

RootCaptureClient::Outcome RootCaptureClient::prepare(const std::string& path, int side, int slots) {
    stop();
    Outcome outcome;
    outcome.ringPath = path;
    if (path.empty() || side <= 0 || slots < 2) {
        outcome.reason = "The capture ring needs a path and a side";
        return outcome;
    }

    mappingBytes_ = RingWriter::bytesFor(slots, side);
    // O_TRUNC: a file left by an earlier run holds a ring nobody is writing now, and a helper that crashed mid-frame
    // could leave a slot that looks complete. Starting from a known-empty file removes both.
    fd_ = ::open(path.c_str(), O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd_ < 0) {
        outcome.reason = "Could not create the capture ring at " + path + ": " + std::strerror(errno);
        fd_ = -1;
        return outcome;
    }
    if (::ftruncate(fd_, static_cast<off_t>(mappingBytes_)) != 0) {
        outcome.reason = std::string("Could not size the capture ring: ") + std::strerror(errno);
        stop();
        return outcome;
    }
    mapping_ = ::mmap(nullptr, mappingBytes_, PROT_READ | PROT_WRITE, MAP_SHARED, fd_, 0);
    if (mapping_ == MAP_FAILED) {
        mapping_ = nullptr;
        outcome.reason = std::string("Could not map the capture ring: ") + std::strerror(errno);
        stop();
        return outcome;
    }

    side_ = side;
    outcome.ready = true;
    outcome.side = side;
    return outcome;
}

bool RootCaptureClient::readHeader() {
    if (mapping_ == nullptr) {
        return false;
    }
    const auto* header = static_cast<const RingHeader*>(mapping_);
    if (header->magic != RingHeader::kMagic || header->version != RingHeader::kVersion || header->side == 0 ||
        header->slotCount < 2) {
        return false;
    }
    side_ = static_cast<int>(header->side);
    regionX_ = header->regionX;
    regionY_ = header->regionY;
    displayWidth_ = header->displayWidth;
    displayHeight_ = header->displayHeight;
    return true;
}

bool RootCaptureClient::awaitFormatted(int timeoutMs) {
    if (mapping_ == nullptr) {
        return false;
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (std::chrono::steady_clock::now() < deadline) {
        if (readHeader()) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return readHeader();
}

void RootCaptureClient::start() {
    if (mapping_ == nullptr || running_.load(std::memory_order_acquire)) {
        return;
    }
    if (!readHeader()) {
        // The helper has not formatted the ring yet; there is nothing to read and no size to trust.
        return;
    }
    stopRequested_.store(false, std::memory_order_release);
    running_.store(true, std::memory_order_release);
    worker_ = std::thread([this] { copyLoop(); });
}

void RootCaptureClient::copyLoop() {
    RingReader reader;
    if (!reader.attach(mapping_, mappingBytes_)) {
        running_.store(false, std::memory_order_release);
        return;
    }
    while (!stopRequested_.load(std::memory_order_acquire)) {
        int64_t captureNs = 0;
        const uint8_t* pixels = reader.take(&captureNs);
        if (pixels == nullptr) {
            // Nothing new yet. The ring lives in shared memory, so its sequence number is the only signal either
            // process can give the other — a condition variable cannot cross the boundary, and a futex would need a
            // second mapping both sides agreed on. What is left is a poll, and how long it waits is the whole of the
            // added latency: at a millisecond, a frame that arrives just after the last check waits almost a whole
            // one, on top of the time the helper took to produce it. A hundred microseconds costs a little CPU on a
            // core that is otherwise idle and takes that wait down by an order of magnitude.
            std::this_thread::sleep_for(std::chrono::microseconds(150));
            continue;
        }
        if (sink_) {
            sink_(pixels, side_, captureNs);
        }
        taken_.fetch_add(1, std::memory_order_relaxed);
        dropped_.store(reader.droppedCount(), std::memory_order_relaxed);
        reader.release();
    }
    running_.store(false, std::memory_order_release);
}

float RootCaptureClient::grabMs() const {
    if (mapping_ == nullptr) {
        return 0.0f;
    }
    const auto* header = static_cast<const RingHeader*>(mapping_);
    if (header->magic != RingHeader::kMagic) {
        return 0.0f;
    }
    return static_cast<float>(header->grabNs.load(std::memory_order_relaxed)) * 1e-6f;
}

void RootCaptureClient::stop() {
    stopRequested_.store(true, std::memory_order_release);
    if (worker_.joinable()) {
        worker_.join();
    }
    running_.store(false, std::memory_order_release);
    if (mapping_ != nullptr) {
        ::munmap(mapping_, mappingBytes_);
        mapping_ = nullptr;
    }
    mappingBytes_ = 0;
    if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
    }
    side_ = 0;
    regionX_ = 0;
    regionY_ = 0;
    displayWidth_ = 0;
    displayHeight_ = 0;
}

}  // namespace aimbuddy
