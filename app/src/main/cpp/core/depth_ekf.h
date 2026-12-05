#ifndef AIMBUDDY_CORE_DEPTH_EKF_H
#define AIMBUDDY_CORE_DEPTH_EKF_H

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace aimbuddy {

/// How far away a target is, judged by how tall its box is on the screen.
enum class DistanceBand : uint8_t {
    kNear = 0,  ///< A large box: the figure fills a good part of the screen. Head and chest are easy to tell apart.
    kMid = 1,   ///< Ordinary fighting range: the whole figure is visible but small.
    kFar = 2,   ///< A few dozen pixels tall: a head is a handful of pixels, and every pixel of error matters.
};

/// The band's name, for logs and for the tests that print what they measured.
inline const char* distanceBandName(DistanceBand band) {
    switch (band) {
        case DistanceBand::kNear: return "near";
        case DistanceBand::kMid: return "mid";
        case DistanceBand::kFar: return "far";
    }
    return "?";
}

/// The height bands' defaults. One place, so the overlay, the controller and the filter start from the same figures;
/// the player can move them (see Settings::aimNearHeightPx), and the filter is told what they are.
constexpr float kNearHeightPx = 110.0f;
constexpr float kFarHeightPx = 55.0f;

/// The band a box height falls in, without hysteresis. The filter applies hysteresis on top of this.
inline DistanceBand bandForHeight(float heightPx, float nearHeightPx = kNearHeightPx, float farHeightPx = kFarHeightPx) {
    if (heightPx >= nearHeightPx) {
        return DistanceBand::kNear;
    }
    return heightPx <= farHeightPx ? DistanceBand::kFar : DistanceBand::kMid;
}

/// Tuning of the depth filter.
struct DepthEkfConfig {
    /// Box height at which the estimated depth is exactly 1.0. Only the scale of the depth number.
    float referenceHeightPx = 120.0f;

    /// Std. dev. of the detector's height error, as a share of the box height.
    float heightSigmaShare = 0.06f;

    /// How fast the box height may change, in log-height per second squared: a target walking towards the camera.
    float logHeightRateNoise = 0.5f;

    /// Box heights may grow or shrink faster than this (in log units a second).
    float maxLogHeightRate = 4.0f;

    /// How far past a band's edge the height must go before the band changes, as a share. Without it a target whose
    /// box wobbles around a threshold would change band — and therefore aim point — every frame.
    float bandHysteresis = 0.12f;

    /// A detection this many standard deviations away from the prediction is doubted rather than believed.
    float outlierSigmas = 4.0f;

    /// Floor and ceiling on the box height the filter will believe, in pixels.
    float minHeightPx = 4.0f;
    float maxHeightPx = 3000.0f;

    /// The height thresholds the bands are read against. Set from the player's settings, so the aim point and the
    /// filter cannot disagree about which band a target is in.
    float nearHeightPx = kNearHeightPx;
    float farHeightPx = kFarHeightPx;
};

/**
 * Extended Kalman filter for **one** quantity: how far away a target is, from how tall its box is on the screen.
 *
 * ## Why this exists, and why it is only this
 *
 * The detector gives no distance. What it does give is the box, and a person does not change size, so the box height
 * measures how far away they are: twice as tall on screen, half the distance. Everything that has to differ between a
 * target across the room and one at the far end of the street is keyed off that, because it is the only distance signal
 * there is — the aim point's placement inside the head, the dead zone, and how much a given screen movement means.
 *
 * ## Why it does not also filter position
 *
 * It was written to, and that was wrong. A six-state filter (position, velocity, log height and its rate) has to be fed
 * the camera's own movement to separate it from the target's, and the camera's movement comes from a *measured*
 * response — which is exactly what is wrong in the cases the assist has to survive: a game whose sensitivity is six
 * times the guess, or a scene whose slide cannot be read at all. Handed a wrong shift, such a filter absorbs the error
 * as the target's own motion, and its position estimate becomes a confident lie. Measured against this project's test
 * suite, it threw the crosshair past the field of view in both of those cases.
 *
 * Position and velocity are the tracker's job, and the tracker already does them properly, with camera compensation and
 * its own guard against a bad response. What it does not do is estimate distance. So this filter does only that, and
 * the two do not fight over the same state.
 *
 * ## What makes it extended rather than linear
 *
 * The state is the **logarithm** of the box height, because apparent size is 1/distance: in log space a target that
 * doubles its distance moves by a constant amount, which makes the process noise the same at every range and keeps the
 * estimate positive without a clamp. The measurement is the height itself, so h(x) = exp(logHeight) and
 * ∂h/∂logHeight = exp(logHeight) — the Jacobian is state dependent, which is what makes it an EKF rather than a
 * linear Kalman filter pretending the height is the state.
 *
 * The measurement noise is state dependent too: a box's error grows with the box, so R is rebuilt from the current
 * estimate at every update rather than fixed once.
 *
 * Header-only and free of any platform call, so it is tested on a development machine.
 */
class DepthEkf {
public:
    /// Size of the state vector: logHeight and its rate.
    static constexpr int kN = 2;

    /// What the filter currently believes.
    struct Estimate {
        float logHeight = 0.0f;
        float logHeightRate = 0.0f;   ///< d(ln height)/dt, positive when the target is closing on the camera.
        float height = 0.0f;          ///< exp(logHeight), screen pixels.
        float depth = 0.0f;           ///< referenceHeightPx / height; 1.0 at the reference size.
        float heightSigma = 0.0f;     ///< Std. dev. of the height estimate, screen pixels.
        float closingPxS = 0.0f;      ///< How fast the box is growing, screen pixels per second.
        DistanceBand band = DistanceBand::kMid;
        bool valid = false;           ///< False until the first measurement.
    };

    explicit DepthEkf(const DepthEkfConfig& config = DepthEkfConfig()) : config_(config) {}

    void setConfig(const DepthEkfConfig& config) { config_ = config; }

    const DepthEkfConfig& config() const { return config_; }

    bool isInitialised() const { return initialised_; }

    /// Starts the filter at a measured box height.
    void reset(float height) {
        const float h = std::clamp(height, config_.minHeightPx, config_.maxHeightPx);
        state_[0] = std::log(h);
        state_[1] = 0.0f;
        covariance_[0][0] = square(config_.heightSigmaShare);
        covariance_[0][1] = 0.0f;
        covariance_[1][0] = 0.0f;
        covariance_[1][1] = square(config_.logHeightRateNoise);
        initialised_ = true;
        band_ = bandForHeight(h, config_.nearHeightPx, config_.farHeightPx);
        bandValid_ = true;
    }

    /// Moves the estimate forward by dt seconds.
    void predict(float dt) {
        if (!initialised_ || dt <= 0.0f) {
            return;
        }
        const float step = std::min(dt, kLongestStepS);
        // The state is linear in log space: logHeight grows at its rate. The Jacobian is therefore the constant
        // [[1, dt], [0, 1]] — the nonlinearity lives in the measurement, not the transition, which is the whole point
        // of filtering in log space.
        state_[0] += state_[1] * step;
        const float p00 = covariance_[0][0] + 2.0f * step * covariance_[0][1] + step * step * covariance_[1][1];
        const float p01 = covariance_[0][1] + step * covariance_[1][1];
        const float p11 = covariance_[1][1];
        // Process noise: the rate itself wanders, which is what lets the filter follow a target that stops closing.
        const float noise = square(config_.logHeightRateNoise);
        covariance_[0][0] = p00 + noise * step * step * step * step * 0.25f;
        covariance_[0][1] = p01 + noise * step * step * step * 0.5f;
        covariance_[1][0] = covariance_[0][1];
        covariance_[1][1] = p11 + noise * step * step;
        clampState();
        refreshBand();
    }

    /**
     * Blends in one detection's box height.
     *
     * `score` is the detector's confidence, 0 to 1; a less confident box is a noisier measurement. A measurement
     * further off than `outlierSigmas` standard deviations is trusted less the further out it is, so one stray box
     * cannot drag the estimate.
     */
    void update(float height, float score = 1.0f) {
        if (!initialised_) {
            reset(height);
            return;
        }
        const float h = std::clamp(height, config_.minHeightPx, config_.maxHeightPx);
        const float predictedHeight = std::exp(state_[0]);
        const float scoreNoise = 1.0f + 4.0f * square(1.0f - std::clamp(score, 0.0f, 1.0f));

        // H = [exp(logHeight), 0]: the measurement is the height, and its derivative with respect to the state is the
        // height itself.
        const float hJacobian = predictedHeight;
        const float s = hJacobian * covariance_[0][0] * hJacobian + square(config_.heightSigmaShare * h) * scoreNoise;
        if (!(s > 0.0f)) {
            return;
        }
        const float residual = h - predictedHeight;
        const float surprise = square(residual) / (square(config_.outlierSigmas) * std::max(s, 1e-6f));
        const float doubt = surprise > 1.0f ? surprise : 1.0f;

        const float measurementVariance = square(config_.heightSigmaShare * h) * scoreNoise * doubt;
        const float denominator = hJacobian * covariance_[0][0] * hJacobian + measurementVariance;
        if (!(denominator > 0.0f)) {
            return;
        }
        const float gainPosition = covariance_[0][0] * hJacobian / denominator;
        const float gainRate = covariance_[1][0] * hJacobian / denominator;

        state_[0] += gainPosition * residual;
        state_[1] += gainRate * residual;

        // Joseph form for the 2x2 case, which keeps the covariance symmetric and positive definite.
        const float a00 = 1.0f - gainPosition * hJacobian;
        const float a01 = 0.0f;
        const float a10 = -gainRate * hJacobian;
        const float a11 = 1.0f;
        const float ap00 = a00 * covariance_[0][0] + a01 * covariance_[1][0];
        const float ap01 = a00 * covariance_[0][1] + a01 * covariance_[1][1];
        const float ap10 = a10 * covariance_[0][0] + a11 * covariance_[1][0];
        const float ap11 = a10 * covariance_[0][1] + a11 * covariance_[1][1];
        const float p00 = ap00 * a00 + ap01 * a01;
        const float p01 = ap00 * a10 + ap01 * a11;
        const float p10 = ap10 * a00 + ap11 * a01;
        const float p11 = ap10 * a10 + ap11 * a11;
        // + K R K^T
        covariance_[0][0] = p00 + gainPosition * measurementVariance * gainPosition;
        covariance_[0][1] = p01 + gainPosition * measurementVariance * gainRate;
        covariance_[1][0] = p10 + gainRate * measurementVariance * gainPosition;
        covariance_[1][1] = p11 + gainRate * measurementVariance * gainRate;

        clampState();
        refreshBand();
    }

    /// The box height `seconds` ahead, from the rate the filter measured.
    float predictHeight(float seconds) const {
        if (!initialised_ || seconds <= 0.0f) {
            return initialised_ ? std::exp(state_[0]) : 0.0f;
        }
        return std::exp(state_[0] + state_[1] * seconds);
    }

    Estimate estimate() const {
        Estimate out;
        out.valid = initialised_;
        if (!initialised_) {
            return out;
        }
        out.logHeight = state_[0];
        out.logHeightRate = state_[1];
        out.height = std::exp(state_[0]);
        out.depth = out.height > 1e-3f ? config_.referenceHeightPx / out.height : 0.0f;
        out.heightSigma = out.height * std::sqrt(std::max(0.0f, covariance_[0][0]));
        out.closingPxS = out.height * state_[1];
        out.band = band_;
        return out;
    }

    /// The distance band, with hysteresis so a box that wobbles around a threshold does not flicker.
    DistanceBand band() const { return band_; }

    /// Forgets everything.
    void reset() {
        initialised_ = false;
        bandValid_ = false;
        band_ = DistanceBand::kMid;
        state_[0] = 0.0f;
        state_[1] = 0.0f;
        covariance_[0][0] = 0.0f;
        covariance_[0][1] = 0.0f;
        covariance_[1][0] = 0.0f;
        covariance_[1][1] = 0.0f;
    }

private:
    /// Longest step the model integrates in one go; a longer gap means the results stalled.
    static constexpr float kLongestStepS = 0.25f;

    static float square(float v) { return v * v; }

    /// Changes the band only once the height has gone clear past the edge, so a wobbling box does not change aim point.
    void refreshBand() {
        const float height = std::exp(state_[0]);
        const float margin = std::clamp(config_.bandHysteresis, 0.0f, 0.5f);
        if (!bandValid_) {
            band_ = bandForHeight(height, config_.nearHeightPx, config_.farHeightPx);
            bandValid_ = true;
            return;
        }
        switch (band_) {
            case DistanceBand::kNear:
                if (height < config_.nearHeightPx * (1.0f - margin)) {
                    band_ = bandForHeight(height, config_.nearHeightPx, config_.farHeightPx);
                }
                break;
            case DistanceBand::kFar:
                if (height > config_.farHeightPx * (1.0f + margin)) {
                    band_ = bandForHeight(height, config_.nearHeightPx, config_.farHeightPx);
                }
                break;
            case DistanceBand::kMid:
                if (height >= config_.nearHeightPx * (1.0f + margin)) {
                    band_ = DistanceBand::kNear;
                } else if (height <= config_.farHeightPx * (1.0f - margin)) {
                    band_ = DistanceBand::kFar;
                }
                break;
        }
    }

    /// Keeps the state inside the range the model is valid in, so a wild box cannot poison the filter for ever.
    void clampState() {
        if (!std::isfinite(state_[0]) || !std::isfinite(state_[1])) {
            reset();
            return;
        }
        state_[0] = std::clamp(state_[0], std::log(config_.minHeightPx), std::log(config_.maxHeightPx));
        state_[1] = std::clamp(state_[1], -config_.maxLogHeightRate, config_.maxLogHeightRate);
        if (covariance_[0][0] < 0.0f) {
            covariance_[0][0] = 0.0f;
        }
        if (covariance_[1][1] < 0.0f) {
            covariance_[1][1] = 0.0f;
        }
    }

    DepthEkfConfig config_;
    float state_[kN] = {};
    float covariance_[kN][kN] = {};
    bool initialised_ = false;
    DistanceBand band_ = DistanceBand::kMid;
    bool bandValid_ = false;
};

}  // namespace aimbuddy

#endif  // AIMBUDDY_CORE_DEPTH_EKF_H
