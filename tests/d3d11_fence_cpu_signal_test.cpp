/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * dmn_d3d11_fence_signal: a D3D11 context's Wait on a fence nothing on the
 * GPU signals holds the work behind it -- an unrelated Map does not wait for
 * it -- and a CPU raise of the fence lets the work go, in order and with
 * its results; GetCompletedValue and SetEventOnCompletion see the raise, a
 * raise never lowers the fence, one fence's raise leaves another alone, and
 * a raise ahead of the Wait lets it straight through.  A fence made with a
 * distinctive initial value reads it back and is raised from it (the event
 * taken is the fence's own); a raise of a shared fence reaches the fence
 * opened from it, and a Wait on that one lets its work go; raises of one
 * fence from several threads at once leave it at the highest.  Prints
 * "FENCE11SIG: PASS".
 */

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <thread>
#include <vector>

#include <d3d11_4.h>
#include <windows.h>

#include "d3dmetal_native.h"
#include "common/com.h"
#include "common/util.h"

#define FAIL(...)                                                          \
    do {                                                                   \
        fprintf(stderr, "FENCE11SIG: " __VA_ARGS__);                       \
        fprintf(stderr, "\n");                                             \
        return 1;                                                          \
    } while (0)

namespace {

bool reached(ID3D11Fence* f, uint64_t v, unsigned ms) {
    const uint64_t t0 = now_ms();
    while (f->GetCompletedValue() < v) {
        if (now_ms() - t0 > ms)
            return false;
        sleep_ms(1);
    }
    return true;
}

uint32_t pixel(ID3D11DeviceContext* ctx, ID3D11Texture2D* staging) {
    D3D11_MAPPED_SUBRESOURCE m;
    if (FAILED(ctx->Map(staging, 0, D3D11_MAP_READ, 0, &m)))
        return 0xdeadbeef;
    const uint32_t px = ((const uint32_t*)m.pData)[0];
    ctx->Unmap(staging, 0);
    return px;
}

} // namespace

int main() {
    setvbuf(stdout, nullptr, _IONBF, 0);
    if (dmn_init(nullptr) != DMN_SUCCESS)
        FAIL("dmn_init");
    Com<ID3D11Device> dev;
    Com<ID3D11DeviceContext> ctx;
    D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_1, flo;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0,
                                 &fl, 1, D3D11_SDK_VERSION, &dev, &flo, &ctx)))
        FAIL("D3D11CreateDevice");
    Com<ID3D11Device5> dev5;
    Com<ID3D11DeviceContext4> ctx4;
    Com<ID3D11Fence> order, other, done;
    if (FAILED(dev->QueryInterface(__uuidof(ID3D11Device5), (void**)&dev5)) ||
        FAILED(ctx->QueryInterface(__uuidof(ID3D11DeviceContext4), (void**)&ctx4)) ||
        FAILED(dev5->CreateFence(0, D3D11_FENCE_FLAG_NONE, __uuidof(ID3D11Fence),
                                 (void**)&order)) ||
        FAILED(dev5->CreateFence(0, D3D11_FENCE_FLAG_NONE, __uuidof(ID3D11Fence),
                                 (void**)&other)) ||
        FAILED(dev5->CreateFence(0, D3D11_FENCE_FLAG_NONE, __uuidof(ID3D11Fence),
                                 (void**)&done)))
        FAIL("fences");

    D3D11_TEXTURE2D_DESC td = {};
    td.Width = td.Height = 4;
    td.MipLevels = td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET;
    Com<ID3D11Texture2D> rt, staging;
    Com<ID3D11RenderTargetView> rtv;
    if (FAILED(dev->CreateTexture2D(&td, nullptr, &rt)))
        FAIL("target");
    td.Usage = D3D11_USAGE_STAGING;
    td.BindFlags = 0;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (FAILED(dev->CreateTexture2D(&td, nullptr, &staging)) ||
        FAILED(dev->CreateRenderTargetView(rt.ptr(), nullptr, &rtv)))
        FAIL("staging/view");
    D3D11_BUFFER_DESC bd = {};
    bd.ByteWidth = 64;
    bd.Usage = D3D11_USAGE_STAGING;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    uint32_t init[16] = {0x1234};
    D3D11_SUBRESOURCE_DATA sd = {init, 0, 0};
    Com<ID3D11Buffer> unrelated;
    if (FAILED(dev->CreateBuffer(&bd, &sd, &unrelated)))
        FAIL("buffer");

    const float red[4] = {1, 0, 0, 1}, green[4] = {0, 1, 0, 1};
    ctx->ClearRenderTargetView(rtv.ptr(), red);
    ctx->CopyResource(staging.ptr(), rt.ptr());
    if (pixel(ctx.ptr(), staging.ptr()) != 0xff0000ffu)
        FAIL("red");

    /* Held: nothing raises the fence for 500 ms. */
    ctx4->Wait(order.ptr(), 1);
    ctx->ClearRenderTargetView(rtv.ptr(), green);
    ctx->CopyResource(staging.ptr(), rt.ptr());
    ctx4->Signal(done.ptr(), 1);
    ctx->Flush();
    if (reached(done.ptr(), 1, 500))
        FAIL("the work behind the Wait ran before the raise");

    /* A Map of a resource the held work does not touch does not wait. */
    const uint64_t t0 = now_ms();
    D3D11_MAPPED_SUBRESOURCE m;
    if (FAILED(ctx->Map(unrelated.ptr(), 0, D3D11_MAP_READ, 0, &m)))
        FAIL("unrelated Map");
    const uint32_t v0 = ((const uint32_t*)m.pData)[0];
    ctx->Unmap(unrelated.ptr(), 0);
    if (now_ms() - t0 > 250 || v0 != 0x1234)
        FAIL("unrelated Map waited %llu ms (0x%x)",
             (unsigned long long)(now_ms() - t0), v0);

    /* Another fence's raise lets nothing go. */
    if (dmn_d3d11_fence_signal(other.ptr(), 9) != S_OK)
        FAIL("raise other");
    if (reached(done.ptr(), 1, 100) || order->GetCompletedValue() != 0)
        FAIL("another fence's raise released the wait");

    /* The raise lets it go, in order, with its results. */
    void* ev = dmn_event_create(1, 0);
    if (!ev || FAILED(order->SetEventOnCompletion(1, ev)))
        FAIL("SetEventOnCompletion");
    const uint64_t t1 = now_ns();
    if (dmn_d3d11_fence_signal(order.ptr(), 1) != S_OK)
        FAIL("raise");
    if (!reached(done.ptr(), 1, 5000))
        FAIL("the raise did not release the wait");
    printf("FENCE11SIG: released in %llu us\n",
           (unsigned long long)((now_ns() - t1) / 1000));
    if (dmn_event_wait(ev, 1000ull * 1000 * 1000) != DXN_WAIT_SIGNALED)
        FAIL("SetEventOnCompletion did not see the raise");
    dmn_event_close(ev);
    if (order->GetCompletedValue() != 1)
        FAIL("GetCompletedValue %llu", (unsigned long long)order->GetCompletedValue());
    if (pixel(ctx.ptr(), staging.ptr()) != 0xff00ff00u)
        FAIL("green");

    /* Never lowered. */
    if (dmn_d3d11_fence_signal(order.ptr(), 5) != S_OK ||
        dmn_d3d11_fence_signal(order.ptr(), 3) != S_OK ||
        order->GetCompletedValue() != 5)
        FAIL("lowered: %llu", (unsigned long long)order->GetCompletedValue());

    /* A raise ahead of the Wait lets it straight through. */
    ctx4->Wait(order.ptr(), 5);
    ctx4->Signal(done.ptr(), 2);
    ctx->Flush();
    if (!reached(done.ptr(), 2, 5000))
        FAIL("a Wait the fence had reached held");

    if (dmn_d3d11_fence_signal(nullptr, 1) != E_INVALIDARG)
        FAIL("NULL");

    /* The event taken is the fence's own: a distinctive initial value reads
     * back through it, and a raise moves the fence on from there. */
    {
        const uint64_t initial = 0x00c0ffee5eed0001ull;
        Com<ID3D11Fence> f;
        if (FAILED(dev5->CreateFence(initial, D3D11_FENCE_FLAG_NONE,
                                     __uuidof(ID3D11Fence), (void**)&f)))
            FAIL("distinctive fence");
        if (f->GetCompletedValue() != initial)
            FAIL("initial %llx", (unsigned long long)f->GetCompletedValue());
        if (dmn_d3d11_fence_signal(f.ptr(), initial + 1) != S_OK ||
            f->GetCompletedValue() != initial + 1)
            FAIL("raise from a distinctive initial value: %llx",
                 (unsigned long long)f->GetCompletedValue());
    }

    /* A raise of a shared fence reaches the fence opened from it, and a
     * Wait on that one lets the work behind it go. */
    {
        Com<ID3D11Fence> shared, opened;
        HANDLE h = nullptr;
        if (FAILED(dev5->CreateFence(0, D3D11_FENCE_FLAG_SHARED,
                                     __uuidof(ID3D11Fence), (void**)&shared)) ||
            FAILED(shared->CreateSharedHandle(nullptr, 0, nullptr, &h)) || !h ||
            FAILED(dev5->OpenSharedFence(h, __uuidof(ID3D11Fence),
                                         (void**)&opened)) || !opened)
            FAIL("shared fence");
        dmn_shared_handle_close(h);
        ctx4->Wait(opened.ptr(), 4);
        ctx4->Signal(done.ptr(), 3);
        ctx->Flush();
        if (reached(done.ptr(), 3, 300))
            FAIL("the Wait on the opened fence did not hold");
        if (dmn_d3d11_fence_signal(shared.ptr(), 4) != S_OK)
            FAIL("raise shared");
        if (!reached(opened.ptr(), 4, 5000))
            FAIL("the opened fence did not see the raise (%llu)",
                 (unsigned long long)opened->GetCompletedValue());
        if (!reached(done.ptr(), 3, 5000))
            FAIL("the raise did not release the Wait on the opened fence");
    }

    /* Raises from several threads at once leave the fence at the highest. */
    {
        Com<ID3D11Fence> f;
        if (FAILED(dev5->CreateFence(0, D3D11_FENCE_FLAG_NONE,
                                     __uuidof(ID3D11Fence), (void**)&f)))
            FAIL("race fence");
        std::atomic<bool> bad{false};
        std::vector<std::thread> ts;
        for (unsigned t = 0; t < 4; t++) {
            ts.emplace_back([&, t] {
                for (uint64_t i = 1; i <= 20000; i++) {
                    const uint64_t v = i * 4 + (3 - t);
                    if (dmn_d3d11_fence_signal(f.ptr(), v) != S_OK ||
                        f->GetCompletedValue() < v)
                        bad = true;
                }
            });
        }
        for (auto& t : ts)
            t.join();
        if (bad || f->GetCompletedValue() != 20000 * 4 + 3)
            FAIL("concurrent raises: %llu", (unsigned long long)f->GetCompletedValue());
    }

    printf("FENCE11SIG: PASS\n");
    return 0;
}
