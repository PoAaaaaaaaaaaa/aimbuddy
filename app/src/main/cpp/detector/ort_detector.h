#ifndef AIMBUDDY_DETECTOR_ORT_DETECTOR_H
#define AIMBUDDY_DETECTOR_ORT_DETECTOR_H

#include <functional>
#include <string>
#include <vector>

#include "../core/model_tensors.h"
#include "../ort/onnxruntime_c_api.h"
#include "detector.h"

namespace aimbuddy {

/**
 * Runs a `.onnx` export of a YOLO-style detector on ONNX Runtime, on the phone's NPU.
 *
 * The point of this format is the Hexagon tensor processor: a `yolov8n` at 384 px takes about 0.9 ms there against
 * 22 ms on the CPU, which is why the model is exported to ONNX at all. ONNX Runtime's QNN execution provider compiles
 * the graph on the DSP the first time a session is made (about 0.7 s) and then hands back one fused node per frame.
 *
 * Whether that actually happens is not something to assume: the provider silently falls back to the CPU when it
 * cannot start, which turns a 0.9 ms model into a 22 ms one with no error anywhere. So [load] asks for the QNN
 * provider first and reports which one it got through [backendName], and a build whose QAIRT libraries are missing or
 * too old shows "CPU (ORT)" in the readout rather than pretending.
 *
 * The model this was written for takes `[1, 384, 384, 3]` floats in 0..1, interleaved, no letterboxing — the app
 * crops a square region of the screen, so a plain resize is the whole of the mapping. It answers with `[1, 6, 3024]`:
 * four box values in input pixels and two class scores per anchor, which is the layout the shared decoder already
 * understands.
 */
class OrtDetector final : public Detector {
public:
    OrtDetector() = default;
    ~OrtDetector() override { unload(); }

    bool load(const ModelFiles& files, const ModelProfile& profile) override;
    /**
     * Confirms the requested NPU with a warm-run timing probe on the inference worker. The
     * label is a timing heuristic, not a substitute for runtime placement or numerical validation.
     */
    void chooseBackend(const std::function<bool()>& shouldStop) override;
    bool prepare(int slot, const RoiFrame& frame) override;
    bool infer(int slot) override;
    bool decode(int slot, DetectionBatch& batch) override;
    const char* backendName() const override { return onNpu_ ? "NPU (QNN)" : "CPU (ORT)"; }
    /// Why the model is on the CPU, when it is; empty while the NPU runs it.
    const char* backendNote() const override { return npuUnavailableReason_.c_str(); }

private:
    /// Frees everything but the runtime, which lives for the process.
    void unload();
    /// Makes a session over the model, on the NPU when `useNpu`. Leaves the detector unloaded when that fails.
    bool createSession(const std::string& modelPath, bool useNpu);
    /// Reads the picture input's size and layout, and prepares the writer that fills it.
    bool readInput();
    /// Reads the answer's shape: how many rows and columns a decoded run will have.
    bool readOutput();
    /// Tells the QNN provider where QAIRT lives, and lets the FastRPC loader find the DSP-side skeleton.
    bool configureQnn();
    /// Runs `slot`'s prepared picture through the session and keeps the answer.
    bool run(int slot);
    /// Sets `onNpu_` from what the session actually did; see the definition for why the clock is the only witness.
    bool confirmNpuByTiming();

    const OrtApi* api_ = nullptr;
    OrtEnv* env_ = nullptr;
    OrtSession* session_ = nullptr;
    OrtMemoryInfo* memory_ = nullptr;
    OrtAllocator* allocator_ = nullptr;
    char* inputName_ = nullptr;
    char* outputName_ = nullptr;
    bool onNpu_ = false;
    /// Whether the QNN provider was asked for at all: what `chooseBackend` needs before it can confirm by timing.
    bool requestedNpu_ = false;
    /// Why the NPU was not used: set when it was skipped or refused, empty while it is in use.
    std::string npuUnavailableReason_;
    int rows_ = 0;   ///< Rows of the answer: 6 for a two class export with boxes first.
    int cols_ = 0;   ///< Columns of the answer: the number of anchors, 3024 at 384 px.
    /**
     * Whether the first run's output shape has been checked against the declared one.
     *
     * Decoding borrows the runtime's float32 output directly. Validate the first output against
     * the model's declared size before decoding, then reuse the fixed-shape allocation per slot.
     */
    bool shapeChecked_ = false;
    /// Reuse each slot's runtime-owned CPU output allocation. Providers rejecting preallocated
    /// outputs fall back once to retaining a fresh output until that slot is reused.
    bool reuseOutput_ = true;
    /// Whether `output`'s element count is `expected`, for that one check.
    bool answerShapeMatches(OrtValue* output, size_t expected);
    InputWriter inputWriter_;
    std::vector<uint8_t> resized_;   ///< The region shrunk to the input size, when it is larger.
    /// What each slot holds between the stages, in the layout the model asked for.
    struct Slot {
        std::vector<float> input;    ///< The prepared picture.
        OrtValue* outputValue = nullptr;  ///< Owns the output until this slot is consumed/reused.
        const float* answer = nullptr;   ///< Borrowed from outputValue; never copied to another vector.
        /**
         * The OrtValue that wraps `input`, made once and reused.
         *
         * It points at `input.data()`, so it has to be rebuilt whenever that vector reallocates — which happens at
         * load and never again, since the size is fixed by the model. Rebuilding it here costs an OrtValue
         * allocation per frame otherwise, together with the release, on the thread that has the least time to spare.
         */
        OrtValue* inputValue = nullptr;
        /// The buffer `inputValue` was built around. A different address means the vector reallocated and the
        /// wrapper points at freed memory, so it has to be remade — a size comparison alone would miss a vector
        /// that reallocated to the same length.
        const void* inputValueData = nullptr;
    };
    Slot slots_[kStageSlots];
};

}  // namespace aimbuddy

#endif  // AIMBUDDY_DETECTOR_ORT_DETECTOR_H