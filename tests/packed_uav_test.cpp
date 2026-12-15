/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * Packed 16-bit textures take typed UAV loads and stores in DXGI packing:
 * a compute shader loads texel (0,0) of one texture into a structured
 * buffer and stores two known colours into another; both are read back.
 * Exercise even unadvertised cases to detect changes in the backend.
 */
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <d3dcompiler.h>
#include <d3d11_1.h>
#include "d3dmetal_native.h"
#include "common/com.h"
#define T_TAG "PACKEDUAV"
#include "common/check.h"
#include "packed_uav_diagnostic.h"

namespace {
const char kCS[] =
    "RWTexture2D<float4> tin : register(u0);\n"
    "RWTexture2D<float4> tout : register(u1);\n"
    "RWStructuredBuffer<float4> o : register(u2);\n"
    "[numthreads(1,1,1)] void main() {\n"
    "  o[0] = tin[uint2(0,0)];\n"
    "  tout[uint2(0,0)] = float4(1, 0, 0, 1);\n"
    "  tout[uint2(1,0)] = float4(0, 0, 1, 0);\n"
    "}\n";

struct Fmt {
    DXGI_FORMAT f;
    const char* name;
    uint16_t red;        /* DXGI packing of (1, 0, 0, 0) */
    uint16_t store0;     /* DXGI packing of (1, 0, 0, 1) */
    uint16_t store1;     /* DXGI packing of (0, 0, 1, 0) */
    float load_a;        /* alpha read back from `red` */
};

const Fmt kFmts[] = {
    {DXGI_FORMAT_B5G6R5_UNORM, "B5G6R5", 0xf800, 0xf800, 0x001f, 1.0f},
    {DXGI_FORMAT_B5G5R5A1_UNORM, "B5G5R5A1", 0x7c00, 0xfc00, 0x001f, 0.0f},
    {DXGI_FORMAT_B4G4R4A4_UNORM, "B4G4R4A4", 0x0f00, 0xff00, 0x000f, 0.0f},
};
} // namespace

int main(int argc, char** argv) {
    packed::Options o;
    const bool diagnostic = argc != 1;
    if (diagnostic && !o.parse(argc, argv)) {
        fprintf(stderr, "usage: packed-uav-test [--diagnostic ORDER (e.g. 654 or 4654) "
                "[--direct] [--fresh] [--explicit] [--device3] [--load] [--store] "
                "[--srv (requires load or store)] [--shaders DIR | --capture DIR]]\n");
        return 2;
    }
    const bool split = o.load || o.store;
    Com<ID3D11Device> dev;
    Com<ID3D11DeviceContext> ctx;
    Com<ID3D11Device3> d3;
    if (diagnostic) {
        if (packed::device(o, dev, ctx, d3)) return 1;
    } else {
        CK_OK(make_d3d11_device(dev, ctx), "D3D11CreateDevice");
    }
    packed::Kernel original;
    packed::Split kernels;
    if (!split && !o.fresh && original.prepare(dev.ptr(), o, "original", kCS)) return 1;

    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth = 16 * (split ? packed::capacity : 1);
    bd.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
    bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
    bd.StructureByteStride = 16;
    Com<ID3D11Buffer> ob;
    CK_OK(dev->CreateBuffer(&bd, nullptr, &ob), "CreateBuffer");
    EXPECT(ob, "missing result buffer");
    Com<ID3D11UnorderedAccessView> ouav;
    D3D11_UNORDERED_ACCESS_VIEW_DESC bufferView{};
    bufferView.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
    bufferView.Buffer.NumElements = packed::capacity;
    CK_OK(dev->CreateUnorderedAccessView(ob.ptr(), split ? &bufferView : nullptr, &ouav),
          "CreateUnorderedAccessView buffer");
    EXPECT(ouav, "missing result view");
    // CPU-access staging resources cannot carry miscellaneous flags.
    bd.MiscFlags = 0;
    bd.StructureByteStride = 0;
    bd.BindFlags = 0;
    bd.Usage = D3D11_USAGE_STAGING;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    Com<ID3D11Buffer> ost;
    CK_OK(dev->CreateBuffer(&bd, nullptr, &ost), "CreateBuffer staging");
    EXPECT(ost, "missing staging buffer");

    bool all = true;
    for (const char* step = o.order; *step; ++step) {
        const unsigned index = '6' - *step;
        const Fmt& fmt = kFmts[index];
        if (diagnostic) printf("PACKED: begin=%s\n", fmt.name);
        UINT support = 0;
        D3D11_FEATURE_DATA_FORMAT_SUPPORT2 extra{fmt.f, 0};
        D3D11_FEATURE_DATA_FORMAT_SUPPORT feature{fmt.f, 0};
        HRESULT a = dev->CheckFormatSupport(fmt.f, &support);
        HRESULT b = dev->CheckFeatureSupport(D3D11_FEATURE_FORMAT_SUPPORT, &feature, sizeof(feature));
        HRESULT c = dev->CheckFeatureSupport(D3D11_FEATURE_FORMAT_SUPPORT2, &extra, sizeof(extra));
        printf("PACKED: caps=%08x/%08x,%08x/%08x,%08x/%08x\n", (unsigned)a, support,
               (unsigned)b, feature.OutFormatSupport, (unsigned)c, extra.OutFormatSupport2);
        if (!o.direct && (a != S_OK || b != S_OK || c != S_OK || feature.OutFormatSupport != support))
            all = false;
        const bool uav = (support & D3D11_FORMAT_SUPPORT_TYPED_UNORDERED_ACCESS_VIEW) != 0;
        const bool load = (extra.OutFormatSupport2 & D3D11_FORMAT_SUPPORT2_UAV_TYPED_LOAD) != 0;
        const bool store = (extra.OutFormatSupport2 & D3D11_FORMAT_SUPPORT2_UAV_TYPED_STORE) != 0;
        if (a == S_OK && c == S_OK)
            printf("PACKEDUAV: %-9s advertised UAV=%d load=%d store=%d\n", fmt.name, uav, load, store);
        else
            printf("PACKED: %s incomplete capability query\n", fmt.name);
        if (!o.direct && (uav != load || uav != store || (!uav && fmt.f != DXGI_FORMAT_B4G4R4A4_UNORM)))
            all = false;
        D3D11_TEXTURE2D_DESC td{};
        td.Width = split ? packed::count : 2;
        td.Height = 1;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = fmt.f;
        td.SampleDesc.Count = 1;
        td.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
        if (o.srv) td.BindFlags |= D3D11_BIND_SHADER_RESOURCE;
        D3D11_TEXTURE2D_DESC sd = td;
        sd.BindFlags = 0;
        sd.Usage = D3D11_USAGE_STAGING;
        sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        Com<ID3D11Texture2D> st;
        CK_OK(dev->CreateTexture2D(&sd, nullptr, &st), "CreateTexture2D staging");
        EXPECT(st, "missing staging texture");

        if (split) {
            if (kernels.run(dev.ptr(), ctx.ptr(), d3.ptr(), o, td, packed::patterns[index],
                            st.ptr(), ob.ptr(), ouav.ptr(), ost.ptr(), all)) return 1;
            continue;
        }
        if (o.fresh && original.prepare(dev.ptr(), o, "original", kCS)) return 1;
        const uint16_t texels[2] = {fmt.red, fmt.red};
        if (diagnostic) packed::hash("input", texels, sizeof(texels));
        D3D11_SUBRESOURCE_DATA init{texels, 4, 0};
        Com<ID3D11Texture2D> tin, tout;
        Com<ID3D11UnorderedAccessView> uin, uout;
        if (FAILED(dev->CreateTexture2D(&td, &init, &tin)) || !tin ||
            FAILED(dev->CreateTexture2D(&td, nullptr, &tout)) || !tout ||
            FAILED(packed::view(dev.ptr(), d3.ptr(), o.explicitView, fmt.f, tin.ptr(), uin)) ||
            FAILED(packed::view(dev.ptr(), d3.ptr(), o.explicitView, fmt.f, tout.ptr(), uout))) {
            printf("PACKEDUAV: %-9s create FAILED\n", fmt.name);
            all = false;
            continue;
        }
        // Adjacent formats can have identical expected loads. A missing write
        // must not inherit the previous dispatch's result.
        const float sentinel[4] = {-1, -1, -1, -1};
        ctx->UpdateSubresource(ob.ptr(), 0, nullptr, sentinel, 0, 0);
        ID3D11UnorderedAccessView* uavs[] = {uin.ptr(), uout.ptr(), ouav.ptr()};
        ctx->CSSetShader(original.shader.ptr(), nullptr, 0);
        ctx->CSSetUnorderedAccessViews(0, 3, uavs, nullptr);
        ctx->Dispatch(1, 1, 1);
        ID3D11UnorderedAccessView* none[3]{};
        ctx->CSSetUnorderedAccessViews(0, 3, none, nullptr);
        ctx->CopyResource(st.ptr(), tout.ptr());
        ctx->CopyResource(ost.ptr(), ob.ptr());

        D3D11_MAPPED_SUBRESOURCE m{};
        CK_OK(ctx->Map(ost.ptr(), 0, D3D11_MAP_READ, 0, &m), "Map buffer");
        EXPECT(m.pData, "missing buffer bytes");
        float v[4];
        memcpy(v, m.pData, sizeof(v));
        ctx->Unmap(ost.ptr(), 0);
        CK_OK(ctx->Map(st.ptr(), 0, D3D11_MAP_READ, 0, &m), "Map texture");
        EXPECT(m.pData && m.RowPitch >= 4, "missing texture bytes");
        uint16_t s[2];
        memcpy(s, m.pData, sizeof(s));
        ctx->Unmap(st.ptr(), 0);

        if (diagnostic) {
            uint16_t after[2];
            if (packed::read(ctx.ptr(), st.ptr(), tin.ptr(), after, sizeof(after))) return 1;
            printf("PACKED: input after=%04x,%04x\n", after[0], after[1]);
            EXPECT(!memcmp(after, texels, sizeof(after)), "load changed input");
        }
        const bool ok = v[0] == 1.0f && v[1] == 0.0f && v[2] == 0.0f && v[3] == fmt.load_a &&
                        s[0] == fmt.store0 && s[1] == fmt.store1;
        printf("PACKEDUAV: %-9s load 0x%04x -> (%g %g %g %g), store -> 0x%04x 0x%04x "
               "(want 0x%04x 0x%04x) %s\n", fmt.name, fmt.red, v[0], v[1], v[2], v[3], s[0], s[1],
               fmt.store0, fmt.store1, ok ? "OK" : "MISMATCH");
        all = all && ok;
    }
    HRESULT removed = dev->GetDeviceRemovedReason();
    printf("PACKED: removed=%08x\n", (unsigned)removed);
    return all && removed == S_OK ? 0 : 1;
}
