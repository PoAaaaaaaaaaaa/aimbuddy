#include "ort_detector.h"

#include <ncnn/mat.h>

#include <dirent.h>
#include <dlfcn.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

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

/// The SoC id the QNN provider is told about, and the HTP generation that goes with it.
constexpr const char* kSocModelKey = "soc_model";
constexpr const char* kHtpArchKey = "htp_arch";

/// Reports a status from a call whose failure is not fatal on its own: the next call says whether the session works.
void noteIfFailed(const OrtApi& api, OrtStatus* status, const char* what) {
    if (status == nullptr) {
        return;
    }
    LOGW("%s: %s", what, api.GetErrorMessage(status));
    api.ReleaseStatus(status);
}

/**
 * Which QAIRT is actually live in this process, and from where.
 *
 * "backend <path>" in the failure text says where QAIRT was *expected*, not what was loaded: the QNN provider
 * resolves `libQnnSystem.so` and the per-arch stub through the dynamic linker, which hands back whatever the
 * namespace offers — possibly a `/vendor/lib64` copy that predates the 2.28 the provider requires. Measured on this
 * device: 63 ms a frame through the vendor copy, 1.5 ms through the app's own 2.46, with no error from either.
 *
 * `QnnHtp_getProperty` would be the tidy answer, but the dispatch library does not export it — a probe against this
 * install read back nothing, so it is not used here. `dladdr` on a symbol the library does export gives the real
 * file instead, and the version string is read out of that file: the same fact, taken from the bytes rather than
 * from a build string the library declines to give.
 */
std::string loadedQairtIdentity() {
    // `QnnBackend_create` is exported by the dispatch library and is the symbol the provider itself calls.
    void* library = dlopen("libQnnHtp.so", RTLD_NOW | RTLD_NOLOAD);
    if (library == nullptr) {
        return {};
    }
    std::string identity;
    Dl_info info{};
    if (dladdr(dlsym(library, "QnnBackend_create"), &info) != 0 && info.dli_fname != nullptr) {
        identity = info.dli_fname;
        // Find the build string in the file. QAIRT writes it as `v2.46.0.260424121129`, and it sits far from the
        // start — past 400 KB in the library on this device — so the whole file is read rather than a fixed
        // prefix. This runs once, on the failure path, and the file is at most a few tens of megabytes.
        FILE* file = std::fopen(info.dli_fname, "rb");
        if (file != nullptr) {
            std::string bytes;
            char chunk[1 << 16];
            size_t got;
            while ((got = std::fread(chunk, 1, sizeof(chunk), file)) > 0) {
                bytes.append(chunk, got);
            }
            std::fclose(file);
            // `v<digits>.<digits>.<digits>` is the shape. QAIRT appends more — `v2.46.0` carries a fourth group —
            // so the scan takes digit groups until it runs out and requires only that there are at least two dots.
            // That minimum is what rejects `v2.metadata`, which appears in this same file.
            for (size_t i = 0; i + 8 < bytes.size(); ++i) {
                if (bytes[i] != 'v' || !std::isdigit(static_cast<unsigned char>(bytes[i + 1]))) {
                    continue;
                }
                size_t end = i + 1;
                int dots = 0;
                while (end < bytes.size() && (std::isdigit(static_cast<unsigned char>(bytes[end])) || bytes[end] == '.')) {
                    if (bytes[end] == '.') {
                        ++dots;
                    }
                    ++end;
                }
                if (dots >= 2 && end - i > 5) {
                    identity += " / ";
                    identity.append(bytes, i, end - i);
                    break;
                }
            }
        }
    }
    dlclose(library);
    return identity;
}

/**
 * What can be found out about the DSP channel from inside the app, as a short phrase for the readout.
 *
 * A graph can fail to reach the DSP for reasons that look identical from the timing: the channel is down, the skeleton
 * is somewhere the loader cannot read, or the DSP looked at the graph and refused it. This reads the two facts that are
 * visible without the loader's own logs — whether the CDSP is running, and whether this process can actually open the
 * skeleton it pointed the loader at — so a failure report says which of them holds.
 */
/// The first line of a small text file, trimmed; empty when it cannot be read.
std::string readFirstLine(const std::string& path) {
    std::string line;
    FILE* file = std::fopen(path.c_str(), "r");
    if (file == nullptr) {
        return line;
    }
    char buffer[64] = {};
    if (std::fgets(buffer, sizeof(buffer), file) != nullptr) {
        line = buffer;
        while (!line.empty() && (line.back() == '\n' || line.back() == '\r' || line.back() == ' ')) {
            line.pop_back();
        }
    }
    std::fclose(file);
    return line;
}

const char* dspChannelState() {
    static std::string state;
    state.clear();

    // The remote processor the NPU lives on. Its name differs between SoCs, so the entry is matched by name.
    //
    // On a stock device this directory is labelled `vendor_sysfs_ssr` and is not readable by an untrusted app, so
    // the read usually fails here and the line says so rather than reporting a state it never saw: "unreadable"
    // means the app is not allowed to look, not that the DSP is down. Confirming the DSP needs `cat
    // /sys/class/remoteproc/remoteproc3/state` as root, which is a different question from the one this report
    // answers.
    static const char* kRemoteprocRoot = "/sys/class/remoteproc";
    DIR* dir = opendir(kRemoteprocRoot);
    std::string cdsp = dir == nullptr ? "cdsp state unreadable (SELinux)" : "cdsp state unknown";
    if (dir != nullptr) {
        while (dirent* entry = readdir(dir)) {
            const std::string name = entry->d_name;
            if (name.find("remoteproc") != 0) {
                continue;
            }
            const std::string path = std::string(kRemoteprocRoot) + "/" + name;
            const std::string firmware = readFirstLine(path + "/firmware");
            if (firmware.find("cdsp") == std::string::npos && firmware.find("nsp") == std::string::npos) {
                continue;
            }
            const std::string running = readFirstLine(path + "/state");
            // An entry that matched but whose state will not read is still a "cannot see", not a state of its own.
            cdsp = running.empty() ? "cdsp state unreadable (SELinux)" : "cdsp " + running;
            break;
        }
        closedir(dir);
    }
    state += cdsp;

    // Whether the skeleton can be opened at all by this process. A file that cannot be read here cannot be read by a
    // loader this process hands it to, which is the difference between a QAIRT that is misplaced and one that is
    // present but unreachable.
    const std::string skeleton = nativeLibraryDir() + "/libQnnHtpV75Skel.so";
    if (fileExists(skeleton)) {
        state += "; skel readable";
    } else if (nativeLibraryDir().empty()) {
        state += "; native library dir unknown";
    } else {
        // "present but unreadable" and "absent" are different faults with different fixes; conflating them sends
        // whoever reads this after the wrong thing.
        state += access(skeleton.c_str(), F_OK) == 0 ? "; skel present but UNREADABLE at " : "; skel MISSING at ";
        state += skeleton;
    }
    return state.c_str();
}

/**
 * The SoC id QNN must be told, read off the device rather than assumed.
 *
 * `soc_model` is not a family number: it is the value the kernel publishes in `/sys/devices/soc0/soc_id`, and the
 * provider passes it straight to the DSP so the skeleton can pick a kernel set for this exact part. Getting it wrong
 * is silent from the outside — the backend loads, the graph compiles for a device that is not there, and every node
 * fails to validate, which surfaces at the far end as "the DSP accepted no part of the graph" and a CPU fallback.
 *
 * That was the state of this file: 57 was hard-coded, and this phone reports 577 (SM8650, Pineapple). The two differ
 * by a digit, which is exactly why it survived so long.
 *
 * 0 when the id cannot be read; the provider then detects the SoC itself, which is better than a wrong number.
 */
int deviceSocModel() {
    for (const char* path : {"/sys/devices/soc0/soc_id", "/sys/devices/system/soc/soc0/id"}) {
        const std::string text = readFirstLine(path);
        if (text.empty()) {
            continue;
        }
        // Strict about the value itself, lenient about the whitespace around it: a partial parse of a value this
        // consequential is worse than no value at all, but a trailing space is not a different number.
        char* end = nullptr;
        const char* begin = text.c_str();
        while (*begin == ' ' || *begin == '\t') {
            ++begin;
        }
        const long id = std::strtol(begin, &end, 10);
        while (end != nullptr && (*end == ' ' || *end == '\t')) {
            ++end;
        }
        if (end != nullptr && *end == '\0' && end != begin && id > 0 && id <= 0xFFFF) {
            return static_cast<int>(id);
        }
        LOGW("%s held %s, which is not a SoC id", path, text.c_str());
    }
    return 0;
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
 * The clock is the only witness, and the gap is not subtle: this model takes about 0.85 ms on the DSP and tens of
 * milliseconds on the CPU. But a clock read on a busy thread measures the thread, not the network — a first version of
 * this ran on the UI thread while the screen was being drawn and read 81 ms for a graph that was in fact on the DSP,
 * then threw the NPU away. So the probe:
 *
 *   * runs more times than a single sample needs, and judges the *median*, not the best — one sample can be lost to a
 *     preemption, and taking the best would make a genuinely slow run look fast when one sample got lucky;
 *   * compares against a threshold an order of magnitude above the DSP's cost, so ordinary jitter cannot cross it;
 *   * is documented as something to run off the UI thread. `chooseBackend` is the caller's hook for exactly that, and
 *     the pipeline already calls it from its own thread.
 */
bool OrtDetector::confirmNpuByTiming() {
    constexpr int kProbeRuns = 7;
    // Twenty times the DSP's cost, and an eighth of the CPU's: a measurement has to be wrong by an order of magnitude
    // in either direction before this line is crossed.
    constexpr float kMaxNpuMs = 15.0f;
    if (session_ == nullptr) {
        onNpu_ = false;
        return false;
    }
    std::vector<float> times;
    times.reserve(kProbeRuns);
    for (int i = 0; i < kProbeRuns; ++i) {
        const auto began = std::chrono::steady_clock::now();
        const bool ok = run(0);
        const float ms = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - began).count();
        if (!ok) {
            npuUnavailableReason_ = "the probe run through the QNN provider failed";
            onNpu_ = false;
            return false;
        }
        times.push_back(ms);
    }
    // The median of the runs after the first: the first pays for the DSP's own finalisation, and the rest are steady.
    std::vector<float> steady(times.begin() + 1, times.end());
    std::sort(steady.begin(), steady.end());
    const float median = steady[steady.size() / 2];
    if (median > kMaxNpuMs) {
        // The reason is what the readout shows, so it carries what decides the next question: where QAIRT was expected,
        // what the loader was told, and whether the DSP channel itself is up. Those three separate the causes that all
        // look alike from here — a path this process cannot read, a loader that never saw it, and a graph the DSP
        // refused to compile.
        char reason[512] = {};
        const std::string loaded = loadedQairtIdentity();
        std::snprintf(reason, sizeof(reason),
                      "the DSP accepted no part of the graph (%.1f ms a frame); backend %s (%s); ADSP_LIBRARY_PATH %s; %s",
                      median, (nativeLibraryDir() + "/" + kQnnBackendLibrary).c_str(),
                      loaded.empty() ? "identity unknown" : loaded.c_str(),
                      std::getenv("ADSP_LIBRARY_PATH") != nullptr ? std::getenv("ADSP_LIBRARY_PATH") : "(unset)",
                      dspChannelState());
        npuUnavailableReason_ = reason;
        LOGW("%s", npuUnavailableReason_.c_str());
        // The DSP loader's own account of the failure goes to the log: the readout has no room for it, and it is the
        // only place that says *why* the skeleton did not come up.
        LOGE("QNN backend did not take the graph: %s", npuUnavailableReason_.c_str());
        onNpu_ = false;
        return false;
    }
    LOGI("The NPU runs the model in %.2f ms a frame", median);
    onNpu_ = true;
    return true;
}

void OrtDetector::unload() {
    if (api_ != nullptr) {
        // Before the session: these wrappers were made against it, and releasing them after it is gone would be
        // handing back a handle to something that no longer exists.
        for (Slot& slot : slots_) {
            if (slot.inputValue != nullptr) {
                api_->ReleaseValue(slot.inputValue);
                slot.inputValue = nullptr;
            }
            slot.inputValueData = nullptr;
            if (slot.outputValue != nullptr) {
                api_->ReleaseValue(slot.outputValue);
                slot.outputValue = nullptr;
            }
            slot.answer = nullptr;
        }
        shapeChecked_ = false;
        reuseOutput_ = true;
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
    requestedNpu_ = false;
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
    // pushes to the DSP. It is looked for along ADSP_LIBRARY_PATH.
    //
    // Only the app's directory goes on that path — deliberately not the vendor's. The vendor copy is v2.21 while the
    // app ships v2.46, and FastRPC resolves the *first* match along the path: listing `/vendor/lib/rfsa/adsp` after
    // the app's directory still does not protect against that, because the search is by directory, not by first-hit
    // overall, and a name present in both is resolved from the earlier directory only if it is *also* the one the
    // loader wants. Keeping the vendor tree off the path makes the version question impossible rather than unlikely.
    //
    // The libraries that genuinely must come from the vendor (libadsprpc, the audio skels) are not loaded through
    // ADSP_LIBRARY_PATH at all — they are linked dependencies resolved by the dynamic linker — so dropping the vendor
    // directories here costs nothing.
    setenv("ADSP_LIBRARY_PATH", dir.c_str(), 1);
    LOGI("ADSP_LIBRARY_PATH=%s", dir.c_str());

    // Map the app's own QAIRT before the provider asks for it.
    //
    // `libQnnHtp.so` has no NEEDED entry for the rest of QAIRT: it opens `libQnnSystem.so` and `libQnnHtpV75Stub.so`
    // at run time by plain name. In an Android app process the linker namespace does not include the app's own
    // library directory on that search path, so those lookups either fail or — worse — resolve to `/vendor/lib64`,
    // which is v2.21, older than the 2.28 the QNN provider requires. Either way the backend never comes up, the
    // provider declines every node, and the graph runs on the CPU at CPU speed with no error from anywhere.
    //
    // Measured on this device, same model and same options throughout:
    //   ORT through /vendor/lib64 QAIRT  -> 63.0 ms a frame
    //   ORT through the app's own 2.46   ->  1.5 ms a frame
    // An app process observed while failing had `libQnnHtp.so` mapped and neither `libQnnSystem.so` nor the stub,
    // and never opened `/dev/adsprpc-smd` — the dependency lookup, not the DSP, is what was missing.
    //
    // Loading them here by absolute path settles both problems: a library already resident is what the linker
    // returns for the plain name afterwards, so the vendor tree cannot win and the lookup cannot fail.
    //
    // FastRPC comes first, for a reason the loader stated outright once the stub was given a line to fail on:
    //
    //   libQnnHtpV75Stub.so did not open: dlopen failed: library "libcdsprpc.so" not found:
    //   needed by .../libQnnHtpV75Stub.so in namespace clns-9
    //
    // The stub's NEEDED lookup runs inside the app's classloader namespace, whose search path has no /vendor/lib64 —
    // so the one library that makes the DSP reachable was invisible, and no amount of loading the app's own QAIRT
    // could fix that. `libcdsprpc.so` lives only in /vendor/lib64, and an absolute-path dlopen does not consult the
    // namespace search path, so opening it by path first is what lets the stub's own lookup succeed afterwards.
    // The manifest names it too (<uses-native-library>), which is the supported way; this is the belt to that
    // braces, and covers an install whose manifest predates that line.
    const char* kVendorFastRpc = "/vendor/lib64/libcdsprpc.so";
    if (access(kVendorFastRpc, R_OK) == 0 && dlopen(kVendorFastRpc, RTLD_NOW | RTLD_GLOBAL) == nullptr) {
        LOGW("%s did not open: %s", kVendorFastRpc, dlerror());
    }
    for (const char* name : {"libQnnSystem.so", "libQnnHtpPrepare.so", "libQnnHtpV75Stub.so", "libQnnHtp.so"}) {
        const std::string path = dir + "/" + name;
        // `access`, not `fileExists`: the latter goes through `stat`, which fails as a whole when any directory on
        // the way is unreadable, and would silently skip a library that is in fact there.
        if (access(path.c_str(), R_OK) != 0) {
            LOGW("%s is not readable, so QAIRT may come from /vendor instead", path.c_str());
            continue;
        }
        if (dlopen(path.c_str(), RTLD_NOW | RTLD_GLOBAL) == nullptr) {
            // Not fatal on its own — the provider may still find one — but it is the difference between a loaded
            // backend and a silent CPU fallback, so it earns a line in the log.
            LOGW("%s did not open: %s", path.c_str(), dlerror());
        }
    }
    // `libQnnHtpV75Skel.so` is deliberately not in that list: it is the Hexagon image FastRPC pushes to the DSP and
    // is never dlopen'd by this process. Loading it here would fail and mean nothing.
    return true;
}

bool OrtDetector::createSession(const std::string& modelPath, bool useNpu) {
    OrtStatus* status = nullptr;
    if (env_ == nullptr) {
        // INFO rather than WARNING: the QNN provider reports at INFO which backend it loaded and whether it took
        // the graph, and that is the one line that separates "the DSP refused it" from "QAIRT never came up". At
        // WARNING both are silent and the readout is left holding a symptom with no cause. VERBOSE would say more
        // still, but it costs a log line per operator per session on a path that runs on every model load.
        status = api_->CreateEnv(ORT_LOGGING_LEVEL_INFO, "aimbuddy", &env_);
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
            // The SoC id, read off this device. A wrong one does not fail loudly here: it makes every node fail to
            // validate on the DSP, which is reported at the far end as "the DSP accepted no part of the graph".
            const int soc = deviceSocModel();
            const std::string socText = soc > 0 ? std::to_string(soc) : std::string();
            if (soc > 0) {
                LOGI("Telling QNN the SoC is %d, as %s reports", soc, "/sys/devices/soc0/soc_id");
            } else {
                // Better to let the provider look it up than to hand it a number from another phone.
                LOGW("The SoC id could not be read, so QNN will detect it");
            }
            const QnnOption qnn[] = {
                {"backend_path", backend.c_str()},
                {kHtpArchKey, "75"},
                {kSocModelKey, socText.c_str()},
                {kFp16Key, "0"},
                // Let the provider pick the fastest layout for the DSP, once, at the cost of a slower first session.
                {"htp_graph_finalization_optimization_mode", "3"},
                {"htp_performance_mode", "burst"},
            };
            // 5 of the 6, or 6: `soc_model` is omitted rather than sent empty when it could not be read.
            const int optionCount = soc > 0 ? 6 : 5;
            const char* keys[6] = {};
            const char* values[6] = {};
            int written = 0;
            for (int i = 0; i < 6; ++i) {
                if (qnn[i].key == kSocModelKey && soc <= 0) {
                    continue;
                }
                keys[written] = qnn[i].key;
                values[written] = qnn[i].value;
                ++written;
            }
            status = api_->SessionOptionsAppendExecutionProvider(options, "QNN", keys, values, optionCount);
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
    ONNXTensorElementDataType element = ONNX_TENSOR_ELEMENT_DATA_TYPE_UNDEFINED;
    bool ok = shape != nullptr && api_->GetDimensionsCount(shape, &dimCount) == nullptr &&
              dimCount <= static_cast<size_t>(kMaxDims);
    if (ok) {
        int64_t raw[kMaxDims] = {};
        ok = api_->GetDimensions(shape, raw, dimCount) == nullptr;
        for (size_t i = 0; ok && i < dimCount; ++i) {
            dims[i] = static_cast<int>(raw[i]);
        }
    }
    if (ok) {
        ok = api_->GetTensorElementType(shape, &element) == nullptr && element == ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT;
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
    // That timing happens in [chooseBackend], not here: this method runs on whichever thread asked for the model — the
    // UI thread, when the player picks one — and a clock read there measures the screen, not the network.
    if (!learnOutput(slots_[0].answer, rows_, cols_, size, profile)) {
        LOGE("The model did not produce a readable detection tensor");
        unload();
        return false;
    }
    // Until something times it, a session that accepted the provider is reported as using it: the pipeline calls
    // chooseBackend before the first frame and settles the question, and a caller that never runs frames keeps the
    // hopeful answer rather than a wrong one.
    requestedNpu_ = onNpu_;
    loaded_ = true;
    LOGI("ONNX Runtime loaded the model for the %s", onNpu_ ? "NPU" : "CPU");
    return true;
}

void OrtDetector::chooseBackend(const std::function<bool()>& shouldStop) {
    (void)shouldStop;
    // The NPU is asked for in [load], but whether it took the graph can only be told by timing, and this is the thread
    // that will run the network: the pipeline calls this on its own thread before the first frame, while [load] ran on
    // the caller's — often the UI thread, whose measurements belong to the screen. Deciding here is what makes the
    // number mean "the network's time" rather than "how busy the drawing thread was".
    if (!isLoaded() || !requestedNpu_) {
        return;
    }
    confirmNpuByTiming();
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

bool OrtDetector::answerShapeMatches(OrtValue* output, size_t expected) {
    OrtTensorTypeAndShapeInfo* info = nullptr;
    if (api_->GetTensorTypeAndShape(output, &info) != nullptr || info == nullptr) {
        return false;
    }
    size_t count = 0;
    const bool read = api_->GetTensorShapeElementCount(info, &count) == nullptr;
    api_->ReleaseTensorTypeAndShapeInfo(info);
    if (!read || count != expected) {
        LOGW("The answer holds %zu values where the model declared %zu", read ? count : 0, expected);
        return false;
    }
    return true;
}

bool OrtDetector::run(int slot) {
    if (session_ == nullptr || memory_ == nullptr) {
        return false;
    }
    Slot& target = slots_[slot];
    const int size = inputWriter_.spec().size;
    // The shape must match the layout the model declared and the writer fills. It used to be
    // `{1, size, size, 3}` unconditionally, which is only right for an interleaved (NHWC) model: a
    // planar (NCHW) model — every standard `yolo export format=onnx` — was handed a tensor whose
    // declared shape disagreed with its own, so ONNX Runtime refused the run with
    // "Got invalid dimensions for input ... index: 1 Got: 384 Expected: 3". readInputShape() already
    // accepts both layouts, so this is the one place that has to follow what it found.
    const bool planar = inputWriter_.spec().layout == PixelLayout::kPlanar;
    int64_t shape[4] = {1, size, size, 3};
    if (planar) {
        shape[1] = 3;
        shape[2] = size;
        shape[3] = size;
    }
    // The wrapper around `target.input` is built once and kept. It holds a pointer into the vector, so it is remade
    // only when the vector's size changed — which is at load, since the model fixes the input size. Every frame after
    // that reuses it, and the release that used to follow each run is gone with it.
    if (target.inputValue == nullptr || target.inputValueData != target.input.data()) {
        if (target.inputValue != nullptr) {
            api_->ReleaseValue(target.inputValue);
            target.inputValue = nullptr;
        }
        OrtStatus* made = api_->CreateTensorWithDataAsOrtValue(
            memory_, target.input.data(), target.input.size() * sizeof(float), shape, 4,
            ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT, &target.inputValue);
        if (made != nullptr) {
            LOGE("The picture could not be handed to ONNX Runtime: %s", api_->GetErrorMessage(made));
            api_->ReleaseStatus(made);
            target.inputValue = nullptr;
            return false;
        }
        target.inputValueData = target.input.data();
    }
    OrtValue* input = target.inputValue;
    target.answer = nullptr;
    if (!reuseOutput_ && target.outputValue != nullptr) {
        api_->ReleaseValue(target.outputValue);
        target.outputValue = nullptr;
    }
    OrtValue* output = target.outputValue;
    const char* inputNames[1] = {inputName_};
    const char* outputNames[1] = {outputName_};
    OrtStatus* status = api_->Run(session_, nullptr, inputNames, &input, 1, outputNames, 1, &output);
    if (status != nullptr && target.outputValue != nullptr && reuseOutput_) {
        // Keep compatibility with providers that cannot write into a previous output. Retry once
        // with runtime allocation; retain that OrtValue for CPU decode instead of memcpy'ing it.
        LOGW("Output reuse unavailable (%s); retaining runtime outputs without a host copy", api_->GetErrorMessage(status));
        api_->ReleaseStatus(status);
        if (output != nullptr && output != target.outputValue) {
            api_->ReleaseValue(output);
        }
        api_->ReleaseValue(target.outputValue);
        target.outputValue = nullptr;
        output = nullptr;
        reuseOutput_ = false;
        status = api_->Run(session_, nullptr, inputNames, &input, 1, outputNames, 1, &output);
    }
    if (output != target.outputValue && target.outputValue != nullptr) {
        api_->ReleaseValue(target.outputValue);
    }
    target.outputValue = output;
    if (status != nullptr) {
        LOGE("The model failed to run: %s", api_->GetErrorMessage(status));
        api_->ReleaseStatus(status);
        return false;
    }
    if (output == nullptr) {
        return false;
    }
    if (!shapeChecked_) {
        if (!answerShapeMatches(output, static_cast<size_t>(rows_) * cols_)) {
            LOGE("The model answered with a shape other than the one it declared; it will not be used");
            return false;
        }
        shapeChecked_ = true;
    }
    void* data = nullptr;
    status = api_->GetTensorMutableData(output, &data);
    if (status != nullptr) {
        LOGE("The answer could not be read: %s", api_->GetErrorMessage(status));
        api_->ReleaseStatus(status);
        return false;
    }
    target.answer = static_cast<const float*>(data);
    return target.answer != nullptr;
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
    if (slots_[slot].answer == nullptr) {
        return false;
    }
    decodeOutput(slots_[slot].answer, rows_, cols_, stage_[slot], batch);
    stage_[slot].prepared = false;
    stage_[slot].inferred = false;
    return true;
}

}  // namespace aimbuddy