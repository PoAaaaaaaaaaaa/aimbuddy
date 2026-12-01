#include <fcntl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "capture/screen_source.h"
#include "test_harness.h"

using namespace aimbuddy;

// `screencap` writes a header of three or four 32-bit words and then the pixels. The third word is the pixel format,
// and it is not always RGBA: RGBX_8888 and BGRA_8888 also occur, and all three are four bytes per pixel, so the size
// check that decides the header length cannot tell them apart. Ignoring the format means feeding the detector a
// picture whose red and blue are swapped — which looks exactly like "the model did not load", because the network
// runs, finds nothing, and has nothing to say about why.
//
// These tests stand a program in for `screencap` and check that the pixels come out as RGBA whichever format the
// header names.

namespace {

/// Writes an executable stand-in for `screencap` that prints the given header and pixel bytes.
std::string makeStandIn(const char* tag, const std::vector<uint8_t>& bytes) {
    char path[256];
    std::snprintf(path, sizeof(path), "/tmp/aimbuddy-screencap-%s-%d", tag, static_cast<int>(::getpid()));
    const std::string dataPath = std::string(path) + ".data";
    FILE* data = std::fopen(dataPath.c_str(), "wb");
    if (data == nullptr) {
        return "";
    }
    std::fwrite(bytes.data(), 1, bytes.size(), data);
    std::fclose(data);

    FILE* script = std::fopen(path, "w");
    if (script == nullptr) {
        return "";
    }
    std::fprintf(script, "#!/bin/sh\ncat '%s'\n", dataPath.c_str());
    std::fclose(script);
    ::chmod(path, 0700);
    return path;
}

/// A raw picture: width, height, format, then tightly packed pixels.
std::vector<uint8_t> rawPicture(uint32_t width, uint32_t height, uint32_t format, bool withDataspace,
                                const std::vector<uint8_t>& pixels) {
    std::vector<uint8_t> bytes;
    auto appendWord = [&bytes](uint32_t word) {
        const auto* p = reinterpret_cast<const uint8_t*>(&word);
        bytes.insert(bytes.end(), p, p + sizeof(word));
    };
    appendWord(width);
    appendWord(height);
    appendWord(format);
    if (withDataspace) {
        appendWord(0u);   // a dataspace value; the parser does not read it, only the length matters
    }
    bytes.insert(bytes.end(), pixels.begin(), pixels.end());
    return bytes;
}

/// Opens a source against a stand-in program, reads one frame, and closes it.
bool readFrame(const std::string& program, std::vector<uint8_t>* frame, std::string* reason) {
    ScreenSource* source = ScreenSource::openWithScreencap(program, reason);
    if (source == nullptr) {
        return false;
    }
    frame->assign(static_cast<size_t>(source->width()) * static_cast<size_t>(source->height()) * 4, 0);
    int64_t stamp = 0;
    const bool ok = source->grab(frame->data(), &stamp);
    delete source;
    return ok;
}

}  // namespace

TEST(screencap_rgba_is_passed_through_unchanged) {
    // The ordinary case: the header names RGBA_8888 and the bytes are already what the detector wants.
    const uint32_t width = 2;
    const uint32_t height = 2;
    std::vector<uint8_t> pixels;
    for (int i = 0; i < 4; ++i) {
        pixels.push_back(static_cast<uint8_t>(10 + i));   // R
        pixels.push_back(static_cast<uint8_t>(20 + i));   // G
        pixels.push_back(static_cast<uint8_t>(30 + i));   // B
        pixels.push_back(0xFF);                           // A
    }
    const std::string program = makeStandIn("rgba", rawPicture(width, height, 1u, true, pixels));
    CHECK(!program.empty());
    if (program.empty()) {
        return;
    }
    std::vector<uint8_t> frame;
    std::string reason;
    CHECK(readFrame(program, &frame, &reason));
    CHECK(frame.size() == pixels.size());
    CHECK(frame == pixels);
    ::unlink(program.c_str());
    ::unlink((program + ".data").c_str());
}

TEST(screencap_bgra_is_swapped_to_rgba) {
    // BGRA carries blue where RGBA has red. Left alone, every detection the model makes is computed from a picture
    // with red and blue exchanged, and a model trained on ordinary colours finds nobody.
    const uint32_t width = 2;
    const uint32_t height = 2;
    std::vector<uint8_t> pixels;
    for (int i = 0; i < 4; ++i) {
        pixels.push_back(static_cast<uint8_t>(200 + i));   // B
        pixels.push_back(static_cast<uint8_t>(100 + i));   // G
        pixels.push_back(static_cast<uint8_t>(50 + i));    // R
        pixels.push_back(0xFF);                            // A
    }
    const std::string program = makeStandIn("bgra", rawPicture(width, height, 5u, true, pixels));
    CHECK(!program.empty());
    if (program.empty()) {
        return;
    }
    std::vector<uint8_t> frame;
    std::string reason;
    CHECK(readFrame(program, &frame, &reason));
    CHECK(frame.size() == pixels.size());
    for (size_t i = 0; i < 4; ++i) {
        CHECK(frame[i * 4 + 0] == static_cast<uint8_t>(50 + i));    // red came from the third source byte
        CHECK(frame[i * 4 + 1] == static_cast<uint8_t>(100 + i));   // green is unchanged
        CHECK(frame[i * 4 + 2] == static_cast<uint8_t>(200 + i));   // blue came from the first
        CHECK(frame[i * 4 + 3] == 0xFF);
    }
    ::unlink(program.c_str());
    ::unlink((program + ".data").c_str());
}

TEST(screencap_rgbx_is_swapped_and_made_opaque) {
    // RGBX's fourth byte is padding, not alpha. A transparent value there would make the whole picture black once
    // the detector's alpha handling runs, so it is set opaque rather than copied.
    const uint32_t width = 2;
    const uint32_t height = 2;
    std::vector<uint8_t> pixels;
    for (int i = 0; i < 4; ++i) {
        pixels.push_back(static_cast<uint8_t>(70 + i));    // B
        pixels.push_back(static_cast<uint8_t>(80 + i));    // G
        pixels.push_back(static_cast<uint8_t>(90 + i));    // R
        pixels.push_back(0x00);                            // padding, not alpha
    }
    const std::string program = makeStandIn("rgbx", rawPicture(width, height, 2u, true, pixels));
    CHECK(!program.empty());
    if (program.empty()) {
        return;
    }
    std::vector<uint8_t> frame;
    std::string reason;
    CHECK(readFrame(program, &frame, &reason));
    for (size_t i = 0; i < 4; ++i) {
        CHECK(frame[i * 4 + 0] == static_cast<uint8_t>(90 + i));
        CHECK(frame[i * 4 + 1] == static_cast<uint8_t>(80 + i));
        CHECK(frame[i * 4 + 2] == static_cast<uint8_t>(70 + i));
        CHECK(frame[i * 4 + 3] == 0xFF);
    }
    ::unlink(program.c_str());
    ::unlink((program + ".data").c_str());
}

TEST(screencap_header_without_a_dataspace_is_read) {
    // Android 12 and earlier write three words; 13 and later write four. The length is what decides, so both work.
    const uint32_t width = 2;
    const uint32_t height = 2;
    std::vector<uint8_t> pixels(static_cast<size_t>(width) * height * 4, 0x11);
    const std::string program = makeStandIn("short", rawPicture(width, height, 1u, false, pixels));
    CHECK(!program.empty());
    if (program.empty()) {
        return;
    }
    std::vector<uint8_t> frame;
    std::string reason;
    CHECK(readFrame(program, &frame, &reason));
    CHECK(frame.size() == pixels.size());
    CHECK(frame == pixels);
    ::unlink(program.c_str());
    ::unlink((program + ".data").c_str());
}

TEST(screencap_a_truncated_picture_is_refused) {
    // A short read must be a failure, not a frame with the tail left as whatever was in the buffer.
    // Two bytes short, not four: a 16-byte header with four bytes missing reads as a 12-byte header with a complete
    // picture, which is a legitimate Android 12 frame and must be accepted. Two bytes short fits neither layout.
    const uint32_t width = 4;
    const uint32_t height = 4;
    std::vector<uint8_t> pixels(static_cast<size_t>(width) * height * 4 - 2, 0x22);
    const std::string program = makeStandIn("short-read", rawPicture(width, height, 1u, true, pixels));
    CHECK(!program.empty());
    if (program.empty()) {
        return;
    }
    std::vector<uint8_t> frame;
    std::string reason;
    CHECK(!readFrame(program, &frame, &reason));
    CHECK(!reason.empty());
    ::unlink(program.c_str());
    ::unlink((program + ".data").c_str());
}
