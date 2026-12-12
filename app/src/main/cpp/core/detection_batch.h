#ifndef AIMBUDDY_CORE_DETECTION_BATCH_H
#define AIMBUDDY_CORE_DETECTION_BATCH_H

#include <cstdint>

#include "tracker.h"

namespace aimbuddy {

/**
 * Everything the detector learned from one frame, in screen pixels.
 *
 * It is a plain fixed-size value so it can be copied between threads without allocating.
 */
struct DetectionBatch {
    Detection detections[kMaxDetections];
    int count = 0;
    ScanRegion scanned;          ///< The part of the screen the detector examined.
    int64_t captureNs = 0;       ///< When the frame was on screen (steady clock).
    /**
     * Which result this is, counting from the start of the run.
     *
     * The aim loop is woken by every finished result and must act on each one exactly once, so it needs to tell a new
     * result from the same one announced twice. A number is the only way: two results of one picture are not
     * distinguishable by their contents, and a timestamp would make two results of the same frame look new.
     */
    uint32_t sequence = 0;
    float inferenceMs = 0.0f;    ///< Runtime inference, including its input/output handoff, not preprocessing.
    float captureWaitMs = 0.0f;  ///< Capture timestamp to the start of preprocessing.
    float preprocessMs = 0.0f;
    float queueMs = 0.0f;        ///< Prepared input waiting for the inference thread.
    float resultWaitMs = 0.0f;   ///< Finished inference waiting for CPU decoding.
    float decodeMs = 0.0f;
    float trackingMs = 0.0f;
    float observerMs = 0.0f;
};

}  // namespace aimbuddy

#endif  // AIMBUDDY_CORE_DETECTION_BATCH_H
