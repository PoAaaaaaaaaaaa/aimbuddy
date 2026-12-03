#ifndef AIMBUDDY_CORE_SHORT_TRACKER_H
#define AIMBUDDY_CORE_SHORT_TRACKER_H

#include <cstdint>
#include <vector>

namespace aimbuddy {

/// A box in the capture image, in pixels.
struct ShortBox {
    float left = 0.0f;
    float top = 0.0f;
    float width = 0.0f;
    float height = 0.0f;

    float centreX() const { return left + width * 0.5f; }
    float centreY() const { return top + height * 0.5f; }
};

/**
 * A short-term tracker for the gap between two detections.
 *
 * The detector runs at whatever the phone can manage — 16 a second on the root route — and the aim controller steps
 * 125 times a second. Between two detections the only thing saying where a target is is the Kalman filter's velocity,
 * carried forward. That is right for a target that keeps its speed and wrong for one that does not: a strafe that
 * reverses, a jump, a sprint out of a walk. Over one 62 ms interval a constant-velocity guess is a few pixels out on a
 * steady runner and 17 px out on a fast one, which on a distant 40 px body is nearly half a body.
 *
 * This fills that gap with the picture itself. The target's box from the last detection is kept as a small grey
 * template, and each new frame is searched for it in a window around where the velocity says it should be. The offset
 * that matches best is what the target did between the two frames, so the box follows a change in direction that the
 * filter has not seen yet.
 *
 * Three things keep it cheap enough to run beside the detector:
 *
 * - It works at a quarter resolution. What is wanted is a correction of a few pixels, and a quarter-scale search
 *   resolves a quarter of a pixel after scaling back — far finer than the box noise it is correcting.
 * - The template is a fixed small size, so the cost does not grow with how close the target is. A 300 px body and a
 *   40 px body cost the same.
 * - The search window is small: a tenth of the box each way, which is where a target that kept roughly its speed will
 *   be. A target that left that window is one the detector will place on its own next frame.
 *
 * It is a refinement, not a replacement. The result is clamped so it can never move the box further than the search
 * window allowed, and a match that is not clearly better than its surroundings is rejected rather than followed: a
 * bad match on a target that has turned to face the camera is worse than no correction.
 */
class ShortTracker {
public:
    /// A match found in the new frame.
    struct Result {
        bool found = false;
        float dx = 0.0f;   ///< How far the target moved since the template was taken, in capture pixels.
        float dy = 0.0f;
        float score = 0.0f;   ///< 0 to 1: how much better the best match is than the average. Low means "not sure".
    };

    /**
     * Takes the template for a target from `frame`, a tightly packed RGBA image `side` by `side` pixels.
     *
     * Called once per detection, with the box the detector found. A box that is off the frame, too small to hold any
     * detail, or too large to be worth tracking this way leaves the tracker empty, and [match] then says nothing.
     */
    void setTarget(const uint8_t* frame, int side, const ShortBox& box);

    /**
     * Finds the template in `frame` and reports how far it moved.
     *
     * `predictedDx` and `predictedDy` are where the velocity says the target should be; the search is centred there, so
     * a good prediction makes the search cheaper and a wrong one still finds the target as long as it is inside the
     * window. Returns a result with `found` false when there is no template, when the frame is too small, or when the
     * best match is not clearly better than the rest.
     */
    Result match(const uint8_t* frame, int side, float predictedDx, float predictedDy);

    /// Forgets the template.
    void clear();

    bool hasTarget() const { return templateWidth_ > 0 && templateHeight_ > 0; }

private:
    /// The template, at quarter resolution, as grey values.
    std::vector<uint8_t> template_;
    int templateWidth_ = 0;
    int templateHeight_ = 0;
    /// Where the template sat in the frame it came from, in full-resolution pixels.
    ShortBox box_;
    /// Quarter-resolution pixels per full-resolution pixel.
    static constexpr float kScale = 0.25f;
};

}  // namespace aimbuddy

#endif  // AIMBUDDY_CORE_SHORT_TRACKER_H
