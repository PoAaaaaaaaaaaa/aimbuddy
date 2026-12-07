// The few Android symbols the tested code calls, for a build that runs on a development machine.
//
// Only what the tests actually link is here. `detector/detector.cpp` logs through `utils/logger.h`, which on a phone
// is `__android_log_print`; on a development machine it has to go somewhere, and printing it to standard error keeps
// the messages the same ones the phone would show, in the same order, without needing the NDK's logging library.
//
// This file is compiled by run.sh and nothing else: the app has the real symbols.

#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <android/hardware_buffer.h>

#if defined(__ANDROID__)
// On the device the real library provides these; defining them here would collide with it.
#else

namespace {

/// The priority names `android/log.h` uses, so a test log line reads like the phone's log.
const char* priorityName(int priority) {
    switch (priority) {
        case 2: return "V";
        case 3: return "D";
        case 4: return "I";
        case 5: return "W";
        case 6: return "E";
        case 7: return "F";
        default: return "?";
    }
}

}  // namespace

extern "C" int __android_log_print(int priority, const char* tag, const char* format, ...) {
    std::fprintf(stderr, "%s/%s: ", priorityName(priority), tag != nullptr ? tag : "aimbuddy");
    va_list arguments;
    va_start(arguments, format);
    const int written = std::vfprintf(stderr, format, arguments);
    va_end(arguments);
    std::fputc('\n', stderr);
    return written;
}

extern "C" void AHardwareBuffer_describe(const AHardwareBuffer*, AHardwareBuffer_Desc* desc) { *desc = {}; }
extern "C" int AHardwareBuffer_lock(AHardwareBuffer*, uint64_t, int32_t, const ARect*, void** out) { *out = nullptr; return -1; }
extern "C" int AHardwareBuffer_unlock(AHardwareBuffer*, int32_t*) { return 0; }
namespace aimbuddy {
// No CPU-affinity changes in unit tests. The app links detector/backend_timing.cpp instead.
void pinToFastCores() {}
}
#endif
