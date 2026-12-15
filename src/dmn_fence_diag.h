/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * Private to the standalone fence diagnostic. Neither Meson configuration
 * defines DMN_FENCE_DIAGNOSTICS or links the counter storage / reporter.
 */
#pragma once

#ifdef DMN_FENCE_DIAGNOSTICS
#include <atomic>
#include <cstdint>

#define DMN_FENCE_PAIRS(X) \
    X(producers) X(imports) X(buffers) X(queues) X(allocators) X(lists) \
    X(drains) X(keepalives) X(mappings) X(owned_fds) X(handles) X(jobs)

struct FenceCounts {
#define DMN_PAIR(name) std::atomic<uint64_t> name##_created{0}, name##_released{0};
    DMN_FENCE_PAIRS(DMN_PAIR)
    DMN_PAIR(backings)
#undef DMN_PAIR
    std::atomic<uint64_t> executing{0}, submitted{0}, completed{0};
    std::atomic<uint64_t> ring_busy{0}, timeouts{0}, errors{0};
    bool helpers_released() const;
};
extern FenceCounts g_fence_counts;
#define DMN_FENCE_COUNT(name) (++g_fence_counts.name)

bool dmn_fence_drain(uint32_t timeout_ms);
bool dmn_fence_wait_for_helpers(uint32_t timeout_ms);
void dmn_fence_snapshot(const char* role, const char* stage, int fds, uint64_t bytes);
#else
#define DMN_FENCE_COUNT(name) ((void)0)
#endif
