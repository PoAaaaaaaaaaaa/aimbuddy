#include <cstdio>
#include <cstring>

#include "test_harness.h"

/// Runs every registered test and returns a non-zero exit code if any check failed.
int main(int argc, char** argv) {
    int failedTests = 0;
    size_t ranTests = 0;
    for (const auto& test : testing::registry()) {
        if (argc > 1 && std::strstr(test.name, argv[1]) == nullptr) {
            continue;
        }
        ++ranTests;
        const int before = testing::failureCount();
        std::printf("[ RUN  ] %s\n", test.name);
        test.body();
        if (testing::failureCount() == before) {
            std::printf("[  OK  ] %s\n", test.name);
        } else {
            std::printf("[ FAIL ] %s\n", test.name);
            ++failedTests;
        }
    }
    std::printf("\n%zu tests, %d failed\n", ranTests, failedTests);
    return ranTests == 0 ? 2 : (failedTests == 0 ? 0 : 1);
}
