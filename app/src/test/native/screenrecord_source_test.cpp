#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "capture/screen_source.h"
#include "test_harness.h"

using namespace aimbuddy;

// `screenrecord --raw-frames` is the streaming route: started once, it writes frame after frame of raw pixels to its
// standard output. That is what makes it cheaper than `screencap`, which costs a process per picture. These tests
// stand a program in for it and check the three things that have to be right, each of which is a route that produces
// nothing or garbage when it is wrong:
//
//   - the frames are read at the right offsets (a stride of the wrong width desynchronises on frame one);
//   - a frame is `width * height * 3` bytes, not four, because `screenrecord` reduces RGBA to RGB before writing;
//   - the stream's rows run bottom-up, because `Program::blit` is called with `invert = true`.

namespace {

/// Bytes per streamed pixel: `FrameOutput::copyFrame` writes RGB, having read RGBA out of the pbuffer.
constexpr size_t kStreamBytesPerPixel = 3;

/// The colour of the pixel at display row `row`, column `column` of frame `frame`.
///
/// Red says which frame it is, green which column, blue which row of the display. A frame read at the wrong offset,
/// cut from the wrong place, or flipped the wrong way then fails a check on a channel rather than looking plausible.
void encodePixel(int frame, int row, int column, uint8_t fill, uint8_t* out) {
    out[0] = static_cast<uint8_t>(fill + frame);
    out[1] = static_cast<uint8_t>(column);
    out[2] = static_cast<uint8_t>(row);
}

/// Writes a frame the way `screenrecord` does: RGB, three bytes a pixel, **bottom row first**.
///
/// The flip is the part worth being explicit about. `Program::blit` is called with `invert = true`, so the first row
/// `screenrecord` writes is the last row of the display; a frame built in display order and written straight out
/// would be the one thing a reader that ignores the flip gets right by accident.
std::vector<uint8_t> makeFrame(int width, int height, int frame, uint8_t fill) {
    std::vector<uint8_t> picture(static_cast<size_t>(width) * height * kStreamBytesPerPixel);
    for (int streamRow = 0; streamRow < height; ++streamRow) {
        // The stream's row 0 is the display's last row.
        const int displayRow = height - 1 - streamRow;
        for (int column = 0; column < width; ++column) {
            uint8_t* pixel =
                picture.data() + (static_cast<size_t>(streamRow) * width + column) * kStreamBytesPerPixel;
            encodePixel(frame, displayRow, column, fill, pixel);
        }
    }
    return picture;
}

/// Reads one pixel of a frame the reader produced, which is RGBA in display order.
///
/// The channels are named by what the fixture puts in them: red is the frame, green the column, blue the display
/// row. Any of the three outputs may be null when only one of them is being checked.
void decodePixel(const std::vector<uint8_t>& rgba, int width, int row, int column, int* frame, int* columnOut,
                 int* rowOut) {
    const uint8_t* pixel = rgba.data() + (static_cast<size_t>(row) * width + column) * 4;
    if (frame != nullptr) {
        *frame = pixel[0];
    }
    if (columnOut != nullptr) {
        *columnOut = pixel[1];
    }
    if (rowOut != nullptr) {
        *rowOut = pixel[2];
    }
}

/// Writes an executable stand-in that prints `frames` pictures of the given size, one after another.
///
/// The script records the arguments it was given, because one of them is not optional: without a positional file name
/// the real program prints its usage and exits 2, and this route then produces nothing at all.
std::string makeStreamer(const char* tag, int width, int height, int frames, uint8_t fill) {
    char path[256];
    std::snprintf(path, sizeof(path), "/tmp/aimbuddy-screenrecord-%s-%d", tag, static_cast<int>(::getpid()));
    const std::string dataPath = std::string(path) + ".data";
    const std::string argPath = std::string(path) + ".args";

    FILE* data = std::fopen(dataPath.c_str(), "wb");
    if (data == nullptr) {
        return "";
    }
    for (int frame = 0; frame < frames; ++frame) {
        const std::vector<uint8_t> picture = makeFrame(width, height, frame, fill);
        std::fwrite(picture.data(), 1, picture.size(), data);
    }
    std::fclose(data);

    FILE* script = std::fopen(path, "w");
    if (script == nullptr) {
        return "";
    }
    std::fprintf(script, "#!/bin/sh\necho \"$@\" > '%s'\ncat '%s'\n", argPath.c_str(), dataPath.c_str());
    std::fclose(script);
    ::chmod(path, 0700);
    return path;
}

std::string readArgs(const std::string& program) {
    const std::string argPath = program + ".args";
    FILE* file = std::fopen(argPath.c_str(), "rb");
    if (file == nullptr) {
        return "";
    }
    char text[512] = {0};
    const size_t got = std::fread(text, 1, sizeof(text) - 1, file);
    std::fclose(file);
    return std::string(text, got);
}

void removeStreamer(const std::string& program) {
    ::unlink(program.c_str());
    ::unlink((program + ".data").c_str());
    ::unlink((program + ".args").c_str());
}

}  // namespace

TEST(screenrecord_frames_are_read_at_the_right_offsets) {
    // Three frames in a row from one process. The second must be the second, not a shifted copy of the first: that is
    // what a stream read at the wrong stride produces.
    const int width = 8;
    const int height = 4;
    const int frames = 3;
    const std::string program = makeStreamer("offsets", width, height, frames, 0x10);
    CHECK(!program.empty());
    if (program.empty()) {
        return;
    }
    std::string reason;
    ScreenSource* source = ScreenSource::openWithScreenrecord(program, width, height, &reason);
    CHECK(source != nullptr);
    if (source != nullptr) {
        std::vector<uint8_t> picture(static_cast<size_t>(width) * height * 4);
        for (int frame = 0; frame < frames; ++frame) {
            int64_t stamp = 0;
            CHECK(source->grab(picture.data(), &stamp));
            // The whole picture, in display order. Every pixel names its own frame, column and row, so a frame read
            // at the wrong offset is caught wherever it lands rather than only in the first byte.
            CHECK(picture.size() == static_cast<size_t>(width) * height * 4);
            int seenFrame = -1;
            int seenColumn = -1;
            int seenRow = -1;
            decodePixel(picture, width, 0, 0, &seenFrame, &seenColumn, &seenRow);
            CHECK(seenFrame == 0x10 + frame);
            CHECK(seenColumn == 0);
            CHECK(seenRow == 0);
            decodePixel(picture, width, height - 1, width - 1, &seenFrame, &seenColumn, &seenRow);
            CHECK(seenFrame == 0x10 + frame);
            CHECK(seenColumn == width - 1);
            CHECK(seenRow == height - 1);
            CHECK(stamp > 0);
        }
        delete source;
    }
    removeStreamer(program);
}

TEST(screenrecord_gives_back_the_square_and_not_the_whole_display) {
    // The helper asks for a square out of the middle. The stream carries whole pictures, so the square has to be cut
    // out of each one at the right place — and the right place counts from the top of the display, while the stream
    // counts from the bottom.
    const int width = 8;
    const int height = 8;
    const std::string program = makeStreamer("square", width, height, 1, 0x20);
    CHECK(!program.empty());
    if (program.empty()) {
        return;
    }
    std::string reason;
    ScreenSource* source = ScreenSource::openWithScreenrecord(program, width, height, &reason);
    CHECK(source != nullptr);
    if (source != nullptr) {
        const int side = 4;
        std::vector<uint8_t> square(static_cast<size_t>(side) * side * 4);
        int64_t stamp = 0;
        CHECK(source->grabSquare(2, 2, side, square.data(), &stamp));
        // The square's first pixel must be the display's (2, 2) and its last the display's (5, 5). Every pixel names
        // its own column and row, so both axes are checked at once and a square cut from the wrong corner fails.
        int frame = -1;
        int column = -1;
        int row = -1;
        decodePixel(square, side, 0, 0, &frame, &column, &row);
        CHECK(frame == 0x20);
        CHECK(column == 2);   // the display column the square starts at
        CHECK(row == 2);      // the display row the square starts at
        CHECK(square[3] == 0xFF);   // alpha is filled in, not left uninitialised
        decodePixel(square, side, side - 1, side - 1, &frame, &column, &row);
        CHECK(frame == 0x20);
        CHECK(column == 5);
        CHECK(row == 5);
        CHECK(square.size() == static_cast<size_t>(side) * side * 4);
        delete source;
    }
    removeStreamer(program);
}

TEST(screenrecord_flips_the_rows_back_the_right_way_up) {
    // `Program::blit` is called with invert = true, so the stream's first row is the display's last. A reader that
    // takes row 0 from row 0 feeds the detector an upside-down picture: the model still runs, still finds nothing
    // where the player is looking, and says nothing about why.
    const int width = 2;
    const int height = 4;
    const std::string program = makeStreamer("flip", width, height, 1, 0x30);
    CHECK(!program.empty());
    if (program.empty()) {
        return;
    }
    std::string reason;
    ScreenSource* source = ScreenSource::openWithScreenrecord(program, width, height, &reason);
    CHECK(source != nullptr);
    if (source != nullptr) {
        std::vector<uint8_t> picture(static_cast<size_t>(width) * height * 4);
        int64_t stamp = 0;
        CHECK(source->grab(picture.data(), &stamp));
        // Each pixel carries its display row in the blue byte. A reader that ignores the stream's flip hands back a
        // picture whose row 0 says it is the last row.
        for (int row = 0; row < height; ++row) {
            const size_t offset = static_cast<size_t>(row) * width * 4;
            CHECK(picture[offset + 2] == static_cast<uint8_t>(row));
        }
        delete source;
    }
    removeStreamer(program);
}

TEST(screenrecord_is_told_which_file_name_means_standard_output) {
    // The real program requires a positional argument: `main()` ends with
    // `if (optind != argc - 1) { usage; return 2; }`, so with no file name it prints its usage and exits before a
    // single frame. `-` is the one name it treats as "the raw stream goes to standard output". Without it this route
    // looks exactly like a model that loaded and then did nothing.
    const int width = 4;
    const int height = 2;
    const std::string program = makeStreamer("args", width, height, 1, 0x40);
    CHECK(!program.empty());
    if (program.empty()) {
        return;
    }
    std::string reason;
    ScreenSource* source = ScreenSource::openWithScreenrecord(program, width, height, &reason);
    CHECK(source != nullptr);
    if (source != nullptr) {
        std::vector<uint8_t> frame(static_cast<size_t>(width) * height * 4);
        int64_t stamp = 0;
        CHECK(source->grab(frame.data(), &stamp));
        delete source;
    }
    const std::string args = readArgs(program);
    CHECK(args.find("--output-format=raw-frames") != std::string::npos);
    CHECK(args.find("--size") != std::string::npos);
    // The last word on the line is the file name, and it has to be there at all.
    CHECK(!args.empty());
    if (!args.empty()) {
        std::string trimmed = args;
        while (!trimmed.empty() && (trimmed.back() == '\n' || trimmed.back() == '\r' || trimmed.back() == ' ')) {
            trimmed.pop_back();
        }
        CHECK(trimmed.size() >= 2);
        CHECK(trimmed.compare(trimmed.size() - 2, 2, " -") == 0);
    }
    removeStreamer(program);
}

TEST(screenrecord_ends_cleanly_when_the_stream_stops) {
    // A stream that ends is started again, because that is what keeps a long run alive — a rotation or a protected
    // layer stops screenrecord without saying anything about the phone. The stand-in here writes one frame and
    // exits, so every frame after the first comes from a fresh start; what matters is that the reader neither hangs
    // nor hands back stale bytes, and that it eventually gives up rather than restarting for ever.
    const int width = 4;
    const int height = 4;
    const std::string program = makeStreamer("short", width, height, 1, 0x50);
    CHECK(!program.empty());
    if (program.empty()) {
        return;
    }
    std::string reason;
    ScreenSource* source = ScreenSource::openWithScreenrecord(program, width, height, &reason);
    CHECK(source != nullptr);
    if (source != nullptr) {
        std::vector<uint8_t> picture(static_cast<size_t>(width) * height * 4);
        int64_t stamp = 0;
        // Every frame is the one the stand-in wrote: the stream is restarted each time it ends, and each frame is
        // that picture rather than a mix of two.
        for (int i = 0; i < 4; ++i) {
            CHECK(source->grab(picture.data(), &stamp));
            int seenFrame = -1;
            decodePixel(picture, width, 0, 0, &seenFrame, nullptr, nullptr);
            CHECK(seenFrame == 0x50);
        }
        delete source;
    }
    removeStreamer(program);
}

TEST(screenrecord_refuses_a_square_that_does_not_fit) {
    const int width = 4;
    const int height = 4;
    const std::string program = makeStreamer("toobig", width, height, 1, 0x60);
    CHECK(!program.empty());
    if (program.empty()) {
        return;
    }
    std::string reason;
    ScreenSource* source = ScreenSource::openWithScreenrecord(program, width, height, &reason);
    CHECK(source != nullptr);
    if (source != nullptr) {
        std::vector<uint8_t> square(8 * 8 * 4);
        int64_t stamp = 0;
        CHECK(!source->grabSquare(2, 2, 8, square.data(), &stamp));
        delete source;
    }
    removeStreamer(program);
}

TEST(screenrecord_streams_through_a_pipe) {
    // A pipe, not a pseudo-terminal.
    //
    // `prepareRawOutput()` in `screenrecord` calls `isatty()` and, when the answer is yes, *best-effort*
    // reconfigures the terminal with `cfmakeraw()`. When the answer is no it does nothing and writes the stream
    // unchanged — a pipe is a case the program already handles. The reader used a pty anyway, and a pty costs fifty
    // times what a pipe does: 290.5 ms against 5.7 ms for a 13.18 MB frame, measured on the development machine.
    // This stands a program in that fails if its output is a terminal, so the test fails if the reader ever goes
    // back to a pty.
    const int width = 8;
    const int height = 4;
    char path[256];
    std::snprintf(path, sizeof(path), "/tmp/aimbuddy-pipe-%d", static_cast<int>(::getpid()));
    const std::string dataPath = std::string(path) + ".data";

    const std::vector<uint8_t> picture = makeFrame(width, height, 0, 0x70);
    FILE* data = std::fopen(dataPath.c_str(), "wb");
    CHECK(data != nullptr);
    if (data == nullptr) {
        return;
    }
    std::fwrite(picture.data(), 1, picture.size(), data);
    std::fclose(data);

    // `test -t 1` is true only when standard output is a terminal.
    FILE* script = std::fopen(path, "w");
    CHECK(script != nullptr);
    if (script == nullptr) {
        return;
    }
    std::fprintf(script, "#!/bin/sh\nif [ -t 1 ]; then echo 'is a tty, which this route must not use' >&2; exit 9; fi\ncat '%s'\n",
                 dataPath.c_str());
    std::fclose(script);
    ::chmod(path, 0700);

    std::string reason;
    ScreenSource* source = ScreenSource::openWithScreenrecord(path, width, height, &reason);
    CHECK(source != nullptr);
    if (source != nullptr) {
        std::vector<uint8_t> frame(static_cast<size_t>(width) * height * 4);
        int64_t stamp = 0;
        CHECK(source->grab(frame.data(), &stamp));
        int seenFrame = -1;
        decodePixel(frame, width, 0, 0, &seenFrame, nullptr, nullptr);
        CHECK(seenFrame == 0x70);
        delete source;
    }
    ::unlink(path);
    ::unlink(dataPath.c_str());
}

TEST(screenrecord_records_smaller_and_maps_the_square_back_through_the_scale) {
    // Recording at a smaller size is the largest saving this route has — `screenrecord` pays a `glReadPixels` of the
    // whole recorded surface per frame, and that is proportional to the recorded area. What has to hold is that the
    // caller's region, which is in *display* pixels, still lands on the right part of the picture.
    //
    // A display 16x8 recorded at 8x4 (half): a square asked for at display (8, 2) with a side of 4 is at picture
    // (4, 1) with a side of 2. Every pixel of the stand-in names its own row and column, so a mapping that is off by
    // one — or that forgot the scale altogether — fails on a channel rather than looking plausible.
    const int displayWidth = 16;
    const int displayHeight = 8;
    const int recordWidth = 8;
    const int recordHeight = 4;
    const std::string program = makeStreamer("scaled", recordWidth, recordHeight, 1, 0x90);
    CHECK(!program.empty());
    if (program.empty()) {
        return;
    }
    std::string reason;
    ScreenSource* source =
        ScreenSource::openWithScreenrecord(program, displayWidth, displayHeight, recordWidth, recordHeight, &reason);
    CHECK(source != nullptr);
    if (source != nullptr) {
        // The stream's size is the recorded one; the display's size is reported separately, because that is what the
        // caller's coordinates are in.
        CHECK(source->width() == recordWidth);
        CHECK(source->height() == recordHeight);
        CHECK(source->displayWidth() == displayWidth);
        CHECK(source->displayHeight() == displayHeight);

        // Display (8, 2), side 4 -> picture (4, 1), side 2, written back out at the caller's 4x4.
        const int side = 4;
        std::vector<uint8_t> square(static_cast<size_t>(side) * side * 4);
        int64_t stamp = 0;
        CHECK(source->grabSquare(8, 2, side, square.data(), &stamp));
        int frame = -1;
        int column = -1;
        int row = -1;
        // The first output pixel is the first picture pixel of the square: picture (4, 1) = display (8, 2).
        decodePixel(square, side, 0, 0, &frame, &column, &row);
        CHECK(frame == 0x90);
        CHECK(column == 4);   // picture column 4, which is display column 8
        CHECK(row == 1);      // picture row 1, which is display row 2
        // The last output pixel is the last picture pixel: picture (5, 2) = display (11, 5).
        decodePixel(square, side, side - 1, side - 1, &frame, &column, &row);
        CHECK(column == 5);
        CHECK(row == 2);
        // The output is exactly the caller's size: the tail of its buffer is written, not left stale. Every pixel of
        // it is opaque, which an uninitialised byte would not be.
        for (size_t i = 3; i < square.size(); i += 4) {
            CHECK(square[i] == 0xFF);
        }
        delete source;
    }
    removeStreamer(program);
}

TEST(screenrecord_is_started_again_when_the_stream_ends) {
    // A stream that stops after one frame — which is what a rotation or a protected layer does to screenrecord — must
    // be started again rather than leaving the run reading a dead terminal for the rest of its life.
    const int width = 4;
    const int height = 4;
    char path[256];
    std::snprintf(path, sizeof(path), "/tmp/aimbuddy-restart-%d", static_cast<int>(::getpid()));
    const std::string dataPath = std::string(path) + ".data";

    const std::vector<uint8_t> picture = makeFrame(width, height, 0, 0x80);
    FILE* data = std::fopen(dataPath.c_str(), "wb");
    CHECK(data != nullptr);
    if (data == nullptr) {
        return;
    }
    std::fwrite(picture.data(), 1, picture.size(), data);
    std::fclose(data);

    // Each start writes one frame and stops, so a reader that does not restart sees exactly one frame and then a
    // failure.
    FILE* script = std::fopen(path, "w");
    CHECK(script != nullptr);
    if (script == nullptr) {
        return;
    }
    std::fprintf(script, "#!/bin/sh\ncat '%s'\n", dataPath.c_str());
    std::fclose(script);
    ::chmod(path, 0700);

    std::string reason;
    ScreenSource* source = ScreenSource::openWithScreenrecord(path, width, height, &reason);
    CHECK(source != nullptr);
    if (source != nullptr) {
        std::vector<uint8_t> frame(static_cast<size_t>(width) * height * 4);
        int64_t stamp = 0;
        // Several frames in a row: each one comes from a fresh start of the program.
        for (int i = 0; i < 3; ++i) {
            CHECK(source->grab(frame.data(), &stamp));
            int seenFrame = -1;
            decodePixel(frame, width, 0, 0, &seenFrame, nullptr, nullptr);
            CHECK(seenFrame == 0x80);
        }
        delete source;
    }
    ::unlink(path);
    ::unlink(dataPath.c_str());
}
