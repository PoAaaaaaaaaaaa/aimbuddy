#include "detector.h"

#include "../settings.h"
#include "../utils/logger.h"

namespace aimbuddy {

bool modelFormatFromCode(int code, ModelFormat* format) {
    switch (code) {
        case static_cast<int>(ModelFormat::kNcnn):
            *format = ModelFormat::kNcnn;
            return true;
        case static_cast<int>(ModelFormat::kTflite):
            *format = ModelFormat::kTflite;
            return true;
        case static_cast<int>(ModelFormat::kOnnx):
            *format = ModelFormat::kOnnx;
            return true;
        default:
            return false;
    }
}

bool Detector::learnOutput(const float* data, int rows, int cols, int inputSize, const ModelProfile& declared) {
    DecodeSpec spec;
    if (!inferDecodeSpec(data, rows, cols, declared.endToEndOutput, &spec)) {
        return false;
    }
    const int anchors = spec.layout == OutputLayout::kChannelsFirst ? cols : rows;
    if (spec.layout != OutputLayout::kEndToEnd && inferInputSize(anchors) != inputSize) {
        LOGW("Model output has %d anchors, unusual for a %d px input", anchors, inputSize);
    }
    if (declared.declaredClassCount != 0 && spec.layout != OutputLayout::kEndToEnd &&
        declared.declaredClassCount != spec.classCount) {
        LOGW("Model has %d classes but its description lists %d", spec.classCount, declared.declaredClassCount);
    }
    spec_ = spec;
    inputSize_ = inputSize;
    // No description saved with the model: the roles are guessed from how many classes it has.
    profile_ = settleProfile(declared, spec);
    LOGI("Model reads %dx%d input, output %dx%d, %d classes, %s coordinates", inputSize, inputSize, rows, cols,
         spec.classCount, spec.normalized ? "normalised" : "pixel");
    return true;
}

void Detector::decodeOutput(const float* data, int rows, int cols, const StageFrame& frame,
                            DetectionBatch& batch) const {
    DecodeParams params;
    params.minScore = minScore_.load(std::memory_order_relaxed);
    params.modelSize = inputSize_;
    decodeIntoBatch(data, rows, cols, spec_, params, profile_, frame.roi, frame.geometry, &batch);
    batch.captureNs = frame.captureNs;
    // The network's own time, not the time since the whole detect() call began: with the stages split across
    // threads the wall time around them belongs to whoever scheduled them, and a number that mixed the two would
    // read as a slower network than there is.
    batch.inferenceMs = frame.inferMs;
}

bool Detector::detect(const RoiFrame& frame, DetectionBatch& batch) {
    // Slot 0 only, and one step after another: a caller using this has no second frame in flight, so there is
    // nothing to overlap and nothing to keep in a second slot.
    if (!prepare(0, frame) || !infer(0)) {
        return false;
    }
    return decode(0, batch);
}

}  // namespace aimbuddy