#ifndef AIMBUDDY_CAPTURE_SCREEN_SOURCE_H
#define AIMBUDDY_CAPTURE_SCREEN_SOURCE_H

#include <cstdint>
#include <string>

namespace aimbuddy {

/**
 * Where the root capture helper gets a picture of the display from.
 *
 * There is no public Android API for this: `MediaProjection` needs the app's own consent dialog and a live
 * `Surface`, and the NDK exports nothing that reads the framebuffer. What is available to a process running as root
 * is the same thing `screencap` uses, and every way of getting there is a private interface whose shape differs
 * between Android releases. So the helper does not commit to one: it tries the sources below in order and keeps the
 * first that works, and the app is told which one it got so the log can say so.
 *
 * A source hands back one tightly packed RGBA picture of the whole display, which the helper then crops to the
 * detector's square. Copying the whole display is what makes this simple; the crop is a few hundred kilobytes and
 * happens once per frame on a thread of its own, so the cost is a memory copy, not a decision.
 */
class ScreenSource {
public:
    /// Which private interface a source uses. The number reaches the app's log and its readout.
    enum class Kind {
        kNone = 0,
        kScreenCaptureLibrary = 1,   ///< `libscreencapture.so`, the library `screencap` links.
        kSurfaceControl = 2,         ///< `SurfaceControl::captureDisplay`, reached through libgui.
    };

    virtual ~ScreenSource() = default;
    ScreenSource(const ScreenSource&) = delete;
    ScreenSource& operator=(const ScreenSource&) = delete;

    /// The display this source reads. Empty when it could not be opened.
    virtual std::string describe() const = 0;

    /// Width and height of the pictures this source produces, in pixels.
    virtual int width() const = 0;
    virtual int height() const = 0;

    /**
     * The display's own size, which the caller's region coordinates are expressed in.
     *
     * For every source but the streaming one this equals [width] and [height]: the picture it produces is the display
     * at its own resolution. The streaming source can record at a smaller size — that is the whole point of it, see
     * `ScreenrecordSource::open` — and then a caller's region has to be scaled into the picture it actually gets.
     */
    virtual int displayWidth() const { return width(); }
    virtual int displayHeight() const { return height(); }

    /**
     * Reads one picture into `rgba`, which must hold `width() * height() * 4` bytes, and stamps it with
     * `CLOCK_MONOTONIC` nanoseconds taken as close to the read as the source allows. False when the frame could not
     * be read, in which case the buffer is untouched.
     */
    virtual bool grab(uint8_t* rgba, int64_t* captureNs) = 0;

    /**
     * Reads the square at (`left`, `top`) of `side` by `side` pixels straight into `rgba`, which must hold
     * `side * side * 4` bytes, already converted to RGBA.
     *
     * This exists because reading the whole display and then copying a square out of it costs two passes over ten
     * megabytes a frame for the few hundred kilobytes the detector actually looks at. Reading the square in place
     * is one pass over the part that matters; the rows above and below are still read from the child, but they are
     * dropped rather than copied.
     *
     * The square must lie inside the picture. False when the frame could not be read, or when it did not have the
     * size the caller expected.
     */
    virtual bool grabSquare(int left, int top, int side, uint8_t* rgba, int64_t* captureNs) = 0;

    /**
     * Opens the first source that works, in the order the phone can support them. Returns null when none does, with
     * `reason` saying what each one answered, which is what the app shows when the root route is chosen and fails.
     */
    static ScreenSource* open(std::string* reason);

    /**
     * The same, reading the display through the `screencap` binary at `path`. Android has kept it at
     * `/system/bin/screencap` since 4.x; the parameter exists so the parser can be exercised against a stand-in
     * program, and so a phone that keeps it elsewhere can still be captured.
     */
    static ScreenSource* openWithScreencap(const std::string& path, std::string* reason);

    /**
     * The same, reading the display through `screenrecord --raw-frames` at `path`.
     *
     * This is the streaming route, and the reason it exists is that `screencap` costs a process per picture: fork,
     * exec, link, bring up a binder thread pool, capture, write, exit. That is most of a frame's budget spent on
     * starting up. `screenrecord` is started once, mirrors the display itself, and writes raw frames to its standard
     * output for as long as it runs, so the cost per frame is the capture and the read, not a process.
     *
     * The parameter exists so the parser can be exercised against a stand-in program, exactly as for `screencap`.
     */
    static ScreenSource* openWithScreenrecord(const std::string& path, int width, int height,
                                              std::string* reason);

    /**
     * The same, recording at `recordWidth` by `recordHeight` instead of at the display's own size.
     *
     * `screenrecord` costs a `glReadPixels` of the whole recorded surface per frame, plus a per-pixel reduction, plus
     * the write — all of it proportional to the recorded area. Recording smaller is the largest single saving
     * available on this route, and it is why the caller is given the display's size separately: the region it asks
     * for is in display pixels, and [displayWidth]/[displayHeight] are what it maps through.
     *
     * Returns null, with `reason` set, when the stream cannot be started or does not begin with pixels.
     */
    static ScreenSource* openWithScreenrecord(const std::string& path, int displayWidth, int displayHeight,
                                              int recordWidth, int recordHeight, std::string* reason);

protected:
    ScreenSource() = default;
};

}  // namespace aimbuddy

#endif  // AIMBUDDY_CAPTURE_SCREEN_SOURCE_H
