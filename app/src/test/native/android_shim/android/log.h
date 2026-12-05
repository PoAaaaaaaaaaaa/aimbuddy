/*
 * A stand-in for the NDK's <android/log.h>, for the host test build only.
 *
 * `utils/logger.h` logs through `__android_log_print` on the phone. On a development machine there is no
 * liblog, so the function is declared here and defined in host_stubs.cpp, which prints to standard error.
 * The priorities are the NDK's values, so a log line reads the same as it does in `adb logcat`.
 */
#ifndef AIMBUDDY_TEST_ANDROID_LOG_H
#define AIMBUDDY_TEST_ANDROID_LOG_H

#ifdef __cplusplus
extern "C" {
#endif

typedef enum android_LogPriority {
    ANDROID_LOG_UNKNOWN = 0,
    ANDROID_LOG_DEFAULT = 1,
    ANDROID_LOG_VERBOSE = 2,
    ANDROID_LOG_DEBUG = 3,
    ANDROID_LOG_INFO = 4,
    ANDROID_LOG_WARN = 5,
    ANDROID_LOG_ERROR = 6,
    ANDROID_LOG_FATAL = 7,
    ANDROID_LOG_SILENT = 8,
} android_LogPriority;

int __android_log_print(int priority, const char* tag, const char* format, ...)
    __attribute__((format(printf, 3, 4)));

#ifdef __cplusplus
}
#endif

#endif  // AIMBUDDY_TEST_ANDROID_LOG_H
