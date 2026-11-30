/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * Shaders which call through HLSL interfaces (dynamic linkage, the DXBC
 * fcall instruction), windowless, single process.
 *
 * A method called through an interface instance compiles to a function body
 * and an fcall which picks the body by the class instance bound at draw
 * time.  The creation of such a shader, and a draw with it, must not take
 * the process down, whatever the depth of the calls.
 *
 * Prints "IFACECALL: PASS" and exits 0 on success.
 */

#include <cstdio>
#include <cstring>

#include <d3d11_4.h>
#include <windows.h>

#include "d3dmetal_native.h"
#include "common/com.h"

#define T_TAG "IFACECALL"
#include "common/check.h"
#include "common/skip.h"
#include "common/dx11.h"
#include "d3d11_interface_call_shaders.h"

static const struct { const unsigned char* code; size_t size; } g_ps[] = {
    { g_ifc_ps1, sizeof(g_ifc_ps1) }, { g_ifc_ps2, sizeof(g_ifc_ps2) },
    { g_ifc_ps3, sizeof(g_ifc_ps3) }, { g_ifc_ps4, sizeof(g_ifc_ps4) },
};

int main(int argc, char** argv) {
    const int max_depth = argc > 1 ? atoi(argv[1]) : 4;
    /* "nolinkage": the shader made with no class linkage and bound with no
     * instances, as a caller which has none does. */
    const bool no_linkage = argc > 2 && !strcmp(argv[2], "nolinkage");
    if (max_depth > 4)
        return 1;
    if (dmn_init(nullptr) != DMN_SUCCESS) {
        fprintf(stderr, "IFACECALL: dmn_init FAILED\n");
        return 1;
    }
    Com<ID3D11Device> dev;
    Com<ID3D11DeviceContext> ctx;
    CK(make_d3d11_device(dev, ctx), "D3D11CreateDevice");

    D3D11_TEXTURE2D_DESC td = { 16, 16, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, { 1, 0 },
                                D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET, 0, 0 };
    Com<ID3D11Texture2D> rt;
    Com<ID3D11RenderTargetView> rtv;
    CK(dev->CreateTexture2D(&td, nullptr, &rt), "CreateTexture2D");
    CK(dev->CreateRenderTargetView(rt.ptr(), nullptr, &rtv), "CreateRenderTargetView");

    for (int depth = 1; depth <= max_depth; depth++) {
        Com<ID3D11ClassLinkage> linkage;
        CK(dev->CreateClassLinkage(&linkage), "CreateClassLinkage");
        Com<ID3D11VertexShader> vs;
        Com<ID3D11PixelShader> ps;
        CK(dev->CreateVertexShader(g_ifc_vs, sizeof(g_ifc_vs), nullptr, &vs),
           "CreateVertexShader");
        HRESULT hr = dev->CreatePixelShader(g_ps[depth - 1].code, g_ps[depth - 1].size,
                                            no_linkage ? nullptr : linkage.ptr(),
                                            &ps);
        printf("IFACECALL: depth %d: CreatePixelShader 0x%08lx\n", depth, (unsigned long)hr);
        fflush(stdout);
        if (FAILED(hr))
            continue;       /* refusing one is allowed; dying is not */

        const float black[4] = { 0, 0, 0, 0 };
        D3D11_VIEWPORT vp = { 0, 0, 16, 16, 0, 1 };
        ID3D11RenderTargetView* rtvs[1] = { rtv.ptr() };
        ctx->ClearRenderTargetView(rtv.ptr(), black);
        ctx->OMSetRenderTargets(1, rtvs, nullptr);
        ctx->RSSetViewports(1, &vp);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx->VSSetShader(vs.ptr(), nullptr, 0);
        /* One interface slot per level; the A class of each. */
        ID3D11ClassInstance* inst[4] = {};
        for (int i = 0; i < depth && !no_linkage; i++) {
            char name[8];
            snprintf(name, sizeof(name), "a%d", i);
            linkage->GetClassInstance(name, 0, &inst[i]);
        }
        ctx->PSSetShader(ps.ptr(), no_linkage ? nullptr : inst, no_linkage ? 0 : depth);
        ctx->Draw(3, 0);
        ctx->Flush();
        for (int i = 0; i < depth; i++)
            if (inst[i])
                inst[i]->Release();
        printf("IFACECALL: depth %d: drawn\n", depth);
        fflush(stdout);
    }
    /* The other stages.  Each with its class instances bound and with
     * none, a pixel shader which is known to work behind it. */
    static const struct {
        const char* name; int stage; const unsigned char* code; size_t size; int depth;
    } stages[] = {
        { "vs1", 0, g_ifc_vs1, sizeof(g_ifc_vs1), 1 }, { "vs2", 0, g_ifc_vs2, sizeof(g_ifc_vs2), 2 },
        { "gs1", 1, g_ifc_gs1, sizeof(g_ifc_gs1), 1 }, { "gs2", 1, g_ifc_gs2, sizeof(g_ifc_gs2), 2 },
        { "cs2", 2, g_ifc_cs2, sizeof(g_ifc_cs2), 2 },
    };
    for (size_t c = 0; c < sizeof(stages) / sizeof(stages[0]) * 2; c++) {
        const auto& st = stages[c / 2];
        const bool bound = (c & 1) == 0;
        Com<ID3D11ClassLinkage> linkage, ps_linkage;
        CK(dev->CreateClassLinkage(&linkage), "CreateClassLinkage");
        CK(dev->CreateClassLinkage(&ps_linkage), "CreateClassLinkage");
        ID3D11ClassLinkage* link = bound ? linkage.ptr() : nullptr;
        Com<ID3D11VertexShader> vs;
        Com<ID3D11GeometryShader> gs;
        Com<ID3D11ComputeShader> cs;
        Com<ID3D11PixelShader> ps;
        HRESULT hr = S_OK;
        if (st.stage == 0)
            hr = dev->CreateVertexShader(st.code, st.size, link, &vs);
        else
            CK(dev->CreateVertexShader(g_ifc_vs, sizeof(g_ifc_vs), nullptr, &vs),
               "CreateVertexShader");
        if (st.stage == 1)
            hr = dev->CreateGeometryShader(st.code, st.size, link, &gs);
        if (st.stage == 2)
            hr = dev->CreateComputeShader(st.code, st.size, link, &cs);
        printf("IFACECALL: %s %s: create 0x%08lx\n", st.name,
               bound ? "bound" : "unbound", (unsigned long)hr);
        fflush(stdout);
        if (FAILED(hr))
            continue;
        ID3D11ClassInstance* inst[4] = {};
        for (int i = 0; i < st.depth && bound; i++) {
            char name[8];
            snprintf(name, sizeof(name), "a%d", i);
            linkage->GetClassInstance(name, 0, &inst[i]);
        }
        const UINT n = bound ? (UINT)st.depth : 0;
        if (st.stage == 2) {
            D3D11_TEXTURE2D_DESC ud = td;
            ud.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
            Com<ID3D11Texture2D> ut;
            Com<ID3D11UnorderedAccessView> uav;
            CK(dev->CreateTexture2D(&ud, nullptr, &ut), "CreateTexture2D(uav)");
            CK(dev->CreateUnorderedAccessView(ut.ptr(), nullptr, &uav), "CreateUnorderedAccessView");
            ID3D11UnorderedAccessView* uavs[1] = { uav.ptr() };
            ctx->CSSetShader(cs.ptr(), bound ? inst : nullptr, n);
            ctx->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
            ctx->Dispatch(4, 4, 1);
            ID3D11UnorderedAccessView* none[1] = { nullptr };
            ctx->CSSetUnorderedAccessViews(0, 1, none, nullptr);
            ctx->CSSetShader(nullptr, nullptr, 0);
        } else {
            CK(dev->CreatePixelShader(g_ifc_ps1, sizeof(g_ifc_ps1), ps_linkage.ptr(), &ps),
               "CreatePixelShader");
            ID3D11ClassInstance* ps_inst = nullptr;
            ps_linkage->GetClassInstance("a0", 0, &ps_inst);
            D3D11_VIEWPORT vp = { 0, 0, 16, 16, 0, 1 };
            ID3D11RenderTargetView* rtvs[1] = { rtv.ptr() };
            ctx->OMSetRenderTargets(1, rtvs, nullptr);
            ctx->RSSetViewports(1, &vp);
            ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            ctx->VSSetShader(vs.ptr(), st.stage == 0 && bound ? inst : nullptr, st.stage == 0 ? n : 0);
            ctx->GSSetShader(gs.ptr(), st.stage == 1 && bound ? inst : nullptr, st.stage == 1 ? n : 0);
            ctx->PSSetShader(ps.ptr(), &ps_inst, 1);
            ctx->Draw(3, 0);
            ctx->GSSetShader(nullptr, nullptr, 0);
            if (ps_inst)
                ps_inst->Release();
        }
        ctx->Flush();
        for (int i = 0; i < st.depth; i++)
            if (inst[i])
                inst[i]->Release();
        printf("IFACECALL: %s %s: run\n", st.name, bound ? "bound" : "unbound");
        fflush(stdout);
    }
    /* Pixel shaders with subroutines ([call]) beside their interface calls,
     * and one with function tables too long for the opcode token's length. */
    static const struct {
        const char* name; const unsigned char* code; size_t size; int depth;
    } subs[] = {
        { "sub", g_ifc_sub, sizeof(g_ifc_sub), 1 },
        { "sub_fcall", g_ifc_sub_fcall, sizeof(g_ifc_sub_fcall), 1 },
        { "sub_nested", g_ifc_sub_nested, sizeof(g_ifc_sub_nested), 2 },
        { "long", g_ifc_long, sizeof(g_ifc_long), 2 },
    };
    for (const auto& sh : subs) {
        Com<ID3D11ClassLinkage> linkage;
        CK(dev->CreateClassLinkage(&linkage), "CreateClassLinkage");
        Com<ID3D11VertexShader> vs;
        Com<ID3D11PixelShader> ps;
        CK(dev->CreateVertexShader(g_ifc_vs, sizeof(g_ifc_vs), nullptr, &vs),
           "CreateVertexShader");
        HRESULT hr = dev->CreatePixelShader(sh.code, sh.size, linkage.ptr(), &ps);
        printf("IFACECALL: %s: CreatePixelShader 0x%08lx\n", sh.name, (unsigned long)hr);
        fflush(stdout);
        if (FAILED(hr))
            continue;
        ID3D11ClassInstance* inst[2] = {};
        for (int i = 0; i < sh.depth; i++) {
            char name[8];
            snprintf(name, sizeof(name), "a%d", i);
            linkage->GetClassInstance(name, 0, &inst[i]);
        }
        const float black[4] = { 0, 0, 0, 0 };
        D3D11_VIEWPORT vp = { 0, 0, 16, 16, 0, 1 };
        ID3D11RenderTargetView* rtvs[1] = { rtv.ptr() };
        ctx->ClearRenderTargetView(rtv.ptr(), black);
        ctx->OMSetRenderTargets(1, rtvs, nullptr);
        ctx->RSSetViewports(1, &vp);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx->VSSetShader(vs.ptr(), nullptr, 0);
        ctx->PSSetShader(ps.ptr(), inst, sh.depth);
        ctx->Draw(3, 0);
        ctx->Flush();
        for (int i = 0; i < sh.depth; i++)
            if (inst[i])
                inst[i]->Release();
        printf("IFACECALL: %s: drawn\n", sh.name);
        fflush(stdout);
    }
    CK(dev->GetDeviceRemovedReason(), "GetDeviceRemovedReason");
    printf("IFACECALL: PASS\n");
    return 0;
}
