#ifndef AIMBUDDY_DETECTOR_ORT_RUNTIME_H
#define AIMBUDDY_DETECTOR_ORT_RUNTIME_H

#include <string>

#include "../ort/onnxruntime_c_api.h"

namespace aimbuddy {

/**
 * ONNX Runtime, opened the first time it is asked for and kept for the life of the process.
 *
 * The app does not link ONNX Runtime: it is `dlopen`ed from the app's own native library directory, the same way
 * LiteRT is. A player who never loads a `.onnx` model never pays for the 24 MB it occupies on disk, and a build that
 * ships without it still runs NCNN models.
 *
 * ONNX Runtime brings the QNN execution provider with it, and that provider in turn loads Qualcomm's QAIRT libraries
 * — which must be next to it, because the ones in `/vendor/lib64` on this class of phone are too old for the provider
 * to accept (2.21 against the 2.28 it requires). [nativeLibraryDir] is what both paths are built from.
 *
 * Returns null, with the reason logged, when the library is not there or does not offer the API this build was
 * compiled against.
 */
const OrtApi* ortRuntime();

/**
 * The directory this library itself was installed to (`.../lib/arm64`), found with `dladdr` rather than passed down
 * from Java: it is where the QAIRT libraries and the model share a parent, and it needs no plumbing to stay right.
 * Empty when it cannot be worked out.
 */
const std::string& nativeLibraryDir();

/// Whether `path` names a readable file.
bool fileExists(const std::string& path);

}  // namespace aimbuddy

#endif  // AIMBUDDY_DETECTOR_ORT_RUNTIME_H
