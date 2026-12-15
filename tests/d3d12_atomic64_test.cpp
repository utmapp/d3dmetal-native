/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * Host twin of the guest's `atomic64.exe`: the same dxc cs_6_6 kernel
 * (shaders/a64sh/, built by builda64.cmd on the dev box) runs 64-bit
 * integer atomics on a typed R32G32_UINT UAV, group shared memory and a
 * raw buffer; every accumulation crosses 2^32.  Passing here backs
 * Triton's SHADER.AtomicInt64On{TypedResource,GroupShared} = host truth.
 *
 * Prints "A64: PASS" and exits 0 on success.
 */

#include <CommonCrypto/CommonDigest.h>
#include <cstdlib>
#include <dlfcn.h>
#include <limits.h>
#include <unistd.h>
#include <cstdio>
#include <cstring>

#include <d3d12.h>
#include <windows.h>

#include "d3dmetal_native.h"

#define T_TAG "A64"
#include "common/check.h"
#include "common/gpu.h"
#include "common/compile.h"
#include "dmn_hook.h"
#include "dmn_d3d12_up.h"
#include "dxil_probe_shaders.h"

typedef unsigned char BYTE;
#include "shaders/a64sh/cs66.h"
#include "shaders/a64sh/cs66b.h" /* typed atomics replaced by plain stores: isolates the typed path */

namespace {

ID3D12Device* g_dev;
ID3D12CommandQueue* g_q;
ID3D12CommandAllocator* g_alloc;
ID3D12GraphicsCommandList* g_cl;
ID3D12Fence* g_fence;
UINT64 g_fenceVal;

ID3D12Resource* makeBuffer(UINT64 bytes, D3D12_HEAP_TYPE type,
                           D3D12_RESOURCE_STATES state, D3D12_RESOURCE_FLAGS flags) {
    D3D12_HEAP_PROPERTIES hp = {}; hp.Type = type;
    D3D12_RESOURCE_DESC rd = {};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; rd.Width = bytes; rd.Height = 1;
    rd.DepthOrArraySize = 1; rd.MipLevels = 1; rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR; rd.Flags = flags;
    ID3D12Resource* r = nullptr;
    if (FAILED(g_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, state,
                                              nullptr, __uuidof(ID3D12Resource), (void**)&r)))
        return nullptr;
    return r;
}

bool execAndWait() {
    if (FAILED(g_cl->Close())) return false;
    ID3D12CommandList* lists[] = {g_cl};
    g_q->ExecuteCommandLists(1, lists);
    const bool done = t_gpu_signal_and_wait_d3d12(g_q, g_fence, ++g_fenceVal, 15000);
    const auto completed = g_fence->GetCompletedValue();
    const HRESULT removed = g_dev->GetDeviceRemovedReason();
    printf("A64: fence=%llu completed=%llu removed=0x%08x\n", g_fenceVal, completed, (unsigned)removed);
    return done && completed == g_fenceVal && removed == S_OK;
}

struct Diagnostic {
    unsigned id = 0;
    bool direct = false, table = false, large = false, repeat = false, maxControl = false;
    const char* file = nullptr;

    bool parse(int argc, char** argv) {
        if (argc < 3 || strlen(argv[2]) != 3 || argv[2][0] != 'A' ||
            argv[2][1] < '0' || argv[2][1] > '1' ||
            argv[2][2] < '0' || argv[2][2] > '9')
            return false;
        id = 10 * (argv[2][1] - '0') + (argv[2][2] - '0');
        for (int i = 3; i < argc; ++i) {
            if (!strcmp(argv[i], "--direct")) direct = true;
            else if (!strcmp(argv[i], "--table")) table = true;
            else if (!strcmp(argv[i], "--large")) large = true;
            else if (!strcmp(argv[i], "--repeat")) repeat = true;
            else if (!strcmp(argv[i], "--max-control")) maxControl = true;
            else if (!strcmp(argv[i], "--shader") && !file && i + 1 < argc) file = argv[++i];
            else return false;
        }
        if (maxControl && id != 6 && id != 7 && id != 9) return false;
        if (id == 1) return true; // Reuse fixed DXBC across framework versions, or compile locally.
        return id >= 2 && id <= 12 && (file != nullptr) == (id >= 3 && id <= 10);
    }
};

void printDigest(const char* label, const void* data, size_t size) {
    unsigned char digest[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256(data, (CC_LONG)size, digest);
    printf("A64: %s bytes=%zu sha256=", label, size);
    for (auto b : digest) printf("%02x", b);
    printf("\n");
}

template<class T, class F>
bool methodOf(const char* name, T* object, F method, const void* expected = nullptr) {
    auto table = *reinterpret_cast<void***>(object);
    Dl_info info{};
    if (!dladdr(table[dmn_vindex(method)], &info)) return false;
    printf("A64: %s image=%s\n", name, info.dli_fname);
    return !expected || info.dli_fbase == expected;
}

int createDiagnosticDevice(bool direct) {
    char cache[PATH_MAX]{};
    size_t n = confstr(_CS_DARWIN_USER_CACHE_DIR, cache, sizeof(cache));
    printf("A64: cache=%s\n", n && n <= sizeof(cache) ? cache : "unavailable");
    EXPECT(dmn_init(nullptr) == DMN_SUCCESS && dmn_framework_path(), "dmn_init failed");
    auto create = &D3D12CreateDevice;
    void* image = dlopen(dmn_framework_path(), RTLD_NOW | RTLD_LOCAL | RTLD_NOLOAD | RTLD_FIRST);
    EXPECT(image, "dlopen RTLD_NOLOAD failed");
    if (direct)
        create = reinterpret_cast<PFN_D3D12_CREATE_DEVICE>(dlsym(image, "D3D12CreateDevice"));
    Dl_info entry{}, wrapper{};
    EXPECT(create && dladdr(reinterpret_cast<void*>(create), &entry) &&
           dladdr(reinterpret_cast<void*>(&dmn_init), &wrapper), "cannot locate device entry");
    char actual[PATH_MAX], expected[PATH_MAX];
    EXPECT(realpath(entry.dli_fname, actual) &&
           realpath(direct ? dmn_framework_path() : wrapper.dli_fname, expected) &&
           !strcmp(actual, expected), "unexpected device provider");
    printf("A64: D3D12CreateDevice image=%s\n", entry.dli_fname);
    CK(create(nullptr, D3D_FEATURE_LEVEL_11_0, __uuidof(ID3D12Device), (void**)&g_dev),
       "D3D12CreateDevice");
    EXPECT(g_dev, "null device");
    printf("A64: host image=%s\n", wrapper.dli_fname);
    auto flag = [image](const char* name) {
        auto p = static_cast<const unsigned char*>(dlsym(image, name));
        return p ? int(*p) : -1;
    };
    printf("A64: EnableWriteBufferImmediate=%d UseInternalHeaps=%d Support64BitAtomics=%d Metal4Supported=%d (-1 absent)\n",
           flag("_ZN10D3DMDevice26EnableWriteBufferImmediateE"),
           flag("_ZN10D3DMDevice16UseInternalHeapsE"),
           flag("_ZN10D3DMDevice19Support64BitAtomicsE"),
           flag("_ZN10D3DMDevice15Metal4SupportedE"));
    dlclose(image);
    EXPECT(dmn_vindex(&ID3D12Device::CreateComputePipelineState) == 11 &&
           methodOf("CreateComputePipelineState", g_dev, &ID3D12Device::CreateComputePipelineState, entry.dli_fbase) &&
           methodOf("CheckFeatureSupport", g_dev, &ID3D12Device::CheckFeatureSupport, entry.dli_fbase) &&
           methodOf("CreateCommittedResource", g_dev, &ID3D12Device::CreateCommittedResource, entry.dli_fbase) &&
           methodOf("CreateUnorderedAccessView", g_dev, &ID3D12Device::CreateUnorderedAccessView) &&
           methodOf("CreateRootSignature", g_dev, &ID3D12Device::CreateRootSignature),
           "unexpected device method provider");
    return 0;
}

void capabilities() {
    // Older runtimes can reject a newer shader model as input.
    for (UINT request = 0x6a; ; request = request == 0x60 ? 0x51 : request - 1) {
        D3D12_FEATURE_DATA_SHADER_MODEL sm{(D3D_SHADER_MODEL)request};
        HRESULT hr = g_dev->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &sm, sizeof(sm));
        printf("A64: SHADER_MODEL request=0x%x hr=0x%08x highest=0x%x\n",
               request, (unsigned)hr, SUCCEEDED(hr) ? (unsigned)sm.HighestShaderModel : 0u);
        if (hr != E_INVALIDARG || request == 0x51) break;
    }
    D3D12_FEATURE_DATA_D3D12_OPTIONS1 o1{};
    DmnOptions9 o9{};
    DmnOptions11 o11{};
    const HRESULT h1 = g_dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS1, &o1, sizeof(o1));
    const HRESULT h9 = g_dev->CheckFeatureSupport(kDmnOptions9, &o9, sizeof(o9));
    const HRESULT h11 = g_dev->CheckFeatureSupport(kDmnOptions11, &o11, sizeof(o11));
    printf("A64: OPTIONS1 hr=0x%08x Int64ShaderOps=%d\n", (unsigned)h1,
           SUCCEEDED(h1) ? o1.Int64ShaderOps : -1);
    printf("A64: OPTIONS9 hr=0x%08x typed=%d group=%d\n", (unsigned)h9,
           SUCCEEDED(h9) ? o9.AtomicInt64OnTypedResourceSupported : -1,
           SUCCEEDED(h9) ? o9.AtomicInt64OnGroupSharedSupported : -1);
    if (SUCCEEDED(h9))
        printf("A64: OPTIONS9 meshStats=%d fullRange=%d derivatives=%d waveMMA=%u\n",
               o9.MeshShaderPipelineStatsSupported, o9.MeshShaderSupportsFullRangeRenderTargetArrayIndex,
               o9.DerivativesInMeshAndAmplificationShadersSupported, o9.WaveMMATier);
    printf("A64: OPTIONS11 hr=0x%08x heap=%d\n", (unsigned)h11,
           SUCCEEDED(h11) ? o11.AtomicInt64OnDescriptorHeapResourceSupported : -1);
}

void expectedWords(const Diagnostic& d, UINT64* words) {
    const unsigned id = d.id;
    constexpr UINT64 sum = 64ull * 0x100000001ull, maximum = 64ull << 33;
    if (id == 1) {
        for (int i = 0; i < 4; ++i) words[i] = (i + 1) * 0x100000001ull;
    } else if (id == 2) {
        words[0] = words[1] = (496ull << 32) | 496;
    } else if (id >= 11) {
        words[0] = id == 11 ? 0x100000001ull : sum;
        words[1] = id == 11 ? 0x200000002ull : maximum;
        words[2] = words[3] = sum;
    } else {
        words[2] = 0x9abcdef012345678ull;
        // Separately compiled max controls differ by one atomic opcode.
        if (d.maxControl) {
            words[id == 9 ? 0 : 3] = 0x100000001ull;
            return;
        }
        switch (id) {
            case 3: words[3] = 0x1122334455667788ull; break;
            case 4: words[3] += 0x3ffffffc40ull; break;
            case 5: words[3] += 64; break;
            case 6: case 7: words[3] += sum; break;
            case 8: words[3] = sum; break;
            case 9: words[0] += sum; break;
            case 10: words[1] = maximum; break;
        }
    }
}

// Re-seed fresh buffers for every PSO, including repeats in the same process.
int diagnosticDispatch(const Diagnostic& d, ID3D12RootSignature* rs, ID3D12PipelineState* pso) {
    const bool wave = d.id == 2;
    auto buffer = [&](UINT bytes, D3D12_HEAP_TYPE type, D3D12_RESOURCE_STATES state,
                      D3D12_RESOURCE_FLAGS flags, ID3D12Resource** out) {
        *out = makeBuffer(d.large ? 65536u : bytes, type, state, flags);
    };
    const UINT sizes[] = {wave ? 128u : 16u, 8, 8};
    const UINT offsets[] = {0, sizes[0], sizes[0] + sizes[1]};
    const UINT total = sizes[0] + sizes[1] + sizes[2];
    Com<ID3D12Resource> targets[3];
    Com<ID3D12Resource> readbacks[3];
    D3D12_RANGE none{0, 0};
    for (int i = 0; i < 3; ++i) {
        buffer(sizes[i], D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COPY_DEST,
               D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, &targets[i]);
        buffer(sizes[i], D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST,
               D3D12_RESOURCE_FLAG_NONE, &readbacks[i]);
        EXPECT(targets[i] && readbacks[i] && targets[i]->GetGPUVirtualAddress(), "invalid buffer");
        void* poison = nullptr;
        CK(readbacks[i]->Map(0, &none, &poison), "poison readback map");
        EXPECT(poison, "null poison pointer");
        memset(poison, 0xa5, sizes[i]);
        D3D12_RANGE modified{0, sizes[i]};
        readbacks[i]->Unmap(0, &modified);
    }
    Com<ID3D12DescriptorHeap> heap;
    D3D12_DESCRIPTOR_HEAP_DESC hd{};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.NumDescriptors = d.table ? 3 : 1;
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    CK(g_dev->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), (void**)&heap),
       "CreateDescriptorHeap");
    EXPECT(heap, "null descriptor heap");
    D3D12_UNORDERED_ACCESS_VIEW_DESC views[3] = {};
    views[0].Format = wave ? DXGI_FORMAT_UNKNOWN : DXGI_FORMAT_R32G32_UINT;
    views[0].Buffer.NumElements = wave ? 32 : 2;
    views[0].Buffer.StructureByteStride = wave ? 4 : 0;
    for (int i = 1; i <= 2; ++i) {
        const bool structured = i == 1 ? d.id == 1 || d.id >= 11 : d.id == 7;
        if (structured) {
            views[i].Buffer.NumElements = 1;
            views[i].Buffer.StructureByteStride = 8;
        } else {
            views[i].Format = DXGI_FORMAT_R32_TYPELESS;
            views[i].Buffer.NumElements = 2;
            views[i].Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
        }
    }
    auto handle = heap->GetCPUDescriptorHandleForHeapStart();
    auto gpu = heap->GetGPUDescriptorHandleForHeapStart();
    const UINT stride = g_dev->GetDescriptorHandleIncrementSize(hd.Type);
    EXPECT(stride && handle.ptr && gpu.ptr, "invalid descriptor handles");
    printf("A64: descriptor count=%u increment=%u copies=%u/%u/%u\n",
           hd.NumDescriptors, stride, sizes[0], sizes[1], sizes[2]);
    for (UINT i = 0; i < hd.NumDescriptors; ++i) {
        views[i].ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        g_dev->CreateUnorderedAccessView(targets[i].ptr(), nullptr, &views[i], handle);
        handle.ptr += stride;
    }

    // Explicit zeroes preserve the original combined shader expectations.
    UINT64 init[] = {0x100, 0x200, 0x300, 0x400};
    if (d.id >= 11) memset(init, 0, sizeof(init));
    Com<ID3D12Resource> upload;
    buffer(total, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ,
           D3D12_RESOURCE_FLAG_NONE, &upload);
    EXPECT(upload, "no upload allocation");
    void* up = nullptr;
    CK(upload->Map(0, &none, &up), "map upload");
    EXPECT(up, "null upload");
    memset(up, 0, total);
    memcpy(up, init, 16);
    memcpy(static_cast<char*>(up) + offsets[1], &init[2], 16);
    printDigest("input", up, total);
    D3D12_RANGE modified{0, total};
    upload->Unmap(0, &modified);
    D3D12_RESOURCE_BARRIER seed[3] = {};
    for (int i = 0; i < 3; ++i) {
        g_cl->CopyBufferRegion(targets[i].ptr(), 0, upload.ptr(), offsets[i], sizes[i]);
        seed[i].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        seed[i].Transition.pResource = targets[i].ptr();
        seed[i].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        seed[i].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
        seed[i].Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    }
    g_cl->ResourceBarrier(3, seed);
    g_cl->SetDescriptorHeaps(1, &heap);
    g_cl->SetPipelineState(pso);
    g_cl->SetComputeRootSignature(rs);
    g_cl->SetComputeRootDescriptorTable(0, gpu);
    if (!d.table) {
        g_cl->SetComputeRootUnorderedAccessView(1, targets[1]->GetGPUVirtualAddress());
        g_cl->SetComputeRootUnorderedAccessView(2, targets[2]->GetGPUVirtualAddress());
    }
    g_cl->Dispatch(1, 1, 1);
    for (auto& barrier : seed) {
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    }
    g_cl->ResourceBarrier(3, seed);
    for (int i = 0; i < 3; ++i)
        g_cl->CopyBufferRegion(readbacks[i].ptr(), 0, targets[i].ptr(), 0, sizes[i]);
    EXPECT(execAndWait(), "execute/wait failed");
    UINT64 m[4] = {};
    unsigned correct = 0;
    for (int i = 0; i < 3; ++i) {
        D3D12_RANGE rangeRead{0, sizes[i]};
        void* p = nullptr;
        CK(readbacks[i]->Map(0, &rangeRead, &p), "readback map");
        EXPECT(p, "null readback");
        memcpy(&m[i ? i + 1 : 0], p, i == 0 ? 16 : 8);
        if (i == 0 && wave) {
            const auto* words = static_cast<const UINT*>(p);
            for (int k = 0; k < 32; ++k)
                if (words[k] == 496u) ++correct;
            printf("A64: WaveActiveSum %u/32 words equal 496\n", correct);
        }
        readbacks[i]->Unmap(0, &none);
    }
    UINT64 want[4];
    memcpy(want, init, sizeof(init));
    expectedWords(d, want);
    if (d.id >= 3 && d.id <= 10)
        printf("A64: markers=0x%08x,0x%08x\n", (UINT)m[2], (UINT)(m[2] >> 32));
    for (int i = 0; i < 4; ++i)
        printf("A64: word=%d seed=0x%llx want=0x%llx actual=0x%llx\n", i, init[i], want[i], m[i]);
    return ((wave && correct != 32) || memcmp(m, want, sizeof(m))) ? 2 : 0;
}

int runDiagnostic(const Diagnostic& d, const D3D12_COMPUTE_PIPELINE_STATE_DESC& cd) {
    EXPECT(methodOf("Dispatch", g_cl, &ID3D12GraphicsCommandList::Dispatch) &&
           methodOf("SetComputeRootUnorderedAccessView", g_cl, &ID3D12GraphicsCommandList::SetComputeRootUnorderedAccessView) &&
           methodOf("SetComputeRootDescriptorTable", g_cl, &ID3D12GraphicsCommandList::SetComputeRootDescriptorTable),
           "missing command list provider");
    printf("A64: A%02u profile=%s mode=%s u0=table u1,u2=%s size=%s\n", d.id,
           d.id == 1 ? "cs_5_0" : d.id == 2 ? "cs_6_0" : "cs_6_6", d.direct ? "direct" : "wrapper",
           d.table ? "table" : "root", d.large ? "65536" : "minimal");
    if (d.maxControl) printf("A64: matched maximum control\n");
    printDigest("shader", cd.CS.pShaderBytecode, cd.CS.BytecodeLength);
    bool correct = true;
    for (int i = 1; i <= (d.repeat ? 3 : 1); ++i) {
        if (i > 1) {
            CK(g_alloc->Reset(), "allocator reset");
            CK(g_cl->Reset(g_alloc, nullptr), "list reset");
        }
        Com<ID3D12PipelineState> pso;
        HRESULT hr = g_dev->CreateComputePipelineState(&cd, __uuidof(ID3D12PipelineState), (void**)&pso);
        printf("A64: pipeline=%d hr=0x%08x object=%d\n", i, (unsigned)hr, int(bool(pso)));
        EXPECT(hr == S_OK && pso, "pipeline creation failed");
        int rc = diagnosticDispatch(d, cd.pRootSignature, pso.ptr());
        if (rc == 1) return 1; // Never reset a failed queue.
        if (rc) correct = false;
    }
    EXPECT(correct, "unexpected diagnostic readback");
    T_PASS();
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    Diagnostic d;
    if (argc > 1 && !strcmp(argv[1], "--diagnostic")) {
        setvbuf(stdout, nullptr, _IONBF, 0);
        EXPECT(d.parse(argc, argv), "usage: --diagnostic A01..A12 [--shader FILE required for A03..A10, optional for A01] "
               "[--direct] [--large] [--table] [--repeat] [--max-control]");
    }
    const bool variantB = d.id == 11 || (argc > 1 && argv[1][0] == 'b');
    /* "-f file.cso": run an arbitrary DXIL container (bisection aid); the
     * pass/fail line is then only informational. */
    static unsigned char fileBlob[1 << 20]; size_t fileLen = 0;
    if (d.file || (argc > 2 && !strcmp(argv[1], "-f"))) {
        FILE* fp = fopen(d.file ? d.file : argv[2], "rb");
        EXPECT(fp != nullptr, "cannot open shader");
        fileLen = fread(fileBlob, 1, sizeof(fileBlob), fp);
        bool complete = fgetc(fp) == EOF && !ferror(fp);
        fclose(fp);
        if (d.file)
            EXPECT(complete && fileLen >= 32 && !memcmp(fileBlob, "DXBC", 4), "invalid or oversized shader");
    }
    if (d.id) {
        if (createDiagnosticDevice(d.direct)) return 1;
        capabilities();
    } else {
        CK(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, __uuidof(ID3D12Device), (void**)&g_dev),
           "D3D12CreateDevice");
    }
    D3D12_COMMAND_QUEUE_DESC qd = {}; qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    CK(g_dev->CreateCommandQueue(&qd, __uuidof(ID3D12CommandQueue), (void**)&g_q), "CreateCommandQueue");
    CK(g_dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), (void**)&g_alloc), "CreateCommandAllocator");
    CK(g_dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g_alloc, nullptr, __uuidof(ID3D12GraphicsCommandList), (void**)&g_cl), "CreateCommandList");
    CK(g_dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), (void**)&g_fence), "CreateFence");

    if (!d.id) {
        DmnOptions9 o9 = {};
        CK(g_dev->CheckFeatureSupport(kDmnOptions9, &o9, sizeof(o9)), "CheckFeatureSupport(OPTIONS9)");
        printf(T_TAG ": host AtomicInt64OnTypedResource=%d OnGroupShared=%d\n",
               (int)o9.AtomicInt64OnTypedResourceSupported, (int)o9.AtomicInt64OnGroupSharedSupported);
    }

    D3D12_DESCRIPTOR_RANGE range = {};
    range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV; range.NumDescriptors = d.table ? 3 : 1;
    D3D12_ROOT_PARAMETER rp[3] = {};
    rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    rp[0].DescriptorTable.NumDescriptorRanges = 1; rp[0].DescriptorTable.pDescriptorRanges = &range;
    rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV; rp[1].Descriptor.ShaderRegister = 1;
    rp[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV; rp[2].Descriptor.ShaderRegister = 2;
    D3D12_ROOT_SIGNATURE_DESC rd = {}; rd.NumParameters = d.table ? 1 : 3; rd.pParameters = rp;
    ID3DBlob* blob = nullptr; ID3DBlob* err = nullptr; ID3D12RootSignature* rs = nullptr;
    CK(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err), "D3D12SerializeRootSignature");
    CK(g_dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), __uuidof(ID3D12RootSignature), (void**)&rs), "CreateRootSignature");
    D3D12_COMPUTE_PIPELINE_STATE_DESC cd = {}; cd.pRootSignature = rs;
    cd.CS.pShaderBytecode = fileLen ? (const void*)fileBlob : variantB ? (const void*)g_a64b_cs : (const void*)g_a64_cs;
    cd.CS.BytecodeLength = fileLen ? fileLen : variantB ? sizeof(g_a64b_cs) : sizeof(g_a64_cs);
    Com<ID3DBlob> compiled;
    if (d.id == 1 && !fileLen) {
        // Exercise all three bindings without any 64-bit integer instructions.
        static const char stores[] = R"hlsl(
            RWBuffer<uint2> T : register(u0);
            RWStructuredBuffer<uint2> G : register(u1);
            RWByteAddressBuffer B : register(u2);
            [numthreads(64,1,1)]
            void CSMain(uint3 id : SV_DispatchThreadID) {
                if (id.x == 0) {
                    T[0] = uint2(1, 1);
                    T[1] = uint2(2, 2);
                    G[0] = uint2(3, 3);
                    B.Store2(0, uint2(4, 4));
                }
            }
        )hlsl";
        EXPECT(t_compile_dxbc(T_TAG, stores, "store_cs", "CSMain", "cs_5_0", compiled),
               "compile store control");
        cd.CS = {compiled->GetBufferPointer(), compiled->GetBufferSize()};
    } else if (d.id == 2) {
        // The existing dxil-container-probe expects all 32 uint lanes to be 496.
        cd.CS = {g_cs_60, sizeof(g_cs_60)};
    }
    if (d.id) return runDiagnostic(d, cd);
    Dl_info wrapper{};
    EXPECT(dladdr((void*)&dmn_init, &wrapper) &&
           methodOf("CreateComputePipelineState", g_dev, &ID3D12Device::CreateComputePipelineState,
                    wrapper.dli_fbase), "unexpected pipeline provider");
    printDigest("shader", cd.CS.pShaderBytecode, cd.CS.BytecodeLength);
    ID3D12PipelineState* pso = nullptr;
    CK_OK(g_dev->CreateComputePipelineState(&cd, __uuidof(ID3D12PipelineState), (void**)&pso),
          "CreateComputePipelineState(int64 atomics cs_6_6)");

    ID3D12Resource* T = makeBuffer(16, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    ID3D12Resource* G = makeBuffer(8, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    ID3D12Resource* B = makeBuffer(8, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    ID3D12Resource* rb = makeBuffer(32, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_FLAG_NONE);
    EXPECT(T && G && B && rb, "buffer create failed");
    ID3D12DescriptorHeap* heap = nullptr;
    D3D12_DESCRIPTOR_HEAP_DESC hd = {}; hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.NumDescriptors = 1; hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    CK(g_dev->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), (void**)&heap), "CreateDescriptorHeap");
    D3D12_UNORDERED_ACCESS_VIEW_DESC uv = {}; uv.Format = DXGI_FORMAT_R32G32_UINT;
    uv.ViewDimension = D3D12_UAV_DIMENSION_BUFFER; uv.Buffer.NumElements = 2;
    g_dev->CreateUnorderedAccessView(T, nullptr, &uv, heap->GetCPUDescriptorHandleForHeapStart());

    g_cl->SetPipelineState(pso);
    g_cl->SetComputeRootSignature(rs);
    g_cl->SetDescriptorHeaps(1, &heap);
    g_cl->SetComputeRootDescriptorTable(0, heap->GetGPUDescriptorHandleForHeapStart());
    g_cl->SetComputeRootUnorderedAccessView(1, G->GetGPUVirtualAddress());
    g_cl->SetComputeRootUnorderedAccessView(2, B->GetGPUVirtualAddress());
    g_cl->Dispatch(1, 1, 1);
    D3D12_RESOURCE_BARRIER bars[3] = {};
    ID3D12Resource* srcs[3] = {T, G, B};
    for (int i = 0; i < 3; i++) {
        bars[i].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        bars[i].Transition.pResource = srcs[i];
        bars[i].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        bars[i].Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        bars[i].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    }
    g_cl->ResourceBarrier(3, bars);
    ID3D12Resource* rbT = makeBuffer(16, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_FLAG_NONE);
    ID3D12Resource* rbG = makeBuffer(8, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_FLAG_NONE);
    ID3D12Resource* rbB = makeBuffer(8, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_FLAG_NONE);
    EXPECT(rbT && rbG && rbB, "readback creation failed");
    g_cl->CopyResource(rbT, T);
    g_cl->CopyResource(rbG, G);
    g_cl->CopyResource(rbB, B);
    EXPECT(execAndWait(), "execute/wait failed");

    UINT64 m[4] = {0, 0, 0, 0};
    {
        UINT64* p = nullptr;
        CK(rbT->Map(0, nullptr, (void**)&p), "Map(rbT)"); m[0] = p[0]; m[1] = p[1]; rbT->Unmap(0, nullptr);
        CK(rbG->Map(0, nullptr, (void**)&p), "Map(rbG)"); m[2] = p[0]; rbG->Unmap(0, nullptr);
        CK(rbB->Map(0, nullptr, (void**)&p), "Map(rbB)"); m[3] = p[0]; rbB->Unmap(0, nullptr);
    }
    const UINT64 wantAdd = 64ull * 0x100000001ull;
    const UINT64 wantMax = variantB ? 0x200000002ull : (64ull << 33);
    const UINT64 wantTypedAdd = variantB ? 0x100000001ull : wantAdd;
    printf(T_TAG ": typed add=0x%llx (want 0x%llx) typed max=0x%llx (want 0x%llx) groupshared=0x%llx raw=0x%llx (want 0x%llx)\n",
           (unsigned long long)m[0], (unsigned long long)wantTypedAdd, (unsigned long long)m[1],
           (unsigned long long)wantMax, (unsigned long long)m[2], (unsigned long long)m[3],
           (unsigned long long)wantAdd);
    const bool ok = m[0] == wantTypedAdd && m[1] == wantMax && m[2] == wantAdd && m[3] == wantAdd;
    (void)rb;
    EXPECT(ok, "64-bit atomics produced wrong values");
    T_PASS();
    return 0;
}
