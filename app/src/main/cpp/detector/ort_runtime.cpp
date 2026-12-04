#include "ort_runtime.h"

#include <dlfcn.h>
#include <sys/stat.h>

#include <cstdlib>

#include "../utils/logger.h"

namespace aimbuddy {

namespace {

/// The runtime this app carries beside its own library.
constexpr const char* kOrtLibrary = "libonnxruntime.so";

/// Where this very function lives: `<nativeLibraryDir>/libesp_native.so`.
std::string dirOfThisLibrary() {
    Dl_info info{};
    if (dladdr(reinterpret_cast<void*>(&dirOfThisLibrary), &info) == 0 || info.dli_fname == nullptr) {
        return {};
    }
    const std::string path(info.dli_fname);
    const size_t slash = path.find_last_of('/');
    return slash == std::string::npos ? std::string() : path.substr(0, slash);
}

/// Opens ONNX Runtime and asks it for the API this translation unit was compiled against.
const OrtApi* openOrt() {
    const std::string dir = dirOfThisLibrary();
    const std::string path = dir.empty() ? std::string(kOrtLibrary) : dir + "/" + kOrtLibrary;
    void* handle = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (handle == nullptr) {
        // Not an error worth shouting about on a build that has no .onnx models: the NCNN and LiteRT paths are
        // untouched by it. It is logged because a player who imported a .onnx model will otherwise be told only
        // that the model could not be read.
        LOGW("ONNX Runtime is not installed beside the app (%s): %s", path.c_str(), dlerror());
        return nullptr;
    }
    // Deliberately never closed: an execution provider holds threads and a DSP context for as long as it lives.
    using GetApiBaseFn = const OrtApiBase* (*)();
    auto getApiBase = reinterpret_cast<GetApiBaseFn>(dlsym(handle, "OrtGetApiBase"));
    if (getApiBase == nullptr) {
        LOGE("%s exports no OrtGetApiBase: %s", path.c_str(), dlerror());
        return nullptr;
    }
    const OrtApiBase* base = getApiBase();
    const OrtApi* api = base == nullptr ? nullptr : base->GetApi(ORT_API_VERSION);
    if (api == nullptr) {
        LOGE("ONNX Runtime %s does not offer API %d; a newer library is needed",
             base == nullptr ? "?" : base->GetVersionString(), ORT_API_VERSION);
        return nullptr;
    }
    LOGI("ONNX Runtime %s opened from %s", base->GetVersionString(), path.c_str());
    return api;
}

}  // namespace

const std::string& nativeLibraryDir() {
    static const std::string dir = dirOfThisLibrary();
    return dir;
}

bool fileExists(const std::string& path) {
    if (path.empty()) {
        return false;
    }
    struct stat info{};
    return stat(path.c_str(), &info) == 0 && S_ISREG(info.st_mode);
}

const OrtApi* ortRuntime() {
    static const OrtApi* api = openOrt();
    return api;
}

}  // namespace aimbuddy