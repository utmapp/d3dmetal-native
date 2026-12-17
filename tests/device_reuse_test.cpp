/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * D3DMetal never frees a released D3D11 device -- its 256 MiB resource pool
 * stays allocated after the final Release -- so a process that creates a
 * device per task grows without bound. The library parks a released device
 * and serves the next D3D11CreateDevice with the same arguments from it.
 *
 *  1. A run of devices, each created, cleared to its own colour, read back
 *     and released: every readback is right, and MTLDevice.currentAllocatedSize
 *     does not grow with the count.
 *  2. A device handed out again starts with its immediate context's state
 *     cleared: the render target and viewport the last owner left bound are
 *     gone.
 *  3. A device released while its immediate context is still held is not
 *     handed out again (it would give one context two owners); the held
 *     context keeps working.
 *  4. A device released with its queue blocked behind a context Wait on a
 *     fence nothing will signal is not handed out again: the next create gets
 *     a device that renders, and does not hang.
 *
 * Windowless, single process. Prints "DEVREUSE: PASS" and exits 0 on success.
 */

#include <cstdio>
#include <cstring>

#include <windows.h>
#include <d3d11_4.h>

#include "d3dmetal_native.h"
#include "common/com.h"

#define T_TAG "DEVREUSE"
#include "common/check.h"
#include "common/dx11.h"
#include "common/util.h"

extern "C" unsigned long long dmn_test_metal_allocated_size(void);

namespace {

constexpr int kDevices = 8;
/* Growth allowed over the run: one device's pool is 256 MiB, so this is well
 * below a second one. */
constexpr unsigned long long kSlack = 200ull << 20;

/* A 4x4 target and a staging copy on `dev`. */
struct Target {
    Com<ID3D11Texture2D> rt, stg;
    Com<ID3D11RenderTargetView> rtv;

    bool make(ID3D11Device* dev) {
        D3D11_TEXTURE2D_DESC td{};
        td.Width = 4;
        td.Height = 4;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        td.SampleDesc = {1, 0};
        td.BindFlags = D3D11_BIND_RENDER_TARGET;
        if (FAILED(dev->CreateTexture2D(&td, nullptr, &rt)) ||
            FAILED(dev->CreateRenderTargetView(rt.ptr(), nullptr, &rtv)))
            return false;
        td.BindFlags = 0;
        td.Usage = D3D11_USAGE_STAGING;
        td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        return SUCCEEDED(dev->CreateTexture2D(&td, nullptr, &stg));
    }

    /* Clear to colour `i` and read the first pixel back (0 on failure). */
    unsigned clear_read(ID3D11DeviceContext* ctx, int i) {
        const float col[4] = {(i % 5) / 4.f, (i % 3) / 2.f, 0.f, 1.f};
        ctx->ClearRenderTargetView(rtv.ptr(), col);
        ctx->CopyResource(stg.ptr(), rt.ptr());
        D3D11_MAPPED_SUBRESOURCE m{};
        if (FAILED(ctx->Map(stg.ptr(), 0, D3D11_MAP_READ, 0, &m)))
            return 0;
        const unsigned px = *(const unsigned*)m.pData;
        ctx->Unmap(stg.ptr(), 0);
        return px;
    }
};

/* Within one step of the 8-bit conversion per channel. */
bool matches(unsigned px, int i) {
    const int r = (int)((i % 5) / 4.f * 255.f + 0.5f);
    const int g = (int)((i % 3) / 2.f * 255.f + 0.5f);
    const int pr = px & 0xff, pg = (px >> 8) & 0xff, pb = (px >> 16) & 0xff,
              pa = px >> 24;
    return pr >= r - 1 && pr <= r + 1 && pg >= g - 1 && pg <= g + 1 &&
           pb == 0 && pa == 255;
}

/* One device lifetime: create, clear, read back, release everything. */
bool one_device(int i, ID3D11Device** seen = nullptr) {
    Com<ID3D11Device> dev;
    Com<ID3D11DeviceContext> ctx;
    if (FAILED(make_d3d11_device(dev, ctx)))
        return false;
    if (seen)
        *seen = dev.ptr();
    Target t;
    if (!t.make(dev.ptr()))
        return false;
    const unsigned px = t.clear_read(ctx.ptr(), i);
    if (!matches(px, i)) {
        printf(T_TAG ": device %d read back %08x\n", i, px);
        return false;
    }
    return true;
}

} // namespace

int main() {
    if (dmn_init(nullptr) != DMN_SUCCESS) {
        fprintf(stderr, T_TAG ": dmn_init FAILED\n");
        return 1;
    }

    /* 1. The first device establishes the pool; growth counts from there. */
    EXPECT(one_device(0), "the first device does not render");
    const unsigned long long base = dmn_test_metal_allocated_size();
    for (int i = 1; i <= kDevices; i++)
        EXPECT(one_device(i), "a device in the run does not render");
    const unsigned long long after = dmn_test_metal_allocated_size();
    const unsigned long long grew = after > base ? after - base : 0;
    printf(T_TAG ": %d more devices grew the Metal allocation by %llu MiB\n",
           kDevices, grew >> 20);
    EXPECT(grew < kSlack, "every released D3D11 device kept its allocation");

    /* The caller's last Release reports the device gone, parked or not. */
    {
        ID3D11Device* dev = nullptr;
        ID3D11DeviceContext* ctx = nullptr;
        D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_1, flo;
        CK(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, &fl,
                             1, D3D11_SDK_VERSION, &dev, &flo, &ctx),
           "D3D11CreateDevice");
        ctx->Release();
        EXPECT(dev->Release() == 0, "the last Release of a device does not "
                                    "return 0");
    }

    /* 2. State left bound by the last owner does not reach the next one. */
    {
        Com<ID3D11Device> dev;
        Com<ID3D11DeviceContext> ctx;
        CK(make_d3d11_device(dev, ctx), "D3D11CreateDevice");
        Target t;
        EXPECT(t.make(dev.ptr()), "target creation failed");
        ID3D11RenderTargetView* rtvs[] = {t.rtv.ptr()};
        ctx->OMSetRenderTargets(1, rtvs, nullptr);
        D3D11_VIEWPORT vp = {0, 0, 4, 4, 0, 1};
        ctx->RSSetViewports(1, &vp);
    }
    {
        Com<ID3D11Device> dev;
        Com<ID3D11DeviceContext> ctx;
        CK(make_d3d11_device(dev, ctx), "D3D11CreateDevice");
        ID3D11RenderTargetView* bound = nullptr;
        ctx->OMGetRenderTargets(1, &bound, nullptr);
        UINT nvp = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
        D3D11_VIEWPORT vps[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE];
        ctx->RSGetViewports(&nvp, vps);
        const bool clean = !bound && nvp == 0;
        if (bound)
            bound->Release();
        EXPECT(clean, "a new device's immediate context holds the state the "
                      "last owner left bound");
    }
    printf(T_TAG ": a device handed out again starts with cleared state\n");

    /* 3. Released with its immediate context still held: not handed out. */
    {
        Com<ID3D11Device> dev;
        Com<ID3D11DeviceContext> held;
        CK(make_d3d11_device(dev, held), "D3D11CreateDevice");
        Target t;
        EXPECT(t.make(dev.ptr()), "target creation failed");
        ID3D11Device* first = dev.ptr();
        dev = nullptr;
        ID3D11Device* next = nullptr;
        EXPECT(one_device(20, &next), "the next device does not render");
        EXPECT(next != first, "a device whose immediate context is still held "
                              "was handed to a second owner");
        EXPECT(matches(t.clear_read(held.ptr(), 21), 21),
               "the held immediate context stopped working");
    }
    printf(T_TAG ": a device whose context is still held is not reused\n");

    /* 4. Released with its queue blocked behind a Wait nothing will raise. */
    {
        Com<ID3D11Device> dev;
        Com<ID3D11DeviceContext> ctx;
        CK(make_d3d11_device(dev, ctx), "D3D11CreateDevice");
        Com<ID3D11Device5> dev5;
        Com<ID3D11DeviceContext4> ctx4;
        Com<ID3D11Fence> never;
        CK(dev->QueryInterface(__uuidof(ID3D11Device5), (void**)&dev5),
           "QI(ID3D11Device5)");
        CK(ctx->QueryInterface(__uuidof(ID3D11DeviceContext4), (void**)&ctx4),
           "QI(ID3D11DeviceContext4)");
        CK(dev5->CreateFence(0, D3D11_FENCE_FLAG_NONE, __uuidof(ID3D11Fence),
                             (void**)&never),
           "CreateFence");
        Target t;
        EXPECT(t.make(dev.ptr()), "target creation failed");
        ctx4->Wait(never.ptr(), 1);
        const float col[4] = {1, 0, 0, 1};
        ctx->ClearRenderTargetView(t.rtv.ptr(), col);
        ctx->Flush();
        ID3D11Device* blocked = dev.ptr();
        ctx4 = nullptr;
        ctx = nullptr;
        dev5 = nullptr;
        dev = nullptr;
        const uint64_t start = now_ms();
        ID3D11Device* next = nullptr;
        EXPECT(one_device(30, &next), "the device after a blocked one does "
                                      "not render");
        EXPECT(next != blocked, "a device whose queue is blocked was handed "
                                "out again");
        printf(T_TAG ": the create after a blocked device took %llu ms\n",
               (unsigned long long)(now_ms() - start));
    }
    printf(T_TAG ": a device whose queue does not drain is not reused\n");

    /* 5. What the last owner set on the device does not reach the next one:
     * its private data, exception mode and the immediate context's
     * multithread protection are a new device's. */
    {
        static const GUID kGuid = {0x3c1d2a7e, 0x55b0, 0x4f1e,
                                   {0x8a, 0x61, 0x0d, 0x92, 0x4e, 0x13, 0x7b, 0x20}};
        Com<ID3D11Device> dev;
        Com<ID3D11DeviceContext> ctx;
        CK(make_d3d11_device(dev, ctx), "D3D11CreateDevice");
        ID3D11Device* first = dev.ptr();
        const UINT mode = dev->GetExceptionMode();
        Com<ID3D11Multithread> mt;
        CK(ctx->QueryInterface(__uuidof(ID3D11Multithread), (void**)&mt),
           "QI(ID3D11Multithread)");
        const BOOL prot = mt->GetMultithreadProtected();
        const unsigned v = 0x5eed;
        CK(dev->SetPrivateData(kGuid, sizeof v, &v), "SetPrivateData");
        mt->SetMultithreadProtected(!prot);
        dev->SetExceptionMode(D3D11_RAISE_FLAG_DRIVER_INTERNAL_ERROR);
        mt = nullptr;
        ctx = nullptr;
        dev = nullptr;
        CK(make_d3d11_device(dev, ctx), "D3D11CreateDevice");
        EXPECT(dev.ptr() == first, "the released device was not served again");
        /* Removed: not found, or (D3DMetal, as after any removal) found
         * with no data. */
        unsigned got = 0;
        UINT size = sizeof got;
        const HRESULT hr = dev->GetPrivateData(kGuid, &size, &got);
        EXPECT(FAILED(hr) || size == 0,
               "the next owner reads the last owner's private data");
        CK(ctx->QueryInterface(__uuidof(ID3D11Multithread), (void**)&mt),
           "QI(ID3D11Multithread)");
        EXPECT(mt->GetMultithreadProtected() == prot,
               "the next owner has the last owner's multithread protection");
        EXPECT(dev->GetExceptionMode() == mode,
               "the next owner has the last owner's exception mode");
    }
    printf(T_TAG ": a device handed out again has none of its last owner's "
           "settings\n");

    /* 6. Released, then reached again through a child it left (GetDevice):
     * not handed to a second owner. */
    {
        Com<ID3D11Device> dev;
        Com<ID3D11DeviceContext> ctx;
        CK(make_d3d11_device(dev, ctx), "D3D11CreateDevice");
        Target t;
        EXPECT(t.make(dev.ptr()), "target creation failed");
        ID3D11Device* first = dev.ptr();
        ctx = nullptr;
        dev = nullptr;
        ID3D11Device* again = nullptr;
        t.rt->GetDevice(&again);
        ID3D11Device* next = nullptr;
        EXPECT(one_device(40, &next), "the next device does not render");
        EXPECT(next != first, "a device reached again through its child was "
                              "handed to a second owner");
        if (again)
            again->Release();
    }
    printf(T_TAG ": a device reached again after its release is not reused\n");

    T_PASS();
    return 0;
}
