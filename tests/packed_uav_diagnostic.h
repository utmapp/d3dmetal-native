/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * Optional packed-uav-test controls. Direct device creation bypasses the COM
 * hooks. Use a separately built host to also omit Metal interception.
 */
#pragma once

#include <CommonCrypto/CommonDigest.h>
#include <cmath>
#include <cstdlib>
#include <dlfcn.h>
#include <fstream>
#include <iterator>
#include <limits.h>
#include <string>
#include <vector>

#include "common/compile.h"
#include "common/dx11.h"
#include "dmn_hook.h"

namespace packed {

struct Options {
    const char* order = "654"; // B5G6R5, B5G5R5A1, B4G4R4A4
    const char* shaders = nullptr;
    const char* capture = nullptr;
    bool direct = false, fresh = false, explicitView = false, device3 = false;
    bool srv = false, load = false, store = false;

    bool parse(int argc, char** argv) {
        if (argc < 3 || strcmp(argv[1], "--diagnostic")) return false;
        order = argv[2];
        if (!*order || strspn(order, "654") != strlen(order)) return false;
        for (int i = 3; i < argc; ++i) {
            if (!strcmp(argv[i], "--direct")) direct = true;
            else if (!strcmp(argv[i], "--fresh")) fresh = true;
            else if (!strcmp(argv[i], "--explicit")) explicitView = true;
            else if (!strcmp(argv[i], "--device3")) device3 = true;
            else if (!strcmp(argv[i], "--srv")) srv = true;
            else if (!strcmp(argv[i], "--load")) load = true;
            else if (!strcmp(argv[i], "--store")) store = true;
            else if (!strcmp(argv[i], "--shaders") && !shaders && i+1 < argc) shaders = argv[++i];
            else if (!strcmp(argv[i], "--capture") && !capture && i+1 < argc) capture = argv[++i];
            else return false;
        }
        return !(capture && shaders) && (!srv || load || store);
    }
};

inline void hash(const char* label, const void* data, size_t size) {
    unsigned char digest[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256(data, (CC_LONG)size, digest);
    printf("PACKED: %s bytes=%zu sha256=", label, size);
    for (auto b : digest) printf("%02x", b);
    printf("\n");
}

template<class T, class F>
bool owner(const char* label, T* object, F method) {
    Dl_info info{};
    auto table = *reinterpret_cast<void***>(object);
    if (!dladdr(table[dmn_vindex(method)], &info)) return false;
    printf("PACKED: %s image=%s\n", label, info.dli_fname);
    return true;
}

inline int device(const Options& o, Com<ID3D11Device>& dev, Com<ID3D11DeviceContext>& ctx,
                  Com<ID3D11Device3>& d3) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    EXPECT(dmn_init(nullptr) == DMN_SUCCESS && dmn_framework_path(), "dmn_init failed");
    void* image = dlopen(dmn_framework_path(), RTLD_NOW | RTLD_LOCAL | RTLD_NOLOAD | RTLD_FIRST);
    EXPECT(image, "cannot locate loaded D3DMetal");
    auto create = &D3D11CreateDevice;
    if (o.direct)
        create = reinterpret_cast<PFN_D3D11_CREATE_DEVICE>(dlsym(image, "D3D11CreateDevice"));
    Dl_info entry{}, host{};
    EXPECT(create && dladdr(reinterpret_cast<void*>(create), &entry) &&
           dladdr(reinterpret_cast<void*>(&dmn_init), &host), "unknown device provider");
    char actual[PATH_MAX], expected[PATH_MAX];
    EXPECT(realpath(entry.dli_fname, actual) &&
           realpath(o.direct ? dmn_framework_path() : host.dli_fname, expected) &&
           !strcmp(actual, expected), "unexpected device provider");
    printf("PACKED: host image=%s\nPACKED: D3D11CreateDevice image=%s\n",
           host.dli_fname, entry.dli_fname);
    D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_1, got{};
    CK(create(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, &fl, 1,
              D3D11_SDK_VERSION, &dev, &got, &ctx), "D3D11CreateDevice");
    auto flag = [image](const char* name) {
        auto p = static_cast<const unsigned char*>(dlsym(image, name));
        return p ? int(*p) : -1;
    };
    printf("PACKED: UseInternalHeaps=%d Metal4Supported=%d (-1 absent)\n",
           flag("_ZN10D3DMDevice16UseInternalHeapsE"),
           flag("_ZN10D3DMDevice15Metal4SupportedE"));
    dlclose(image);
    EXPECT(dev && ctx && got == fl, "missing device, context or feature level");
    D3D11_FEATURE_DATA_D3D11_OPTIONS2 opts{};
    HRESULT hr = dev->CheckFeatureSupport(D3D11_FEATURE_D3D11_OPTIONS2, &opts, sizeof(opts));
    printf("PACKED: level=%x flags=%x options2=%08x additional=%d\n",
           got, dev->GetCreationFlags(), (unsigned)hr, opts.TypedUAVLoadAdditionalFormats);
    EXPECT(owner("CheckFormatSupport", dev.ptr(), &ID3D11Device::CheckFormatSupport) &&
           owner("CheckFeatureSupport", dev.ptr(), &ID3D11Device::CheckFeatureSupport) &&
           owner("CreateTexture2D", dev.ptr(), &ID3D11Device::CreateTexture2D) &&
           owner("CreateBuffer", dev.ptr(), &ID3D11Device::CreateBuffer) &&
           owner("CreateUnorderedAccessView", dev.ptr(), &ID3D11Device::CreateUnorderedAccessView) &&
           owner("CreateShaderResourceView", dev.ptr(), &ID3D11Device::CreateShaderResourceView) &&
           owner("CreateComputeShader", dev.ptr(), &ID3D11Device::CreateComputeShader) &&
           owner("CSSetShader", ctx.ptr(), &ID3D11DeviceContext::CSSetShader) &&
           owner("CSSetShaderResources", ctx.ptr(), &ID3D11DeviceContext::CSSetShaderResources) &&
           owner("CSSetUnorderedAccessViews", ctx.ptr(), &ID3D11DeviceContext::CSSetUnorderedAccessViews) &&
           owner("Dispatch", ctx.ptr(), &ID3D11DeviceContext::Dispatch) &&
           owner("CopyResource", ctx.ptr(), &ID3D11DeviceContext::CopyResource) &&
           owner("Map", ctx.ptr(), &ID3D11DeviceContext::Map), "unknown method provider");
    if (o.device3) {
        CK(dev->QueryInterface(__uuidof(ID3D11Device3), (void**)&d3), "ID3D11Device3");
        EXPECT(d3 && owner("CreateUnorderedAccessView1", d3.ptr(),
                           &ID3D11Device3::CreateUnorderedAccessView1), "missing Device3 UAV provider");
    }
    return 0;
}

struct Kernel {
    std::vector<char> code;
    Com<ID3D11ComputeShader> shader;

    int prepare(ID3D11Device* dev, const Options& o, const char* name, const char* source) {
        if (code.empty()) {
            if (o.shaders) {
                std::ifstream file(std::string(o.shaders) + "/" + name + ".cso", std::ios::binary);
                code.assign(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
                EXPECT(code.size() > 4 && !memcmp(code.data(), "DXBC", 4), "invalid shader file");
            } else {
                Com<ID3DBlob> blob;
                EXPECT(t_compile_dxbc(T_TAG, source, "cs", "main", "cs_5_0", blob), "compile failed");
                auto p = static_cast<const char*>(blob->GetBufferPointer());
                code.assign(p, p + blob->GetBufferSize());
                if (o.capture) {
                    auto path = std::string(o.capture) + "/" + name + ".cso";
                    FILE* f = fopen(path.c_str(), "wbx");
                    EXPECT(f, "capture needs an unused file");
                    size_t n = fwrite(code.data(), 1, code.size(), f);
                    EXPECT(!fclose(f) && n == code.size(), "incomplete shader capture");
                }
            }
            hash(name, code.data(), code.size());
        }
        if (!shader || o.fresh) {
            Com<ID3D11ComputeShader> next;
            CK(dev->CreateComputeShader(code.data(), code.size(), nullptr, &next), "CreateComputeShader");
            EXPECT(next, "missing shader");
            printf("PACKED: create=%s shader=%p\n", name, (void*)next.ptr());
            shader = std::move(next);
        }
        return 0;
    }
};

inline HRESULT view(ID3D11Device* dev, ID3D11Device3* d3, bool explicitView,
                    DXGI_FORMAT format, ID3D11Texture2D* tex, Com<ID3D11UnorderedAccessView>& out) {
    HRESULT hr;
    if (d3) {
        D3D11_UNORDERED_ACCESS_VIEW_DESC1 d{};
        d.Format = format;
        d.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
        Com<ID3D11UnorderedAccessView1> v;
        hr = d3->CreateUnorderedAccessView1(tex, explicitView ? &d : nullptr, &v);
        if (SUCCEEDED(hr)) out = v.ptr();
    } else {
        D3D11_UNORDERED_ACCESS_VIEW_DESC d{};
        d.Format = format;
        d.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
        hr = dev->CreateUnorderedAccessView(tex, explicitView ? &d : nullptr, &out);
    }
    printf("PACKED: view device3=%d explicit=%d hr=%08x object=%d\n",
           !!d3, explicitView, (unsigned)hr, !!out);
    if (FAILED(hr)) return hr;
    if (!out) return E_FAIL;
    D3D11_UNORDERED_ACCESS_VIEW_DESC got{};
    out->GetDesc(&got);
    Com<ID3D11Resource> resource;
    out->GetResource(&resource);
    printf("PACKED: format=%d dimension=%d mip=%u same=%d\n",
           got.Format, got.ViewDimension, got.Texture2D.MipSlice, resource.ptr() == tex);
    return got.Format == format && got.ViewDimension == D3D11_UAV_DIMENSION_TEXTURE2D &&
           got.Texture2D.MipSlice == 0 && resource.ptr() == tex ? S_OK : E_FAIL;
}

inline int read(ID3D11DeviceContext* ctx, ID3D11Resource* stage, ID3D11Resource* src,
                void* data, size_t bytes) {
    ctx->CopyResource(stage, src);
    D3D11_MAPPED_SUBRESOURCE m{};
    CK(ctx->Map(stage, 0, D3D11_MAP_READ, 0, &m), "Map staging");
    const bool valid = m.pData && m.RowPitch >= bytes;
    if (valid) memcpy(data, m.pData, bytes);
    ctx->Unmap(stage, 0);
    EXPECT(valid, "missing or short mapped row");
    return 0;
}

// Keep typed loads and stores independent. Store constants do not depend on
// the loaded values. Point sampling accesses the same bytes through an SRV.
constexpr char kLoad[] = R"(
RWTexture2D<float4> t : register(u0);
RWStructuredBuffer<float4> o : register(u1);
[numthreads(1,1,1)] void main(uint3 p : SV_DispatchThreadID) {
    o[p.x] = t[p.xy];
})";
constexpr char kStore[] = R"(
RWTexture2D<float4> t : register(u0);
[numthreads(1,1,1)] void main() {
    t[uint2(0,0)] = float4(1,0,0,0);
    t[uint2(1,0)] = float4(0,1,0,0);
    t[uint2(2,0)] = float4(0,0,1,0);
    t[uint2(3,0)] = float4(0,0,0,1);
    t[uint2(4,0)] = float4(1,0,0,1);
    t[uint2(5,0)] = float4(11,4,8,15) / 15.0;
})";
constexpr char kSample[] = R"(
Texture2D<float4> t : register(t0);
SamplerState s : register(s0);
RWStructuredBuffer<float4> o : register(u1);
[numthreads(1,1,1)] void main(uint3 p : SV_DispatchThreadID) {
    o[p.x] = t.SampleLevel(s, float2((p.x + 0.5) / 6.0, 0.5), 0);
})";

constexpr UINT count = 6;
// A six-element default structured UAV left four lanes untouched on GPTK 3.
// Use the same explicit, padded view everywhere and check its unused tail.
constexpr UINT capacity = 32;
using Words = uint16_t[count];
constexpr Words patterns[] = {
    {0xf800, 0x07e0, 0x001f, 0x0000, 0xf800, 0xba31},
    {0x7c00, 0x03e0, 0x001f, 0x8000, 0xfc00, 0xdd11},
    {0x0f00, 0x00f0, 0x000f, 0xf000, 0xff00, 0xfb48},
};

struct Color { float r, g, b, a; };

inline Color unpack(DXGI_FORMAT f, uint16_t v) {
    if (f == DXGI_FORMAT_B4G4R4A4_UNORM)
        return {((v >> 8) & 15)/15.f, ((v >> 4) & 15)/15.f, (v & 15)/15.f, (v >> 12)/15.f};
    if (f == DXGI_FORMAT_B5G5R5A1_UNORM)
        return {((v >> 10) & 31)/31.f, ((v >> 5) & 31)/31.f, (v & 31)/31.f, float(v >> 15)};
    return {(v >> 11)/31.f, ((v >> 5) & 63)/63.f, (v & 31)/31.f, 1.f};
}

struct Split {
    Kernel load, store, sample;
    Com<ID3D11SamplerState> sampler;

    int run(ID3D11Device* dev, ID3D11DeviceContext* ctx, ID3D11Device3* d3, const Options& o,
            const D3D11_TEXTURE2D_DESC& td, const Words& words, ID3D11Texture2D* st,
            ID3D11Buffer* ob, ID3D11UnorderedAccessView* output, ID3D11Buffer* ost, bool& all) {
        if ((o.load && load.prepare(dev, o, "load", kLoad)) ||
            (o.store && store.prepare(dev, o, "store", kStore)) ||
            (o.srv && sample.prepare(dev, o, "sample", kSample))) return 1;
        if (o.srv && !sampler) {
            D3D11_SAMPLER_DESC sd{};
            sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
            sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
            sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
            sd.MaxAnisotropy = 1;
            CK(dev->CreateSamplerState(&sd, &sampler), "CreateSamplerState");
            ctx->CSSetSamplers(0, 1, &sampler);
        }
        hash("patterns", words, sizeof(words));
        D3D11_SUBRESOURCE_DATA init{words, sizeof(words), 0};
        Com<ID3D11Texture2D> tex;
        CK(dev->CreateTexture2D(&td, &init, &tex), "CreateTexture2D");
        EXPECT(tex, "missing texture");
        D3D11_TEXTURE2D_DESC actual{};
        tex->GetDesc(&actual);
        printf("PACKED: texture=%ux%u format=%u usage=%u bind=%x\n", actual.Width, actual.Height,
               actual.Format, actual.Usage, actual.BindFlags);
        EXPECT(actual.Format == td.Format && actual.Width == td.Width && actual.Height == td.Height &&
               actual.Usage == td.Usage && actual.BindFlags == td.BindFlags, "wrong texture descriptor");
        Com<ID3D11UnorderedAccessView> uav;
        HRESULT hr = view(dev, d3, o.explicitView, td.Format, tex.ptr(), uav);
        if (hr == E_NOTIMPL && d3) {
            printf("PACKED: Device3 unsupported\n");
            all = false;
            return 0;
        }
        CK(hr, "CreateUnorderedAccessView");
        Com<ID3D11ShaderResourceView> srv;
        if (o.srv) {
            CK(dev->CreateShaderResourceView(tex.ptr(), nullptr, &srv), "CreateShaderResourceView");
            EXPECT(srv, "missing SRV");
        }
        Words raw{};
        if (read(ctx, st, tex.ptr(), raw, sizeof(raw))) return 1;
        EXPECT(!memcmp(raw, words, sizeof(raw)), "upload changed bytes");

        auto dispatch = [&](Kernel& kernel, ID3D11UnorderedAccessView* input,
                            ID3D11ShaderResourceView* sampled, bool writing) {
            ID3D11UnorderedAccessView* views[] = {input, writing ? nullptr : output};
            ctx->CSSetShader(kernel.shader.ptr(), nullptr, 0);
            ctx->CSSetShaderResources(0, 1, &sampled);
            ctx->CSSetUnorderedAccessViews(0, 2, views, nullptr);
            ctx->Dispatch(writing ? 1 : count, 1, 1);
            views[0] = views[1] = nullptr;
            sampled = nullptr;
            ctx->CSSetUnorderedAccessViews(0, 2, views, nullptr);
            ctx->CSSetShaderResources(0, 1, &sampled);
        };
        auto inspect = [&](const char* label, bool sampled) -> int {
            Color colors[capacity];
            for (auto& c : colors) c = {-1, -1, -1, -1};
            ctx->UpdateSubresource(ob, 0, nullptr, colors, 0, 0);
            dispatch(sampled ? sample : load, sampled ? nullptr : uav.ptr(),
                     sampled ? srv.ptr() : nullptr, false);
            Words after;
            if (read(ctx, ost, ob, colors, sizeof(colors)) ||
                read(ctx, st, tex.ptr(), after, sizeof(after))) return 1;
            for (UINT i = count; i < capacity; ++i) {
                const auto c = colors[i];
                EXPECT(c.r == -1 && c.g == -1 && c.b == -1 && c.a == -1, "output overrun");
            }
            for (UINT i = 0; i < count; ++i) {
                const auto c = colors[i], want = unpack(td.Format, raw[i]);
                // Allow half-precision UNORM decoding, well below one code point.
                const bool ok = raw[i] == after[i] && fabsf(c.r-want.r) < .001f &&
                    fabsf(c.g-want.g) < .001f && fabsf(c.b-want.b) < .001f && fabsf(c.a-want.a) < .001f;
                printf("PACKED: %s %u raw=%04x rgba=%.8g,%.8g,%.8g,%.8g after=%04x %s\n",
                       label, i, raw[i], c.r, c.g, c.b, c.a, after[i], ok ? "OK" : "MISMATCH");
                all &= ok;
            }
            return 0;
        };
        if (o.srv && inspect("sample", true)) return 1;
        if (o.load && inspect("load", false)) return 1;
        if (o.store) {
            // Every lane must change, including zero-valued channels.
            Words seed;
            for (UINT i = 0; i < count; ++i) seed[i] = ~words[i];
            hash("seed", seed, sizeof(seed));
            ctx->UpdateSubresource(tex.ptr(), 0, nullptr, seed, sizeof(seed), 0);
            if (read(ctx, st, tex.ptr(), raw, sizeof(raw))) return 1;
            EXPECT(!memcmp(raw, seed, sizeof(raw)), "incorrect store seed");
            dispatch(store, uav.ptr(), nullptr, true);
            if (read(ctx, st, tex.ptr(), raw, sizeof(raw))) return 1;
            for (UINT i = 0; i < count; ++i) {
                bool ok = raw[i] == words[i];
                printf("PACKED: store %u seed=%04x raw=%04x want=%04x %s\n",
                       i, seed[i], raw[i], words[i], ok ? "OK" : "MISMATCH");
                all &= ok;
            }
            // Judge the SRV against actual stored bytes, independently of store success.
            if (o.srv && inspect("resample", true)) return 1;
        }
        return 0;
    }
};

} // namespace packed
