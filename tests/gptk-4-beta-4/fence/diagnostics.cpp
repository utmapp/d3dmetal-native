/* SPDX-License-Identifier: MIT */
#include "dmn_fence_diag.h"
#include <cstdio>
#include <string>
#include <unistd.h>

FenceCounts g_fence_counts;

bool FenceCounts::helpers_released() const {
#define CHECK(name) if (name##_created != name##_released) return false;
    DMN_FENCE_PAIRS(CHECK)
#undef CHECK
    return !executing && submitted == completed;
}

void dmn_fence_snapshot(const char* role, const char* stage, int fds, uint64_t bytes) {
    std::string line = "FENCE-SAMPLE {\"role\":\"" + std::string(role) +
        "\",\"stage\":\"" + stage + "\",\"fds\":" + std::to_string(fds) +
        ",\"bytes\":" + std::to_string(bytes);
#define FIELD(name) line += ",\"" #name "\":" + std::to_string(g_fence_counts.name.load());
#define PAIR(name) FIELD(name##_created) FIELD(name##_released)
    DMN_FENCE_PAIRS(PAIR)
    PAIR(backings)
    FIELD(executing) FIELD(submitted) FIELD(completed)
    FIELD(ring_busy) FIELD(timeouts) FIELD(errors)
#undef PAIR
#undef FIELD
    line += "}\n";
    // Parent and child share the log. Emit a complete record in one write.
    if (write(STDOUT_FILENO, line.data(), line.size()) != (ssize_t)line.size())
        std::perror("fence snapshot");
}
