// The root capture helper: a small program that reads the display as root and keeps a ring of the detector's square
// full, in a file the app made. The app maps the same file and takes the newest frame from it.
//
// It is started the way the touch helper is — by root, from the app — and it prints one line once the ring is being
// filled, so the app knows when to start reading. Everything else it has to say goes to its error output.
//
// There is deliberately no socket here. The first version had the helper listen on an abstract Unix socket and hand
// the app a memfd descriptor over it, which SELinux forbids: an `untrusted_app` may not connect to the `su` domain.
// A file the app creates and root opens needs no policy exception at all, so that is what this does.
//
// See capture/root_capture.h for what it does per frame and capture/frame_ring.h for the ring.

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include <unistd.h>

#include "root_capture.h"

namespace {

void printUsage(const char* program) {
    std::fprintf(stderr,
                 "usage: %s --ring <path> [--screencap <path>] [--screenrecord <path>] [--region <x> <y> <side>]\n"
                 "          [--side-max N] [--model-size N] [--zone-radius N] [--max-fps N] [--no-stream]\n"
                 "          [--no-scaled-record] [--verbose]\n",
                 program);
}

/// Prints the line the app waits for, then keeps the ring full until the app ends this process.
int run(const aimbuddy::RootCapture::Options& options) {
    aimbuddy::RootCapture capture;
    std::string reason;
    if (!capture.start(options, &reason)) {
        std::fprintf(stderr, "capture failed: %s\n", reason.c_str());
        return 1;
    }
    const aimbuddy::RootCapture::Region region = capture.region();
    // The app reads this line to learn that the ring is being filled, and with which square. The display size is here
    // too so the app can set the pipeline's screen grid without a second round trip.
    std::printf("listening %dx%d at %d %d %dx%d\n", region.side, region.side, region.x, region.y,
                capture.displayWidth(), capture.displayHeight());
    std::fflush(stdout);

    // The app owns the other end: it ends this process when the assist stops. Until then the ring is kept full.
    while (capture.isRunning()) {
        ::usleep(100 * 1000);
    }
    std::fprintf(stderr, "capture stopped after %llu frames\n",
                 static_cast<unsigned long long>(capture.framesPublished()));
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    aimbuddy::RootCapture::Options options;
    bool hasRegion = false;
    int region[3] = {0, 0, 0};

    for (int i = 1; i < argc; ++i) {
        const std::string name = argv[i];
        const bool hasValue = i + 1 < argc;
        if (name == "--verbose") {
            options.verbose = true;
        } else if (name == "--ring" && hasValue) {
            options.ringPath = argv[++i];
        } else if (name == "--screencap" && hasValue) {
            options.screencapPath = argv[++i];
        } else if (name == "--screenrecord" && hasValue) {
            options.screenrecordPath = argv[++i];
        } else if (name == "--no-stream") {
            options.useStreaming = false;
        } else if (name == "--no-scaled-record") {
            options.allowScaledRecord = false;
        } else if (name == "--side-max" && hasValue) {
            options.sideMax = std::atoi(argv[++i]);
        } else if (name == "--model-size" && hasValue) {
            options.modelSize = std::atoi(argv[++i]);
        } else if (name == "--zone-radius" && hasValue) {
            options.zoneRadiusPx = static_cast<float>(std::atof(argv[++i]));
        } else if (name == "--max-fps" && hasValue) {
            options.maxFps = static_cast<float>(std::atof(argv[++i]));
        } else if (name == "--region" && i + 3 < argc) {
            region[0] = std::atoi(argv[++i]);
            region[1] = std::atoi(argv[++i]);
            region[2] = std::atoi(argv[++i]);
            hasRegion = true;
        } else {
            printUsage(argv[0]);
            return 2;
        }
    }
    if (hasRegion) {
        options.region.x = region[0];
        options.region.y = region[1];
        options.region.side = region[2];
    }
    if (options.ringPath.empty()) {
        printUsage(argv[0]);
        return 2;
    }
    return run(options);
}
