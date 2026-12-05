#include "screen_source.h"

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace aimbuddy {

namespace {

/// Nanoseconds on CLOCK_MONOTONIC, the clock the app stamps its frames with.
int64_t monotonicNs() {
    timespec now{};
    clock_gettime(CLOCK_MONOTONIC, &now);
    return static_cast<int64_t>(now.tv_sec) * 1'000'000'000 + now.tv_nsec;
}

/// The most a display may be, so a corrupt header cannot ask for a huge allocation.
constexpr int kMaxSide = 8192;

/// How long the streaming route may take to produce its first frame before it is declared unusable.
constexpr int kProbeTimeoutMs = 400;

/// How many times a stream that ended on its own is started again before the route is given up on.
constexpr int kMaxRestarts = 5;

/**
 * How much of the stream one `read` asks for.
 *
 * The cost of a `read` is the syscall and the wake-up, not the bytes, so a big ask is much cheaper per byte than a
 * small one: a row at a time meant 3200 calls a frame on a 1440-pixel-wide display. This is a few rows' worth at that
 * width, which brings the count down to a handful while still never holding the whole picture.
 */
constexpr size_t kReadChunkBytes = 256 * 1024;

/// The pixel formats `screencap` writes into its raw header's third word, from Android's PixelFormat. All three are
/// four bytes per pixel, which is why a size check cannot tell them apart and the channel order has to be read.
constexpr uint32_t kFormatRgba8888 = 1;
constexpr uint32_t kFormatRgbx8888 = 2;
constexpr uint32_t kFormatBgra8888 = 5;

/// Says which pixel format the display is composed in, once per process. The helper's error stream reaches the app's
/// log, so this is the first thing to look at when the picture looks wrong: a format the conversion does not know is
/// passed through unchanged, and that shows up as a picture whose colours are shifted.
void logFormatOnce(uint32_t format) {
    static std::atomic<bool> said{false};
    if (said.exchange(true, std::memory_order_relaxed)) {
        return;
    }
    const char* name = format == kFormatRgba8888 ? "RGBA_8888"
                       : format == kFormatRgbx8888 ? "RGBX_8888 (converted to RGBA)"
                       : format == kFormatBgra8888 ? "BGRA_8888 (converted to RGBA)"
                                                   : "an unknown format (passed through unchanged)";
    std::fprintf(stderr, "screencap pixel format: %u, %s\n", format, name);
}

/**
 * Reads the display by running `screencap` and taking the raw picture it writes.
 *
 * Why this and not a library call: `screencap` is on every Android release, its raw output format has been stable for
 * a decade, and it runs as root here, which is the whole reason the helper exists. The alternative — calling
 * `android::ScreenCapture::createScreenCapture` out of `libscreencapture.so` — is a private C++ ABI whose class
 * layout and `StatusOr` return type have changed between releases, so a binary that works on Android 13 can take the
 * process down on Android 16 with no diagnostic. A wrong answer about a picture is recoverable; a wrong guess about
 * an ABI is a segfault in a root process.
 *
 * The cost is one child process per frame. `screencap` is a thin wrapper over the same compositor read
 * MediaProjection performs, so the capture itself is not slower; the spawn is. That is measured rather than hidden:
 * the helper logs its frame rate and the app's readout shows it.
 *
 * Raw output (no `-p`) is a header followed by tightly packed pixels. The header is three `uint32` on Android 12 and
 * earlier (width, height, format) and four from 13 (a dataspace is added), so its length is not assumed: the stream
 * is read whole and the header length is whatever makes the remainder exactly `width * height * 4` bytes.
 */
class ScreencapSource : public ScreenSource {
public:
    ~ScreencapSource() override = default;

    static ScreencapSource* open(const std::string& path, std::string* reason) {
        auto* source = new ScreencapSource();
        source->path_ = path;
        int width = 0;
        int height = 0;
        std::string why;
        if (!source->runOnce(&width, &height, nullptr, nullptr, &why)) {
            if (reason != nullptr) {
                *reason = "screencap: " + why;
            }
            delete source;
            return nullptr;
        }
        source->width_ = width;
        source->height_ = height;
        return source;
    }

    std::string describe() const override {
        char text[96];
        std::snprintf(text, sizeof(text), "screencap %dx%d", width_, height_);
        return text;
    }

    int width() const override { return width_; }
    int height() const override { return height_; }

    bool grab(uint8_t* rgba, int64_t* captureNs) override {
        if (rgba == nullptr || width_ <= 0 || height_ <= 0) {
            return false;
        }
        int width = 0;
        int height = 0;
        if (!runOnce(&width, &height, rgba, captureNs, nullptr)) {
            return false;
        }
        // A display that changed shape between frames is not something the caller can use: the region it asked for
        // was computed for the old size.
        return width == width_ && height == height_;
    }

    bool grabSquare(int left, int top, int side, uint8_t* rgba, int64_t* captureNs) override {
        if (rgba == nullptr || width_ <= 0 || height_ <= 0 || side <= 0 || left < 0 || top < 0 ||
            left + side > width_ || top + side > height_) {
            return false;
        }
        int width = 0;
        int height = 0;
        if (!runSquare(left, top, side, &width, &height, rgba, captureNs, nullptr)) {
            return false;
        }
        return width == width_ && height == height_;
    }

private:
    ScreencapSource() = default;

    /**
     * Runs `screencap` once and parses what it wrote. With `rgba` null only the size is learned. The stamp is taken
     * when the last byte has arrived, which is the earliest moment the picture is known to be complete.
     */
    bool runOnce(int* widthOut, int* heightOut, uint8_t* rgba, int64_t* captureNs, std::string* reason) {
        return runSquare(-1, 0, 0, widthOut, heightOut, rgba, captureNs, reason);
    }

    /**
     * Runs `screencap` once. With `rgba` null only the size is learned. With `side` above zero only the square at
     * (`left`, `top`) is copied out; the rest of the picture is read and dropped.
     *
     * The buffer the child writes into is a member, so a frame does not allocate: the old code made a fresh
     * sixteen-megabyte vector for every frame, which is a `malloc` and a `free` of that size thirty times a second,
     * on top of the copy out of it.
     */
    bool runSquare(int left, int top, int side, int* widthOut, int* heightOut, uint8_t* rgba, int64_t* captureNs,
                   std::string* reason) {
        int pipeFds[2] = {-1, -1};
        if (::pipe2(pipeFds, O_CLOEXEC) != 0) {
            if (reason != nullptr) {
                *reason = std::string("pipe2: ") + std::strerror(errno);
            }
            return false;
        }
        const pid_t child = ::fork();
        if (child < 0) {
            if (reason != nullptr) {
                *reason = std::string("fork: ") + std::strerror(errno);
            }
            ::close(pipeFds[0]);
            ::close(pipeFds[1]);
            return false;
        }
        if (child == 0) {
            ::dup2(pipeFds[1], STDOUT_FILENO);
            ::close(pipeFds[0]);
            ::close(pipeFds[1]);
            ::execl(path_.c_str(), "screencap", static_cast<char*>(nullptr));
            ::_exit(127);
        }
        ::close(pipeFds[1]);

        // Read everything the child writes into the buffer kept from the last frame. A 1440p display is about 15 MB,
        // so it grows once and then fits; the buffer is never shrunk, so a display that changes size does not make
        // the next frame allocate again.
        std::vector<uint8_t>& stream = stream_;
        stream.clear();
        uint8_t chunk[64 * 1024];
        bool readFailed = false;
        while (true) {
            const ssize_t read = ::read(pipeFds[0], chunk, sizeof(chunk));
            if (read == 0) {
                break;
            }
            if (read < 0) {
                if (errno == EINTR) {
                    continue;
                }
                readFailed = true;
                break;
            }
            stream.insert(stream.end(), chunk, chunk + read);
            // A display bigger than the cap is not one this app can use; stop reading rather than grow for ever.
            if (stream.size() > static_cast<size_t>(kMaxSide) * kMaxSide * 4 + 64) {
                readFailed = true;
                break;
            }
        }
        ::close(pipeFds[0]);
        int status = 0;
        ::waitpid(child, &status, 0);

        if (readFailed || stream.size() < 12) {
            if (reason != nullptr) {
                *reason = stream.size() < 12 ? "screencap wrote no header (is it executable here?)"
                                             : "reading screencap's output failed";
            }
            return false;
        }

        uint32_t width = 0;
        uint32_t height = 0;
        uint32_t format = 0;
        std::memcpy(&width, stream.data(), sizeof(width));
        std::memcpy(&height, stream.data() + 4, sizeof(height));
        std::memcpy(&format, stream.data() + 8, sizeof(format));
        if (width == 0 || height == 0 || width > kMaxSide || height > kMaxSide) {
            if (reason != nullptr) {
                *reason = "screencap's picture is not a usable size";
            }
            return false;
        }
        const size_t pixels = static_cast<size_t>(width) * static_cast<size_t>(height) * 4;
        // Three uint32 of header up to Android 12, four from 13. Whichever leaves exactly the pixels is right.
        size_t headerBytes = 0;
        if (stream.size() == 12 + pixels) {
            headerBytes = 12;
        } else if (stream.size() == 16 + pixels) {
            headerBytes = 16;
        } else {
            if (reason != nullptr) {
                char text[128];
                std::snprintf(text, sizeof(text),
                              "screencap wrote %zu bytes for a %ux%u display, which is not a whole picture",
                              stream.size(), width, height);
                *reason = text;
            }
            return false;
        }

        // The header's third word is the pixel format, and it is not always the one the rest of this code assumes.
        // `screencap` writes whatever the display is composed in: RGBA_8888 (1) most often, but RGBX_8888 (2) and
        // BGRA_8888 (5) also appear, and both are still four bytes per pixel — so a size check passes and the bytes
        // arrive with the wrong channel order. The detector would then be fed a picture whose red and blue are
        // swapped, which looks like "the model did not load" from the outside: it runs, finds nothing, and says
        // nothing. Every format is normalised to RGBA here, once per frame, so nothing downstream has to know.
        //
        // The conversion is a channel swap only; alpha is left as the source wrote it, and the detector's
        // PIXEL_RGBA2RGB conversion drops it either way.
        const bool needsSwap = (format == kFormatRgbx8888 || format == kFormatBgra8888);
        // Anything else is copied as it is: RGBA_8888 is what the rest of the code assumes, and a format this build
        // has never seen is better passed through than guessed at. Which one it was is said once, on the error
        // stream, because it is the first thing to check when a picture looks wrong.
        logFormatOnce(format);

        if (widthOut != nullptr) {
            *widthOut = static_cast<int>(width);
        }
        if (heightOut != nullptr) {
            *heightOut = static_cast<int>(height);
        }
        if (rgba != nullptr) {
            // Only the square asked for is copied. `side` of zero means the whole picture, which is what grab() wants;
            // anything else is the helper taking its square straight out of the stream without a second pass over the
            // whole display. The rows above and below are read and dropped, which is a read of the pipe, not a copy:
            // the child writes them whatever happens.
            const bool whole = side <= 0;
            const int firstRow = whole ? 0 : top;
            const int rowCount = whole ? static_cast<int>(height) : side;
            const int firstColumn = whole ? 0 : left;
            const int columnCount = whole ? static_cast<int>(width) : side;
            const size_t pictureRowBytes = static_cast<size_t>(width) * 4;
            const size_t squareRowBytes = static_cast<size_t>(columnCount) * 4;
            const uint8_t* source = stream.data() + headerBytes + static_cast<size_t>(firstRow) * pictureRowBytes +
                                    static_cast<size_t>(firstColumn) * 4;
            const size_t copyBytes = static_cast<size_t>(rowCount) * squareRowBytes;
            if (needsSwap) {
                // The swap walks the source row by row, because a square narrower than the picture has a gap between
                // the end of one of its rows and the start of the next.
                for (int row = 0; row < rowCount; ++row) {
                    const uint8_t* in = source + static_cast<size_t>(row) * pictureRowBytes;
                    uint8_t* out = rgba + static_cast<size_t>(row) * squareRowBytes;
                    for (size_t i = 0; i < squareRowBytes; i += 4) {
                        const uint8_t b = in[i];
                        const uint8_t g = in[i + 1];
                        const uint8_t r = in[i + 2];
                        out[i] = r;
                        out[i + 1] = g;
                        out[i + 2] = b;
                        out[i + 3] = format == kFormatRgbx8888 ? 0xFF : in[i + 3];
                    }
                }
            } else if (squareRowBytes == pictureRowBytes) {
                std::memcpy(rgba, source, copyBytes);
            } else {
                for (int row = 0; row < rowCount; ++row) {
                    std::memcpy(rgba + static_cast<size_t>(row) * squareRowBytes,
                                source + static_cast<size_t>(row) * pictureRowBytes, squareRowBytes);
                }
            }
        }
        if (captureNs != nullptr) {
            *captureNs = monotonicNs();
        }
        return true;
    }

    std::string path_;
    int width_ = 0;
    int height_ = 0;
    /// What the child wrote last time, kept so a frame does not allocate sixteen megabytes.
    std::vector<uint8_t> stream_;
};

}  // namespace


/**
 * Reads the display from a `screenrecord --raw-frames` that is started once and left running.
 *
 * Why this is the faster route. `screencap` does one picture per process: fork, exec, dynamic link, bring up a
 * binder thread pool, capture, write the whole display, exit. Measured on a phone that is the great majority of what
 * a frame costs — the capture itself is a compositor read, the same one MediaProjection does. `screenrecord` is
 * started once, mirrors the display on its own surface, and writes raw frames to its standard output for as long as
 * it runs. The per-frame cost becomes the capture and one read from a pipe.
 *
 * What it writes. With `--output-format=raw-frames` it emits, for each frame, a fixed-size block of pixels with no
 * header and no per-frame marker: the size is the one it was told to record at, so a reader knows where each frame
 * ends without being told. That is what makes this a stream rather than a sequence of files, and it is also the one
 * thing that must be got right: a frame's worth of bytes read at the wrong offset turns every picture after it into
 * noise.
 *
 * Three things about this program are not in its own help text and each of them, got wrong, is a route that produces
 * nothing at all:
 *
 * - It requires a file name argument. `main()` ends with `if (optind != argc - 1) { usage; return 2; }`, so with no
 *   positional argument it prints usage and exits before a single frame. It is given `-`, which is the one name it
 *   treats as "write the raw stream to standard output".
 * - It reduces every frame to three bytes per pixel. `FrameOutput::copyFrame` reads GL_RGBA and then runs
 *   `reduceRgbaToRgb` over the buffer, so a raw frame is `width * height * 3` bytes of RGB, not four. Reading at a
 *   stride of four desynchronises on the first frame and every picture after it is noise.
 * - It flips the picture vertically. `Program::blit(..., invert = true)` negates the projection's Y, so the first
 *   row written is the bottom row of the display. The square the caller asks for is in display coordinates, with the
 *   origin at the top left, so the row is taken from the other end.
 *
 * The display's shape can change under it — a turn — and `screenrecord` keeps writing at the size it started with,
 * so the caller is told the picture is no longer the one it asked for and the route is restarted.
 */
class ScreenrecordSource : public ScreenSource {
public:
    ~ScreenrecordSource() override { stop(); }

    /**
     * Starts the stream, recording at `recordWidth` by `recordHeight` rather than at the display's own size.
     *
     * `screenrecord` can be told to capture a smaller picture, and that is the single largest lever on this route.
     * Every frame it produces costs it a `glReadPixels` of the whole recorded surface — 15.6 MB at 1600x2560 — plus a
     * per-pixel RGBA-to-RGB reduction, plus the write. All of that scales with the *recorded* area, not with what the
     * detector needs, so recording at half the linear size cuts its work to a quarter while the square the detector
     * gets is still resampled from far more pixels than the network can use.
     *
     * The recorded size keeps the display's aspect ratio, which is what makes the mapping simple: `screenrecord`
     * centres the picture inside the requested rectangle preserving aspect, so recording at a uniform scale of the
     * display means every display coordinate maps by that one scale. `scaleX()` and `scaleY()` say what it is.
     */
    static ScreenrecordSource* open(const std::string& path, int displayWidth, int displayHeight, int recordWidth,
                                    int recordHeight, std::string* reason) {
        // `--output-format=raw-frames` is not in every `screenrecord`. Android 14 ships 1.4 here, whose `--help`
        // lists `--size`, `--bit-rate`, `--bugreport`, `--time-limit`, `--display-id`, `--verbose`, `--version`
        // and nothing else: no `--output-format`, no raw stream at all. Started with that flag the program prints
        // usage and exits 2 without writing a frame, which used to surface only as a silent fall back to the
        // `screencap` route — one process and a full compositor read per frame, which is the 160 ms frame age this
        // was found through.
        //
        // Asking `--help` costs one short-lived process at start-up and turns that into a sentence.
        if (!supportsRawFrames(path, reason)) {
            return nullptr;
        }
        auto* source = new ScreenrecordSource();
        source->path_ = path;
        source->displayWidth_ = displayWidth;
        source->displayHeight_ = displayHeight;
        source->width_ = recordWidth;
        source->height_ = recordHeight;
        if (!source->start(reason)) {
            delete source;
            return nullptr;
        }
        return source;
    }

    std::string describe() const override {
        char text[160];
        if (width_ == displayWidth_ && height_ == displayHeight_) {
            std::snprintf(text, sizeof(text), "screenrecord --raw-frames %dx%d", width_, height_);
        } else {
            std::snprintf(text, sizeof(text), "screenrecord --raw-frames %dx%d (display %dx%d)",
                          width_, height_, displayWidth_, displayHeight_);
        }
        return text;
    }

    /// The recorded picture's size, which is what every frame in the stream holds.
    int width() const override { return width_; }
    int height() const override { return height_; }

    /// The display's size, which the caller's coordinates are in.
    int displayWidth() const override { return displayWidth_; }
    int displayHeight() const override { return displayHeight_; }

    bool grab(uint8_t* rgba, int64_t* captureNs) override {
        return grabSquare(0, 0, 0, rgba, captureNs);
    }

    /**
     * Reads the next frame and copies the square out of it, converting RGB to RGBA as it goes.
     *
     * The whole frame is read every time, because the stream is a sequence of whole pictures: there is no seeking in
     * a pipe. What is saved is the process, not the read — and a read of ten megabytes out of a pipe that is already
     * full costs a memory copy, where a process costs tens of milliseconds.
     */
    bool grabSquare(int left, int top, int side, uint8_t* rgba, int64_t* captureNs) override {
        if (rgba == nullptr || width_ <= 0 || height_ <= 0) {
            return false;
        }
        if (side <= 0) {
            return grabWhole(rgba, captureNs);
        }
        // The caller's region is in display pixels; the stream holds a picture that may be smaller than the display.
        // One scale for both axes, because `screenrecord` preserves the aspect ratio when it is told a size — see
        // `open()`. The square keeps its requested side in display pixels and is resampled by the detector anyway, so
        // the side is scaled down with everything else.
        // The caller's region is in display pixels; the stream may hold a smaller picture than the display.
        //
        // One scale for both axes, because `screenrecord` preserves the aspect ratio when it is told a size — see
        // `open()`. The square is cut out of the recorded picture at its scaled position, and then **written back out
        // at the caller's size**: the caller asked for `side` by `side` and its buffer is that big, so the picture it
        // receives must be too. Writing a smaller square would leave the tail of its buffer untouched and every
        // consumer downstream would read stale bytes as pixels.
        int regionLeft = left;
        int regionTop = top;
        int regionSide = side;
        if (width_ != displayWidth_ || height_ != displayHeight_) {
            const float scale = static_cast<float>(width_) / static_cast<float>(std::max(displayWidth_, 1));
            regionSide = std::max(1, static_cast<int>(static_cast<float>(side) * scale));
            regionSide = std::min(regionSide, std::min(width_, height_));
            // Where the square sits, in the recorded picture. Clamped so rounding at the edge cannot overhang; the
            // clamp moves the square by at most a pixel, which the detector's own box noise dwarfs.
            regionLeft = static_cast<int>(static_cast<float>(left) * scale);
            regionTop = static_cast<int>(static_cast<float>(top) * scale);
            regionLeft = std::clamp(regionLeft, 0, width_ - regionSide);
            regionTop = std::clamp(regionTop, 0, height_ - regionSide);
        }
        if (regionLeft < 0 || regionTop < 0 || regionLeft + regionSide > width_ ||
            regionTop + regionSide > height_) {
            return false;
        }
        // The rows above and below the square are read and thrown away; the square's own rows are converted as they
        // are read. What matters here is *how* they are read.
        //
        // A row at a time is the obvious way to avoid holding the whole frame, and it is what this did first: one
        // `read()` of `width * 3` bytes, 3200 times a frame. On a 1440x3200 display that is 3200 system calls and
        // 3200 wake-ups per frame, and the syscall is far more expensive than the copy it saves — a `read` of 4 KB
        // costs about as much as a `read` of 4 MB, because the cost is the entry and the wake, not the bytes. It made
        // the route slower than the version it replaced while looking like an optimisation.
        //
        // So the frame is read in the largest pieces that fit a reused buffer, and the square is cut out of each
        // piece as it arrives. The buffer is a few rows, not the frame: the square's rows still never wait for the
        // whole picture, and the read count per frame drops from thousands to a handful.
        const size_t sourceRowBytes = static_cast<size_t>(width_) * kStreamBytesPerPixel;
        const size_t squareRowBytes = static_cast<size_t>(regionSide) * 4;
        const int rowsPerChunk = std::max(1, static_cast<int>(kReadChunkBytes / std::max<size_t>(sourceRowBytes, 1)));
        const size_t chunkRows = static_cast<size_t>(rowsPerChunk);
        readScratch_.resize(chunkRows * sourceRowBytes);

        int streamRow = 0;   // the next row of the stream to arrive
        while (streamRow < height_) {
            const int rows = std::min(rowsPerChunk, height_ - streamRow);
            const size_t bytes = static_cast<size_t>(rows) * sourceRowBytes;
            if (!readExactly(readScratch_.data(), bytes)) {
                if (!restart()) {
                    return false;
                }
                // The frame the restart kept is whole, so the square is taken from it rather than re-reading a
                // stream into the middle of a frame that has already been consumed.
                return grabSquareFromFrame(left, top, side, rgba, captureNs);
            }
            for (int i = 0; i < rows; ++i) {
                // The stream's rows run bottom-up, so the picture row this line carries is `height_ - 1 - streamRow`.
                const int pictureRow = height_ - 1 - (streamRow + i);
                if (pictureRow < regionTop || pictureRow >= regionTop + regionSide) {
                    continue;   // above or below the square: read and dropped
                }
                const uint8_t* in = readScratch_.data() + static_cast<size_t>(i) * sourceRowBytes +
                                    static_cast<size_t>(regionLeft) * kStreamBytesPerPixel;
                if (regionSide == side) {
                    // The stream is the display's own size: one pixel of the square is one of the picture.
                    uint8_t* out = rgba + static_cast<size_t>(pictureRow - regionTop) * squareRowBytes;
                    for (int column = 0; column < side; ++column) {
                        out[0] = in[0];
                        out[1] = in[1];
                        out[2] = in[2];
                        out[3] = 0xFF;   // the detector drops alpha; an uninitialised byte in a dump is a red herring
                        in += kStreamBytesPerPixel;
                        out += 4;
                    }
                    continue;
                }
                // The stream was recorded smaller, so the square arrives with fewer pixels than the caller asked for
                // and has to be written back out at its requested size. Nearest neighbour, deliberately: the detector
                // resizes whatever it gets to the network's input anyway, so a smoother filter here would cost time
                // and be thrown away by the next resize. What matters is that the output is exactly `side` wide, so
                // the caller's buffer is filled and nothing downstream reads stale bytes as pixels.
                //
                // Each streamed row fills every output row it covers. Mapping one output row per source row leaves
                // gaps when the source is smaller than the output — 2 source rows over 4 output rows lands on 0 and
                // 2, and rows 1 and 3 keep whatever was in the buffer. So the range is computed, not the point: the
                // source row `pictureRow - regionTop` covers output rows from `firstOutRow` up to the next source
                // row's first, and each of them gets the same pixels.
                const int sourceRow = pictureRow - regionTop;
                const int firstOutRow = sourceRow * side / regionSide;
                const int nextOutRow = (sourceRow + 1) * side / regionSide;
                for (int outRow = firstOutRow; outRow < nextOutRow && outRow < side; ++outRow) {
                    uint8_t* out = rgba + static_cast<size_t>(outRow) * squareRowBytes;
                    for (int column = 0; column < side; ++column) {
                        const uint8_t* pixel =
                            in + static_cast<size_t>(column) * regionSide / side * kStreamBytesPerPixel;
                        out[0] = pixel[0];
                        out[1] = pixel[1];
                        out[2] = pixel[2];
                        out[3] = 0xFF;
                        out += 4;
                    }
                }
            }
            streamRow += rows;
        }
        if (captureNs != nullptr) {
            *captureNs = monotonicNs();
        }
        return true;
    }

    /// True when the stream did not begin with pixels, so this route cannot be used on this phone.
    bool formatSuspect() const { return formatSuspect_; }

    /// How many times the stream has been started again after ending on its own.
    int restarts() const { return restarts_; }

    void stop() {
        if (child_ > 0) {
            ::kill(child_, SIGTERM);
            int status = 0;
            ::waitpid(child_, &status, 0);
            child_ = -1;
        }
        if (readFd_ >= 0) {
            ::close(readFd_);
            readFd_ = -1;
        }
    }

private:
    ScreenrecordSource() = default;

    /**
     * Whether this `screenrecord` knows `--output-format`, by reading its `--help`.
     *
     * One fork, one short pipe, a couple of kilobytes of text, once per start. It is worth that: without it the
     * missing flag shows up as a route that loads, produces nothing, and quietly falls back to a per-frame process,
     * which is indistinguishable from "the capture is slow" until someone measures it.
     *
     * `--help` exits non-zero on some builds, so the exit status is not the answer — the text is.
     */
    static bool supportsRawFrames(const std::string& path, std::string* reason) {
        int fds[2] = {-1, -1};
        if (::pipe2(fds, O_CLOEXEC) != 0) {
            return true;   // cannot ask; let the start-up probe be the judge rather than refusing outright
        }
        const pid_t child = ::fork();
        if (child < 0) {
            ::close(fds[0]);
            ::close(fds[1]);
            return true;
        }
        if (child == 0) {
            ::dup2(fds[1], STDOUT_FILENO);
            ::dup2(fds[1], STDERR_FILENO);   // usage goes to stderr on some builds
            ::close(fds[0]);
            ::close(fds[1]);
            ::execl(path.c_str(), "screenrecord", "--help", static_cast<char*>(nullptr));
            ::_exit(127);
        }
        ::close(fds[1]);
        std::string text;
        char chunk[1024];
        while (true) {
            const ssize_t got = ::read(fds[0], chunk, sizeof(chunk));
            if (got <= 0) {
                break;
            }
            text.append(chunk, static_cast<size_t>(got));
            if (text.size() > 64 * 1024) {
                break;   // a help screen is short; anything longer is not one
            }
        }
        ::close(fds[0]);
        int status = 0;
        ::waitpid(child, &status, 0);

        if (text.find("output-format") != std::string::npos) {
            return true;
        }
        if (reason != nullptr) {
            *reason = "this phone's screenrecord has no --output-format (it cannot stream raw frames)";
        }
        return false;
    }

    /// Bytes a streamed frame takes: three per pixel, because `screenrecord` reduces RGBA to RGB before writing.
    static constexpr size_t kStreamBytesPerPixel = 3;

    size_t frameBytes() const {
        return static_cast<size_t>(width_) * static_cast<size_t>(height_) * kStreamBytesPerPixel;
    }

    bool start(std::string* reason) {
        // A pipe, not a pseudo-terminal.
        //
        // The first version used a pty, on the belief that `screenrecord` refuses to write its raw frames anywhere
        // else. It does not: `prepareRawOutput()` calls `isatty()`, and when the answer is yes it *best-effort*
        // reconfigures the terminal with `cfmakeraw()`; when the answer is no it simply does not, and writes the
        // stream to the pipe unchanged. A pipe is the case the program already handles.
        //
        // The cost of getting this wrong was measured on the development machine, moving a 13.18 MB frame:
        //
        //     pty : 290.5 ms a frame,   45 MB/s
        //     pipe:   5.7 ms a frame, 2324 MB/s
        //
        // Fifty-one times slower, which put a hard ceiling of about 3.4 frames a second on the whole capture route no
        // matter what else was tuned — the throughput complaint this route had was this line. A pty copies every byte
        // through the line discipline and wakes the reader for each chunk; a pipe is a ring buffer between two file
        // descriptors and the reader takes what is there.
        int pipeFds[2] = {-1, -1};
        if (::pipe2(pipeFds, O_CLOEXEC) != 0) {
            if (reason != nullptr) {
                *reason = std::string("pipe2: ") + std::strerror(errno);
            }
            return false;
        }
        // A generous pipe buffer. The default is 64 KB, which at 13 MB a frame means the writer blocks and wakes
        // constantly; the reader is only ever one frame behind, so the whole frame fits and both sides run without
        // ping-ponging. F_SETPIPE_SZ is advisory — an unprivileged process is capped — so a failure is not fatal.
        ::fcntl(pipeFds[0], F_SETPIPE_SZ, 1024 * 1024);

        const pid_t child = ::fork();
        if (child < 0) {
            if (reason != nullptr) {
                *reason = std::string("fork: ") + std::strerror(errno);
            }
            ::close(pipeFds[0]);
            ::close(pipeFds[1]);
            return false;
        }
        if (child == 0) {
            ::dup2(pipeFds[1], STDOUT_FILENO);
            ::close(pipeFds[0]);
            ::close(pipeFds[1]);
            char size[64];
            std::snprintf(size, sizeof(size), "%dx%d", width_, height_);
            // `-` is the file name that means "the raw stream goes to standard output". Without a positional
            // argument at all the program prints its usage and exits 2, which is what made this route produce
            // nothing however long it was waited for.
            //
            // `--bit-rate` is set high on purpose. With `--raw-frames` the value is not a compression budget — the
            // frames are uncompressed — but `screenrecord` still builds an encoder around it, and a low rate makes
            // that encoder throttle the capture loop. On the device this was measured on (SM8650, Android 14,
            // screenrecord 1.4) the default made the stream produce a frame every ~160 ms.
            ::execl(path_.c_str(), "screenrecord", "--output-format=raw-frames", "--size", size, "--bit-rate",
                    "100M", "--time-limit", "0", "-", static_cast<char*>(nullptr));
            ::_exit(127);
        }
        ::close(pipeFds[1]);
        child_ = child;
        readFd_ = pipeFds[0];
        // Whether `--raw-frames` writes pixels alone or puts something in front of them is not documented and differs
        // between releases, so the first frame is checked rather than assumed: a picture of a real display has some
        // variation in it, while a run of identical bytes at the start of the stream is a header. The check costs one
        // frame at start-up and removes the possibility of feeding the detector a picture shifted by a few bytes.
        probeFirstFrame();
        return true;
    }

    /**
     * Reads the first frame and keeps it, so the first grab() returns it rather than the second.
     *
     * `screenrecord --raw-frames` writes, on every release checked, the pixels of each frame and nothing else — the
     * frame size is implied by the size it was told to record at, which is why the stream can be read at a fixed
     * stride. That is not guaranteed by any documentation, so the first frame is read here and examined: a real
     * display varies across the picture, and if the bytes do not, something is in front of them and the route says so
     * instead of feeding the detector a shifted picture for the rest of the run.
     */
    void probeFirstFrame() {
        if (readFd_ < 0 || width_ <= 0 || height_ <= 0) {
            return;
        }
        // Bounded. A stream that never produces a frame is a run that loads a model and then does nothing, with no
        // reason anywhere; `poll()` is the wait that works on a terminal here.
        pollfd waiting{};
        waiting.fd = readFd_;
        waiting.events = POLLIN;
        if (::poll(&waiting, 1, kProbeTimeoutMs) <= 0) {
            formatSuspect_ = true;   // nothing came: this phone's screenrecord does not write to a terminal
            return;
        }
        spare_.resize(frameBytes());
        if (!readExactly(spare_.data(), spare_.size())) {
            spare_.clear();
            // Nothing arrived: this route cannot be used on this phone.
            formatSuspect_ = true;
            return;
        }
        // How many bytes at the front are all the same value. A picture of a display changes within the first row;
        // a header does not.
        size_t run = 0;
        while (run + 1 < spare_.size() && spare_[run] == spare_[run + 1] && run < 64) {
            ++run;
        }
        formatSuspect_ = run >= 32;
        if (formatSuspect_) {
            // The frame is a header followed by part of a picture, and there is no way to tell how long the header
            // is from here. The route refuses rather than guessing: a shifted picture detects nothing, and a route
            // that silently detects nothing is worse than one that says it cannot.
            spare_.clear();
        }
    }

    /// Reads one whole frame and converts it to RGBA in display order. Only used when the caller wants all of it.
    bool grabWhole(uint8_t* rgba, int64_t* captureNs) {
        if (!nextFrame()) {
            return false;
        }
        const int64_t stamp = monotonicNs();
        const size_t sourceRowBytes = static_cast<size_t>(width_) * kStreamBytesPerPixel;
        for (int row = 0; row < height_; ++row) {
            const int streamRow = height_ - 1 - row;
            const uint8_t* in = frame_.data() + static_cast<size_t>(streamRow) * sourceRowBytes;
            uint8_t* out = rgba + static_cast<size_t>(row) * static_cast<size_t>(width_) * 4;
            for (int column = 0; column < width_; ++column) {
                out[0] = in[0];
                out[1] = in[1];
                out[2] = in[2];
                out[3] = 0xFF;
                in += kStreamBytesPerPixel;
                out += 4;
            }
        }
        if (captureNs != nullptr) {
            *captureNs = stamp;
        }
        return true;
    }

    /**
     * The same square, cut from the whole frame [nextFrame] just made current.
     *
     * Reached when a stream ended part-way through a square and had to be started again: the restarted stream's
     * first frame is whole and already in hand, so the square is taken from it rather than re-reading a stream into
     * the middle of a frame that has already been consumed.
     */
    bool grabSquareFromFrame(int left, int top, int side, uint8_t* rgba, int64_t* captureNs) {
        if (!nextFrame()) {
            return false;
        }
        const int64_t stamp = monotonicNs();
        // The same scaling [grabSquare] applies: `left`, `top` and `side` are display pixels, and the frame in hand
        // may have been recorded smaller. Doing the arithmetic in one place and calling it from both would be
        // tidier, but the two paths differ in where the pixels come from and this one is the rare path — a stream
        // that ended part-way through a square — so the mapping is repeated here rather than abstracted over.
        int regionLeft = left;
        int regionTop = top;
        int regionSide = side;
        if (width_ != displayWidth_ || height_ != displayHeight_) {
            const float scale = static_cast<float>(width_) / static_cast<float>(std::max(displayWidth_, 1));
            regionSide = std::max(1, static_cast<int>(static_cast<float>(side) * scale));
            regionSide = std::min(regionSide, std::min(width_, height_));
            regionLeft = static_cast<int>(static_cast<float>(left) * scale);
            regionTop = static_cast<int>(static_cast<float>(top) * scale);
            regionLeft = std::clamp(regionLeft, 0, width_ - regionSide);
            regionTop = std::clamp(regionTop, 0, height_ - regionSide);
        }
        if (regionLeft < 0 || regionTop < 0 || regionLeft + regionSide > width_ ||
            regionTop + regionSide > height_) {
            return false;
        }
        const size_t sourceRowBytes = static_cast<size_t>(width_) * kStreamBytesPerPixel;
        const size_t squareRowBytes = static_cast<size_t>(side) * 4;
        for (int pictureRow = regionTop; pictureRow < regionTop + regionSide; ++pictureRow) {
            const int streamRow = height_ - 1 - pictureRow;
            const uint8_t* in = frame_.data() + static_cast<size_t>(streamRow) * sourceRowBytes +
                                static_cast<size_t>(regionLeft) * kStreamBytesPerPixel;
            const int sourceRow = pictureRow - regionTop;
            const int firstOutRow = sourceRow * side / regionSide;
            const int nextOutRow = (sourceRow + 1) * side / regionSide;
            for (int outRow = firstOutRow; outRow < nextOutRow && outRow < side; ++outRow) {
                uint8_t* out = rgba + static_cast<size_t>(outRow) * squareRowBytes;
                for (int column = 0; column < side; ++column) {
                    const uint8_t* pixel =
                        in + static_cast<size_t>(column) * regionSide / side * kStreamBytesPerPixel;
                    out[0] = pixel[0];
                    out[1] = pixel[1];
                    out[2] = pixel[2];
                    out[3] = 0xFF;
                    out += 4;
                }
            }
        }
        if (captureNs != nullptr) {
            *captureNs = stamp;
        }
        return true;
    }

    /**
     * Makes the next whole frame the one [grabWhole] and [grabSquareFromFrame] cut from.
     *
     * The frame the probe read is used first, so nothing is skipped at start-up. A stream that ended is started
     * again, a bounded number of times.
     */
    bool nextFrame() {
        if (!spare_.empty()) {
            frame_ = std::move(spare_);
            spare_.clear();
            return true;
        }
        frame_.resize(frameBytes());
        if (readExactly(frame_.data(), frame_.size())) {
            return true;
        }
        // The stream ended: `screenrecord` stopped, was killed, or the phone ended it. A run that kept reading a dead
        // terminal would produce nothing for the rest of its life, which is the difference between a route that works
        // and one that worked once.
        if (!restart()) {
            return false;
        }
        if (!spare_.empty()) {
            frame_ = std::move(spare_);
            spare_.clear();
            return true;
        }
        frame_.resize(frameBytes());
        return readExactly(frame_.data(), frame_.size());
    }

    /**
     * Starts the stream again after it ended. False when it has already been restarted as often as it is allowed to.
     *
     * `screenrecord` can stop for reasons that say nothing about the phone: a rotation, a protected layer coming on
     * top, the system reclaiming it. Starting it again is what keeps a long run alive, and the count is bounded so a
     * phone where it dies every time does not turn into a loop that costs a process a second.
     */
    bool restart() {
        stop();
        spare_.clear();
        if (restarts_ >= kMaxRestarts) {
            return false;
        }
        ++restarts_;
        std::string why;
        // `start` reads and keeps the first frame, so the caller's next read gets the frame after it — which is the
        // one it wanted, since the stream it was reading had ended.
        if (!start(&why)) {
            return false;
        }
        return !formatSuspect_;
    }

    bool readExactly(uint8_t* out, size_t count) {
        size_t done = 0;
        while (done < count) {
            const ssize_t got = ::read(readFd_, out + done, count - done);
            if (got <= 0) {
                if (got < 0 && errno == EINTR) {
                    continue;
                }
                return false;
            }
            done += static_cast<size_t>(got);
        }
        return true;
    }

    std::string path_;
    int width_ = 0;          ///< The recorded picture's width, which every streamed frame holds.
    int height_ = 0;
    int displayWidth_ = 0;   ///< The display's width, which the caller's region coordinates are in.
    int displayHeight_ = 0;
    pid_t child_ = -1;
    int readFd_ = -1;
    std::vector<uint8_t> frame_;
    /// True when the first frame did not look like pixels, which means this phone puts something in front of them.
    bool formatSuspect_ = false;
    /// The frame the probe read, kept so the first grab() does not have to skip one.
    std::vector<uint8_t> spare_;
    /**
     * A few rows of the stream, reused by [grabSquare].
     *
     * Big enough that one `read` covers many rows, small enough that the square does not wait for the whole frame.
     * See the note in [grabSquare] for why reading a row at a time was the wrong shape of optimisation.
     */
    std::vector<uint8_t> readScratch_;
    int restarts_ = 0;
};

ScreenSource* ScreenSource::openWithScreencap(const std::string& path, std::string* reason) {
    std::string why;
    if (auto* source = ScreencapSource::open(path, &why)) {
        return source;
    }
    if (reason != nullptr) {
        *reason = why.empty() ? "No way to read the display was found" : why;
    }
    return nullptr;
}

ScreenSource* ScreenSource::openWithScreenrecord(const std::string& path, int width, int height,
                                                 std::string* reason) {
    return openWithScreenrecord(path, width, height, width, height, reason);
}

ScreenSource* ScreenSource::openWithScreenrecord(const std::string& path, int displayWidth, int displayHeight,
                                                 int recordWidth, int recordHeight, std::string* reason) {
    std::string why;
    if (auto* source = ScreenrecordSource::open(path, displayWidth, displayHeight, recordWidth, recordHeight, &why)) {
        if (source->formatSuspect()) {
            if (reason != nullptr) {
                *reason = "screenrecord's raw frames do not begin with pixels on this phone";
            }
            delete source;
            return nullptr;
        }
        return source;
    }
    if (reason != nullptr) {
        *reason = why.empty() ? "screenrecord could not be started" : why;
    }
    return nullptr;
}

ScreenSource* ScreenSource::open(std::string* reason) {
    return openWithScreencap("/system/bin/screencap", reason);
}

}  // namespace aimbuddy