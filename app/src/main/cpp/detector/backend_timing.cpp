#include "backend_timing.h"

#include <ncnn/cpu.h>

#include <algorithm>
#include <chrono>
#include <vector>

namespace aimbuddy {

namespace {

/// Runs thrown away before timing, so caches and GPU pipelines are warm, then the runs that are timed.
constexpr int kBenchmarkWarmupRuns = 3;
constexpr int kBenchmarkTimedRuns = 12;

/**
 * The most CPU worker threads inference may use.
 *
 * The cap exists so the game keeps cores of its own: this app is a passenger on a phone that is busy running something
 * else, and taking every fast core would trade the game's frame rate for the detector's. But three was too few. A
 * phone with six fast cores ran the network on half of them, and the cost of that is not a tenth — convolution
 * layers do not scale linearly once the per-thread work is smaller than the scheduling around it, but going from
 * three to five is still worth roughly a third of the inference time on the phones that have the cores.
 *
 * Five is the balance: it leaves at least one fast core for the game and the system on a six-core cluster, and on a
 * phone with four fast cores it leaves one. `fastCoreThreadCount` never asks for more cores than there are.
 */
constexpr int kMaxCpuThreads = 5;

}  // namespace

int fastCoreThreadCount() {
    const int big = ncnn::get_big_cpu_count();
    if (big > 0) {
        return std::min(big, kMaxCpuThreads);
    }
    return std::max(1, std::min(ncnn::get_cpu_count() / 2, kMaxCpuThreads));
}

void pinToFastCores() {
    ncnn::set_cpu_powersave(2);
    ncnn::set_kmp_blocktime(kSpinWaitMs);
}

float medianRunMs(const std::function<bool()>& runOnce, const std::function<bool()>& shouldStop) {
    for (int i = 0; i < kBenchmarkWarmupRuns; ++i) {
        if (shouldStop() || !runOnce()) {
            return -1.0f;
        }
    }
    std::vector<float> times;
    times.reserve(kBenchmarkTimedRuns);
    for (int i = 0; i < kBenchmarkTimedRuns; ++i) {
        if (shouldStop()) {
            return -1.0f;
        }
        const auto start = std::chrono::steady_clock::now();
        if (!runOnce()) {
            return -1.0f;
        }
        times.push_back(std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - start).count());
    }
    std::sort(times.begin(), times.end());
    return times[times.size() / 2];
}

}  // namespace aimbuddy
