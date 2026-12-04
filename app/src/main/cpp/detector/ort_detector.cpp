#include "ort_detector.h"

#include <ncnn/mat.h>

#include <chrono>
#include <cstdlib>
#include <cstring>

#include "../settings.h"
#include "../utils/logger.h"
#include "ort_runtime.h"

namespace aimbuddy {

namespace {

/// Bytes per pixel of the RGBA pictures the capture hands over.
constexpr int kRgbaBytes = 4;

/// The grey of the picture used to probe the model: 0.45 of full brightness, as for the other formats.
constexpr uint8_t kProbeGrey = 115;

/// The most dimensions a picture input or a detection output has.
constexpr int kMaxDims = 4;

/// The QAIRT libraries the QNN provider loads, by the names they must have next to the app's own library.
constexpr const char* kQnnBackendLibrary = "libQnnHtp.so";

/**
 * Opens the model with the QNN provider's own defaults overridden for one job: a fixed graph on the DSP for as long as
 * the session lives, compiled once, run flat out.
 *
 * `enable_htp_fp16_precision` is off on purpose. Left on, the whole graph runs in half precision, which is both slower
 * here and further from the float32 answer the model was trained to give; off, the provider quantises the weights and
 * uses the integer path the DSP is built for.
 */
struct QnnOption {
    const char* key;
    const char* value;
};

constexpr const char* kFp16Key = "enable_htp_fp16_precision";

/// Reports a status from a call whose failure is not fatal on its own: the next call says whether the session works.
void noteIfFailed(const OrtApi& api, OrtStatus* status, const char* what) {
    if (status == nullptr) {
        return;
    }
    LOGW("%s: %s", what, api.GetErrorMessage(status));
    api.ReleaseStatus(status);
}

}  // namespace

/**
 * Sets `onNpu_` from what the session actually did, not from what it was asked for.
 *
 * ONNX Runtime does not report provider placement through its C API (`SessionGetProviders` is a C++/Java API only),
 * and it does not report failure either: when the QNN backend cannot start — QAIRT too old, the DSP refusing the
 * graph — `CreateSession` still succeeds and every node is quietly left to the CPU. That is how a phone with a stale
 * `/vendor/lib64/libQnnHtp.so` came to claim "NPU (QNN)" while running at 64 ms a frame.
 *
 * The one thing that cannot lie is the clock, and the gap is not a subtle one: this model takes about 0.85 ms on the
 * DSP and 60 ms or more on the CPU, so any threshold in between separates them. The probe runs the session a few times
 * and keeps the fastest, because the first run after a session is made pays for the DSP's own finalisation.
 */
bool OrtDetector::confirmNpuByTiming() {
    constexpr int kProbeRuns = 3;
    // Three times the DSP's cost and well under a third of the CPU's: this model cannot land between 2.5 ms and 60 ms.
    constexpr float kMaxNpuMs = 5.0f;
    if (session_ == nullptr) {
        onNpu_ = false;
        return false;
    }
    float best = 1e9f;
    for (int i = 0; i < kProbeRuns; ++i) {
        const auto began = std::chrono::steady_clock::now();
        const bool ok = run(0);
        const float ms = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - began).count();
        if (!ok) {
            npuUnavailableReason_ = "the probe run through the QNN provider failed";
            onNpu_ = false;
            return false;
        }
        if (ms < best) {
            best = ms;
        }
    }
    if (best > kMaxNpuMs) {
        npuUnavailableReason_ = "the DSP accepted no part of the graph (" + std::to_string(best) + " ms a frame)";
        LOGW("%s", npuUnavailableReason_.c_str());
        onNpu_ = false;
        return false;
    }
    LOGI("The NPU runs the model in %.2f ms a frame", best);
    onNpu_ = true;
    return true;
}

void OrtDetector::unload() {
    if (api_ != nullptr) {
        if (session_ != nullptr) {
            api_->ReleaseSession(session_);
        }
        if (allocator_ != nullptr) {
            if (inputName_ != nullptr) {
                allocator_->Free(allocator_, inputName_);
            }
            if (outputName_ != nullptr) {
                allocator_->Free(allocator_, outputName_);
            }
        }
        if (memory_ != nullptr) {
            api_->ReleaseMemoryInfo(memory_);
        }
        if (env_ != nullptr) {
            api_->ReleaseEnv(env_);
        }
    }
    session_ = nullptr;
    memory_ = nullptr;
    inputName_ = nullptr;
    outputName_ = nullptr;
    env_ = nullptr;
    allocator_ = nullptr;
    api_ = nullptr;
    onNpu_ = false;
    loaded_ = false;
    // Cleared here rather than in `load`, so a reason from a previous model never outlives it: the readout shows this
    // string, and a stale one would blame the wrong cause.
    npuUnavailableReason_.clear();
}

bool OrtDetector::configureQnn() {
    const std::string dir = nativeLibraryDir();
    if (dir.empty()) {
        npuUnavailableReason_ = "the app's native library directory could not be worked out";
        LOGW("%s, so the NPU cannot be reached", npuUnavailableReason_.c_str());
        return false;
    }
    const std::string backend = dir + "/" + kQnnBackendLibrary;
    if (!fileExists(backend)) {
        npuUnavailableReason_ = "no QAIRT backend at " + backend;
        LOGW("%s, so the model will run on the CPU", npuUnavailableReason_.c_str());
        return false;
    }
    // The prepare library compiles the graph for the DSP. Without it every operation fails to validate, which is worth
    // catching here rather than letting it turn into "the provider accepted no nodes" further down.
    const std::string prepare = dir + "/libQnnHtpPrepare.so";
    if (!fileExists(prepare)) {
        npuUnavailableReason_ = "no QNN graph compiler at " + prepare;
        LOGW("%s, so the model will run on the CPU", npuUnavailableReason_.c_str());
        return false;
    }
    // The DSP-side skeleton is not linked into the app and cannot be: it is a 32-bit Hexagon library that FastRPC
    // pushes to the DSP. It is looked for along ADSP_LIBRARY_PATH, which by default has the vendor's too-old copy of
    // QAIRT on it — this puts the app's copy first, and keeps the vendor paths as a fallback for the audio/adsprpc
    // libraries that must still come from there.
    const std::string adsp = dir + ";/vendor/lib64;/vendor/lib/rfsa/adsp";
    setenv("ADSP_LIBRARY_PATH", adsp.c_str(), 1);
    return true;
}

bool OrtDetector::createSession(const std::string& modelPath, bool useNpu) {
    OrtStatus* status = nullptr;
    if (env_ == nullptr) {
        status = api_->CreateEnv(ORT_LOGGING_LEVEL_WARNING, "aimbuddy", &env_);
        if (status != nullptr) {
            LOGE("ONNX Runtime could not start: %s", api_->GetErrorMessage(status));
            api_->ReleaseStatus(status);
            return false;
        }
    }
    OrtSessionOptions* options = nullptr;
    status = api_->CreateSessionOptions(&options);
    if (status != nullptr || options == nullptr) {
        LOGE("Session options could not be made: %s", status == nullptr ? "no options" : api_->GetErrorMessage(status));
        if (status != nullptr) {
            api_->ReleaseStatus(status);
        }
        return false;
    }
    // The allocator and the memory descriptor are what the per-frame tensors are made with, so they exist before the
    // session does: a session that cannot be made would otherwise leak them.
    if (allocator_ == nullptr) {
        status = api_->GetAllocatorWithDefaultOptions(&allocator_);
        if (status != nullptr) {
            LOGE("The default allocator could not be got: %s", api_->GetErrorMessage(status));
            api_->ReleaseStatus(status);
            api_->ReleaseSessionOptions(options);
            return false;
        }
    }
    if (memory_ == nullptr) {
        status = api_->CreateCpuMemoryInfo(OrtArenaAllocator, OrtMemTypeDefault, &memory_);
        if (status != nullptr) {
            LOGE("A CPU memory descriptor could not be made: %s", api_->GetErrorMessage(status));
            api_->ReleaseStatus(status);
            api_->ReleaseSessionOptions(options);
            return false;
        }
    }
    noteIfFailed(*api_, api_->SetSessionGraphOptimizationLevel(options, ORT_ENABLE_ALL), "The optimisation level was refused");
    // One thread: on the NPU the graph is one node and the CPU threads would only fight the capture for the fast cores.
    noteIfFailed(*api_, api_->SetIntraOpNumThreads(options, 1), "The intra-op thread count was refused");
    noteIfFailed(*api_, api_->SetInterOpNumThreads(options, 1), "The inter-op thread count was refused");

    bool configured = true;
    std::string backend;
    if (useNpu) {
        if (!configureQnn()) {
            configured = false;
        } else {
            backend = nativeLibraryDir() + "/" + kQnnBackendLibrary;
            npuUnavailableReason_.clear();
            const QnnOption qnn[] = {
                {"backend_path", backend.c_str()},
                {"htp_arch", "75"},
                {"soc_model", "57"},
                {kFp16Key, "0"},
                // Let the provider pick the fastest layout for the DSP, once, at the cost of a slower first session.
                {"htp_graph_finalization_optimization_mode", "3"},
                {"htp_performance_mode", "burst"},
            };
            const char* keys[6] = {};
            const char* values[6] = {};
            for (int i = 0; i < 6; ++i) {
                keys[i] = qnn[i].key;
                values[i] = qnn[i].value;
            }
            status = api_->SessionOptionsAppendExecutionProvider(options, "QNN", keys, values, 6);
            if (status != nullptr) {
                // The commonest reason on this hardware is a QAIRT older than the provider accepts, which it reports
                // as "Unable to find a valid interface". Falling back to the CPU is better than refusing to start.
                LOGW("The QNN provider could not be added: %s", api_->GetErrorMessage(status));
                api_->ReleaseStatus(status);
                configured = false;
            }
        }
    }
    if (configured) {
        status = api_->CreateSession(env_, modelPath.c_str(), options, &session_);
        api_->ReleaseSessionOptions(options);
        if (status != nullptr) {
            LOGE("The model could not be opened: %s", api_->GetErrorMessage(status));
            if (useNpu) {
                // The provider was added, so the failure can be its doing: record it, and let the caller retry on the
                // CPU rather than reporting a model that could not be read at all.
                npuUnavailableReason_ = api_->GetErrorMessage(status);
            }
            api_->ReleaseStatus(status);
            session_ = nullptr;
            onNpu_ = false;
            return false;
        }
        // The provider was added, but that is not proof it will be used: `load` confirms by timing once the session can run.
        onNpu_ = useNpu;
    } else {
        api_->ReleaseSessionOptions(options);
        return false;
    }

    if (inputName_ == nullptr) {
        status = api_->SessionGetInputName(session_, 0, allocator_, &inputName_);
        if (status != nullptr || inputName_ == nullptr) {
            LOGE("The model's input has no name: %s", status == nullptr ? "none" : api_->GetErrorMessage(status));
            if (status != nullptr) {
                api_->ReleaseStatus(status);
            }
            return false;
        }
    }
    if (outputName_ == nullptr) {
        status = api_->SessionGetOutputName(session_, 0, allocator_, &outputName_);
        if (status != nullptr || outputName_ == nullptr) {
            LOGE("The model's answer has no name: %s", status == nullptr ? "none" : api_->GetErrorMessage(status));
            if (status != nullptr) {
                api_->ReleaseStatus(status);
            }
            return false;
        }
    }
    return true;
}

bool OrtDetector::readInput() {
    OrtTypeInfo* info = nullptr;
    OrtStatus* status = api_->SessionGetInputTypeInfo(session_, 0, &info);
    if (status != nullptr) {
        LOGE("The model's input could not be read: %s", api_->GetErrorMessage(status));
        api_->ReleaseStatus(status);
        return false;
    }
    const OrtTensorTypeAndShapeInfo* shape = nullptr;
    status = api_->CastTypeInfoToTensorInfo(info, &shape);
    if (status != nullptr) {
        LOGW("The model's input type is not a tensor: %s", api_->GetErrorMessage(status));
        api_->ReleaseStatus(status);
    }
    size_t dimCount = 0;
    ONNXTensorElementDataType element = ONNX_TENSOR_ELEMENT_DATA_TYPE_UNDEFINED;
    int dims[kMaxDims] = {};
    bool ok = shape != nullptr && api_->GetDimensionsCount(shape, &dimCount) == nullptr &&
              dimCount <= static_cast<size_t>(kMaxDims);
    if (ok) {
        int64_t raw[kMaxDims] = {};
        ok = api_->GetDimensions(shape, raw, dimCount) == nullptr;
        for (size_t i = 0; ok && i < dimCount; ++i) {
            dims[i] = static_cast<int>(raw[i]);
        }
        ok = ok && api_->GetTensorElementType(shape, &element) == nullptr;
    }
    // `shape` is borrowed from `info`, not owned: releasing it here would free memory `info` still owns.
    api_->ReleaseTypeInfo(info);
    if (!ok) {
        LOGE("The model has no readable picture input");
        return false;
    }
    if (element != ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT) {
        LOGE("The model's input is not float32 (type %d); only float exports are supported", static_cast<int>(element));
        return false;
    }
    int size = 0;
    PixelLayout layout = PixelLayout::kInterleaved;
    if (!readInputShape(dims, static_cast<int>(dimCount), &size, &layout)) {
        LOGE("The model's input is not one square RGB picture");
        return false;
    }
    InputSpec spec;
    spec.size = size;
    spec.layout = layout;
    spec.element = TensorElement::kFloat32;
    if (!inputWriter_.configure(spec)) {
        LOGE("The picture writer cannot fill a %d px float input", size);
        return false;
    }
    if (size != 384) {
        LOGW("The model runs at %d px; it was exported at 384", size);
    }
    return true;
}

bool OrtDetector::readOutput() {
    OrtTypeInfo* info = nullptr;
    OrtStatus* status = api_->SessionGetOutputTypeInfo(session_, 0, &info);
    if (status != nullptr) {
        LOGE("The model's answer could not be read: %s", api_->GetErrorMessage(status));
        api_->ReleaseStatus(status);
        return false;
    }
    const OrtTensorTypeAndShapeInfo* shape = nullptr;
    status = api_->CastTypeInfoToTensorInfo(info, &shape);
    if (status != nullptr) {
        LOGW("The model's answer is not a tensor: %s", api_->GetErrorMessage(status));
        api_->ReleaseStatus(status);
    }
    size_t dimCount = 0;
    int dims[kMaxDims] = {};
    bool ok = shape != nullptr && api_->GetDimensionsCount(shape, &dimCount) == nullptr &&
              dimCount <= static_cast<size_t>(kMaxDims);
    if (ok) {
        int64_t raw[kMaxDims] = {};
        ok = api_->GetDimensions(shape, raw, dimCount) == nullptr;
        for (size_t i = 0; ok && i < dimCount; ++i) {
            dims[i] = static_cast<int>(raw[i]);
        }
    }
    // Same as above: `shape` belongs to `info`.
    api_->ReleaseTypeInfo(info);
    if (!ok || !readOutputShape(dims, static_cast<int>(dimCount), &rows_, &cols_)) {
        LOGE("The model's answer is not a detection tensor");
        return false;
    }
    return true;
}

bool OrtDetector::load(const ModelFiles& files, const ModelProfile& profile) {
    unload();
    api_ = ortRuntime();
    if (api_ == nullptr) {
        LOGE("ONNX Runtime could not be opened, so a .onnx model cannot be used");
        return false;
    }
    // The NPU first: that is the whole reason this format exists. A build without QAIRT beside it, or a phone whose
    // DSP rejects the graph, still runs — on the CPU — and says so through npuUnavailableReason().
    //
    // Two ways this can end on the CPU, and they need different handling:
    //   * the provider never got added (QAIRT missing/too old) — createSession returns false and there is no session;
    //   * the provider was added but its backend failed, and ONNX Runtime quietly left every node to the CPU — the
    //     session exists and works, and rebuilding it without QNN would only be slower to reach the same place.
    bool onNpu = createSession(files.modelPath, true);
    if (!onNpu && session_ == nullptr) {
        LOGW("The model will run on the CPU; the NPU was not available");
        if (!createSession(files.modelPath, false)) {
            unload();
            return false;
        }
    } else if (!onNpu) {
        LOGW("The model will run on the CPU; %s", npuUnavailableReason_.c_str());
    }
    if (!readInput() || !readOutput()) {
        unload();
        return false;
    }
    const int size = inputWriter_.spec().size;
    // A run on a flat grey picture shows how the answer is laid out and in what units; the answer itself is thrown
    // away, only what the decoder can learn from it is kept.
    slots_[0].input.assign(static_cast<size_t>(size) * size * 3, 0.0f);
    const std::vector<uint8_t> probe(static_cast<size_t>(size) * size * kRgbaBytes, kProbeGrey);
    inputWriter_.write(probe.data(), size * kRgbaBytes, slots_[0].input.data());
    if (!run(0)) {
        LOGE("The model did not run on a probe picture");
        unload();
        return false;
    }
    // The probe run doubles as the measurement that says whether the QNN provider actually took the graph: a session
    // that only accepted the provider's name still runs the model on the CPU, and would otherwise be reported as an
    // NPU one. `onNpu_` is settled from that timing, not from the provider having been asked for.
    //
    // It has to happen *after* `learnOutput`, because the timing runs overwrite slot 0 — the probe's answer is the only
    // sample the decoder is taught from, and it cannot be re-taken once the picture has been replaced.
    if (!learnOutput(slots_[0].answer.data(), rows_, cols_, size, profile)) {
        LOGE("The model did not produce a readable detection tensor");
        unload();
        return false;
    }
    if (onNpu_ && !confirmNpuByTiming()) {
        LOGW("The model stays on the CPU: %s", npuUnavailableReason_.c_str());
    }
    loaded_ = true;
    LOGI("ONNX Runtime loaded the model for the %s", onNpu_ ? "NPU" : "CPU");
    return true;
}

void OrtDetector::chooseBackend(const std::function<bool()>& shouldStop) {
    // Nothing to time: [load] already made the session on the DSP or gave up on it. The thread still gets pinned to
    // the fast cores by the caller, which is what this step is for in the other formats too.
    (void)shouldStop;
}

bool OrtDetector::prepare(int slot, const RoiFrame& frame) {
    if (!loaded_ || slot < 0 || slot >= kStageSlots) {
        return false;
    }
    const int side = frame.roi.side;
    if (side <= 0 || frame.rgba.size() < static_cast<size_t>(side) * static_cast<size_t>(side) * kRgbaBytes) {
        return false;
    }
    stage_[slot].prepared = false;
    stage_[slot].inferred = false;
    stage_[slot].roi = frame.roi;
    stage_[slot].geometry = frame.geometry;
    stage_[slot].captureNs = frame.captureTimeNs;
    const int size = inputWriter_.spec().size;
    const uint8_t* picture = frame.rgba.data();
    if (side != size) {
        if (resized_.size() != static_cast<size_t>(size) * size * kRgbaBytes) {
            resized_.resize(static_cast<size_t>(size) * size * kRgbaBytes);
        }
        ncnn::resize_bilinear_c4(frame.rgba.data(), side, side, side * kRgbaBytes, resized_.data(), size, size,
                                 size * kRgbaBytes);
        picture = resized_.data();
    }
    Slot& target = slots_[slot];
    const size_t values = static_cast<size_t>(size) * size * 3;
    if (target.input.size() != values) {
        target.input.assign(values, 0.0f);
    }
    inputWriter_.write(picture, size * kRgbaBytes, target.input.data());
    stage_[slot].prepared = true;
    return true;
}

bool OrtDetector::run(int slot) {
    if (session_ == nullptr || memory_ == nullptr) {
        return false;
    }
    Slot& target = slots_[slot];
    const int size = inputWriter_.spec().size;
    const int64_t shape[4] = {1, size, size, 3};
    OrtValue* input = nullptr;
    OrtStatus* status = api_->CreateTensorWithDataAsOrtValue(memory_, target.input.data(),
                                                            target.input.size() * sizeof(float), shape, 4,
                                                            ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT, &input);
    if (status != nullptr) {
        LOGE("The picture could not be handed to ONNX Runtime: %s", api_->GetErrorMessage(status));
        api_->ReleaseStatus(status);
        return false;
    }
    OrtValue* output = nullptr;
    const char* inputNames[1] = {inputName_};
    const char* outputNames[1] = {outputName_};
    status = api_->Run(session_, nullptr, inputNames, &input, 1, outputNames, 1, &output);
    api_->ReleaseValue(input);
    if (status != nullptr) {
        LOGE("The model failed to run: %s", api_->GetErrorMessage(status));
        api_->ReleaseStatus(status);
        return false;
    }
    if (output == nullptr) {
        return false;
    }
    const size_t expected = static_cast<size_t>(rows_) * cols_;
    target.answer.assign(expected, 0.0f);
    void* data = nullptr;
    status = api_->GetTensorMutableData(output, &data);
    bool ok = status == nullptr && data != nullptr;
    if (status != nullptr) {
        LOGE("The answer could not be read: %s", api_->GetErrorMessage(status));
        api_->ReleaseStatus(status);
    }
    if (ok) {
        OrtTensorTypeAndShapeInfo* shapeInfo = nullptr;
        if (api_->GetTensorTypeAndShape(output, &shapeInfo) == nullptr && shapeInfo != nullptr) {
            size_t count = 0;
            if (api_->GetTensorShapeElementCount(shapeInfo, &count) == nullptr &&
                count == target.answer.size()) {
                std::memcpy(target.answer.data(), data, count * sizeof(float));
            } else {
                ok = false;
            }
            api_->ReleaseTensorTypeAndShapeInfo(shapeInfo);
        } else {
            ok = false;
        }
    }
    api_->ReleaseValue(output);
    return ok;
}

bool OrtDetector::infer(int slot) {
    if (!loaded_ || slot < 0 || slot >= kStageSlots || !stage_[slot].prepared) {
        return false;
    }
    stage_[slot].inferred = false;
    const auto began = std::chrono::steady_clock::now();
    const bool ok = run(slot);
    const auto ended = std::chrono::steady_clock::now();
    stage_[slot].inferMs =
        std::chrono::duration<float, std::milli>(ended - began).count();
    stage_[slot].inferred = ok;
    return ok;
}

bool OrtDetector::decode(int slot, DetectionBatch& batch) {
    if (!loaded_ || slot < 0 || slot >= kStageSlots || !stage_[slot].inferred) {
        return false;
    }
    decodeOutput(slots_[slot].answer.data(), rows_, cols_, stage_[slot], batch);
    return true;
}

}  // namespace aimbuddy