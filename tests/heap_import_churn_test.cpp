/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * Imported heaps recycled by a copy-only workload give their windows back.
 *
 * A buffer placed on an imported heap is backed by a window (an MTLBuffer over
 * the caller's shm object) that the library keeps in its residency set; the
 * set's reference is the last one once the placement is destroyed, and the
 * library drops it from there. A process that only ever copies -- the guest's
 * staging traffic, CopyBufferRegion and CopyTextureRegion -- must get its
 * windows back as surely as one that also renders or dispatches.
 *
 *  1. 96 cycles of: import an 8 MiB heap, place an 8 MiB buffer on it, copy
 *     from it, release the buffer and the heap, close the fd -- beside one
 *     import that stays live. Every command list holds copies only.
 *  2. With copies still being submitted, MTLDevice.currentAllocatedSize
 *     returns to within a small allowance of where it was before the churn
 *     (it grew by 8 MiB per cycle while windows were never freed).
 *  3. Every cycle's copy read that cycle's bytes, and the live import still
 *     reads its own after the churn: freeing stays limited to dead windows.
 *
 * Prints "HEAPCHURN: PASS" and exits 0 on success.
 */

#include <cstdint>
#include <cstdio>
#include <cstring>

#include <sys/mman.h>
#include <unistd.h>

#include <d3d12.h>
#include <windows.h>

#include "d3dmetal_native.h"
#include "dmn_share.h" /* dmn_share_anon_file */
#include "common/com.h"

#define T_TAG "HEAPCHURN"
#include "common/check.h"
#include "common/dx12.h"
#include "common/util.h"

extern "C" unsigned long long dmn_test_metal_allocated_size(void);

namespace {

constexpr int      kCycles    = 96;
constexpr uint64_t kHeapBytes = 8ull << 20;
constexpr UINT     kProbe     = 4096; /* bytes copied out of each window */
/* What may stay allocated after the churn: the framework's own small
 * allocations along the way. Far below one cycle's worth of windows x 96. */
constexpr uint64_t kSlack     = 64ull << 20;
/* A window is freed on its second sighting at least 0.5 s after the first,
 * once the command buffers in flight at the first have completed. */
constexpr uint64_t kDrainMs   = 10000;

const GUID kIidHeap = __uuidof(ID3D12Heap);

D3D12_RESOURCE_DESC buf_desc(uint64_t width) {
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = width;
    rd.Height = 1;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    return rd;
}

double mib(uint64_t b) { return (double)b / 1048576.0; }

struct Copier {
    ID3D12Device* dev = nullptr;
    Com<ID3D12CommandQueue> queue;
    Com<ID3D12CommandAllocator> alloc;
    Com<ID3D12GraphicsCommandList> list;
    Com<ID3D12Fence> fence;
    Com<ID3D12Resource> rb; /* READBACK, kProbe bytes */
    UINT64 value = 0;

    bool init(ID3D12Device* d) {
        dev = d;
        if (FAILED(make_d3d12_queue(dev, queue)) ||
            FAILED(dev->CreateCommandAllocator(
                D3D12_COMMAND_LIST_TYPE_DIRECT,
                __uuidof(ID3D12CommandAllocator), (void**)&alloc)) ||
            FAILED(dev->CreateCommandList(
                0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.ptr(), nullptr,
                __uuidof(ID3D12GraphicsCommandList), (void**)&list)) ||
            FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE,
                                    __uuidof(ID3D12Fence), (void**)&fence)))
            return false;
        list->Close();
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC rd = buf_desc(kProbe);
        return SUCCEEDED(dev->CreateCommittedResource(
            &hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST,
            nullptr, __uuidof(ID3D12Resource), (void**)&rb));
    }

    /* Copy the first kProbe bytes of `src` into the readback buffer and wait;
     * true when they equal `want` (nullptr: do not compare). */
    bool copy_out(ID3D12Resource* src, const uint8_t* want, bool* ok) {
        if (FAILED(alloc->Reset()) || FAILED(list->Reset(alloc.ptr(), nullptr)))
            return false;
        list->CopyBufferRegion(rb.ptr(), 0, src, 0, kProbe);
        if (FAILED(list->Close()))
            return false;
        ID3D12CommandList* lists[] = {list.ptr()};
        queue->ExecuteCommandLists(1, lists);
        const UINT64 target = ++value;
        queue->Signal(fence.ptr(), target);
        const uint64_t start = now_ms();
        while (fence->GetCompletedValue() < target) {
            if (now_ms() - start > 5000) {
                fprintf(stderr, T_TAG ": GPU wait timed out\n");
                return false;
            }
            sleep_ms(1);
        }
        if (want) {
            void* m = nullptr;
            D3D12_RANGE r{0, kProbe};
            if (FAILED(rb->Map(0, &r, &m)))
                return false;
            *ok = memcmp(m, want, kProbe) == 0;
            D3D12_RANGE none{0, 0};
            rb->Unmap(0, &none);
        }
        return true;
    }
};

void fill(uint8_t* p, uint32_t seed) {
    auto* w = reinterpret_cast<uint32_t*>(p);
    for (UINT i = 0; i < kProbe / 4; i++)
        w[i] = seed ^ (i * 2654435761u);
}

/* A guest-written staging heap: its first kProbe bytes carry `seed`'s
 * pattern. Returns the fd, or -1. */
int make_import(uint32_t seed, uint8_t* pattern) {
    const int fd = dmn_share_anon_file((size_t)kHeapBytes);
    if (fd < 0)
        return -1;
    void* m = mmap(nullptr, kProbe, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (m == MAP_FAILED) {
        close(fd);
        return -1;
    }
    fill(pattern, seed);
    memcpy(m, pattern, kProbe);
    munmap(m, kProbe);
    return fd;
}

HRESULT import_and_place(ID3D12Device* dev, int fd, Com<ID3D12Heap>& heap,
                         Com<ID3D12Resource>& buf) {
    /* 4 = CUSTOM: what the guest's staging heaps report. */
    if (dmn_open_existing_heap_from_fd(dev, fd, 0, kHeapBytes, 4, 0, &kIidHeap,
                                       (void**)&heap) < 0 || !heap.ptr())
        return E_FAIL;
    D3D12_RESOURCE_DESC rd = buf_desc(kHeapBytes);
    return dev->CreatePlacedResource(heap.ptr(), 0, &rd,
                                     D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                     __uuidof(ID3D12Resource), (void**)&buf);
}

} // namespace

int main() {
    if (dmn_init(nullptr) != DMN_SUCCESS) {
        fprintf(stderr, T_TAG ": dmn_init FAILED\n");
        return 1;
    }
    Com<ID3D12Device> dev;
    CK(make_d3d12_device(dev), "D3D12CreateDevice");
    Copier gpu;
    EXPECT(gpu.init(dev.ptr()), "GPU setup (queue, list, readback) failed");

    uint8_t want[kProbe];
    bool ok = false;

    /* The import that stays live through the churn. */
    uint8_t anchor_want[kProbe];
    const int anchor_fd = make_import(0xA0C0u, anchor_want);
    EXPECT(anchor_fd >= 0, "staging import setup failed");
    Com<ID3D12Heap> anchor_heap;
    Com<ID3D12Resource> anchor;
    CK(import_and_place(dev.ptr(), anchor_fd, anchor_heap, anchor),
       "import + place (live import)");
    EXPECT(gpu.copy_out(anchor.ptr(), anchor_want, &ok), "copy failed");
    EXPECT(ok, "a copy from the live import did not read its bytes");

    /* One cycle before the baseline, so the first window's framework-side
     * setup (donor heap, pools) is not counted against the churn. */
    {
        const int fd = make_import(0xB000u, want);
        EXPECT(fd >= 0, "staging import setup failed");
        Com<ID3D12Heap> heap;
        Com<ID3D12Resource> buf;
        CK(import_and_place(dev.ptr(), fd, heap, buf), "import + place");
        EXPECT(gpu.copy_out(buf.ptr(), want, &ok), "copy failed");
        EXPECT(ok, "a copy from a staging import did not read its bytes");
        buf = nullptr;
        heap = nullptr;
        close(fd);
    }
    const uint64_t base = dmn_test_metal_allocated_size();

    /* 1. The churn. */
    uint64_t peak = 0;
    for (int i = 0; i < kCycles; i++) {
        const int fd = make_import(0xC000u + (uint32_t)i, want);
        EXPECT(fd >= 0, "staging import setup failed");
        Com<ID3D12Heap> heap;
        Com<ID3D12Resource> buf;
        CK(import_and_place(dev.ptr(), fd, heap, buf), "import + place");
        EXPECT(gpu.copy_out(buf.ptr(), want, &ok), "copy failed");
        EXPECT(ok, "a copy from a staging import did not read that cycle's "
                   "bytes");
        buf = nullptr;
        heap = nullptr;
        close(fd);
        const uint64_t now = dmn_test_metal_allocated_size();
        if (now > base && now - base > peak)
            peak = now - base;
    }

    /* 2. Keep copying (from the live import) until the dead windows are
     * gone, or the deadline passes. */
    uint64_t grown = 0;
    const uint64_t start = now_ms();
    for (;;) {
        EXPECT(gpu.copy_out(anchor.ptr(), nullptr, nullptr), "copy failed");
        const uint64_t now = dmn_test_metal_allocated_size();
        grown = now > base ? now - base : 0;
        if (grown <= kSlack || now_ms() - start > kDrainMs)
            break;
        sleep_ms(50);
    }
    printf(T_TAG ": %d x %.0f MiB imports recycled by copies only: peak %+.0f "
           "MiB, %+.0f MiB after %.1f s of copies\n", kCycles, mib(kHeapBytes),
           mib(peak), mib(grown), (double)(now_ms() - start) / 1000.0);
    EXPECT(grown <= kSlack,
           "windows of released imports stay allocated under a copy-only "
           "workload");

    /* 3. The live import is untouched. */
    EXPECT(gpu.copy_out(anchor.ptr(), anchor_want, &ok), "copy failed");
    EXPECT(ok, "the live import no longer reads its own bytes after the "
               "churn");

    anchor = nullptr;
    anchor_heap = nullptr;
    close(anchor_fd);
    T_PASS();
    return 0;
}
