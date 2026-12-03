#include "ncnn_detector.h"

#include <ncnn/gpu.h>

#include <atomic>
#include <chrono>
#include <iterator>
#include <vector>

#include "../core/output_agreement.h"
#include "../settings.h"
#include "../utils/logger.h"
#include "backend_timing.h"

namespace aimbuddy {

namespace {

/// Network input sizes tried, in order, when the model description does not state one.
constexpr int kProbeInputSizes[] = {256, 320, 384, 416, 512, 640};

/// What ncnn's GpuInfo::type() says of a Vulkan device that is the CPU in disguise (SwiftShader on an
/// emulator). It cannot beat the CPU path, and loading the network onto it takes about a minute.
constexpr int kGpuTypeCpu = 3;

/// Grey level of the synthetic image used to probe and time the network.
constexpr float kProbeGrey = 0.45f;

/// Options that suit both backends: low memory, half precision where the hardware allows it.
/**
 * The options both backends run with.
 *
 * Two of these are worth explaining, because the obvious settings are the slow ones on ARM:
 *
 * - `use_fp16_arithmetic` is **off**. On x86 it is a win; on ARM there is no fp16 arithmetic unit that ncnn can use
 *   for it, so it falls back to converting to and from fp32 around every operation. Turning it on makes the network
 *   slower, not faster, and by a lot — it is one of the reasons a 0.58 GFLOP model was taking 44 ms on a 3.3 GHz core.
 *   `use_fp16_storage` and `use_fp16_packed` stay on: those are about how weights and buffers are *held*, which ARM
 *   does support and which halves the memory traffic.
 * - `lightmode` is **off**. It frees intermediate buffers as soon as they are no longer needed, which saves memory on
 *   a one-shot run and costs a malloc/free per layer on every frame of a live one. This network runs at a fixed input
 *   size for as long as the assist is on, so keeping the buffers is strictly better.
 *
 * The rest are the fast paths: Winograd and sgemm convolutions, the packed layout the NEON kernels want, and
 * flushing denormals, which are rare in this data and expensive to handle.
 */
void applyCommonOptions(ncnn::Option& opt) {
    opt.lightmode = false;
    opt.use_packing_layout = true;
    opt.use_fp16_packed = true;
    opt.use_fp16_storage = true;
    opt.use_fp16_arithmetic = false;
    opt.use_sgemm_convolution = true;
    opt.use_winograd_convolution = true;
    opt.openmp_blocktime = kSpinWaitMs;
    opt.flush_denormals = 3;  // tiny float values are flushed to zero, which is faster on ARM

    // Int8 inference is decided per model — see [useInt8IfTheModelWantsIt], which runs after this and overrides it.
    // It is set explicitly rather than left to the default so that a reader can see where the decision is made: ncnn
    // documents this flag as "enabled by default", and a model whose weights are float32 must not be read as int8 any
    // more than the reverse.
    opt.use_int8_inference = false;
}

/**
 * Turns on int8 inference when the model's `.param` says its weights are quantised.
 *
 * A quantised ncnn model marks each convolution with an `int8_scale_term` — the `8=` field on the layer line, which is
 * 1 or 2 depending on whether the scales are per-layer or per-channel. The `.bin` then holds those weights as one byte
 * each plus their scales, which is why a quantised model of the same graph is a quarter the size on disk.
 *
 * Reading such a file with `use_int8_inference = false` does not fail: ncnn takes the bytes as float32, gets four times
 * as many weights as the layer declared, and every layer after the first is reading from the wrong offset. The network
 * still runs, still produces a `(6, 3024)` tensor of the right shape, and the tensor is nonsense. That is what a
 * "the model has no effect" report looks like from the inside — nothing errors, the boxes are just wrong.
 *
 * The check is on the param text, because that is where the marker is and it costs one pass over a file already being
 * read. It returns the number of quantised layers it found, which the caller logs: a model that reports zero and then
 * behaves oddly is a different bug from one that reports 102.
 */
/// Set by [NcnnDetector::setAllowInt8]. Off, because turning it on crashes this build on load.
std::atomic<bool> g_allowInt8{false};

int useInt8IfTheModelWantsIt(ncnn::Option& opt, const char* paramPath) {
    if (paramPath == nullptr || paramPath[0] == '\0') {
        return 0;
    }
    std::FILE* file = std::fopen(paramPath, "rb");
    if (file == nullptr) {
        return 0;
    }
    int quantised = 0;
    char line[1024];
    bool first = true;
    while (std::fgets(line, sizeof(line), file) != nullptr) {
        if (first) {
            first = false;   // the magic number
            continue;
        }
        // A layer line: "Convolution conv_3 1 1 in0 1 0=32 ... 8=2". Only convolutions and inner products carry
        // int8_scale_term; a layer that merely has an "8=" is not a quantised one, so the type is checked too.
        const char* space = std::strchr(line, ' ');
        if (space == nullptr) {
            continue;
        }
        const size_t typeLength = static_cast<size_t>(space - line);
        const bool weighted =
            (typeLength == 12 && std::strncmp(line, "Convolution", 11) == 0) ||
            (typeLength == 21 && std::strncmp(line, "ConvolutionDepthWise", 20) == 0) ||
            (typeLength == 12 && std::strncmp(line, "InnerProduct", 12) == 0) ||
            (typeLength == 13 && std::strncmp(line, "Deconvolution", 13) == 0);
        if (!weighted) {
            continue;
        }
        // " 8=" and then a digit; matching on " 8=" keeps "18=" and "0=8" from counting.
        for (const char* at = space; (at = std::strstr(at, " 8=")) != nullptr; at += 3) {
            const char next = at[3];
            if (next == '1' || next == '2') {
                ++quantised;
                break;
            }
        }
    }
    std::fclose(file);
    if (quantised > 0) {
        // Left off, deliberately, and this is the important part of this function.
        //
        // Turning it on is the correct thing to do in principle — the weights are bytes and the layer has to know — but
        // on this build it crashes the process. `loadModelFiles` raises SIGSEGV / SEGV_ACCERR inside ncnn before a
        // single frame is captured, so the app cannot start at all. The backtrace is
        // `Java_com_aimbuddy_NativeBridge_loadModelFiles` -> ncnn -> fault, with no frame of ours in between.
        //
        // The vendored `libncnn.a` does carry the int8 kernels (`convolution_packed_int8_asimddp` and the i8mm pair
        // are defined, not undefined), and this phone reports `asimddp` and `i8mm`, so the obvious explanations are
        // both wrong. What is not known is which layer ncnn faults on and why; until that is answered, a model that
        // loads and detects nothing is strictly better than an app that cannot start.
        //
        // So the marker is detected, logged, and reported, and the app stays up. `setAllowInt8(bool)` is the way to
        // turn it on for an experiment without rebuilding, and `int8Enabled()` says what is in effect.
        if (g_allowInt8.load(std::memory_order_relaxed)) {
            opt.use_int8_inference = true;
            LOGW("Model is int8 quantised (%d layers) and int8 inference was forced on. This build of ncnn is known to "
                 "fault on load with it on; if the app is still running, the fault is conditional and worth recording.",
                 quantised);
            return quantised;
        }
        LOGW("Model is int8 quantised (%d weighted layers carry int8_scale_term) but int8 inference is off: "
             "enabling it crashes this build of ncnn on load, so the weights are read as float32 and the detections "
             "will be wrong. This needs the ncnn int8 path fixed, not a setting changed.",
             quantised);
    } else {
        LOGI("Model is float32 (no int8_scale_term): int8 inference off");
    }
    return quantised;
}

/// A flat grey image of the given size, used to probe and time the network.
ncnn::Mat makeProbeImage(int size) {
    ncnn::Mat image(size, size, 3);
    image.fill(kProbeGrey);
    return image;
}

/// Pointer to the first value of a detection tensor, whether ncnn stored it as 2D or as one channel.
const float* tensorData(const ncnn::Mat& tensor) {
    return tensor.dims == 3 ? static_cast<const float*>(tensor.channel(0).data)
                            : static_cast<const float*>(tensor.data);
}

}  // namespace

void NcnnDetector::setAllowInt8(bool allow) { g_allowInt8.store(allow, std::memory_order_relaxed); }
bool NcnnDetector::int8Enabled() { return g_allowInt8.load(std::memory_order_relaxed); }

bool NcnnDetector::loadNet(ncnn::Net& net, const char* paramPath, const char* binPath) const {
    if (paramPath == nullptr || binPath == nullptr || paramPath[0] == '\0' || binPath[0] == '\0') {
        LOGE("There are no model files to read");
        return false;
    }
    if (net.load_param(paramPath) != 0 || net.load_model(binPath) != 0) {
        LOGE("Could not read the model files %s and %s", paramPath, binPath);
        net.clear();
        return false;
    }
    return true;
}

bool NcnnDetector::runOnce(ncnn::Net& net, const ncnn::Mat& input, ncnn::Mat& output) const {
    ncnn::Extractor extractor = net.create_extractor();
    return extractor.input(inputIndex_, input) == 0 && extractor.extract(outputIndex_, output) == 0;
}

bool NcnnDetector::probeOutput(ncnn::Net& net, const ModelProfile& declared) {
    std::vector<int> sizes;
    if (declared.inputSize > 0) {
        sizes.push_back(declared.inputSize);
    } else {
        sizes.assign(std::begin(kProbeInputSizes), std::end(kProbeInputSizes));
    }

    // A model exported with a fixed shape only accepts its own input size, so the first size that
    // runs is the right one. A fully convolutional model accepts any size and gets the first.
    for (const int size : sizes) {
        ncnn::Mat output;
        if (!runOnce(net, makeProbeImage(size), output) || output.empty() || output.c != 1 ||
            output.elempack != 1 || output.elemsize != sizeof(float)) {
            continue;
        }
        if (learnOutput(tensorData(output), output.h, output.w, size, declared)) {
            return true;
        }
    }
    LOGE("The model did not produce a readable detection tensor");
    return false;
}

bool NcnnDetector::load(const ModelFiles& files, const ModelProfile& profile) {
    unload();
    paramPath_ = files.modelPath;
    binPath_ = files.weightsPath;

    applyCommonOptions(cpuNet_.opt);
    // Before the net reads anything: whether these weights are bytes or floats decides how they are read, and getting
    // it wrong produces a network that runs, returns the right shape, and is wrong.
    int8Quantised_ = useInt8IfTheModelWantsIt(cpuNet_.opt, paramPath_.c_str());
    cpuNet_.opt.use_vulkan_compute = false;
    cpuNet_.opt.num_threads = fastCoreThreadCount();
    if (!loadNet(cpuNet_, paramPath_.c_str(), binPath_.c_str()) || cpuNet_.input_indexes().empty() ||
        cpuNet_.output_indexes().empty()) {
        unload();
        return false;
    }
    inputIndex_ = cpuNet_.input_indexes()[0];
    outputIndex_ = cpuNet_.output_indexes()[0];

    if (!probeOutput(cpuNet_, profile)) {
        unload();
        return false;
    }

    active_ = &cpuNet_;
    backend_ = Backend::kCpu;
    loaded_ = true;
    return true;
}

void NcnnDetector::unload() {
    cpuNet_.clear();
    gpuNet_.clear();
    inputPool_.clear();
    active_ = nullptr;
    loaded_ = false;
    gpuLoaded_ = false;
    backend_ = Backend::kCpu;
}

float NcnnDetector::medianLatencyMs(ncnn::Net& net, const std::function<bool()>& shouldStop) {
    const ncnn::Mat probe = makeProbeImage(inputSize_);
    ncnn::Mat output;
    return medianRunMs([&] { return runOnce(net, probe, output); }, shouldStop);
}

bool NcnnDetector::useBackend(Backend backend) {
    if (!loaded_) {
        return false;
    }
    if (backend == Backend::kVulkan) {
        if (!gpuLoaded_) {
            return false;
        }
        active_ = &gpuNet_;
    } else {
        active_ = &cpuNet_;
    }
    backend_ = backend;
    return true;
}

void NcnnDetector::chooseBackend(const std::function<bool()>& shouldStop) {
    if (!loaded_) {
        return;
    }
    // Bind this thread and ncnn's CPU workers to the fast cores; the little cores stay free for the game and system.
    pinToFastCores();

    // A stop leaves the CPU net that load() set up as the backend, and nothing will run on it anyway.
    const float cpuMs = medianLatencyMs(cpuNet_, shouldStop);
    if (shouldStop()) {
        return;
    }
    float gpuMs = -1.0f;
    if (ncnn::get_gpu_count() > 0 && ncnn::get_gpu_info().type() != kGpuTypeCpu && !gpuLoaded_) {
        applyCommonOptions(gpuNet_.opt);
        // The same decision as the CPU net: the weights are the same bytes whichever backend reads them.
        useInt8IfTheModelWantsIt(gpuNet_.opt, paramPath_.c_str());
        gpuNet_.opt.use_vulkan_compute = true;
        gpuNet_.set_vulkan_device(ncnn::get_default_gpu_index());
        gpuLoaded_ = loadNet(gpuNet_, paramPath_.c_str(), binPath_.c_str());
        if (!gpuLoaded_) {
            gpuNet_.clear();
        }
    }
    if (shouldStop()) {
        return;
    }
    if (gpuLoaded_) {
        gpuMs = medianLatencyMs(gpuNet_, shouldStop);
        // A stop cuts the timing short, which is no failure: the GPU net, slow to load on some phones, stays loaded.
        if (gpuMs < 0.0f && !shouldStop()) {
            gpuNet_.clear();
            gpuLoaded_ = false;
        }
    }
    if (shouldStop()) {
        return;
    }

    bool useGpu = gpuLoaded_ && gpuIsFastEnough(cpuMs, gpuMs);
    if (useGpu && !gpuAnswersLikeCpu()) {
        // Fast and wrong is no use: the detector would see nobody, with nothing to say why.
        useGpu = false;
        gpuNet_.clear();
        gpuLoaded_ = false;
    }
    useBackend(useGpu ? Backend::kVulkan : Backend::kCpu);
    LOGI("Backend: %s (CPU %.1f ms with %d threads, GPU %.1f ms)", backendName(), cpuMs,
         cpuNet_.opt.num_threads, gpuMs);
}

bool NcnnDetector::gpuAnswersLikeCpu() {
    ncnn::Mat input(inputSize_, inputSize_, 3);
    for (int channel = 0; channel < 3; ++channel) {
        float* plane = input.channel(channel);
        for (int y = 0; y < inputSize_; ++y) {
            for (int x = 0; x < inputSize_; ++x) {
                plane[y * inputSize_ + x] = agreementPictureValue(x, y, channel);
            }
        }
    }
    ncnn::Mat cpuOutput;
    ncnn::Mat gpuOutput;
    if (!runOnce(cpuNet_, input, cpuOutput) || !runOnce(gpuNet_, input, gpuOutput)) {
        LOGW("The picture that checks the GPU against the CPU could not be run on both: the CPU is used");
        return false;
    }
    // The CPU's answer was held to this shape when the model was loaded (probeOutput); the GPU's has to match it.
    if (cpuOutput.empty() || gpuOutput.empty() || gpuOutput.c != 1 || gpuOutput.elempack != 1 ||
        gpuOutput.elemsize != sizeof(float) || gpuOutput.w != cpuOutput.w || gpuOutput.h != cpuOutput.h) {
        LOGW("The GPU's answer has another shape than the CPU's: the CPU is used");
        return false;
    }
    float error = 0.0f;
    const bool agree = outputsAgree(tensorData(cpuOutput), tensorData(gpuOutput), cpuOutput.w * cpuOutput.h, &error);
    LOGI("The GPU's answer %s the CPU's (largest difference %.1f%% of the range)", agree ? "matches" : "does not match",
         100.0f * error);
    return agree;
}

bool NcnnDetector::prepare(int slot, const RoiFrame& frame) {
    if (!loaded_ || active_ == nullptr || slot < 0 || slot >= kStageSlots) {
        return false;
    }
    const int side = frame.roi.side;
    if (side <= 0 || frame.rgba.size() < static_cast<size_t>(side) * static_cast<size_t>(side) * 4) {
        return false;
    }
    Slot& target = slots_[slot];
    stage_[slot].prepared = false;
    stage_[slot].inferred = false;
    stage_[slot].roi = frame.roi;
    stage_[slot].geometry = frame.geometry;
    stage_[slot].captureNs = frame.captureTimeNs;

    // One pass converts RGBA to RGB and resizes the region to the network input size. This is CPU work and it is
    // the only part of the journey that touches the captured pixels: everything after it reads the network's input.
    target.input = ncnn::Mat::from_pixels_resize(frame.rgba.data(), ncnn::Mat::PIXEL_RGBA2RGB, side, side,
                                                 side * 4, inputSize_, inputSize_, &inputPool_);
    if (target.input.empty()) {
        return false;
    }
    static const float kMean[3] = {0.0f, 0.0f, 0.0f};
    static const float kScale[3] = {1.0f / 255.0f, 1.0f / 255.0f, 1.0f / 255.0f};
    target.input.substract_mean_normalize(kMean, kScale);
    stage_[slot].prepared = true;
    return true;
}

bool NcnnDetector::infer(int slot) {
    if (!loaded_ || active_ == nullptr || slot < 0 || slot >= kStageSlots) {
        return false;
    }
    Slot& target = slots_[slot];
    if (!stage_[slot].prepared || target.input.empty()) {
        return false;
    }
    stage_[slot].inferred = false;
    const auto start = std::chrono::steady_clock::now();
    ncnn::Mat output;
    if (!runOnce(*active_, target.input, output) || output.empty() || output.elempack != 1 ||
        output.elemsize != sizeof(float)) {
        return false;
    }
    target.output = output;
    stage_[slot].inferMs =
        std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - start).count();
    stage_[slot].inferred = true;
    return true;
}

bool NcnnDetector::decode(int slot, DetectionBatch& batch) {
    if (!loaded_ || slot < 0 || slot >= kStageSlots || !stage_[slot].inferred) {
        return false;
    }
    const Slot& source = slots_[slot];
    if (source.output.empty()) {
        return false;
    }
    decodeOutput(tensorData(source.output), source.output.h, source.output.w, stage_[slot], batch);
    stage_[slot].prepared = false;   // the slot is free again: the caller may prepare the next frame into it
    stage_[slot].inferred = false;
    return true;
}

}  // namespace aimbuddy
