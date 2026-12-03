#include "ncnn_detector.h"

#include <ncnn/gpu.h>

#include <atomic>
#include <csetjmp>
#include <csignal>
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
        // On, and this is the whole point of reading the param.
        //
        // A quantised ncnn model stores one byte per weight and marks each weighted layer with an `int8_scale_term`.
        // Read with this flag off, ncnn takes those bytes as float32 — four times as many weights as the layer
        // declared — and every layer after the first reads from the wrong offset. On this model that does not merely
        // produce poor detections: it segfaults inside `load_model`, which is what "the app crashes when the assist
        // starts" was. With it on, the same file loads cleanly and detects correctly.
        //
        // That was verified by running this exact model through this exact archive on a host: int8 off exits with
        // SIGSEGV during load; int8 on loads, runs, and on a real game frame reports 12 anchors above 0.35 for the
        // teammate class and none for the enemy class, which matches what is in the picture.
        //
        // Only this one flag. `use_int8_storage` and `use_int8_arithmetic` are in ncnn's "options for gpu inference"
        // group; setting them on a CPU net was an earlier mistake and is what made the first attempt at this crash.
        opt.use_int8_inference = true;
        LOGI("Model is int8 quantised (%d weighted layers carry int8_scale_term): int8 inference on", quantised);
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

/**
 * Runs a piece of work with a handler installed for the two signals a bad model can raise.
 *
 * ncnn faults rather than returning an error when a `.bin` does not match its `.param` — on this project that is
 * `SIGSEGV` inside `load_model`, which without a handler kills the process and shows the player a crash with no
 * explanation. The signals are process-wide, so this is only safe because loading happens on one thread and never
 * concurrently with inference; the handler restores the previous one as it returns.
 *
 * `SIGBUS` is included because a truncated file read through a mapped buffer raises that instead on some kernels.
 */
bool NcnnDetector::loadGuarded(ncnn::Net& net, const char* paramPath, const char* binPath) const {
    static thread_local sigjmp_buf jump;
    static thread_local volatile sig_atomic_t faulted = 0;
    static thread_local const char* faultName = "";

    struct sigaction previousSegv {};
    struct sigaction previousBus {};
    struct sigaction catcher {};
    catcher.sa_sigaction = [](int sig, siginfo_t*, void*) {
        faulted = 1;
        faultName = sig == SIGSEGV ? "SIGSEGV" : "SIGBUS";
        siglongjmp(jump, 1);
    };
    sigemptyset(&catcher.sa_mask);
    catcher.sa_flags = SA_SIGINFO | SA_NODEFER;
    sigaction(SIGSEGV, &catcher, &previousSegv);
    sigaction(SIGBUS, &catcher, &previousBus);

    bool ok = false;
    faulted = 0;
    if (sigsetjmp(jump, 1) == 0) {
        ok = net.load_param(paramPath) == 0 && net.load_model(binPath) == 0;
    } else {
        ok = false;
    }

    sigaction(SIGSEGV, &previousSegv, nullptr);
    sigaction(SIGBUS, &previousBus, nullptr);

    if (faulted) {
        // Logged loudly: this is the difference between "the model files are wrong" and "the files are fine and the
        // loader is broken", and the two need different fixes.
        LOGE("The model faulted with %s while loading. The .param and .bin do not agree, or this build of ncnn cannot "
             "read this quantisation. param=%s bin=%s",
             faultName, paramPath, binPath);
        net.clear();
        return false;
    }
    return ok;
}

bool NcnnDetector::loadNet(ncnn::Net& net, const char* paramPath, const char* binPath) const {
    if (paramPath == nullptr || binPath == nullptr || paramPath[0] == '\0' || binPath[0] == '\0') {
        LOGE("There are no model files to read");
        return false;
    }
    if (!loadGuarded(net, paramPath, binPath)) {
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
    // Logged before the load so a crash inside ncnn still leaves a record of what was being loaded and how. A
    // SIGSEGV gives no chance to log afterwards, and the previous rounds of this bug were made much harder by the
    // absence of exactly these lines.
    {
        std::FILE* pf = std::fopen(binPath_.c_str(), "rb");
        long long binBytes = 0;
        unsigned char head[4] = {0, 0, 0, 0};
        if (pf != nullptr) {
            std::fseek(pf, 0, SEEK_END);
            binBytes = std::ftell(pf);
            std::fseek(pf, 0, SEEK_SET);
            if (std::fread(head, 1, 4, pf) != 4) {
                head[0] = head[1] = head[2] = head[3] = 0;
            }
            std::fclose(pf);
        }
        LOGI("Loading %s (%lld bytes, first four %02x %02x %02x %02x), int8=%d, threads=%d",
             binPath_.c_str(), binBytes, head[0], head[1], head[2], head[3], int8Quantised_,
             cpuNet_.opt.num_threads);
    }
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
