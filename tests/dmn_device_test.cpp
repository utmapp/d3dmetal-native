/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * Device test (windowless):
 *   phase 1 — factory/adapter enumeration, D3D11 device creation,
 *             headless clear+readback, D3DCompile.
 *   phase 2 — swapchain on an offscreen CAMetalLayer: CreateSwapChainForHwnd
 *             with a dmn pseudo-HWND, GetBuffer, clear, Present x10.
 *   --combined — use D3D11CreateDeviceAndSwapChain in a fresh process and
 *                exercise the same backbuffer and presentation checks.
 *
 * Prints "DEVICE: PASS" and exits 0 on success.
 */

#include <cstdio>
#include <cstring>
#include <dlfcn.h>

#include <d3dcompiler.h>
#include <d3d11_1.h>
#include <dxgi1_6.h>

#include "d3dmetal_native.h"
#include "dmn_hook.h"
#include "cocoa_window.h"
#include "common/com.h"
#include "common/compile.h"

#define T_TAG "DEVICE"
#include "common/check.h"

static const char g_vertexShaderCode[] =
    "float4 main(float4 v_pos : IN_POSITION) : SV_POSITION {\n"
    "  return v_pos;\n"
    "}\n";

/* Declare before the swapchain so its HWND outlives every COM release. */
struct OffscreenWindow {
    void* layer = cocoa_create_offscreen_layer(640, 480);
    dmn_window_t window = dmn_window_create_for_layer(layer);
    HWND hwnd = (HWND)dmn_window_get_hwnd(window);

    ~OffscreenWindow() {
        dmn_window_destroy(window);
        cocoa_release_layer(layer);
    }
};

static int check_presentation(ID3D11Device* device, ID3D11DeviceContext* context,
                              IDXGISwapChain* swapchain);

static int run_device() {
    /* == Phase 1: factory, adapter, device, headless render ============= */

    Com<IDXGIFactory1> factory;
    CK_OK(CreateDXGIFactory1(__uuidof(IDXGIFactory1), (void**)&factory),
          "CreateDXGIFactory1");
    EXPECT(factory, "CreateDXGIFactory1 returned no factory");

    Com<IDXGIAdapter1> adapter;
    CK_OK(factory->EnumAdapters1(0, &adapter), "EnumAdapters1(0)");
    EXPECT(adapter, "EnumAdapters1 returned no adapter");

    DXGI_ADAPTER_DESC1 adapterDesc = {};
    CK_OK(adapter->GetDesc1(&adapterDesc), "GetDesc1");
    {
        char name[129] = {};
        for (int i = 0; i < 128 && adapterDesc.Description[i]; i++) {
            WCHAR c = adapterDesc.Description[i];
            name[i] = (c >= 0x20 && c < 0x7f) ? (char)c : '?';
        }
        printf("DEVICE: adapter: \"%s\" vendor=0x%04x device=0x%04x "
               "luid=%08x:%08x vram=%zuMB\n",
               name, adapterDesc.VendorId, adapterDesc.DeviceId,
               (unsigned)adapterDesc.AdapterLuid.HighPart,
               (unsigned)adapterDesc.AdapterLuid.LowPart,
               (size_t)(adapterDesc.DedicatedVideoMemory >> 20));
    }

    Com<ID3D11Device> device;
    Com<ID3D11DeviceContext> context;
    D3D_FEATURE_LEVEL flOut = (D3D_FEATURE_LEVEL)0;
    {
        D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
        CK_OK(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0,
                                &fl, 1, D3D11_SDK_VERSION, &device, &flOut,
                                &context),
              "D3D11CreateDevice");
        printf("DEVICE: feature level: 0x%04x\n", (unsigned)flOut);
        EXPECT(device && context, "D3D11CreateDevice returned incomplete outputs");
        EXPECT(flOut == fl, "expected feature level 11.0");
    }

    /* Headless render: clear a small RT red, copy to staging, verify. */
    {
        D3D11_TEXTURE2D_DESC texDesc = {};
        texDesc.Width = 64;
        texDesc.Height = 64;
        texDesc.MipLevels = 1;
        texDesc.ArraySize = 1;
        texDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        texDesc.SampleDesc = {1, 0};
        texDesc.Usage = D3D11_USAGE_DEFAULT;
        texDesc.BindFlags = D3D11_BIND_RENDER_TARGET;

        Com<ID3D11Texture2D> rt;
        CK_OK(device->CreateTexture2D(&texDesc, nullptr, &rt),
              "CreateTexture2D(rt)");
        EXPECT(rt, "missing render target");

        Com<ID3D11RenderTargetView> rtv;
        CK_OK(device->CreateRenderTargetView(rt.ptr(), nullptr, &rtv),
              "CreateRenderTargetView");
        EXPECT(rtv, "missing render target view");

        FLOAT red[4] = {1.0f, 0.0f, 0.0f, 1.0f};
        context->ClearRenderTargetView(rtv.ptr(), red);

        texDesc.Usage = D3D11_USAGE_STAGING;
        texDesc.BindFlags = 0;
        texDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;

        Com<ID3D11Texture2D> staging;
        CK_OK(device->CreateTexture2D(&texDesc, nullptr, &staging),
              "CreateTexture2D(staging)");
        EXPECT(staging, "missing staging texture");

        context->CopyResource(staging.ptr(), rt.ptr());

        D3D11_MAPPED_SUBRESOURCE mapped = {};
        CK_OK(context->Map(staging.ptr(), 0, D3D11_MAP_READ, 0, &mapped),
              "Map(staging)");

        const uint8_t* px = (const uint8_t*)mapped.pData;
        if (!px || mapped.RowPitch < texDesc.Width * 4) {
            context->Unmap(staging.ptr(), 0);
            fprintf(stderr, "DEVICE: invalid staging map (row pitch %u)\n",
                    mapped.RowPitch);
            return 1;
        }
        bool ok = px[0] == 0xff && px[1] == 0x00 && px[2] == 0x00 &&
                  px[3] == 0xff;
        printf("DEVICE: readback pixel: %02x %02x %02x %02x (%s)\n", px[0],
               px[1], px[2], px[3], ok ? "OK" : "MISMATCH");
        context->Unmap(staging.ptr(), 0);
        if (!ok)
            return 1;
    }

    /* D3DCompile — exercises the dxcompiler load path through the GFXT
     * library interface before any windowing exists. GPTk 2.1 and earlier do
     * not ship it at all, so this one check stands down there rather than
     * failing the whole device bring-up test. */
    if (!dmn_framework_has_entry_point("D3DCompile")) {
        printf("DEVICE: D3DCompile: skipped (not exported by this D3DMetal)\n");
    } else {
        Com<ID3DBlob> code;
        if (!t_compile_dxbc(T_TAG, g_vertexShaderCode, "vs", "main", "vs_5_0", code))
            return 1;
    }

    /* == Phase 2: offscreen-layer swapchain ============================== */

    OffscreenWindow window;
    EXPECT(window.hwnd, "failed to create offscreen window");
    printf("DEVICE: pseudo-hwnd: %p\n", window.hwnd);

    Com<IDXGIFactory2> factory2;
    CK_OK(factory->QueryInterface(__uuidof(IDXGIFactory2), (void**)&factory2),
          "QueryInterface(IDXGIFactory2)");
    EXPECT(factory2, "missing IDXGIFactory2");

    DXGI_SWAP_CHAIN_DESC1 scDesc = {};
    scDesc.Width = 640;
    scDesc.Height = 480;
    scDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    scDesc.SampleDesc = {1, 0};
    scDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    scDesc.BufferCount = 2;
    scDesc.Scaling = DXGI_SCALING_STRETCH;
    scDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    scDesc.AlphaMode = DXGI_ALPHA_MODE_UNSPECIFIED;
    scDesc.Flags = 0;

    Com<IDXGISwapChain1> swapchain;
    CK_OK(factory2->CreateSwapChainForHwnd(device.ptr(), window.hwnd, &scDesc,
                                           nullptr, nullptr, &swapchain),
          "CreateSwapChainForHwnd");
    EXPECT(swapchain, "CreateSwapChainForHwnd returned no swapchain");
    return check_presentation(device.ptr(), context.ptr(), swapchain.ptr());
}

static int run_combined() {
    OffscreenWindow window;
    EXPECT(window.hwnd, "failed to create offscreen window");
    printf("DEVICE: pseudo-hwnd: %p\n", window.hwnd);

    DXGI_SWAP_CHAIN_DESC desc = {};
    desc.BufferDesc.Width = 640;
    desc.BufferDesc.Height = 480;
    desc.BufferDesc.RefreshRate = {60, 1};
    desc.BufferDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc = {1, 0};
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.BufferCount = 2;
    desc.OutputWindow = window.hwnd;
    desc.Windowed = TRUE;
    desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;

    /* The four trailing outputs exercise stack arguments on both ABIs. */
    Com<ID3D11Device> device;
    Com<ID3D11DeviceContext> context;
    Com<IDXGISwapChain> swapchain;
    D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
    D3D_FEATURE_LEVEL flOut = (D3D_FEATURE_LEVEL)0;
    CK_OK(D3D11CreateDeviceAndSwapChain(
              nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, &fl, 1,
              D3D11_SDK_VERSION, &desc, &swapchain, &device, &flOut, &context),
          "D3D11CreateDeviceAndSwapChain");
    printf("DEVICE: feature level: 0x%04x\n", (unsigned)flOut);
    EXPECT(device && context && swapchain,
           "D3D11CreateDeviceAndSwapChain returned incomplete outputs");
    EXPECT(flOut == fl, "expected feature level 11.0");
    return check_presentation(device.ptr(), context.ptr(), swapchain.ptr());
}

static int check_presentation(ID3D11Device* device, ID3D11DeviceContext* context,
                              IDXGISwapChain* swapchain) {
    /* Both device entry points must install the wrapper's COM hooks. */
    const size_t slot = dmn_vindex(&ID3D11Device::OpenSharedResource);
    void** vt = *reinterpret_cast<void***>(device);
    Dl_info hook{}, wrapper{};
    EXPECT(dladdr(vt[slot], &hook) && dladdr((void*)&dmn_init, &wrapper) &&
               hook.dli_fbase == wrapper.dli_fbase,
           "OpenSharedResource hook missing");
    printf("DEVICE: OpenSharedResource slot=%zu image=%s\n", slot, hook.dli_fname);

    Com<ID3D11Texture2D> backbuffer;
    CK_OK(swapchain->GetBuffer(0, __uuidof(ID3D11Texture2D),
                               (void**)&backbuffer),
          "GetBuffer(0)");
    EXPECT(backbuffer, "GetBuffer returned no backbuffer");

    {
        D3D11_TEXTURE2D_DESC bbDesc = {};
        backbuffer->GetDesc(&bbDesc);
        printf("DEVICE: backbuffer: %ux%u fmt=%u bind=0x%x\n", bbDesc.Width,
               bbDesc.Height, (unsigned)bbDesc.Format, bbDesc.BindFlags);
        EXPECT(bbDesc.Width == 640 && bbDesc.Height == 480 &&
                   bbDesc.Format == DXGI_FORMAT_B8G8R8A8_UNORM &&
                   (bbDesc.BindFlags & D3D11_BIND_RENDER_TARGET),
               "expected a 640x480 BGRA8 render target");
    }

    Com<ID3D11RenderTargetView> rtv;
    CK_OK(device->CreateRenderTargetView(backbuffer.ptr(), nullptr, &rtv),
          "CreateRenderTargetView(backbuffer)");
    EXPECT(rtv, "missing backbuffer render target view");

    for (int frame = 0; frame < 10; frame++) {
        FLOAT color[4] = {0.0f, (frame % 2) ? 1.0f : 0.5f, 0.25f, 1.0f};
        context->ClearRenderTargetView(rtv.ptr(), color);
        HRESULT hr = swapchain->Present(0, 0);
        if (hr != S_OK) {
            fprintf(stderr, "DEVICE: Present #%d FAILED hr=0x%08x\n", frame + 1,
                    (unsigned)hr);
            return 1;
        }
    }
    printf("DEVICE: Present x10: OK\n");
    return 0;
}

int main(int argc, char** argv) {
    setvbuf(stdout, nullptr, _IOLBF, 0);
    bool combined = argc == 2 && !strcmp(argv[1], "--combined");
    if (argc != 1 && !combined) {
        fprintf(stderr, "usage: %s [--combined]\n", argv[0]);
        return 1;
    }
    EXPECT(dmn_init(nullptr) == DMN_SUCCESS, "dmn_init FAILED");
    printf("DEVICE: dmn_init: OK\n");

    int result = combined ? run_combined() : run_device();
    if (!result)
        T_PASS();
    return result;
}
