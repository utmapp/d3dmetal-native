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
                                            linkage.ptr(), &ps);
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
        for (int i = 0; i < depth; i++) {
            char name[8];
            snprintf(name, sizeof(name), "a%d", i);
            linkage->GetClassInstance(name, 0, &inst[i]);
        }
        ctx->PSSetShader(ps.ptr(), inst, depth);
        ctx->Draw(3, 0);
        ctx->Flush();
        for (int i = 0; i < depth; i++)
            if (inst[i])
                inst[i]->Release();
        printf("IFACECALL: depth %d: drawn\n", depth);
        fflush(stdout);
    }
    CK(dev->GetDeviceRemovedReason(), "GetDeviceRemovedReason");
    printf("IFACECALL: PASS\n");
    return 0;
}
