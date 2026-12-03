#include <cmath>
#include <cstdio>
#include <vector>

#include "core/short_tracker.h"
#include "test_harness.h"

using namespace aimbuddy;

namespace {

/// An RGBA frame with a patterned square drawn on a plain background.
///
/// The pattern matters: a flat square would match equally well anywhere, which is the case the tracker is supposed to
/// refuse. The stripes give every candidate a distinct error, so a correct match is unambiguous.
struct Scene {
    int side = 0;
    std::vector<uint8_t> pixels;

    explicit Scene(int s, uint8_t background = 30) : side(s), pixels(static_cast<size_t>(s) * s * 4) {
        for (size_t i = 0; i < pixels.size(); i += 4) {
            pixels[i] = background;
            pixels[i + 1] = background;
            pixels[i + 2] = background;
            pixels[i + 3] = 255;
        }
    }

    /// Draws a striped square whose top-left corner is at (left, top).
    void drawTarget(int left, int top, int w, int h) {
        for (int y = 0; y < h; ++y) {
            for (int x = 0; x < w; ++x) {
                const int px = left + x;
                const int py = top + y;
                if (px < 0 || py < 0 || px >= side || py >= side) {
                    continue;
                }
                // Vertical and horizontal stripes: a pattern with no translational symmetry inside the square.
                const bool bright = ((x / 3) % 2 == 0) != ((y / 3) % 2 == 0);
                const uint8_t value = bright ? 220 : 70;
                uint8_t* p = pixels.data() + (static_cast<size_t>(py) * side + px) * 4;
                p[0] = value;
                p[1] = value;
                p[2] = value;
                p[3] = 255;
            }
        }
    }
};

}  // namespace

TEST(the_short_tracker_finds_a_target_that_moved) {
    const int side = 200;
    Scene before(side);
    before.drawTarget(80, 80, 40, 60);
    ShortTracker tracker;
    tracker.setTarget(before.pixels.data(), side, ShortBox{80.0f, 80.0f, 40.0f, 60.0f});
    CHECK(tracker.hasTarget());

    // The target moved 6 px right and 4 px down between the frames.
    Scene after(side);
    after.drawTarget(86, 84, 40, 60);
    const ShortTracker::Result result = tracker.match(after.pixels.data(), side, 0.0f, 0.0f);
    CHECK(result.found);
    CHECK(std::fabs(result.dx - 6.0f) <= 1.0f);
    CHECK(std::fabs(result.dy - 4.0f) <= 1.0f);
    CHECK(result.score > 0.0f);
}

TEST(the_short_tracker_reports_a_good_prediction_as_no_movement) {
    // The velocity predicted where the target actually went, so the best match is the prediction itself and the
    // correction it reports is zero. That is what makes it a refinement of the filter rather than a competitor.
    const int side = 200;
    Scene before(side);
    before.drawTarget(80, 80, 40, 60);
    ShortTracker tracker;
    tracker.setTarget(before.pixels.data(), side, ShortBox{80.0f, 80.0f, 40.0f, 60.0f});

    Scene after(side);
    after.drawTarget(92, 88, 40, 60);
    const ShortTracker::Result result = tracker.match(after.pixels.data(), side, 12.0f, 8.0f);
    CHECK(result.found);
    CHECK(std::fabs(result.dx) <= 1.0f);
    CHECK(std::fabs(result.dy) <= 1.0f);
}

TEST(the_short_tracker_refuses_a_frame_with_nothing_to_match) {
    // The case that must be refused is a frame where every candidate scores the same, so the best match says nothing
    // about where the target is. A *uniform* frame is that case: the template is a flat patch and the whole search
    // window is the same flat colour, so there is no evidence for any position.
    //
    // A flat patch surrounded by different background is not this case, and an earlier version of this test wrongly
    // asserted it was: the edges of the patch are a real feature, and the tracker finds them correctly.
    const int side = 120;
    Scene before(side, 40);
    for (int y = 50; y < 80; ++y) {
        for (int x = 50; x < 80; ++x) {
            uint8_t* p = before.pixels.data() + (static_cast<size_t>(y) * side + x) * 4;
            p[0] = p[1] = p[2] = 40;   // the same as the background: nothing anywhere in the frame
        }
    }
    ShortTracker tracker;
    tracker.setTarget(before.pixels.data(), side, ShortBox{50.0f, 50.0f, 30.0f, 30.0f});
    CHECK(tracker.hasTarget());

    Scene after(side, 40);
    const ShortTracker::Result result = tracker.match(after.pixels.data(), side, 0.0f, 0.0f);
    CHECK(!result.found);   // no evidence for any position, so no correction is offered
}

TEST(the_short_tracker_says_nothing_without_a_target) {
    ShortTracker tracker;
    Scene frame(100);
    CHECK(!tracker.hasTarget());
    const ShortTracker::Result result = tracker.match(frame.pixels.data(), 100, 0.0f, 0.0f);
    CHECK(!result.found);
}

TEST(the_short_tracker_refuses_a_box_that_runs_off_the_frame) {
    Scene frame(100);
    frame.drawTarget(80, 80, 40, 60);   // runs past the right and bottom edges
    ShortTracker tracker;
    tracker.setTarget(frame.pixels.data(), 100, ShortBox{80.0f, 80.0f, 40.0f, 60.0f});
    CHECK(!tracker.hasTarget());
}
