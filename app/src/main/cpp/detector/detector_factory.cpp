// The one place that knows every detector format there is.
//
// It is a file of its own, and not part of detector.cpp, because that file holds the part every format shares —
// how an answer is decoded, what a picture means — and that part is compiled and tested on the development machine.
// Naming the two concrete detectors there would drag both of them, and their native libraries, into every test build
// of the shared code. Here the two includes are cheap: only the app links this.

#include "detector.h"

#include <memory>

#include "ncnn_detector.h"
#include "ort_detector.h"
#include "tflite_detector.h"

namespace aimbuddy {

std::unique_ptr<Detector> makeDetector(ModelFormat format) {
    switch (format) {
        case ModelFormat::kNcnn:
            return std::make_unique<NcnnDetector>();
        case ModelFormat::kTflite:
            return std::make_unique<TfliteDetector>();
        case ModelFormat::kOnnx:
            return std::make_unique<OrtDetector>();
    }
    return nullptr;
}

}  // namespace aimbuddy