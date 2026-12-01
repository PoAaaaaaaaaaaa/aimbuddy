// The root capture helper announces itself with one line on its standard output. The app reads the helper's error
// output merged into that stream, and a debug build runs the helper with --verbose, so the announcement arrives
// among log lines. A loose match on the first line beginning with "listening" is what broke the route: the verbose
// line "listening on <socket>" matched it first and the strict parse of it then failed.
#include <cstdio>
#include <cstring>
#include <regex>
#include <string>
#include <vector>
#include "test_harness.h"

namespace {

// The strict pattern the app uses to parse the announcement.
const std::regex kAnnouncement(
    R"(listening\s+(\S+)\s+(\d+)x(\d+)\s+at\s+(-?\d+)\s+(-?\d+)(?:\s+(\d+)x(\d+))?)");

/// The lines a debug build of the helper writes, in order, with its stderr merged into stdout.
std::vector<std::string> debugOutput() {
    return {
        "capture source: screencap 1080x2400",
        "region: 400x400 at (340,1000) of 1080x2400",
        "ring: 3 slots of 400 px, 1.83 MB",
        "capture socket: @aimbuddy-capture-1234",
        "listening @aimbuddy-capture-1234 400x400 at 340 1000 1080x2400",
        "16.1 frames/s, 3 dropped so far",
    };
}

}  // namespace

TEST(the_announcement_is_found_among_a_debug_build_s_own_log_lines) {
    for (const std::string& line : debugOutput()) {
        std::smatch match;
        if (!std::regex_search(line, match, kAnnouncement)) {
            continue;
        }
        // The first line the strict pattern accepts must be the real announcement, not a verbose one.
        CHECK(match[1].str() == "@aimbuddy-capture-1234");
        CHECK(match[2].str() == "400");
        CHECK(match[4].str() == "340");
        CHECK(match[5].str() == "1000");
        CHECK(match[6].str() == "1080");
        CHECK(match[7].str() == "2400");
        return;
    }
    CHECK(false);   // nothing matched at all
}

TEST(no_verbose_line_begins_with_the_word_the_announcement_starts_with) {
    // A helper that prints "listening on <socket>" while it starts is a trap for any reader that looks only at the
    // first word. The real announcement is the only line allowed to begin with it.
    int startingWithListening = 0;
    for (const std::string& line : debugOutput()) {
        if (line.rfind("listening", 0) == 0) {
            ++startingWithListening;
        }
    }
    CHECK(startingWithListening == 1);
}

TEST(the_announcement_parses_for_a_small_display_too) {
    const std::string line = "listening @aimbuddy-fix 48x48 at 8 0 64x48";
    std::smatch match;
    CHECK(std::regex_search(line, match, kAnnouncement));
    CHECK(match[1].str() == "@aimbuddy-fix");
    CHECK(match[2].str() == "48");
    CHECK(match[4].str() == "8");
    CHECK(match[5].str() == "0");
    CHECK(match[6].str() == "64");
    CHECK(match[7].str() == "48");
}
