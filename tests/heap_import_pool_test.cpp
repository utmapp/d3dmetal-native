/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * A buffer placed on an imported heap (dmn_open_existing_heap_from_fd) costs
 * its window and nothing else -- no framework memory of its own -- and the
 * GPU reaches the window through the buffer's GPU virtual address.
 *
 * D3DMetal backs a committed buffer with a range of a 256 MiB pool heap. A
 * placement made as a committed buffer whose Metal buffer is substituted
 * leaves that range taken and unused for the buffer's lifetime, so every
 * placed byte cost a second, resident byte (the Neptune guest stages
 * gigabytes through imported heaps during a game's load).
 *
 *  1. 64 imported 8 MiB heaps, one 8 MiB buffer placed on each (the shape
 *     the guest's staging heaps have): MTLDevice.currentAllocatedSize may
 *     grow by the windows plus a small allowance, not by twice them.
 *  2. Map of three of those placements -- all on one donor heap -- hands
 *     back three pointers, each aliasing its own window both ways.
 *  3. Two of them, as copy sources into textures, deliver each its own
 *     window's bytes.
 *  4. Compute dispatches write through root UAVs at the GPU virtual
 *     addresses of buffers placed on two imported DEFAULT-typed heaps (one
 *     donor, distinct addresses), plus an offset inside the buffer: each
 *     dispatch's output lands in its own window at the composed offset,
 *     equal to what it writes into a committed buffer, and nowhere else.
 *  5. Those heaps are released before their placements: the dispatches run
 *     after their heaps are gone.
 *
 * Prints "HEAPPOOL: PASS" and exits 0 on success.
 */

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#include <sys/mman.h>
#include <unistd.h>

#include <d3d12.h>
#include <windows.h>

#include "d3dmetal_native.h"
#include "dmn_share.h" /* dmn_share_anon_file */
#include "common/com.h"

#define T_TAG "HEAPPOOL"
#include "common/check.h"
#include "common/dx12.h"
#include "common/util.h"

#include "shaders/n16sh/cs62.h"

extern "C" unsigned long long dmn_test_metal_allocated_size(void);


namespace {

constexpr int      kHeaps     = 64;
constexpr uint64_t kHeapBytes = 8ull << 20;
/* What a correct import may add beyond its windows: the framework's own
 * small allocations along the way (descriptors, command buffers). One pool
 * chunk is 256 MiB, so this stays far below the 512 MiB the duplication
 * costs for 64 x 8 MiB. */
constexpr uint64_t kSlack     = 64ull << 20;

constexpr UINT     kOutWords  = 64 * 2; /* the shader's output */
constexpr UINT     kOutBytes  = kOutWords * 4;
constexpr uint64_t kPlaceOff  = 64 * 1024; /* placement offset in the heap */
constexpr uint64_t kVaOff     = 256;       /* root UAV offset in the buffer */

const GUID kIidHeap = __uuidof(ID3D12Heap);

D3D12_RESOURCE_DESC buf_desc(uint64_t width, D3D12_RESOURCE_FLAGS flags) {
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = width;
    rd.Height = 1;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    rd.Flags = flags;
    return rd;
}

double mib(uint64_t b) { return (double)b / 1048576.0; }

void fill_pattern(uint8_t* dst, uint64_t bytes, uint32_t seed) {
    auto* p = reinterpret_cast<uint32_t*>(dst);
    for (uint64_t i = 0; i < bytes / 4; i++)
        p[i] = seed ^ (uint32_t)(i * 2654435761u);
}

bool check_pattern(const uint8_t* src, uint64_t bytes, uint32_t seed) {
    auto* p = reinterpret_cast<const uint32_t*>(src);
    for (uint64_t i = 0; i < bytes / 4; i++)
        if (p[i] != (seed ^ (uint32_t)(i * 2654435761u)))
            return false;
    return true;
}

struct Gpu {
    ID3D12Device* dev = nullptr;
    Com<ID3D12CommandQueue> queue;
    Com<ID3D12CommandAllocator> alloc;
    Com<ID3D12GraphicsCommandList> list;
    Com<ID3D12Fence> fence;
    Com<ID3D12RootSignature> rs;
    Com<ID3D12PipelineState> pso;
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
        D3D12_ROOT_PARAMETER rp{};
        rp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        D3D12_ROOT_SIGNATURE_DESC rsd{};
        rsd.NumParameters = 1;
        rsd.pParameters = &rp;
        ID3DBlob* blob = nullptr;
        ID3DBlob* err = nullptr;
        if (FAILED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1,
                                               &blob, &err)))
            return false;
        HRESULT hr = dev->CreateRootSignature(0, blob->GetBufferPointer(),
                                              blob->GetBufferSize(),
                                              __uuidof(ID3D12RootSignature),
                                              (void**)&rs);
        blob->Release();
        if (FAILED(hr))
            return false;
        D3D12_COMPUTE_PIPELINE_STATE_DESC cd{};
        cd.pRootSignature = rs.ptr();
        cd.CS.pShaderBytecode = g_n16_cs;
        cd.CS.BytecodeLength = sizeof(g_n16_cs);
        return SUCCEEDED(dev->CreateComputePipelineState(
            &cd, __uuidof(ID3D12PipelineState), (void**)&pso));
    }

    bool begin() {
        return SUCCEEDED(alloc->Reset()) &&
               SUCCEEDED(list->Reset(alloc.ptr(), nullptr));
    }

    bool run() {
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
        return true;
    }

    /* The shader's output through a root UAV at `va`. */
    void dispatch(D3D12_GPU_VIRTUAL_ADDRESS va) {
        list->SetPipelineState(pso.ptr());
        list->SetComputeRootSignature(rs.ptr());
        list->SetComputeRootUnorderedAccessView(0, va);
        list->Dispatch(1, 1, 1);
    }
};

} // namespace

int main() {
    if (dmn_init(nullptr) != DMN_SUCCESS) {
        fprintf(stderr, T_TAG ": dmn_init FAILED\n");
        return 1;
    }
    Com<ID3D12Device> dev;
    CK(make_d3d12_device(dev), "D3D12CreateDevice");
    Gpu gpu;
    EXPECT(gpu.init(dev.ptr()), "GPU setup (queue, list, compute PSO) failed");

    /* The control: the dispatch into a committed buffer, read back. Made
     * before the baseline so its allocations are not counted. */
    std::vector<uint8_t> want(kOutBytes);
    {
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC rd =
            buf_desc(kOutBytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        Com<ID3D12Resource> uav, rb;
        CK(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
                                        D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                        nullptr, __uuidof(ID3D12Resource),
                                        (void**)&uav),
           "CreateCommittedResource(control UAV)");
        hp.Type = D3D12_HEAP_TYPE_READBACK;
        rd = buf_desc(kOutBytes, D3D12_RESOURCE_FLAG_NONE);
        CK(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
                                        D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                        __uuidof(ID3D12Resource), (void**)&rb),
           "CreateCommittedResource(readback)");
        EXPECT(gpu.begin(), "command list reset failed");
        gpu.dispatch(uav->GetGPUVirtualAddress());
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = uav.ptr();
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        gpu.list->ResourceBarrier(1, &b);
        gpu.list->CopyResource(rb.ptr(), uav.ptr());
        EXPECT(gpu.run(), "control dispatch failed");
        void* m = nullptr;
        CK(rb->Map(0, nullptr, &m), "Map(readback)");
        memcpy(want.data(), m, kOutBytes);
        rb->Unmap(0, nullptr);
    }

    /* 1. The footprint of 64 staging-shaped imports. */
    const uint64_t base = dmn_test_metal_allocated_size();
    std::vector<int> fds;
    std::vector<Com<ID3D12Heap>> heaps;
    std::vector<Com<ID3D12Resource>> bufs;
    for (int i = 0; i < kHeaps; i++) {
        const int fd = dmn_share_anon_file((size_t)kHeapBytes);
        EXPECT(fd >= 0, "dmn_share_anon_file failed");
        fds.push_back(fd);
        Com<ID3D12Heap> heap;
        /* 4 = CUSTOM: what the guest's staging heaps report; the import
         * treats an out-of-range type as UPLOAD. */
        CK(dmn_open_existing_heap_from_fd(dev.ptr(), fd, 0, kHeapBytes, 4, 0,
                                          &kIidHeap, (void**)&heap),
           "dmn_open_existing_heap_from_fd");
        D3D12_RESOURCE_DESC rd = buf_desc(kHeapBytes, D3D12_RESOURCE_FLAG_NONE);
        Com<ID3D12Resource> buf;
        CK(dev->CreatePlacedResource(heap.ptr(), 0, &rd,
                                     D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                     __uuidof(ID3D12Resource), (void**)&buf),
           "CreatePlacedResource(imported staging heap)");
        heaps.push_back(heap);
        bufs.push_back(buf);
    }
    const uint64_t grown = dmn_test_metal_allocated_size() - base;
    const uint64_t payload = (uint64_t)kHeaps * kHeapBytes;
    printf(T_TAG ": %d x %.0f MiB imported and placed: device grew %.0f MiB "
           "for %.0f MiB of windows (%.2fx)\n", kHeaps, mib(kHeapBytes),
           mib(grown), mib(payload), (double)grown / (double)payload);
    EXPECT(grown <= payload + kSlack,
           "placements on imported heaps took framework memory of their own "
           "beside their windows");

    /* 2. Map: every placement on the shared donor maps its own window. */
    {
        std::vector<uint8_t*> win(3);
        const int pick[3] = {0, 1, kHeaps - 1};
        for (int k = 0; k < 3; k++) {
            win[k] = static_cast<uint8_t*>(mmap(nullptr, kHeapBytes,
                                                PROT_READ | PROT_WRITE,
                                                MAP_SHARED, fds[pick[k]], 0));
            EXPECT(win[k] != MAP_FAILED, "mmap of a staging import failed");
        }
        void* p[3] = {};
        for (int k = 0; k < 3; k++)
            CK(bufs[pick[k]]->Map(0, nullptr, &p[k]), "Map(placed staging buffer)");
        EXPECT(p[0] != p[1] && p[1] != p[2] && p[0] != p[2],
               "two placements on one donor Map to the same pointer");
        for (int k = 0; k < 3; k++) {
            fill_pattern(static_cast<uint8_t*>(p[k]) + 4096, 65536, 0x100u + k);
            fill_pattern(win[k] + (1 << 20), 65536, 0x200u + k);
        }
        for (int k = 0; k < 3; k++) {
            EXPECT(check_pattern(win[k] + 4096, 65536, 0x100u + k),
                   "a write through Map is not in the placement's own window");
            EXPECT(check_pattern(static_cast<uint8_t*>(p[k]) + (1 << 20), 65536,
                                 0x200u + k),
                   "Map does not see the window's bytes");
            bufs[pick[k]]->Unmap(0, nullptr);
            munmap(win[k], kHeapBytes);
        }
        printf(T_TAG ": Map of placements sharing a donor aliases each one's "
               "window\n");
    }

    /* 3. Staging buffers on the donor as copy sources into textures. */
    {
        const UINT w = 64, h = 64, pitch = w * 4;
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC td{};
        td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        td.Width = w;
        td.Height = h;
        td.DepthOrArraySize = 1;
        td.MipLevels = 1;
        td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        td.SampleDesc.Count = 1;
        Com<ID3D12Resource> tex[2], rb;
        for (auto& t : tex)
            CK(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td,
                                            D3D12_RESOURCE_STATE_COPY_DEST,
                                            nullptr, __uuidof(ID3D12Resource),
                                            (void**)&t),
               "CreateCommittedResource(texture)");
        hp.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC rd = buf_desc(2ull * pitch * h, D3D12_RESOURCE_FLAG_NONE);
        CK(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
                                        D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                        __uuidof(ID3D12Resource), (void**)&rb),
           "CreateCommittedResource(texture readback)");
        const int src[2] = {5, 6};
        for (int k = 0; k < 2; k++) {
            void* m = mmap(nullptr, kHeapBytes, PROT_READ | PROT_WRITE,
                           MAP_SHARED, fds[src[k]], 0);
            EXPECT(m != MAP_FAILED, "mmap of a staging import failed");
            fill_pattern(static_cast<uint8_t*>(m) + kPlaceOff, pitch * h,
                         0x300u + k);
            munmap(m, kHeapBytes);
        }
        EXPECT(gpu.begin(), "command list reset failed");
        for (int k = 0; k < 2; k++) {
            D3D12_TEXTURE_COPY_LOCATION from{}, to{};
            from.pResource = bufs[src[k]].ptr();
            from.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            from.PlacedFootprint.Offset = kPlaceOff;
            from.PlacedFootprint.Footprint = {DXGI_FORMAT_R8G8B8A8_UNORM, w, h, 1,
                                              pitch};
            to.pResource = tex[k].ptr();
            to.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            gpu.list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
            D3D12_RESOURCE_BARRIER b{};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition.pResource = tex[k].ptr();
            b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
            b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
            gpu.list->ResourceBarrier(1, &b);
            D3D12_TEXTURE_COPY_LOCATION back{}, tsrc{};
            back.pResource = rb.ptr();
            back.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            back.PlacedFootprint.Offset = (UINT64)k * pitch * h;
            back.PlacedFootprint.Footprint = from.PlacedFootprint.Footprint;
            tsrc.pResource = tex[k].ptr();
            tsrc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            gpu.list->CopyTextureRegion(&back, 0, 0, 0, &tsrc, nullptr);
        }
        EXPECT(gpu.run(), "buffer-to-texture copies failed");
        void* m = nullptr;
        CK(rb->Map(0, nullptr, &m), "Map(texture readback)");
        for (int k = 0; k < 2; k++)
            EXPECT(check_pattern(static_cast<uint8_t*>(m) + (size_t)k * pitch * h,
                                 pitch * h, 0x300u + k),
                   "a texture copied from a placed staging buffer does not hold "
                   "that buffer's window");
        rb->Unmap(0, nullptr);
        printf(T_TAG ": buffer-to-texture copies read each staging window\n");
    }

    /* 4. GPU writes through the virtual addresses of two placements on one
     * donor land each in its own window, and nowhere else. */
    {
        const uint64_t heap_bytes = 4ull << 20;
        int fd[2];
        uint8_t* map[2];
        Com<ID3D12Heap> heap[2];
        Com<ID3D12Resource> uav[2];
        for (int k = 0; k < 2; k++) {
            fd[k] = dmn_share_anon_file((size_t)heap_bytes);
            EXPECT(fd[k] >= 0, "dmn_share_anon_file failed");
            map[k] = static_cast<uint8_t*>(mmap(nullptr, heap_bytes,
                                                PROT_READ | PROT_WRITE,
                                                MAP_SHARED, fd[k], 0));
            EXPECT(map[k] != MAP_FAILED, "mmap of the import failed");
            memset(map[k], 0xCD, heap_bytes);
            CK(dmn_open_existing_heap_from_fd(dev.ptr(), fd[k], 0, heap_bytes,
                                              D3D12_HEAP_TYPE_DEFAULT, 0,
                                              &kIidHeap, (void**)&heap[k]),
               "dmn_open_existing_heap_from_fd(DEFAULT)");
            D3D12_RESOURCE_DESC rd =
                buf_desc(64 * 1024, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
            CK(dev->CreatePlacedResource(heap[k].ptr(), kPlaceOff * (k + 1), &rd,
                                         D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                         nullptr, __uuidof(ID3D12Resource),
                                         (void**)&uav[k]),
               "CreatePlacedResource(UAV on imported heap)");
        }
        EXPECT(uav[0]->GetGPUVirtualAddress() != uav[1]->GetGPUVirtualAddress(),
               "two placements on one donor share a GPU virtual address");

        /* 5. Heaps first, buffers after: the placements must stand alone. */
        for (auto& hh : heap)
            hh = nullptr;
        heaps.clear();

        for (int k = 0; k < 2; k++) {
            EXPECT(gpu.begin(), "command list reset failed");
            gpu.dispatch(uav[k]->GetGPUVirtualAddress() + kVaOff);
            EXPECT(gpu.run(), "dispatch through the placed buffer's VA failed");
            const uint64_t at = kPlaceOff * (k + 1);
            EXPECT(memcmp(map[k] + at + kVaOff, want.data(), kOutBytes) == 0,
                   "the dispatch's writes are not in the imported window at the "
                   "placement + VA offset");
            bool untouched = true;
            for (uint64_t i = 0; i < kVaOff; i++)
                untouched &= map[k][at + i] == 0xCD;
            if (k == 0) /* the other window has seen nothing yet */
                for (uint64_t i = 0; i < heap_bytes; i++)
                    untouched &= map[1][i] == 0xCD;
            EXPECT(untouched, "the dispatch wrote outside its own range");
        }
        printf(T_TAG ": GPU writes through two placements' VAs landed each in "
               "its own window\n");
        for (int k = 0; k < 2; k++) {
            uav[k] = nullptr;
            munmap(map[k], heap_bytes);
            close(fd[k]);
        }
    }

    /* 5. A placement past its heap is refused before any framework memory
     * is had for it: the guest names the size. */
    {
        const int fd = dmn_share_anon_file((size_t)kHeapBytes);
        EXPECT(fd >= 0, "dmn_share_anon_file failed");
        Com<ID3D12Heap> heap;
        CK(dmn_open_existing_heap_from_fd(dev.ptr(), fd, 0, kHeapBytes, 4, 0,
                                          &kIidHeap, (void**)&heap),
           "dmn_open_existing_heap_from_fd(oversized placements)");
        const uint64_t before = dmn_test_metal_allocated_size();
        for (uint64_t w = 1ull << 30; w <= 4ull << 30; w <<= 1) {
            D3D12_RESOURCE_DESC rd = buf_desc(w, D3D12_RESOURCE_FLAG_NONE);
            ID3D12Resource* r = nullptr;
            const HRESULT hr = dev->CreatePlacedResource(
                heap.ptr(), 0, &rd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                __uuidof(ID3D12Resource), (void**)&r);
            EXPECT(hr == E_INVALIDARG && !r,
                   "a placement larger than its heap was not refused");
        }
        const uint64_t g = dmn_test_metal_allocated_size() - before;
        printf(T_TAG ": 1/2/4 GiB placements on an %.0f MiB import refused; "
               "device grew %.0f MiB\n", mib(kHeapBytes), mib(g));
        EXPECT(g < kSlack, "a refused placement had framework memory made "
                           "for it");
        heap = nullptr;
        close(fd);
    }

    /* 6. A placement carries no private datum of the library's: the guest
     * can name any GUID, and one would hand it a host pointer. */
    {
        static const GUID kPublishedPin = {
            0x5f0c6a41, 0x2d7e, 0x4b8a,
            {0x9c, 0x3e, 0x71, 0xd2, 0xa5, 0xb8, 0xe6, 0x04}};
        void* p = nullptr;
        UINT size = sizeof(p);
        const HRESULT hr = bufs[0]->GetPrivateData(kPublishedPin, &size, &p);
        if (SUCCEEDED(hr) && p)
            reinterpret_cast<IUnknown*>(p)->Release();
        EXPECT(FAILED(hr), "a placement answers GetPrivateData for the "
                           "library's GUID");
    }

    bufs.clear();
    for (int fd : fds)
        close(fd);
    fds.clear();

    T_PASS();
    return 0;
}
