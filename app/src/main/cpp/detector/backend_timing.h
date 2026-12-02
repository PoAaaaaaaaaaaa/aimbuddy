#ifndef AIMBUDDY_DETECTOR_BACKEND_TIMING_H
#define AIMBUDDY_DETECTOR_BACKEND_TIMING_H

#include <functional>

namespace aimbuddy {

/**
 * How much faster than the CPU the GPU must be before it is used: its time must be under this share of the CPU's.
 *
 * The GPU is shared with the game, so it has to be worth taking — but 0.80 was too strict, and on this phone it meant
 * the GPU was measured, found to be within 20% of the CPU, and rejected. A CPU inference at 44 ms is the whole
 * bottleneck of the route (the capture is 25 ms), and a GPU that ties the CPU is still a GPU: it leaves the fast cores
 * for the game, and it does not compete with the capture thread for them.
 *
 * 0.95 says "use the GPU unless the CPU is clearly better". A GPU that is slower is still refused, and the answer
 * agreement check still runs, so a fast-and-wrong driver is still caught.
 */
constexpr float kGpuMustBeFasterBy = 0.95f;

/// How long idle CPU workers spin before sleeping. A library default of a few hundred milliseconds
/// would keep every worker busy between 30 to 60 Hz frames, wasting power and heat for no latency gain.
constexpr int kSpinWaitMs = 1;

/// Worker threads for CPU inference: the fast cores, but at most three, so the game keeps the rest.
int fastCoreThreadCount();

/**
 * Binds the calling thread to the fast cores, leaving the little cores to the game and the system.
 * A thread the caller starts afterwards inherits the binding, which is how an inference library's
 * own worker threads end up on the fast cores too.
 */
void pinToFastCores();

/**
 * Median time of one run in milliseconds, after a few runs that warm caches and GPU pipelines up.
 * Returns a negative number when a run fails or `shouldStop` says true between two runs.
 */
float medianRunMs(const std::function<bool()>& runOnce, const std::function<bool()>& shouldStop);

/// Whether a GPU that took `gpuMs` a run is worth taking over a CPU that took `cpuMs`. A negative time is a failed timing.
inline bool gpuIsFastEnough(float cpuMs, float gpuMs) {
    return cpuMs > 0.0f && gpuMs >= 0.0f && gpuMs < cpuMs * kGpuMustBeFasterBy;
}

}  // namespace aimbuddy

#endif  // AIMBUDDY_DETECTOR_BACKEND_TIMING_H
