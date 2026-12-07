#ifndef AIMBUDDY_DETECTOR_DETECTOR_H
#define AIMBUDDY_DETECTOR_DETECTOR_H

#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <string>

#include "../capture/roi_capture.h"
#include "../core/detection_batch.h"
#include "../core/detection_decoder.h"
#include "../core/model_profile.h"

namespace aimbuddy {

/// The formats a detection model comes in. The numbers are the ones Kotlin passes (ModelFiles.formatCode).
enum class ModelFormat : int {
    kNcnn = 0,    ///< A .param file and a .bin file, run by NCNN.
    kTflite = 1,  ///< One .tflite file, run by LiteRT.
    kOnnx = 2,    ///< One .onnx file, run by ONNX Runtime — on the NPU through its QNN provider when QAIRT is shipped.
};

/// The format Kotlin names by `code`; false for a number this build does not know.
bool modelFormatFromCode(int code, ModelFormat* format);

/// Where a model's files are.
struct ModelFiles {
    ModelFormat format = ModelFormat::kNcnn;
    std::string modelPath;     ///< The NCNN .param file, or the .tflite file.
    std::string weightsPath;   ///< The NCNN .bin file; empty for a .tflite model, which holds its weights.
};

/**
 * One frame's journey through the detector, between the steps that can run on different threads.
 *
 * The three steps are not equally expensive and they do not need the same processor: resizing and
 * normalising the picture is CPU work, running the network is whatever processor was chosen (often the
 * GPU), and decoding the answer back into boxes is CPU work again. On a phone they cost roughly
 * 1 : 10 : 1, so running them back to back leaves the CPU idle for the whole inference and the GPU idle
 * for both ends of it.
 *
 * This is what a slot holds while a frame is between two of those steps. Two slots are enough to have
 * one frame being prepared or decoded while the other runs.
 */
struct StageFrame {
    RoiRect roi;                            ///< Where the square sits in the capture image.
    CaptureGeometry geometry;               ///< Grid sizes in effect when the frame was taken.
    int64_t captureNs = 0;                  ///< When the frame was on screen (steady clock).
    float inferMs = 0.0f;                   ///< How long the network took on this frame.
    bool prepared = false;                  ///< prepare() has filled this slot; infer() may run on it.
    bool inferred = false;                  ///< infer() has run and left an answer for decode().
};

/**
 * Runs the user's detection model on the centre region of each captured frame.
 *
 * Users train their own models, so nothing about a model is assumed beyond what it tells us: the
 * input size, the output layout and the coordinate units are worked out when it loads, and what each
 * class means comes from the ModelProfile. A subclass per format runs the network; what its answer
 * means, and turning it into targets on the screen, is the same for every format and lives here.
 *
 * A frame is taken through three calls rather than one: [prepare] on the CPU, [infer] on whatever runs
 * the network, [decode] on the CPU again. That split is what lets two frames be inside the detector at
 * once — the CPU prepares frame N+1 and decodes frame N-1 while frame N is in the network. [detect]
 * runs the three back to back for callers that have no reason to split them.
 *
 * Threading: [prepare] and [decode] may be called from one thread and [infer] from another, on
 * different slots. Nothing else may overlap: two calls that name the same slot are never in flight at
 * once, which is what the two slots are for. setMinScore() may be called from anywhere.
 */
class Detector {
public:
    virtual ~Detector() = default;
    Detector(const Detector&) = delete;
    Detector& operator=(const Detector&) = delete;

    /**
     * Loads the model and works out its input size and output layout with a trial run. Returns
     * false, leaving the detector unloaded, if the files are not there or the model cannot be used.
     */
    virtual bool load(const ModelFiles& files, const ModelProfile& profile) = 0;

    /**
     * Times the model on each processor it can run on and keeps the fastest. Call it on the thread
     * that will run detect(): it also pins that thread to the fast cores.
     *
     * The timing takes seconds on a slow phone, and whoever stops the assist waits for it, so
     * `shouldStop` is asked between its steps: once it says true the timing ends and the CPU stays
     * the backend. A step already under way (loading the network onto the GPU) is not cut short.
     */
    virtual void chooseBackend(const std::function<bool()>& shouldStop) = 0;

    /// Called on the inference thread before it exits. Thread-affine delegates must be released
    /// here, so a later start does not reuse a GPU context made on a dead thread.
    virtual void releaseThreadResources() {}

    /// How many frames can be inside the detector at once: one in the network, one being prepared or decoded.
    static constexpr int kStageSlots = 2;

    /**
     * CPU: reads `frame`'s picture into `slot`, resized and normalised the way the network wants it. No
     * network runs here, and nothing is decoded.
     *
     * `slot` is free when this is called: whoever calls it has already had the answer of the previous run
     * on that slot decoded, so this may overwrite whatever was there.
     */
    virtual bool prepare(int slot, const RoiFrame& frame) = 0;

    /**
     * The network: runs what [prepare] left in `slot`. Called on the thread that will run every inference,
     * which is the thread [chooseBackend] must have timed the processors on.
     */
    virtual bool infer(int slot) = 0;

    /**
     * CPU: turns `slot`'s answer into boxes in screen pixels, strongest first, stamped with the frame's
     * time and how long the network took. False when the run failed or the answer was unreadable.
     */
    virtual bool decode(int slot, DetectionBatch& batch) = 0;

    /**
     * The three steps back to back on slot 0. This is the whole of the old one-call interface: a caller that
     * does not want two frames in flight at once can keep using it and get exactly the behaviour it had.
     */
    bool detect(const RoiFrame& frame, DetectionBatch& batch);

    /// What runs the network, for the readout. It starts with "GPU" when a graphics processor does.
    virtual const char* backendName() const = 0;

    /**
     * Why the network is not on the fastest processor it could have used, in a form fit for a readout; empty when it is.
     *
     * Only the ONNX format has anything to say here: its NPU either takes the graph or leaves it to the CPU, and a
     * player looking at a slow run deserves to know which of those happened and why. The other formats choose their
     * processor by timing it, so there is nothing hidden to report — they answer with an empty string.
     */
    virtual const char* backendNote() const { return ""; }

    bool isLoaded() const { return loaded_; }

    /// Width and height of the network input, in pixels.
    int inputSize() const { return inputSize_; }

    /// What each class means, with defaults filled in for a model that came without a description.
    const ModelProfile& profile() const { return profile_; }

    /// Lowest score worth reporting; weaker candidates are dropped while decoding. Thread safe.
    void setMinScore(float score) { minScore_.store(score, std::memory_order_relaxed); }

protected:
    Detector() = default;

    /**
     * Learns from the output of a run on a probe picture how the output is laid out and what each
     * class means, and keeps that with the input size. Returns false when the tensor cannot be a
     * detector's output.
     */
    bool learnOutput(const float* data, int rows, int cols, int inputSize, const ModelProfile& declared);

    /// Decodes one output tensor into `batch`, stamped with the frame's time and how long the network took.
    void decodeOutput(const float* data, int rows, int cols, const StageFrame& frame, DetectionBatch& batch) const;

    /// The per-slot bookkeeping [prepare], [infer] and [decode] fill in. Subclasses own the pixels.
    StageFrame stage_[kStageSlots];

    bool loaded_ = false;
    int inputSize_ = 0;
    ModelProfile profile_;
    DecodeSpec spec_;

private:
    std::atomic<float> minScore_{0.12f};
};

/// A detector for models of the given format, not loaded yet.
std::unique_ptr<Detector> makeDetector(ModelFormat format);

}  // namespace aimbuddy

#endif  // AIMBUDDY_DETECTOR_DETECTOR_H