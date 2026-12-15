/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * The shared fence-value slot protocol: a uint64 at the start of an fd-shared
 * companion buffer (the same shm backing as textures/buffers). The producer
 * writes the reached value once the fence's GPU work completes — from the
 * GPU (D3D12 helper queue) or the CPU (D3D11, on completion) — and readers
 * poll the mapped slot. Each
 * dmn_shared_fence_t is an independent view with its own mapping; both the
 * consumer side (imported fences, watcher threads) and the producer's own
 * merge/watch views in dmn_fence_d3d.cpp are built on it.
 *
 * Plain C++ (no Metal, no DirectX); the mapping comes from dmn_share_map_fd.
 */

#include <sched.h>
#include <time.h>

#include <cstdint>

#include "d3dmetal_native.h"
#include "dmn_fence.h"
#include "dmn_fence_diag.h"
#include "dmn_log.h"
#include "dmn_share.h"

namespace {

uint64_t now_ns() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

/* The GPU writes the 64-bit value as two 32-bit stores (low at +0, high at +4).
 * Read seqlock-style: if the high word is stable across the read, the pair is
 * consistent. Values are monotonic, so this converges immediately. */
uint64_t read64(const volatile uint32_t* s) {
    for (;;) {
        uint32_t hi1 = s[1];
        uint32_t lo = s[0];
        uint32_t hi2 = s[1];
        if (hi1 == hi2)
            return ((uint64_t)hi1 << 32) | lo;
    }
}

} // namespace

struct dmn_shared_fence {
    void* map;
    size_t map_size;
    volatile uint32_t* slot;
    uint64_t initial;
};

extern "C" dmn_shared_fence_t dmn_shared_fence_open(
        const dxn_shared_fence* handle) {
    if (!dxn_shared_check(handle, DXN_SHARED_FENCE_MAGIC, sizeof(*handle)) ||
        handle->fd < 0) {
        DMN_WARN("shared_fence_open: invalid handle");
        return nullptr;
    }
    size_t need = sizeof(uint64_t); /* the value slot sits at offset 0 */
    void* map = dmn_share_map_fd(handle->fd, need);
    if (!map) {
        DMN_ERROR("shared_fence_open: map(fd=%d, %zu) failed", handle->fd, need);
        return nullptr;
    }
    auto* f = new dmn_shared_fence();
    f->map = map;
    f->map_size = need;
    f->slot = reinterpret_cast<volatile uint32_t*>(map);
    f->initial = handle->initial_value;
    DMN_FENCE_COUNT(mappings_created);
    return f;
}

extern "C" void dmn_shared_fence_close(dmn_shared_fence_t f) {
    if (!f)
        return;
    dmn_share_unmap(f->map, f->map_size);
    DMN_FENCE_COUNT(mappings_released);
    delete f;
}

extern "C" uint64_t dmn_shared_fence_get_completed(dmn_shared_fence_t f) {
    if (!f)
        return 0;
    uint64_t v = read64(f->slot);
    return v > f->initial ? v : f->initial;
}

/* Monotonic: CPU stores race each other (two completion watchers waking in
 * either order) and must never move the slot backwards, so the store is a
 * compare-and-swap on the whole word. A single 64-bit store also keeps the
 * seqlock read above consistent. */
extern "C" void dmn_shared_fence_signal(dmn_shared_fence_t f, uint64_t value) {
    if (!f)
        return;
    auto* w = reinterpret_cast<volatile uint64_t*>(f->slot);
    uint64_t cur = __atomic_load_n(w, __ATOMIC_ACQUIRE);
    while (cur < value &&
           !__atomic_compare_exchange_n(w, &cur, value, true,
                                        __ATOMIC_RELEASE, __ATOMIC_ACQUIRE)) {
    }
}

extern "C" dxn_wait_status dmn_shared_fence_wait(dmn_shared_fence_t f,
                                                 uint64_t value,
                                                 uint64_t timeout_ns) {
    if (!f)
        return DXN_WAIT_FAILED;
    if (dmn_shared_fence_get_completed(f) >= value)
        return DXN_WAIT_SIGNALED;

    const bool infinite = (timeout_ns == DXN_WAIT_INFINITE);
    const uint64_t deadline = infinite ? 0 : now_ns() + timeout_ns;
    uint32_t spins = 0;
    for (;;) {
        if (dmn_shared_fence_get_completed(f) >= value)
            return DXN_WAIT_SIGNALED;
        if (!infinite && now_ns() >= deadline)
            return DXN_WAIT_TIMEOUT;
        /* Backoff: spin-yield briefly, then sleep. */
        if (spins < 128) {
            sched_yield();
            spins++;
        } else {
            struct timespec ns = {0, 200 * 1000}; /* 0.2 ms */
            nanosleep(&ns, nullptr);
        }
    }
}
