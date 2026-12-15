// SPDX-License-Identifier: MIT
// Standalone Phase 5C D3D12 diagnostic. Never registered with Meson.
#include <CommonCrypto/CommonDigest.h>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <dlfcn.h>
#include <fstream>
#include <string>
#include <d3d12.h>
#include "d3dmetal_native.h"
#define T_TAG "PACKED12"
#include "common/check.h"
#include "common/compile.h"
#include "common/gpu.h"
#include "dmn_hook.h"

namespace {
constexpr UINT width = 6;
constexpr UINT step = D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT;
constexpr UINT outputBytes = width * 4 * sizeof(float);
struct Format {
    DXGI_FORMAT id;
    const char* name;
    uint16_t words[width];  // R G B A R+A mixed
    unsigned bits[4], shift[4];
};
constexpr Format formats[] = {
    {DXGI_FORMAT_B4G4R4A4_UNORM, "B4G4R4A4", {0x0f00,0x00f0,0x000f,0xf000,0xff00,0xfb48},
     {4,4,4,4}, {8,4,0,12}},
    {DXGI_FORMAT_B5G6R5_UNORM, "B5G6R5", {0xf800,0x07e0,0x001f,0,0xf800,(23<<11)|(17<<5)|17},
     {5,6,5,0}, {11,5,0,0}},
    {DXGI_FORMAT_B5G5R5A1_UNORM, "B5G5R5A1", {0x7c00,0x03e0,0x001f,0x8000,0xfc00,0x8000|(23<<10)|(8<<5)|17},
     {5,5,5,1}, {10,5,0,15}},
};
const char* stages[] = {"SampleCS", "LoadCS", "StoreCS"};

std::string contents(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(f), {}};
}

int compile(const char* path) {
    const auto source = contents(path);
    EXPECT(!source.empty(), "empty source");
    for (const auto* entry : stages) {
        Com<ID3DBlob> bytes;
        EXPECT(t_compile_dxbc(T_TAG, source, "probe.hlsl", entry, "cs_5_0", bytes), "compile");
        std::ofstream out(std::string(entry) + ".cso", std::ios::binary);
        out.write(static_cast<const char*>(bytes->GetBufferPointer()), bytes->GetBufferSize());
        out.close();
        EXPECT(out, "write shader");
    }
    return 0;
}

void digest(const char* what, const void* data, size_t n) {
    unsigned char sha[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256(data, static_cast<CC_LONG>(n), sha);
    printf("%s bytes=%zu sha256=", what, n);
    for (auto b : sha) printf("%02x", b);
    puts("");
}

template<typename T, typename F>
bool owner(const char* name, T* obj, F method, const void* expected = nullptr) {
    Dl_info image{};
    if (!obj || !dladdr((*reinterpret_cast<void***>(obj))[dmn_vindex(method)], &image))
        return false;
    printf("%s image=%s\n", name, image.dli_fname);
    return !expected || image.dli_fbase == expected;
}

int device(bool direct, ID3D12Device** out) {
    auto image = dlopen(dmn_framework_path(), RTLD_NOW | RTLD_LOCAL | RTLD_NOLOAD | RTLD_FIRST);
    EXPECT(image, "dlopen");
    auto create = direct ? reinterpret_cast<PFN_D3D12_CREATE_DEVICE>(dlsym(image, "D3D12CreateDevice"))
                         : &D3D12CreateDevice;
    Dl_info entry{}, host{};
    EXPECT(create && dladdr((void*)create, &entry) && dladdr((void*)&dmn_init, &host), "owners");
    char actual[PATH_MAX], wanted[PATH_MAX];
    EXPECT(realpath(entry.dli_fname, actual) && realpath(direct ? dmn_framework_path() :
           host.dli_fname, wanted) && !strcmp(actual, wanted), "wrong provider");
    printf("D3D12CreateDevice image=%s\nhost image=%s\n", entry.dli_fname, host.dli_fname);
    CK(create(nullptr, D3D_FEATURE_LEVEL_11_0, __uuidof(ID3D12Device), (void**)out), "device");
    auto d = *out;
    auto flag = [image](const char* name) {
        auto value = static_cast<const unsigned char*>(dlsym(image, name));
        return value ? int(*value) : -1;
    };
    printf("EnableWriteBufferImmediate=%d UseInternalHeaps=%d Metal4Supported=%d (-1 absent)\n",
           flag("_ZN10D3DMDevice26EnableWriteBufferImmediateE"),
           flag("_ZN10D3DMDevice16UseInternalHeapsE"),
           flag("_ZN10D3DMDevice15Metal4SupportedE"));
    dlclose(image);
    EXPECT(owner("CheckFeatureSupport", d, &ID3D12Device::CheckFeatureSupport, entry.dli_fbase) &&
           owner("CreateCommittedResource", d, &ID3D12Device::CreateCommittedResource, entry.dli_fbase) &&
           owner("CreateComputePipelineState", d, &ID3D12Device::CreateComputePipelineState, entry.dli_fbase) &&
           owner("CreateRootSignature", d, &ID3D12Device::CreateRootSignature) &&
           owner("CreateUnorderedAccessView", d, &ID3D12Device::CreateUnorderedAccessView) &&
           owner("CreateShaderResourceView", d, &ID3D12Device::CreateShaderResourceView), "method owner");
    return 0;
}

int pipeline(ID3D12Device* d, unsigned op, ID3D12RootSignature** root, ID3D12PipelineState** pso) {
    D3D12_DESCRIPTOR_RANGE range{};
    range.RangeType = op ? D3D12_DESCRIPTOR_RANGE_TYPE_UAV : D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    range.NumDescriptors = 1;
    D3D12_ROOT_PARAMETER params[2]{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[0].DescriptorTable = {1, &range};
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    params[1].Descriptor.ShaderRegister = 1;
    D3D12_STATIC_SAMPLER_DESC sampler{};
    sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
    sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.MaxAnisotropy = 1;
    sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
    D3D12_ROOT_SIGNATURE_DESC desc{};
    desc.NumParameters = op == 2 ? 1 : 2;
    desc.pParameters = params;
    if (!op) {
        desc.NumStaticSamplers = 1;
        desc.pStaticSamplers = &sampler;
    }
    Com<ID3DBlob> blob, errors;
    CK(D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors), "serialize");
    CK(d->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(),
                              __uuidof(ID3D12RootSignature), (void**)root), "root");
    auto bytes = contents(std::string(stages[op]) + ".cso");
    EXPECT(bytes.size() >= 32 && !bytes.compare(0, 4, "DXBC"), "bad DXBC");
    digest(stages[op], bytes.data(), bytes.size());
    D3D12_COMPUTE_PIPELINE_STATE_DESC p{};
    p.pRootSignature = *root;
    p.CS = {bytes.data(), bytes.size()};
    HRESULT hr = d->CreateComputePipelineState(&p, __uuidof(ID3D12PipelineState), (void**)pso);
    printf("pso=%s hr=0x%08x\n", stages[op], (unsigned)hr);
    EXPECT(hr == S_OK && *pso, "PSO");
    return 0;
}

bool check(const Format& fmt, const char* bytes) {
    bool ok = true;
    for (unsigned i = 0; i < width; ++i) {
        uint16_t raw[4];
        float want[4], sample[4], load[4];
        for (unsigned s = 0; s < 4; ++s) {
            memcpy(&raw[s], bytes + s * step + i * 2, 2);
            ok &= raw[s] == fmt.words[i];
            unsigned mask = (1u << fmt.bits[s]) - 1u;
            want[s] = mask ? float((fmt.words[i] >> fmt.shift[s]) & mask) / mask : 1.f;
        }
        memcpy(sample, bytes + 4 * step + i * 16, 16);
        memcpy(load, bytes + 5 * step + i * 16, 16);
        printf("texel=%u want=%04x seed=%04x sampled=%04x loaded=%04x stored=%04x",
               i, fmt.words[i], raw[0], raw[1], raw[2], raw[3]);
        for (auto vec : {want, sample, load}) {
            printf(" %.8g,%.8g,%.8g,%.8g", vec[0], vec[1], vec[2], vec[3]);
            for (int c = 0; c < 4; ++c) ok &= std::fabs(vec[c] - want[c]) <= .001f;
        }
        puts("");
    }
    return ok;
}

int run(const Format& fmt, bool direct) {
    Com<ID3D12Device> devicePtr;
    if (device(direct, &devicePtr)) return 1;
    auto d = devicePtr.ptr();
    D3D12_FEATURE_DATA_D3D12_OPTIONS options{};
    CK(d->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &options, sizeof(options)), "options");
    D3D12_FEATURE_DATA_FORMAT_SUPPORT f{};
    f.Format = fmt.id;
    CK(d->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &f, sizeof(f)), "format");
    printf("format=%s support1=%08x support2=%08x additional=%d sample=%d uav=%d load=%d store=%d\n",
           fmt.name, f.Support1, f.Support2, options.TypedUAVLoadAdditionalFormats,
           !!(f.Support1 & D3D12_FORMAT_SUPPORT1_SHADER_SAMPLE),
           !!(f.Support1 & D3D12_FORMAT_SUPPORT1_TYPED_UNORDERED_ACCESS_VIEW),
           !!(f.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_LOAD),
           !!(f.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE));
    digest("input", fmt.words, sizeof(fmt.words));

    Com<ID3D12CommandQueue> queue;
    Com<ID3D12CommandAllocator> alloc;
    Com<ID3D12GraphicsCommandList> list;
    Com<ID3D12Fence> fence;
    D3D12_COMMAND_QUEUE_DESC qd{};
    CK(d->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue)), "queue");
    CK(d->CreateCommandAllocator(qd.Type, IID_PPV_ARGS(&alloc)), "allocator");
    CK(d->CreateCommandList(0, qd.Type, alloc.ptr(), nullptr, IID_PPV_ARGS(&list)), "list");
    CK(d->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)), "fence");
    EXPECT(owner("Dispatch", list.ptr(), &ID3D12GraphicsCommandList::Dispatch) &&
           owner("SetComputeRootDescriptorTable", list.ptr(), &ID3D12GraphicsCommandList::SetComputeRootDescriptorTable) &&
           owner("CopyTextureRegion", list.ptr(), &ID3D12GraphicsCommandList::CopyTextureRegion), "list owner");

    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rd.Width = width;
    rd.Height = rd.DepthOrArraySize = rd.MipLevels = rd.SampleDesc.Count = 1;
    rd.Format = fmt.id;
    rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    auto make = [&](D3D12_HEAP_TYPE heap, D3D12_RESOURCE_STATES state, ID3D12Resource** out) {
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = heap;
        return d->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, state,
                                          nullptr, __uuidof(ID3D12Resource), (void**)out);
    };
    Com<ID3D12Resource> tex, upload, readback, output;
    CK(make(D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COPY_DEST, &tex), "texture");
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    rd.Format = DXGI_FORMAT_UNKNOWN;
    rd.Width = outputBytes;
    CK(make(D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COPY_DEST, &output), "output");
    rd.Flags = D3D12_RESOURCE_FLAG_NONE;
    rd.Width = 2 * step;
    CK(make(D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, &upload), "upload");
    rd.Width = 6 * step;
    CK(make(D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, &readback), "readback");
    D3D12_RANGE none{};
    void* mapped = nullptr;
    CK(upload->Map(0, &none, &mapped), "map upload");
    EXPECT(mapped && output->GetGPUVirtualAddress(), "invalid allocation");
    memset(mapped, 0xa5, 2 * step);
    memcpy(mapped, fmt.words, sizeof(fmt.words));
    upload->Unmap(0, nullptr);
    CK(readback->Map(0, &none, &mapped), "poison readback");
    EXPECT(mapped, "null readback");
    memset(mapped, 0x33, 6 * step);
    readback->Unmap(0, nullptr);

    Com<ID3D12DescriptorHeap> heap;
    D3D12_DESCRIPTOR_HEAP_DESC hd{};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    hd.NumDescriptors = 2;
    CK(d->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap)), "heap");
    auto cpu = heap->GetCPUDescriptorHandleForHeapStart();
    auto gpu = heap->GetGPUDescriptorHandleForHeapStart();
    const UINT stride = d->GetDescriptorHandleIncrementSize(hd.Type);
    EXPECT(cpu.ptr && gpu.ptr && stride, "heap handles");
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Format = fmt.id;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Texture2D.MipLevels = 1;
    d->CreateShaderResourceView(tex.ptr(), &srv, cpu);
    cpu.ptr += stride;
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
    uav.Format = fmt.id;
    uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    d->CreateUnorderedAccessView(tex.ptr(), nullptr, &uav, cpu);
    list->SetDescriptorHeaps(1, &heap);

    auto transition = [&](ID3D12Resource* resource, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition = {resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after};
        list->ResourceBarrier(1, &b);
    };
    D3D12_TEXTURE_COPY_LOCATION texture{};
    texture.pResource = tex.ptr();
    texture.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    auto copy = [&](bool toTexture, unsigned slot) {
        D3D12_TEXTURE_COPY_LOCATION buffer{};
        buffer.pResource = toTexture ? upload.ptr() : readback.ptr();
        buffer.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        buffer.PlacedFootprint.Offset = slot * step;
        buffer.PlacedFootprint.Footprint = {fmt.id, width, 1, 1, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT};
        list->CopyTextureRegion(toTexture ? &texture : &buffer, 0, 0, 0,
                                toTexture ? &buffer : &texture, nullptr);
    };
    constexpr auto source = D3D12_RESOURCE_STATE_COPY_SOURCE;
    constexpr auto dest = D3D12_RESOURCE_STATE_COPY_DEST;
    constexpr auto unordered = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    copy(true, 0);
    transition(tex.ptr(), dest, source);
    copy(false, 0);
    Com<ID3D12RootSignature> roots[3];
    Com<ID3D12PipelineState> psos[3];
    for (unsigned op = 0; op < 3; ++op) {
        if (pipeline(d, op, &roots[op], &psos[op])) return 1;
        list->SetComputeRootSignature(roots[op].ptr());
        list->SetPipelineState(psos[op].ptr());
        if (op == 1) gpu.ptr += stride;
        list->SetComputeRootDescriptorTable(0, gpu);
        const auto state = op ? unordered : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        if (op != 2) {
            if (op) transition(output.ptr(), source, dest);
            list->CopyBufferRegion(output.ptr(), 0, upload.ptr(), step, outputBytes);
            transition(output.ptr(), dest, unordered);
            list->SetComputeRootUnorderedAccessView(1, output->GetGPUVirtualAddress());
            transition(tex.ptr(), source, state);
        } else {
            // Pre-poison so a dropped store cannot look like correct DXGI packing.
            transition(tex.ptr(), source, dest);
            copy(true, 1);
            transition(tex.ptr(), dest, state);
        }
        list->Dispatch(op == 2 ? 1 : width, 1, 1);
        transition(tex.ptr(), state, source);
        copy(false, op + 1);
        if (op != 2) {
            transition(output.ptr(), unordered, source);
            list->CopyBufferRegion(readback.ptr(), (4 + op) * step, output.ptr(), 0, outputBytes);
        }
    }
    CK(list->Close(), "close");
    ID3D12CommandList* lists[] = {list.ptr()};
    queue->ExecuteCommandLists(1, lists);
    bool done = t_gpu_signal_and_wait_d3d12(queue.ptr(), fence.ptr(), 1, 15000);
    const auto completed = fence->GetCompletedValue();
    const auto removed = d->GetDeviceRemovedReason();
    printf("fence=1 completed=%llu removed=0x%08x\n", completed, (unsigned)removed);
    EXPECT(done && completed == 1 && removed == S_OK, "GPU completion");
    D3D12_RANGE range{0, 6 * step};
    CK(readback->Map(0, &range, &mapped), "map result");
    EXPECT(mapped, "null result");
    const auto ok = check(fmt, static_cast<const char*>(mapped));
    readback->Unmap(0, &none);
    printf("readback=%s\n", ok ? "OK" : "MISMATCH");
    return ok ? 0 : 2;
}
} // namespace

int main(int argc, char** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    EXPECT(argc == 3, "usage: probe --compile FILE | {wrapped|direct} FORMAT");
    EXPECT(dmn_init(nullptr) == DMN_SUCCESS && dmn_framework_path(), "dmn_init");
    if (!strcmp(argv[1], "--compile")) return compile(argv[2]);
    EXPECT(!strcmp(argv[1], "wrapped") || !strcmp(argv[1], "direct"), "mode");
    for (const auto& fmt : formats)
        if (!strcmp(argv[2], fmt.name)) return run(fmt, !strcmp(argv[1], "direct"));
    return 1;
}
