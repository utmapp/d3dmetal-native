/*
 * GPU-side wait on an IMPORTED shared fence, D3D11 consumer.
 * ID3D11DeviceContext4::Wait on an imported fence is a native wait on the
 * real local fence; the wait watcher in dmn_fence_d3d.cpp must release it
 * when the producer's GPU writes V into the shared slot.  The release may not
 * be a Signal on the waiting context: that Signal is queued behind the very
 * Wait it is meant to release.
 *
 * Parent = D3D12 producer (shared fence). Child = D3D11 consumer: it imports
 * the fence and on its immediate context enqueues Wait(imported, TARGET), a
 * draw-free clear, then Signal(localFence, DONE). It proves localFence stays
 * unsignaled while the producer has not reached TARGET, tells the producer to
 * signal, and then requires localFence to reach DONE, over several rounds.
 * Prints "GPUWAIT11: PASS".
 */

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>

#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <d3d11_4.h>
#include <d3d12.h>
#include <dxgi1_2.h>
#include <windows.h>

#include "d3dmetal_native.h"
#include "common/com.h"
#include "common/dx12.h"
#include "common/ipc.h"
#include "common/util.h"

namespace {

constexpr uint64_t kTarget = 7;
constexpr uint64_t kDone = 0xABCD;
constexpr int kCycles = 8; /* repeated wait/release rounds after the first */

int producer(int sock) {
    Com<ID3D12Device> dev;
    if (FAILED(make_d3d12_device(dev))) { fprintf(stderr, "GPUWAIT11: prod device FAILED\n"); return 1; }
    Com<ID3D12CommandQueue> q;
    make_d3d12_queue(dev.ptr(), q);
    Com<ID3D12Fence> fence;
    if (!q || FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_SHARED,
                                      __uuidof(ID3D12Fence), (void**)&fence))) {
        fprintf(stderr, "GPUWAIT11: prod queue/fence FAILED\n"); return 1;
    }
    HANDLE h = nullptr;
    if (FAILED(dev->CreateSharedHandle(fence.ptr(), nullptr, 0, nullptr, &h)) || !h) {
        fprintf(stderr, "GPUWAIT11: prod CreateSharedHandle FAILED\n"); return 1;
    }
    dxn_shared_fence pod;
    memcpy(&pod, h, sizeof(pod));
    if (!send_with_fd(sock, &pod, sizeof(pod), pod.fd)) {
        fprintf(stderr, "GPUWAIT11: prod send FAILED\n"); return 1;
    }
    dmn_shared_handle_close(h); /* NT-style handle; POD + fd are shipped */

    /* Wait for the consumer to arm its GPU wait + assert not-yet-signaled. */
    char go = 0;
    if (read(sock, &go, 1) != 1) { fprintf(stderr, "GPUWAIT11: prod go FAILED\n"); return 1; }

    q->Signal(fence.ptr(), kTarget); /* GPU writes kTarget into the shared slot */
    printf("GPUWAIT11: producer signaled target %llu\n", (unsigned long long)kTarget);

    /* Repeated rounds: signal each next value when the consumer asks. */
    for (int i = 1; i <= kCycles; i++) {
        char c = 0;
        if (read(sock, &c, 1) != 1) {
            fprintf(stderr, "GPUWAIT11: prod cycle %d read FAILED\n", i);
            return 1;
        }
        q->Signal(fence.ptr(), kTarget + (uint64_t)i);
    }

    char ack = 0;
    if (read(sock, &ack, 1) != 1) { fprintf(stderr, "GPUWAIT11: prod ack FAILED\n"); return 1; }
    return 0;
}

int consumer(int sock) {
    if (dmn_init(nullptr) != DMN_SUCCESS) return 1;
    Com<ID3D11Device> dev;
    Com<ID3D11DeviceContext> ctx;
    D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_1, flo;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, &fl, 1,
                                 D3D11_SDK_VERSION, &dev, &flo, &ctx))) {
        fprintf(stderr, "GPUWAIT11: cons device FAILED\n"); return 1;
    }
    Com<ID3D11Device5> dev5;
    Com<ID3D11DeviceContext4> ctx4;
    if (FAILED(dev->QueryInterface(__uuidof(ID3D11Device5), (void**)&dev5)) ||
        FAILED(ctx->QueryInterface(__uuidof(ID3D11DeviceContext4), (void**)&ctx4))) {
        fprintf(stderr, "GPUWAIT11: cons Device5/Context4 FAILED\n"); return 1;
    }

    dxn_shared_fence pod;
    int fd = -1;
    if (!recv_with_fd(sock, &pod, sizeof(pod), &fd)) {
        fprintf(stderr, "GPUWAIT11: cons recv FAILED\n"); return 1;
    }
    pod.fd = fd;
    if (pod.magic != DXN_SHARED_FENCE_MAGIC) {
        fprintf(stderr, "GPUWAIT11: cons bad magic\n"); return 1;
    }
    Com<ID3D11Fence> imported;
    if (FAILED(dev5->OpenSharedFence((HANDLE)&pod, __uuidof(ID3D11Fence),
                                     (void**)&imported)) || !imported) {
        fprintf(stderr, "GPUWAIT11: cons OpenSharedFence FAILED\n"); return 1;
    }
    Com<ID3D11Fence> local;
    if (FAILED(dev5->CreateFence(0, D3D11_FENCE_FLAG_NONE, __uuidof(ID3D11Fence),
                                 (void**)&local))) {
        fprintf(stderr, "GPUWAIT11: cons local fence FAILED\n"); return 1;
    }
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = td.Height = 16; td.MipLevels = td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM; td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_RENDER_TARGET;
    Com<ID3D11Texture2D> rt;
    Com<ID3D11RenderTargetView> rtv;
    if (FAILED(dev->CreateTexture2D(&td, nullptr, &rt)) ||
        FAILED(dev->CreateRenderTargetView(rt.ptr(), nullptr, &rtv))) {
        fprintf(stderr, "GPUWAIT11: cons target FAILED\n"); return 1;
    }
    const float col[4] = {0, 1, 0, 1};

    for (int i = 0; i <= kCycles; i++) {
        /* GPU-side: wait for the imported fence, then bump the local fence.
         * The Signal cannot execute until the Wait is satisfied. */
        if (FAILED(ctx4->Wait(imported.ptr(), kTarget + (uint64_t)i))) {
            fprintf(stderr, "GPUWAIT11: round %d Wait FAILED\n", i); return 1;
        }
        ctx->ClearRenderTargetView(rtv.ptr(), col);
        if (FAILED(ctx4->Signal(local.ptr(), kDone + (uint64_t)i))) {
            fprintf(stderr, "GPUWAIT11: round %d Signal FAILED\n", i); return 1;
        }
        ctx->Flush();
        sleep_ms(250);
        if (local->GetCompletedValue() >= kDone + (uint64_t)i) {
            fprintf(stderr, "GPUWAIT11: round %d: local fence completed BEFORE the "
                    "producer signaled -- the wait did not hold\n", i);
            return 1;
        }
        char go = 1;
        if (write(sock, &go, 1) != 1) { fprintf(stderr, "GPUWAIT11: go FAILED\n"); return 1; }
        uint64_t start = now_ms();
        while (local->GetCompletedValue() < kDone + (uint64_t)i) {
            if (now_ms() - start > 10000) {
                fprintf(stderr, "GPUWAIT11: round %d timed out: the watcher did not "
                        "release the context's wait\n", i);
                return 1;
            }
            sleep_ms(2);
        }
    }
    printf("GPUWAIT11: PASS\n");
    char ack = 1;
    (void)write(sock, &ack, 1);
    return 0;
}

} // namespace

namespace {
int producer_main(int sock) {
    if (dmn_init(nullptr) != DMN_SUCCESS)
        return 1;
    return producer(sock);
}
} // namespace

int main() {
    return run_fork_pair("GPUWAIT11", producer_main, consumer);
}
