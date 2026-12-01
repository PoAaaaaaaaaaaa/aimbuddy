#include "screen_source.h"

#include <fcntl.h>
#include <poll.h>
#include <termios.h>
#include <sys/ioctl.h>
#include <signal.h>
#include <sys/wait.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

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

    static ScreenrecordSource* open(const std::string& path, int width, int height, std::string* reason) {
        auto* source = new ScreenrecordSource();
        source->path_ = path;
        source->width_ = width;
        source->height_ = height;
        if (!source->start(reason)) {
            delete source;
            return nullptr;
        }
        return source;
    }

    std::string describe() const override {
        char text[128];
        std::snprintf(text, sizeof(text), "screenrecord --raw-frames %dx%d", width_, height_);
        return text;
    }

    int width() const override { return width_; }
    int height() const override { return height_; }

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
        if (left < 0 || top < 0 || left + side > width_ || top + side > height_) {
            return false;
        }
        // Row by row, straight into the caller's buffer.
        //
        // The obvious version reads the whole frame into a buffer and then copies the square out of it. On a 1440x3200
        // display that is a 18 MB allocation and a 18 MB copy per frame to end up with a 1.8 MB square — the single
        // largest cost on the app side of this route, and it is paid for rows the detector never looks at. Here each
        // row is read into one reusable line buffer, the columns inside the square are converted into the
        // destination, and the columns outside it are dropped where they land. The bytes still come off the terminal
        // (there is no seeking in a stream), but they are never all held at once.
        const size_t sourceRowBytes = static_cast<size_t>(width_) * kStreamBytesPerPixel;
        rowScratch_.resize(sourceRowBytes);
        uint8_t* const scratch = rowScratch_.data();
        const size_t squareRowBytes = static_cast<size_t>(side) * 4;
        for (int streamRow = 0; streamRow < height_; ++streamRow) {
            if (!readExactly(scratch, sourceRowBytes)) {
                if (!restart()) {
                    return false;
                }
                // The frame the restart kept is whole, so this row can be taken from it directly rather than
                // re-reading the stream into the middle of a frame.
                return grabSquareFromFrame(left, top, side, rgba, captureNs);
            }
            // The stream's rows run bottom-up, so the display row this line carries is `height_ - 1 - streamRow`.
            const int displayRow = height_ - 1 - streamRow;
            if (displayRow < top || displayRow >= top + side) {
                continue;   // above or below the square: read and dropped
            }
            const uint8_t* in = scratch + static_cast<size_t>(left) * kStreamBytesPerPixel;
            uint8_t* out = rgba + static_cast<size_t>(displayRow - top) * squareRowBytes;
            for (int column = 0; column < side; ++column) {
                out[0] = in[0];
                out[1] = in[1];
                out[2] = in[2];
                out[3] = 0xFF;   // the detector drops alpha, but an uninitialised byte in a debug dump is a red herring
                in += kStreamBytesPerPixel;
                out += 4;
            }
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

    /// Bytes a streamed frame takes: three per pixel, because `screenrecord` reduces RGBA to RGB before writing.
    static constexpr size_t kStreamBytesPerPixel = 3;

    size_t frameBytes() const {
        return static_cast<size_t>(width_) * static_cast<size_t>(height_) * kStreamBytesPerPixel;
    }

    /// Puts a pseudo-terminal into raw mode: no echo, no line editing, no CR/LF translation. False when it could not.
    static bool makeRaw(int fd) {
        termios settings{};
        if (::tcgetattr(fd, &settings) != 0) {
            return false;
        }
        ::cfmakeraw(&settings);
        return ::tcsetattr(fd, TCSANOW, &settings) == 0;
    }

    bool start(std::string* reason) {
        // A pseudo-terminal, not a pipe. `screenrecord` reconfigures a terminal for its raw output (`isatty()`, then
        // `cfmakeraw()`) and a pipe is not one, so with a pipe the CR/LF translation of an `adb shell`-style reader
        // would corrupt the bytes even if it did write. A pty satisfies every test it applies and needs nothing from
        // the phone beyond /dev/ptmx, which every Android has.
        int master = ::posix_openpt(O_RDWR | O_NOCTTY);
        if (master < 0) {
            if (reason != nullptr) {
                *reason = std::string("posix_openpt: ") + std::strerror(errno);
            }
            return false;
        }
        if (::grantpt(master) != 0 || ::unlockpt(master) != 0) {
            if (reason != nullptr) {
                *reason = std::string("grantpt/unlockpt: ") + std::strerror(errno);
            }
            ::close(master);
            return false;
        }
        const char* slaveName = ::ptsname(master);
        if (slaveName == nullptr) {
            if (reason != nullptr) {
                *reason = "ptsname gave no name";
            }
            ::close(master);
            return false;
        }
        // Opened before the fork so a failure is reported rather than left to a child that cannot say anything.
        const int slave = ::open(slaveName, O_RDWR | O_NOCTTY);
        if (slave < 0) {
            if (reason != nullptr) {
                *reason = std::string("open ") + slaveName + ": " + std::strerror(errno);
            }
            ::close(master);
            return false;
        }
        // Raw mode *before* the fork, on the terminal itself. A pseudo-terminal starts with the usual line discipline
        // in place: ONLCR turns every 0x0A byte the child writes into 0x0D 0x0A, which over a stream of pixels
        // corrupts one byte in every picture and desynchronises the reader for the rest of the run. Setting it on the
        // master after the fork raced with the child's first write, so the corruption appeared on some runs and not
        // others — the worst kind of bug to leave in a capture path. The master and the slave are two handles on one
        // terminal, so setting it here covers both ends.
        if (!makeRaw(slave)) {
            if (reason != nullptr) {
                *reason = std::string("tcsetattr ") + slaveName + ": " + std::strerror(errno);
            }
            ::close(master);
            ::close(slave);
            return false;
        }
        const pid_t child = ::fork();
        if (child < 0) {
            if (reason != nullptr) {
                *reason = std::string("fork: ") + std::strerror(errno);
            }
            ::close(master);
            ::close(slave);
            return false;
        }
        if (child == 0) {
            // The child talks to the terminal, and makes it its controlling terminal so that a reader can tell it
            // what it is: `screenrecord` writes its raw frames to the tty it was given.
            ::close(master);
            ::setsid();
            ::ioctl(slave, TIOCSCTTY, 0);
            ::dup2(slave, STDIN_FILENO);
            ::dup2(slave, STDOUT_FILENO);
            ::dup2(slave, STDERR_FILENO);
            if (slave > STDERR_FILENO) {
                ::close(slave);
            }
            char size[64];
            std::snprintf(size, sizeof(size), "%dx%d", width_, height_);
            // `-` is the file name that means "the raw stream goes to standard output". Without a positional
            // argument at all the program prints its usage and exits 2, which is what made this route produce
            // nothing however long it was waited for.
            ::execl(path_.c_str(), "screenrecord", "--output-format=raw-frames", "--size", size,
                    "--time-limit", "0", "-", static_cast<char*>(nullptr));
            ::_exit(127);
        }
        ::close(slave);
        child_ = child;
        readFd_ = master;
        // Belt and braces: the terminal was already put in raw mode on the slave before the fork, and this makes the
        // master's view of it agree.
        makeRaw(readFd_);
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
        const size_t sourceRowBytes = static_cast<size_t>(width_) * kStreamBytesPerPixel;
        const size_t squareRowBytes = static_cast<size_t>(side) * 4;
        for (int row = 0; row < side; ++row) {
            const int streamRow = height_ - 1 - (top + row);
            const uint8_t* in = frame_.data() + static_cast<size_t>(streamRow) * sourceRowBytes +
                                static_cast<size_t>(left) * kStreamBytesPerPixel;
            uint8_t* out = rgba + static_cast<size_t>(row) * squareRowBytes;
            for (int column = 0; column < side; ++column) {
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
    int width_ = 0;
    int height_ = 0;
    pid_t child_ = -1;
    int readFd_ = -1;
    std::vector<uint8_t> frame_;
    /// True when the first frame did not look like pixels, which means this phone puts something in front of them.
    bool formatSuspect_ = false;
    /// The frame the probe read, kept so the first grab() does not have to skip one.
    std::vector<uint8_t> spare_;
    /**
     * One row of the stream, reused by [grabSquare].
     *
     * This is what makes the square path cheap: the rows outside the square are read into this one buffer and
     * dropped, instead of being held in a whole-frame allocation that the caller only ever takes a square out of.
     */
    std::vector<uint8_t> rowScratch_;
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

ScreenSource* ScreenSource::openWithScreenrecord(const std::string& path, int width, int height, std::string* reason) {
    std::string why;
    if (auto* source = ScreenrecordSource::open(path, width, height, &why)) {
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
