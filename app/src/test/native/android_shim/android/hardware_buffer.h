/*
 * A stand-in for the NDK's <android/hardware_buffer.h>, for the host test build only.
 *
 * The core tests link `detector/detector.cpp`, which includes `capture/roi_capture.h`, which names
 * `AHardwareBuffer` in one function signature. Nothing on a development machine ever creates or
 * locks one — the capture side is not part of the tested core — so the type only has to exist.
 * The real header is used when the app is built with the NDK; this one is never on that include path.
 */
#ifndef AIMBUDDY_TEST_ANDROID_HARDWARE_BUFFER_H
#define AIMBUDDY_TEST_ANDROID_HARDWARE_BUFFER_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct AHardwareBuffer AHardwareBuffer;

typedef struct AHardwareBuffer_Desc {
    uint32_t width;
    uint32_t height;
    uint32_t layers;
    uint32_t format;
    uint64_t usage;
    uint32_t stride;
    uint32_t rfu0;
    uint64_t rfu1;
} AHardwareBuffer_Desc;

#ifdef __cplusplus
}
#endif

#endif  // AIMBUDDY_TEST_ANDROID_HARDWARE_BUFFER_H
