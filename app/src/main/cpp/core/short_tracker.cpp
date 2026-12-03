#include "short_tracker.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace aimbuddy {

namespace {

/// The smallest template worth searching for, in quarter-resolution pixels.
constexpr int kMinTemplateSide = 4;
/// The largest, so a target filling the frame does not make the search cost grow without bound.
constexpr int kMaxTemplateSide = 24;
/// How far each way to search, as a share of the template's own size.
constexpr float kSearchMarginShare = 0.5f;
/// The best match must beat the average by this much (as a share of the average) to be believed.
constexpr float kMinMatchMargin = 0.08f;

/// Luma of a packed RGBA pixel. Integer weights of the usual 0.299/0.587/0.114, scaled so the sum is 256.
inline int luma(const uint8_t* p) {
    return (77 * p[0] + 150 * p[1] + 29 * p[2]) >> 8;
}

}  // namespace

void ShortTracker::clear() {
    template_.clear();
    templateWidth_ = 0;
    templateHeight_ = 0;
    box_ = ShortBox();
}

void ShortTracker::setTarget(const uint8_t* frame, int side, const ShortBox& box) {
    clear();
    if (frame == nullptr || side <= 0 || box.width < 4.0f || box.height < 4.0f) {
        return;
    }
    // Quarter resolution, clamped to a sane template size.
    int w = static_cast<int>(box.width * kScale + 0.5f);
    int h = static_cast<int>(box.height * kScale + 0.5f);
    w = std::clamp(w, kMinTemplateSide, kMaxTemplateSide);
    h = std::clamp(h, kMinTemplateSide, kMaxTemplateSide);

    // Where the template is taken from: the box as the detector gave it, in full-resolution pixels.
    const int left = static_cast<int>(box.left + 0.5f);
    const int top = static_cast<int>(box.top + 0.5f);
    const int fullW = std::max(1, static_cast<int>(box.width + 0.5f));
    const int fullH = std::max(1, static_cast<int>(box.height + 0.5f));
    if (left < 0 || top < 0 || left + fullW > side || top + fullH > side) {
        return;   // the box runs off the frame; there is nothing whole to take
    }

    template_.resize(static_cast<size_t>(w) * h);
    for (int y = 0; y < h; ++y) {
        const int srcY = top + y * fullH / h;
        for (int x = 0; x < w; ++x) {
            const int srcX = left + x * fullW / w;
            const uint8_t* p = frame + (static_cast<size_t>(srcY) * side + srcX) * 4;
            template_[static_cast<size_t>(y) * w + x] = static_cast<uint8_t>(luma(p));
        }
    }
    templateWidth_ = w;
    templateHeight_ = h;
    box_ = box;
}

ShortTracker::Result ShortTracker::match(const uint8_t* frame, int side, float predictedDx, float predictedDy) {
    Result result;
    if (!hasTarget() || frame == nullptr || side <= 0) {
        return result;
    }
    const int w = templateWidth_;
    const int h = templateHeight_;
    // The full-resolution box the template was taken from, moved by the prediction, then back to quarter scale.
    const int fullW = std::max(1, static_cast<int>(box_.width + 0.5f));
    const int fullH = std::max(1, static_cast<int>(box_.height + 0.5f));
    const int baseLeft = static_cast<int>((box_.left + predictedDx) + 0.5f);
    const int baseTop = static_cast<int>((box_.top + predictedDy) + 0.5f);
    if (baseLeft < 0 || baseTop < 0 || baseLeft + fullW > side || baseTop + fullH > side) {
        return result;   // the prediction leaves the frame
    }

    // How far to search, in full-resolution pixels: a share of the box, at least a couple of pixels.
    const int marginX = std::max(2, static_cast<int>(fullW * kSearchMarginShare));
    const int marginY = std::max(2, static_cast<int>(fullH * kSearchMarginShare));

    // The search steps one full-resolution pixel at a time, and only the *template* is at quarter scale.
    //
    // Stepping by the template's own stride was the obvious way to keep the candidate count fixed, and it is wrong: at
    // a 40 px box the stride is 4 px, so the search can only report a multiple of 4. A target that moved 6 px was
    // reported as having moved 12 — the tracker then moved the box twice as far as the target did, which is worse than
    // leaving it to the filter. The template's downsampling already gives the speed: it is what makes the inner loop
    // small. The outer loop costs one comparison per pixel of the window, which for a 40 px box is 1600 candidates of
    // a 150-element template — cheap, and exact to the pixel.
    constexpr int stepX = 1;
    constexpr int stepY = 1;
    const int stepsX = std::max(1, 2 * marginX);
    const int stepsY = std::max(1, 2 * marginY);

    long long best = std::numeric_limits<long long>::max();
    int bestDx = 0;
    int bestDy = 0;
    long long total = 0;
    int counted = 0;
    for (int sy = -stepsY; sy <= stepsY; ++sy) {
        for (int sx = -stepsX; sx <= stepsX; ++sx) {
            const int dx = sx * stepX;
            const int dy = sy * stepY;
            const int left = baseLeft + dx;
            const int top = baseTop + dy;
            if (left < 0 || top < 0 || left + fullW > side || top + fullH > side) {
                continue;
            }
            long long sad = 0;
            for (int y = 0; y < h; ++y) {
                const int srcY = top + y * fullH / h;
                const uint8_t* row = frame + static_cast<size_t>(srcY) * side * 4;
                for (int x = 0; x < w; ++x) {
                    const int srcX = left + x * fullW / w;
                    const int d = static_cast<int>(template_[static_cast<size_t>(y) * w + x]) - luma(row + srcX * 4);
                    sad += d < 0 ? -d : d;
                }
            }
            total += sad;
            ++counted;
            if (sad < best) {
                best = sad;
                bestDx = dx;
                bestDy = dy;
            }
        }
    }
    if (counted == 0 || best == std::numeric_limits<long long>::max()) {
        return result;
    }
    // A match is only believed when it is clearly better than the average candidate. A flat, featureless patch matches
    // everywhere about equally, and following that would drag the box off the target.
    const double average = static_cast<double>(total) / counted;
    // Every candidate scored the same. That is a featureless patch — the target's box holds a flat wall, or the whole
    // search window is inside a uniform region — and there is nothing in it to say which position is right. Returning
    // the first candidate with a perfect score, which is what happens without this check, is the worst possible
    // answer: it reports a confident zero correction on no evidence at all.
    if (average <= 0.0 || static_cast<double>(best) == average) {
        return result;
    }
    const double margin = (average - static_cast<double>(best)) / average;
    if (margin < kMinMatchMargin) {
        return result;
    }
    result.found = true;
    result.dx = static_cast<float>(bestDx);
    result.dy = static_cast<float>(bestDy);
    result.score = static_cast<float>(std::clamp(margin, 0.0, 1.0));
    return result;
}

}  // namespace aimbuddy
