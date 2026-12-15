/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * D3D-facing shared-fence implementation. See dmn_fence_d3d.h for the API and
 * the module boundaries.
 *
 * Producer mechanism (the reached value is written into the companion slot
 * only once the work it stands for is complete and visible outside the
 * producer):
 *   D3D12: a helper command queue does Wait(realFence,V) then a command list
 *          of two WriteBufferImmediate stores (low word, then high).
 *   D3D11: the value is stored from the CPU when the fence's own completion
 *          for it fires. D3D11 has no second queue to order a GPU store
 *          behind the app's, and a store encoded on the immediate context
 *          beside the render is not ordered against the render's memory
 *          writes as seen from another process — only command-buffer
 *          completion is.
 *
 * Consumer mechanism: an import is a REAL fence created on the opening device,
 * plus a view of the shared slot (dmn_fence.cpp). Reads merge the slot into
 * the local value (hooked GetCompletedValue / SetEventOnCompletion). A GPU
 * wait stays native; the hooked wait entry point arms a watcher thread that
 * raises the local fence when the slot arrives (D3D12: CPU Signal; D3D11:
 * context Signal under ID3D11Multithread protection — there is no CPU fence
 * signal in D3D11), releasing the wait. GPU signal-back also stays native; a
 * watcher stores the value into the slot once the local fence completes it.
 * Watchers hold a reference on the imported fence, so import state (whose
 * lifetime is destruction-driven, like everything else) outlives them.
 */

#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <functional>
#include <iterator>
#include <mutex>
#include <new>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <vector>

#include <d3d11_4.h>
#include <d3d12.h>

#include "d3dmetal_native.h"
#include "dmn_fence.h"
#include "dmn_fence_d3d.h"
#include "dmn_fence_diag.h"
#include "dmn_hook.h"
#include "dmn_log.h"
#include "dmn_share.h"

/* GFXT event handles (dmn_gfxt_event.cpp): the HANDLEs apps pass into
 * SetEventOnCompletion are these, and the watcher threads use them too. */
extern "C" void dmn_event_signal(void* handle);
extern "C" void* dmn_event_create(int manual_reset, int initial_state);
extern "C" void dmn_event_close(void* handle);

namespace {

/* == Producer state ======================================================= */
struct GpuFence {
    bool      is_d3d12 = false;
    IUnknown* realFence = nullptr;         /* borrowed — an AddRef here would
                                              keep the fence alive forever and
                                              destruction could never evict us */
    dxn_shared_buffer bufPod{};     /* companion buffer (fd/size); the
                                              value slot is at offset 0 */
    uint64_t  initial = 0;
    uint32_t  flags = 0;
    dmn_shared_fence_t view = nullptr;     /* our own mapping of the slot */

    /* Track the last submitted use of each allocator. A ring wrap alone
     * does not imply that the GPU has consumed its command memory. */
    static constexpr int kRing = 8;
    ID3D12Resource*             d12buf = nullptr;
    void*                       metalBuffer = nullptr;
    UINT64                      gpuVA = 0;
    ID3D12CommandQueue*         helperQ = nullptr;
    ID3D12CommandAllocator*     helperAlloc[kRing] = {};
    ID3D12GraphicsCommandList2* helperList = nullptr;
    uint64_t                    lastUse[kRing] = {};

    /* A keepalive protects this producer through its own drain marker,
     * ordered after both the queue Wait and the two slot stores. */
    ID3D12Fence*                drainF = nullptr;
    uint64_t                    drainSeq = 0;   /* last successful Signal */
    bool                        unmarked = false;

    /* D3D11: the slot is a plain page of shared memory, written from the CPU
     * on completion; nothing on the GPU side refers to it. */
    int                         d11slot_fd = -1; /* owned */

    std::mutex mtx;                        /* serialize signals on this fence */
};

std::mutex g_fence_mtx;
std::unordered_map<void*, GpuFence*> g_fence_reg; /* com identity -> producer */

GpuFence* lookup_producer(IUnknown* fence) {
    if (!fence)
        return nullptr;
    void* id = dmn_com_identity(fence);
    std::lock_guard<std::mutex> lk(g_fence_mtx);
    auto it = g_fence_reg.find(id);
    return it == g_fence_reg.end() ? nullptr : it->second;
}

/* Open the producer's own view of its slot (for completed-merge/watch). */
void open_producer_view(GpuFence* gf) {
    dxn_shared_fence pod{};
    pod.magic = DXN_SHARED_FENCE_MAGIC;
    pod.version = DXN_SHARED_VERSION;
    pod.struct_size = sizeof(pod);
    pod.fd = gf->bufPod.fd;
    pod.flags = gf->flags;
    pod.initial_value = gf->initial;
    gf->view = dmn_shared_fence_open(&pod);
    if (!gf->view)
        DMN_WARN("fence: producer slot view unavailable (signal-back from "
                 "consumers will not be visible)");
}

void register_producer(IUnknown* fence, GpuFence* gf) {
    void* id = dmn_com_identity(fence);
    {
        std::lock_guard<std::mutex> lk(g_fence_mtx);
        g_fence_reg[id] = gf;
        DMN_FENCE_COUNT(producers_created);
    }
    DMN_INFO("fence: %s producer identity=%p buf fd=%d initial=%llu",
             gf->is_d3d12 ? "D3D12" : "D3D11", id, gf->bufPod.fd,
             (unsigned long long)gf->initial);
}

void release_helpers(GpuFence* gf) {
    if (gf->helperList) {
        gf->helperList->Release();
        gf->helperList = nullptr;
        DMN_FENCE_COUNT(lists_released);
    }
    for (auto& alloc : gf->helperAlloc) {
        if (alloc) {
            alloc->Release();
            alloc = nullptr;
            DMN_FENCE_COUNT(allocators_released);
        }
    }
    if (gf->drainF) {
        gf->drainF->Release();
        gf->drainF = nullptr;
        DMN_FENCE_COUNT(drains_released);
    }
    if (gf->helperQ) {
        gf->helperQ->Release();
        gf->helperQ = nullptr;
        DMN_FENCE_COUNT(queues_released);
    }
}

void close_slot_fd(int fd) {
    if (fd >= 0) {
        if (close(fd) != 0)
            DMN_FENCE_COUNT(errors);
        DMN_FENCE_COUNT(owned_fds_released);
    }
}

/* Destruction is only possible after every keepalive has retired. Check
 * again before releasing anything the GPU could still be using. */
bool gpufence_teardown(GpuFence* gf) {
    const uint64_t want = gf->drainSeq;
    const uint64_t have = want ? dmn_hooks_f12_completed_orig(gf->drainF) : 0;
    if (gf->unmarked || have == UINT64_MAX || have < want) {
        DMN_FENCE_COUNT(errors);
        DMN_ERROR("fence: unsafe helper teardown (have=%llu want=%llu unmarked=%d), "
                  "retaining objects", have, want, gf->unmarked);
        return false;
    }
    release_helpers(gf);
    if (gf->d12buf) {
        gf->d12buf->Release();
        DMN_FENCE_COUNT(buffers_released);
    }
    dmn_share_retire_fence_buffer(gf->metalBuffer);
    close_slot_fd(gf->d11slot_fd);
    if (gf->view) dmn_shared_fence_close(gf->view);
    delete gf;
    return true;
}

bool gpufence_setup_d3d11(GpuFence* gf) {
    gf->d11slot_fd = dmn_share_anon_file(dmn_share_page_align(1));
    if (gf->d11slot_fd < 0) {
        DMN_ERROR("fence: D3D11 slot allocation failed");
        return false;
    }
    DMN_FENCE_COUNT(owned_fds_created);
    gf->bufPod.magic = DXN_SHARED_BUFFER_MAGIC;
    gf->bufPod.version = DXN_SHARED_VERSION;
    gf->bufPod.struct_size = sizeof(gf->bufPod);
    gf->bufPod.fd = gf->d11slot_fd;
    gf->bufPod.size = dmn_share_page_align(1);
    return true;
}

bool gpufence_setup_d3d12(ID3D12Device* dev, GpuFence* gf) {
    /* Companion shared buffer via the standard hooked path. */
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = 4096;
    rd.Height = 1;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.Format = DXGI_FORMAT_UNKNOWN;
    rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    dmn_share_capture_fence_buffer(&gf->metalBuffer);
    HRESULT hr = dev->CreateCommittedResource(
        &hp, D3D12_HEAP_FLAG_SHARED, &rd, D3D12_RESOURCE_STATE_COMMON, nullptr,
        __uuidof(ID3D12Resource), reinterpret_cast<void**>(&gf->d12buf));
    dmn_share_capture_fence_buffer(nullptr);
    if (gf->d12buf) DMN_FENCE_COUNT(buffers_created);
    if (FAILED(hr) || !gf->d12buf) {
        DMN_ERROR("fence: companion buffer CreateCommittedResource 0x%08x",
                  (unsigned)hr);
        return false;
    }
    if (!dmn_res_lookup_buffer_pod(gf->d12buf, &gf->bufPod)) {
        DMN_ERROR("fence: companion buffer not routed through the swizzle");
        return false;
    }
    gf->gpuVA = gf->d12buf->GetGPUVirtualAddress();
    return true;
}

/* The helper queue, allocator ring, list and drain fence behind a D3D12
 * producer's stores. Built on the first Signal, not at create: a fence that is
 * exported and never signalled from this process (a consumer's signal-back
 * fence, say) then costs no Metal command queue — and command queues are what
 * make process teardown slow or fragile on some framework versions. */
bool gpufence_helper_ensure(GpuFence* gf) {
    if (gf->helperQ)
        return true;
    ID3D12Device* dev = nullptr;
    auto* rf = reinterpret_cast<ID3D12Fence*>(gf->realFence);
    if (FAILED(rf->GetDevice(__uuidof(ID3D12Device),
                             reinterpret_cast<void**>(&dev))) || !dev)
        return false;
    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    HRESULT hr = dev->CreateCommandQueue(&qd, __uuidof(ID3D12CommandQueue),
                                         reinterpret_cast<void**>(&gf->helperQ));
    if (gf->helperQ) DMN_FENCE_COUNT(queues_created);
    else if (SUCCEEDED(hr)) hr = E_FAIL;
    if (FAILED(hr)) { DMN_ERROR("fence: helper queue 0x%08x", (unsigned)hr); }
    for (int i = 0; SUCCEEDED(hr) && i < GpuFence::kRing; i++) {
        hr = dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                         __uuidof(ID3D12CommandAllocator),
                                         reinterpret_cast<void**>(&gf->helperAlloc[i]));
        if (gf->helperAlloc[i]) DMN_FENCE_COUNT(allocators_created);
        else if (SUCCEEDED(hr)) hr = E_FAIL;
        if (FAILED(hr)) { DMN_ERROR("fence: helper alloc 0x%08x", (unsigned)hr); }
    }
    if (SUCCEEDED(hr)) {
        ID3D12GraphicsCommandList* l0 = nullptr;
        hr = dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT,
                                    gf->helperAlloc[0], nullptr,
                                    __uuidof(ID3D12GraphicsCommandList),
                                    reinterpret_cast<void**>(&l0));
        if (FAILED(hr) || !l0) {
            DMN_ERROR("fence: helper list 0x%08x", (unsigned)hr);
            hr = FAILED(hr) ? hr : E_FAIL;
        } else {
            hr = l0->QueryInterface(__uuidof(ID3D12GraphicsCommandList2),
                                    reinterpret_cast<void**>(&gf->helperList));
            l0->Release();
            if (gf->helperList) DMN_FENCE_COUNT(lists_created);
            if (FAILED(hr) || !gf->helperList) {
                DMN_ERROR("fence: GraphicsCommandList2 unavailable 0x%08x",
                          (unsigned)hr);
                hr = FAILED(hr) ? hr : E_FAIL;
            } else {
                hr = gf->helperList->Close(); /* created open */
            }
        }
    }
    if (SUCCEEDED(hr)) {
        hr = dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence),
                              reinterpret_cast<void**>(&gf->drainF));
        if (gf->drainF) DMN_FENCE_COUNT(drains_created);
        if (FAILED(hr) || !gf->drainF) {
            DMN_ERROR("fence: drain fence 0x%08x", (unsigned)hr);
            hr = FAILED(hr) ? hr : E_FAIL;
        }
    }
    dev->Release();
    if (FAILED(hr)) {
        release_helpers(gf); /* nothing submitted */
        return false;
    }
    return true;
}

/* The real fence reference also owns this private drain fence. Never look
 * up mutable producer state from the pending list. A non-null fence with
 * value zero quarantines work for which even the recovery marker failed. */
struct DrainMarker {
    ID3D12Fence* fence = nullptr;
    UINT64 value = 0;
};

HRESULT helper_failure(const char* operation, HRESULT hr) {
    DMN_FENCE_COUNT(errors);
    DMN_ERROR("fence: helper %s failed 0x%08x", operation, (unsigned)hr);
    return hr;
}

HRESULT gpufence_signal_d3d12(GpuFence* gf, UINT64 value, DrainMarker& marker) {
    std::lock_guard<std::mutex> lk(gf->mtx);
    if (gf->unmarked || !gpufence_helper_ensure(gf))
        return helper_failure("unavailable", E_FAIL);

    const UINT64 completed = dmn_hooks_f12_completed_orig(gf->drainF);
    if (completed == UINT64_MAX)
        return helper_failure("device removed", DXGI_ERROR_DEVICE_REMOVED);
    auto first = std::begin(gf->lastUse);
    auto last = std::end(gf->lastUse);
    auto slot = std::min_element(first, last) - first;
    if (completed >= gf->lastUse[slot]) {
        HRESULT hr = gf->helperAlloc[slot]->Reset();
        if (FAILED(hr)) return helper_failure("allocator Reset", hr);
    } else {
        /* Append to the newest allocator so the others can retire even
         * during sustained bursts. Waiting here can deadlock an app that
         * must signal a gate on this thread. Only one list records at once. */
        slot = std::max_element(first, last) - first;
        DMN_FENCE_COUNT(ring_busy);
    }
    HRESULT hr = gf->helperList->Reset(gf->helperAlloc[slot], nullptr);
    if (FAILED(hr)) return helper_failure("list Reset", hr);
    /* Low word first so a torn read crossing a 32-bit boundary under-reports. */
    D3D12_WRITEBUFFERIMMEDIATE_PARAMETER lo{gf->gpuVA,
                                            (UINT32)(value & 0xffffffffu)};
    D3D12_WRITEBUFFERIMMEDIATE_PARAMETER hi{gf->gpuVA + 4,
                                            (UINT32)(value >> 32)};
    gf->helperList->WriteBufferImmediate(1, &lo, nullptr);
    gf->helperList->WriteBufferImmediate(1, &hi, nullptr);
    hr = gf->helperList->Close();
    if (FAILED(hr)) return helper_failure("Close", hr);
    auto* rf = reinterpret_cast<ID3D12Fence*>(gf->realFence);
    hr = gf->helperQ->Wait(rf, value);
    if (FAILED(hr)) return helper_failure("Wait", hr);

    ID3D12CommandList* lists[] = {gf->helperList};
    gf->helperQ->ExecuteCommandLists(1, lists);
    /* This internal marker must not recurse through the app signal hook.
     * Once Execute has run, keep the producer alive even on marker failure. */
    marker.fence = gf->drainF;
    const UINT64 next = gf->drainSeq + 1;
    hr = dmn_hooks_queue_signal_orig(gf->helperQ, gf->drainF, next);
    if (FAILED(hr)) {
        helper_failure("Signal", hr);
        hr = dmn_hooks_queue_signal_orig(gf->helperQ, gf->drainF, next);
        if (FAILED(hr)) {
            gf->unmarked = true;
            return helper_failure("recovery Signal (retaining producer)", hr);
        }
    }
    gf->lastUse[slot] = gf->drainSeq = marker.value = next;
    DMN_FENCE_COUNT(submitted);
    return S_OK;
}

/* == Consumer (import) state =============================================== */
/* Watchers never touch ImportedFence after the fence could die: every watcher
 * holds its own AddRef on the imported fence for its whole lifetime, and the
 * import state is only torn down by destruction-driven eviction — which
 * cannot run while a watcher's reference is outstanding. Watchers also open
 * their own slot views (same reason as dmn_fd3d_watch_slot). */
struct ImportedFence {
    bool is_d3d12 = false;
    IUnknown* realFence = nullptr;      /* borrowed — an AddRef here would make
                                           destruction unobservable */
    dmn_shared_fence_t view = nullptr;  /* our own mapping of the slot */
    dxn_shared_fence pod{};      /* fd = registry-owned dup (re-export +
                                           watcher views) */
    std::mutex mtx;                     /* guards raised + d11mt */
    uint64_t raised = 0;                /* highest value watcher-signaled into
                                           the local fence (Signal can rewind a
                                           fence; watchers must never) */
    ID3D11Multithread* d11mt = nullptr; /* AddRef'd; a watcher signaling on the
                                           immediate context races the app's
                                           thread without it */
};

std::unordered_map<void*, ImportedFence*> g_import_reg; /* identity -> import;
                                                           under g_fence_mtx */

ImportedFence* lookup_import(IUnknown* fence) {
    if (!fence)
        return nullptr;
    void* id = dmn_com_identity(fence);
    std::lock_guard<std::mutex> lk(g_fence_mtx);
    auto it = g_import_reg.find(id);
    return it == g_import_reg.end() ? nullptr : it->second;
}

/* Common import setup: slot view + owned fd dup. */
ImportedFence* import_open(const dxn_shared_fence* pod, bool is_d3d12) {
    auto* imp = new (std::nothrow) ImportedFence();
    if (!imp)
        return nullptr;
    imp->is_d3d12 = is_d3d12;
    imp->view = dmn_shared_fence_open(pod);
    if (!imp->view) {
        delete imp;
        return nullptr;
    }
    imp->pod = *pod;
    imp->pod.fd = fcntl(pod->fd, F_DUPFD_CLOEXEC, 0);
    if (imp->pod.fd < 0) {
        DMN_ERROR("fence: import dup(fd=%d) failed", pod->fd);
        dmn_shared_fence_close(imp->view);
        delete imp;
        return nullptr;
    }
    DMN_FENCE_COUNT(owned_fds_created);
    return imp;
}

void register_import(IUnknown* fence, ImportedFence* imp) {
    imp->realFence = fence; /* borrowed, see ImportedFence */
    void* id = dmn_com_identity(fence);
    {
        std::lock_guard<std::mutex> lk(g_fence_mtx);
        g_import_reg[id] = imp;
        DMN_FENCE_COUNT(imports_created);
    }
    DMN_INFO("fence: %s import identity=%p slot fd=%d",
             imp->is_d3d12 ? "D3D12" : "D3D11", id, imp->pod.fd);
}

/* Raise the local fence to `value` from a watcher, monotonically. Raises go
 * through the ORIGINAL Signal methods (dmn_hooks_*_signal_orig): a raise is
 * not an app signal — the value came FROM the slot, so mirroring it back is
 * pointless, and re-entering the hooks under imp->mtx would deadlock. */
void import_raise_d3d12(ImportedFence* imp, ID3D12Fence* f, UINT64 value) {
    std::lock_guard<std::mutex> lk(imp->mtx);
    if (value > imp->raised) {
        HRESULT hr = dmn_hooks_f12_signal_orig(f, value);
        if (FAILED(hr))
            helper_failure("D3D12 import Signal", hr);
        else
            imp->raised = value;
    }
}

void import_raise_d3d11(ImportedFence* imp, ID3D11DeviceContext4* c,
                        ID3D11Fence* f, UINT64 value) {
    std::lock_guard<std::mutex> lk(imp->mtx);
    if (value <= imp->raised || !imp->d11mt)
        return;
    imp->d11mt->Enter();
    HRESULT hr = dmn_hooks_ctx_signal_orig(c, f, value);
    if (SUCCEEDED(hr)) {
        c->Flush();
        imp->raised = value;
    }
    imp->d11mt->Leave();
    if (FAILED(hr))
        helper_failure("D3D11 import Signal", hr);
}

/* Block until the fence ITSELF has completed `value`, through the original
 * entry points: the hooked ones merge the slot, which may already hold the
 * value this caller is about to publish. */
template<class FenceT, class Register, class Completed>
bool wait_local_completion(FenceT* f, UINT64 value, Register arm, Completed completed) {
    void* ev = dmn_event_create(1, 0);
    if (ev && SUCCEEDED(arm(f, value, ev)))
        dmn_event_wait(ev, DXN_WAIT_INFINITE);
    if (ev)
        dmn_event_close(ev);
    for (;;) {
        const UINT64 have = completed(f);
        if (have == UINT64_MAX) {
            helper_failure("watcher device removed", DXGI_ERROR_DEVICE_REMOVED);
            return false;
        }
        if (have >= value)
            return true;
        std::this_thread::sleep_for(std::chrono::microseconds(200));
    }
}

/* Publish `value` into `view` once the fence completes it. The thread holds a
 * reference on the fence, so the producer/import state that owns `view`
 * (freed only by destruction-driven eviction) outlives the store. */
template <class FenceT>
void arm_signal_store(dmn_shared_fence_t view, FenceT* f, UINT64 value) {
    f->AddRef();
    std::thread([view, f, value]() {
        bool ready;
        if constexpr (std::is_same_v<FenceT, ID3D12Fence>)
            ready = wait_local_completion(f, value, dmn_hooks_f12_seoc_orig,
                                          dmn_hooks_f12_completed_orig);
        else
            ready = wait_local_completion(f, value, dmn_hooks_f11_seoc_orig,
                                          dmn_hooks_f11_completed_orig);
        if (ready)
            dmn_shared_fence_signal(view, value);
        f->Release();
    }).detach();
}

/* == Teardown reaper ======================================================
 * One thread runs every fence teardown, in order. A thread per teardown would
 * let hundreds of Metal queue finalizations run concurrently and, at process
 * exit, leave some of them half done when the process is torn down — which
 * some framework versions turn into a multi-second or indefinite kernel-side
 * exit. The atexit hook waits (bounded) for the reaper to drain first. */
std::mutex g_reaper_mtx;
std::condition_variable g_reaper_cv;
std::deque<std::function<void()>> g_reaper_q;
bool g_reaper_started = false;
bool g_reaper_busy = false;

/* A last signal can complete after the last app call. Use the same worker
 * for that tail. Never release a COM reference under either worker lock. */
bool keepalive_reap();
bool g_reap_pending = false;
bool g_reaper_stop = false;

void reaper_main() {
    std::unique_lock<std::mutex> lk(g_reaper_mtx);
    unsigned delay = 1;
    for (;;) {
        g_reaper_cv.wait(lk, [] {
            return g_reaper_stop || g_reap_pending || !g_reaper_q.empty();
        });
        if (g_reaper_stop && g_reaper_q.empty() && !g_reap_pending)
            break;
        g_reaper_busy = true;
        if (!g_reaper_q.empty()) {
            auto job = std::move(g_reaper_q.front());
            g_reaper_q.pop_front();
            DMN_FENCE_COUNT(executing);
            lk.unlock();
            job();
            lk.lock();
#ifdef DMN_FENCE_DIAGNOSTICS
            --g_fence_counts.executing;
#endif
            DMN_FENCE_COUNT(jobs_released);
        } else {
            g_reap_pending = false;
            lk.unlock();
            const bool pending = keepalive_reap();
            lk.lock();
            /* Do one last reap at exit. Never wait for an unflushed
             * application batch, but still run jobs that reap enqueued. */
            g_reap_pending |= pending && !g_reaper_stop;
            if (pending && !g_reaper_stop && g_reaper_q.empty()) {
                g_reaper_cv.wait_for(lk, std::chrono::milliseconds(delay), [] {
                    return g_reaper_stop || !g_reaper_q.empty();
                });
                if (delay < 64) delay *= 2;
            } else {
                delay = 1;
            }
        }
        g_reaper_busy = false;
        g_reaper_cv.notify_all();
    }
    g_reaper_started = false;
    g_reaper_cv.notify_all();
}

void reaper_drain_at_exit() {
    std::unique_lock<std::mutex> lk(g_reaper_mtx);
    g_reaper_stop = true;
    g_reaper_cv.notify_all();
    if (!g_reaper_cv.wait_for(lk, std::chrono::seconds(5), [] {
            return !g_reaper_started;
        })) {
        DMN_FENCE_COUNT(timeouts);
        DMN_WARN("fence: timeout waiting for teardown worker at exit");
    }
}

void reaper_enqueue(std::function<void()> job = {}) {
    std::lock_guard<std::mutex> lk(g_reaper_mtx);
    if (!g_reaper_started && !g_reaper_stop) {
        g_reaper_started = true;
        std::thread(reaper_main).detach();
        atexit(reaper_drain_at_exit);
    }
    if (job) {
        g_reaper_q.push_back(std::move(job));
        DMN_FENCE_COUNT(jobs_created);
    } else {
        g_reap_pending = true;
    }
    g_reaper_cv.notify_all();
}

} // namespace

/* == Producer API ========================================================== */

bool dmn_fd3d_producer_create_d3d11(ID3D11Fence* fence, UINT64 initial,
                                    UINT flags) {
    auto* gf = new GpuFence();
    gf->is_d3d12 = false;
    gf->initial = initial;
    gf->flags = flags;
    if (!gpufence_setup_d3d11(gf)) {
        gpufence_teardown(gf); /* releases whatever setup got to */
        return false;
    }
    gf->realFence = fence; /* borrowed, see GpuFence */
    open_producer_view(gf);
    register_producer(fence, gf);
    return true;
}

bool dmn_fd3d_producer_create_d3d12(ID3D12Device* dev, ID3D12Fence* fence,
                                    UINT64 initial, UINT flags) {
    auto* gf = new GpuFence();
    gf->is_d3d12 = true;
    gf->initial = initial;
    gf->flags = flags;
    if (!gpufence_setup_d3d12(dev, gf)) {
        gpufence_teardown(gf); /* releases whatever setup got to */
        return false;
    }
    gf->realFence = fence; /* borrowed, see GpuFence */
    open_producer_view(gf);
    register_producer(fence, gf);
    return true;
}

void dmn_fd3d_fence_destroy(void* identity) {
    GpuFence* gf = nullptr;
    ImportedFence* imp = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_fence_mtx);
        auto it = g_fence_reg.find(identity);
        if (it != g_fence_reg.end()) {
            gf = it->second;
            g_fence_reg.erase(it);
        }
        auto ii = g_import_reg.find(identity);
        if (ii != g_import_reg.end()) {
            imp = ii->second;
            g_import_reg.erase(ii);
        }
    }
    if (!gf && !imp)
        return;
    /* Only the unlink above may run on this thread. This is called from the
     * eviction sentinel, whose final Release happens inside the framework's
     * fence destructor with the fence's own lock held; the teardown releases
     * D3D objects whose destruction can wait on Metal's serial completion
     * queue, whose current callback may itself be waiting for that lock.
     * The reaper does the real work outside every framework lock. */
    reaper_enqueue([gf, imp, identity]() {
        if (gf && gpufence_teardown(gf)) {
            DMN_FENCE_COUNT(producers_released);
            DMN_INFO("fence: destroyed producer identity=%p", identity);
        }
        if (imp) {
            if (imp->d11mt)
                imp->d11mt->Release();
            dmn_shared_fence_close(imp->view);
            close_slot_fd(imp->pod.fd);
            delete imp;
            DMN_FENCE_COUNT(imports_released);
            DMN_INFO("fence: destroyed import identity=%p", identity);
        }
    });
}

/* The slot pod + live view of a fence that is a producer or an import; false
 * for foreign fences. One identity resolution and one lock — this sits on the
 * hooked GetCompletedValue path, which apps spin-poll. */
static bool fence_slot(IUnknown* fence, dxn_shared_fence* pod,
                       dmn_shared_fence_t* view) {
    if (!fence)
        return false;
    void* id = dmn_com_identity(fence);
    GpuFence* gf = nullptr;
    ImportedFence* imp = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_fence_mtx);
        auto it = g_fence_reg.find(id);
        if (it != g_fence_reg.end()) {
            gf = it->second;
        } else {
            auto ii = g_import_reg.find(id);
            if (ii != g_import_reg.end())
                imp = ii->second;
        }
    }
    if (gf) {
        pod->magic = DXN_SHARED_FENCE_MAGIC;
        pod->version = DXN_SHARED_VERSION;
        pod->struct_size = sizeof(*pod);
        pod->fd = gf->bufPod.fd;
        pod->flags = gf->flags;
        pod->initial_value = gf->initial;
        *view = gf->view;
        return true;
    }
    if (imp) {
        *pod = imp->pod;
        *view = imp->view;
        return true;
    }
    return false;
}

bool dmn_fd3d_export(IUnknown* fence, dxn_shared_fence* out) {
    dmn_shared_fence_t view = nullptr;
    return out && fence_slot(fence, out, &view);
}

/* == Signalled-fence keepalive (see dmn_fence_d3d.h) ====================== */
namespace {

struct PendingSignal {
    IUnknown* fence;   /* +1 held here */
    UINT64    value;
    bool      is_d3d12;
    DrainMarker marker;
    bool removed = false;
};

/* A D3D11 context batches commands, so a signalled value only retires once the
 * batch is submitted — and an app is free never to Flush. Past this many
 * outstanding signals the deferred context is flushed to let them retire, which
 * the D3D11 runtime may do at any point anyway. */
constexpr size_t kFlushAt = 8;

/* A signal is retired asynchronously, so the flush above only makes progress
 * possible — the reap on a later call is what collects it. The list is
 * therefore never trimmed by force: releasing a fence the GPU has not reached
 * is precisely what wedges the queue (an over-retain leaks, an over-release
 * corrupts), so past this many outstanding signals say so and keep holding. */
constexpr size_t kComplainAt = 512;

std::mutex g_keep_mtx;
std::vector<PendingSignal> g_keep; /* oldest first */
bool g_keep_complained = false;

/* The fence's OWN completed value — deliberately not the hooked, slot-merged
 * one: the slot can hold V (a peer's signal-back) while the fence's own signal
 * command is still queued, and releasing on that reading destroys the fence
 * under a pending signal. */
UINT64 pending_completed(const PendingSignal& p) {
    return p.is_d3d12
        ? dmn_hooks_f12_completed_orig(reinterpret_cast<ID3D12Fence*>(p.fence))
        : dmn_hooks_f11_completed_orig(reinterpret_cast<ID3D11Fence*>(p.fence));
}

/* May the fence's last reference be dropped for this signal? The value being
 * observed is NOT enough for a shared D3D12 producer: the helper queue may
 * still hold a Wait on the fence, and the fence's own completion callback may
 * still be queued. The drain fence proves both are past (see
 * GpuFence::drainF). */
bool pending_done(PendingSignal& p) {
    if (p.removed || (p.marker.fence && !p.marker.value))
        return false;
    const UINT64 local = pending_completed(p);
    const UINT64 drained = p.marker.fence ? dmn_hooks_f12_completed_orig(p.marker.fence) : 0;
    if (local == UINT64_MAX || drained == UINT64_MAX) {
        p.removed = true;
        helper_failure("completion device removed", DXGI_ERROR_DEVICE_REMOVED);
        return false;
    }
    if (local < p.value || drained < p.marker.value)
        return false;
    if (p.marker.fence)
        DMN_FENCE_COUNT(completed);
    return true;
}

/* Reap entries the GPU has caught up with, oldest-first order preserved.
 * Returns them for release outside the lock: a fence's destructor runs
 * eviction, which takes other locks. */
void reap_locked(std::vector<IUnknown*>& done) {
    size_t keep = 0;
    for (size_t i = 0; i < g_keep.size(); i++) {
        if (pending_done(g_keep[i]))
            done.push_back(g_keep[i].fence);
        else
            g_keep[keep++] = g_keep[i];
    }
    g_keep.resize(keep);
    if (g_keep.size() > kComplainAt && !g_keep_complained) {
        g_keep_complained = true;
        DMN_WARN("fence: %zu signalled fences the GPU has not reached; it has "
                 "stopped retiring them (each shared one holds a companion "
                 "buffer and its fd)", g_keep.size());
    }
}

void release_completed(const std::vector<IUnknown*>& done) {
    for (IUnknown* f : done) {
        f->Release();
        DMN_FENCE_COUNT(keepalives_released);
    }
}

size_t keepalive_add(IUnknown* fence, UINT64 value, bool is_d3d12,
                     DrainMarker marker = {}) {
    std::vector<IUnknown*> done;
    size_t pending;
    fence->AddRef();
    DMN_FENCE_COUNT(keepalives_created);
    {
        std::lock_guard<std::mutex> lk(g_keep_mtx);
        reap_locked(done);
        g_keep.push_back({fence, value, is_d3d12, marker});
        pending = g_keep.size();
    }
    release_completed(done);
    if (pending == 1)
        reaper_enqueue();
    return pending;
}

bool keepalive_reap() {
    std::vector<IUnknown*> done;
    bool pending;
    {
        std::lock_guard<std::mutex> lk(g_keep_mtx);
        reap_locked(done);
        pending = !g_keep.empty();
    }
    release_completed(done);
    return pending;
}

} // namespace

void dmn_fd3d_keepalive_d3d11(ID3D11DeviceContext4* ctx, ID3D11Fence* fence,
                              UINT64 value) {
    if (!fence)
        return;
    if (keepalive_add(fence, value, /*is_d3d12=*/false) > kFlushAt && ctx) {
        /* Submit what is queued so the outstanding signals can retire, then
         * reap. Without this an app that signals and never flushes would have
         * us hold every fence it ever signalled. */
        ctx->Flush();
        keepalive_reap();
    }
}

void dmn_fd3d_after_ctx_signal(ID3D11Fence* fence, UINT64 value) {
    if (GpuFence* gf = lookup_producer(fence)) {
        if (!gf->is_d3d12 && gf->view)
            arm_signal_store(gf->view, fence, value);
        return;
    }
    ImportedFence* imp = lookup_import(reinterpret_cast<IUnknown*>(fence));
    if (imp && !imp->is_d3d12)
        arm_signal_store(imp->view, fence, value);
}

HRESULT dmn_fd3d_on_queue_signal(ID3D12Fence* fence, UINT64 value) {
    if (!fence)
        return E_INVALIDARG;
    DrainMarker marker;
    HRESULT hr = S_OK;
    if (GpuFence* gf = lookup_producer(fence)) {
        if (gf->is_d3d12)
            hr = gpufence_signal_d3d12(gf, value, marker);
    } else if (ImportedFence* imp = lookup_import(fence)) {
        if (imp->is_d3d12)
            arm_signal_store(imp->view, fence, value);
    }
    /* The app still owns fence until Signal returns. Even on helper failure
     * the original app queue has already accepted its signal. */
    keepalive_add(fence, value, /*is_d3d12=*/true, marker);
    return hr;
}

void dmn_fd3d_on_cpu_signal(IUnknown* fence, UINT64 value) {
    dxn_shared_fence pod{};
    dmn_shared_fence_t view = nullptr;
    if (!fence_slot(fence, &pod, &view) || !view)
        return;
    dmn_shared_fence_signal(view, value);
    /* The local fence now holds `value`; watchers must not signal it lower. */
    if (ImportedFence* imp = lookup_import(fence)) {
        std::lock_guard<std::mutex> lk(imp->mtx);
        if (value > imp->raised)
            imp->raised = value;
    }
}

UINT64 dmn_fd3d_completed_merge(IUnknown* fence, UINT64 from_fence) {
    dxn_shared_fence pod{};
    dmn_shared_fence_t view = nullptr;
    if (!fence_slot(fence, &pod, &view) || !view)
        return from_fence;
    UINT64 slot = dmn_shared_fence_get_completed(view);
    return slot > from_fence ? slot : from_fence;
}

bool dmn_fd3d_watch_slot(IUnknown* fence, UINT64 value, HANDLE event) {
    dxn_shared_fence pod{};
    dmn_shared_fence_t view = nullptr;
    if (!event)
        return false;
    if (!fence_slot(fence, &pod, &view) || !view) {
        dmn_event_close(event);
        return false;
    }
    if (dmn_shared_fence_get_completed(view) >= value) {
        dmn_event_signal(event);
        dmn_event_close(event);
        return true;
    }
    /* The watcher gets its own mapping of the slot: the registered view is
     * torn down when the fence is destroyed, which must not yank the mapping
     * from under a thread that legitimately outlives it. */
    dmn_shared_fence_t watch = dmn_shared_fence_open(&pod);
    if (!watch) {
        dmn_event_close(event);
        return false;
    }
    std::thread([watch, value, event]() {
        dmn_shared_fence_wait(watch, value, DXN_WAIT_INFINITE);
        dmn_event_signal(event);
        dmn_event_close(event);
        dmn_shared_fence_close(watch);
    }).detach();
    return true;
}


namespace {

/* Failed import setup before registration: release what import_open built. */
void import_abandon(ImportedFence* imp) {
    dmn_shared_fence_close(imp->view);
    close_slot_fd(imp->pod.fd);
    delete imp;
}

} // namespace

HRESULT dmn_fd3d_import_d3d12(ID3D12Device* dev,
                              const dxn_shared_fence* pod,
                              ID3D12Fence** out) {
    if (!dev || !pod || !out)
        return E_INVALIDARG;
    ImportedFence* imp = import_open(pod, /*is_d3d12=*/true);
    if (!imp)
        return E_FAIL;
    /* Local value starts at the slot's current merged value; later slot
     * growth arrives via the completed-merge hook and the wait watchers. */
    UINT64 init = dmn_shared_fence_get_completed(imp->view);
    ID3D12Fence* f = nullptr;
    HRESULT hr = dev->CreateFence(init, D3D12_FENCE_FLAG_NONE,
                                  __uuidof(ID3D12Fence),
                                  reinterpret_cast<void**>(&f));
    if (FAILED(hr) || !f) {
        DMN_ERROR("fence: import CreateFence 0x%08x", (unsigned)hr);
        import_abandon(imp);
        return FAILED(hr) ? hr : E_FAIL;
    }
    imp->raised = init;
    register_import(reinterpret_cast<IUnknown*>(f), imp);
    *out = f; /* +1 from CreateFence; caller owns */
    return S_OK;
}

HRESULT dmn_fd3d_import_d3d11(ID3D11Device5* dev,
                              const dxn_shared_fence* pod,
                              ID3D11Fence** out) {
    if (!dev || !pod || !out)
        return E_INVALIDARG;
    ImportedFence* imp = import_open(pod, /*is_d3d12=*/false);
    if (!imp)
        return E_FAIL;
    UINT64 init = dmn_shared_fence_get_completed(imp->view);
    ID3D11Fence* f = nullptr;
    HRESULT hr = dev->CreateFence(init, D3D11_FENCE_FLAG_NONE,
                                  __uuidof(ID3D11Fence),
                                  reinterpret_cast<void**>(&f));
    if (FAILED(hr) || !f) {
        DMN_ERROR("fence: D3D11 import CreateFence 0x%08x", (unsigned)hr);
        import_abandon(imp);
        return FAILED(hr) ? hr : E_FAIL;
    }
    imp->raised = init;
    register_import(reinterpret_cast<IUnknown*>(f), imp);
    *out = f; /* +1 from CreateFence; caller owns */
    return S_OK;
}

void dmn_fd3d_before_queue_wait(ID3D12Fence* fence, UINT64 value) {
    ImportedFence* imp = lookup_import(reinterpret_cast<IUnknown*>(fence));
    if (!imp || !imp->is_d3d12)
        return;
    if (dmn_shared_fence_get_completed(imp->view) >= value) {
        import_raise_d3d12(imp, fence, value);
        return;
    }
    dmn_shared_fence_t watch = dmn_shared_fence_open(&imp->pod);
    if (!watch) {
        DMN_WARN("fence: import wait watcher view failed; the wait may stall");
        return;
    }
    fence->AddRef();
    std::thread([imp, fence, value, watch]() {
        dmn_shared_fence_wait(watch, value, DXN_WAIT_INFINITE);
        dmn_shared_fence_close(watch);
        import_raise_d3d12(imp, fence, value);
        fence->Release();
    }).detach();
}

void dmn_fd3d_before_ctx_wait(ID3D11DeviceContext4* c, ID3D11Fence* fence,
                              UINT64 value) {
    ImportedFence* imp = lookup_import(reinterpret_cast<IUnknown*>(fence));
    if (!imp || imp->is_d3d12 || !c)
        return;
    {
        std::lock_guard<std::mutex> lk(imp->mtx);
        if (!imp->d11mt) {
            ID3D11Multithread* mt = nullptr;
            if (SUCCEEDED(c->QueryInterface(__uuidof(ID3D11Multithread),
                                            reinterpret_cast<void**>(&mt))) && mt) {
                mt->SetMultithreadProtected(TRUE);
                imp->d11mt = mt;
                DMN_INFO("fence: enabled ID3D11Multithread protection for "
                         "imported-fence waits");
            }
        }
        if (!imp->d11mt) {
            DMN_WARN("fence: no ID3D11Multithread; imported-fence wait may stall");
            return;
        }
    }
    if (dmn_shared_fence_get_completed(imp->view) >= value) {
        import_raise_d3d11(imp, c, fence, value);
        return;
    }
    dmn_shared_fence_t watch = dmn_shared_fence_open(&imp->pod);
    if (!watch) {
        DMN_WARN("fence: import wait watcher view failed; the wait may stall");
        return;
    }
    c->AddRef();
    fence->AddRef();
    std::thread([imp, c, fence, value, watch]() {
        dmn_shared_fence_wait(watch, value, DXN_WAIT_INFINITE);
        dmn_shared_fence_close(watch);
        import_raise_d3d11(imp, c, fence, value);
        c->Release();
        fence->Release();
    }).detach();
}

#ifdef DMN_FENCE_DIAGNOSTICS
/* Call only after stopping submissions and releasing workload references.
 * Counts span the gap between registry eviction and teardown enqueue, and
 * include watcher mappings and Metal's asynchronous deallocator. */
static bool wait_for_teardown(uint32_t timeout_ms, bool include_backings) {
    using namespace std::chrono;
    const auto deadline = steady_clock::now() + milliseconds(timeout_ms);
    std::unique_lock<std::mutex> lk(g_reaper_mtx);
    for (;;) {
        // Only the worker polls the GPU and calls Release. A stalled driver
        // must not prevent the diagnostic thread from reporting its deadline.
        if (!g_reaper_busy && g_reaper_q.empty() && g_fence_counts.helpers_released() &&
            (!include_backings || g_fence_counts.backings_created == g_fence_counts.backings_released))
            return !g_fence_counts.errors && !g_fence_counts.timeouts;
        const auto now = steady_clock::now();
        if (now >= deadline) {
            DMN_FENCE_COUNT(timeouts);
            DMN_ERROR("fence: drain timeout after %u ms, queued=%zu busy=%d",
                      timeout_ms, g_reaper_q.size(), g_reaper_busy);
            lk.unlock();
            dmn_fence_snapshot("diagnostic", "timeout", -1, 0);
            return false;
        }
        g_reaper_cv.wait_until(lk, std::min(deadline, now + milliseconds(1)));
    }
}

bool dmn_fence_wait_for_helpers(uint32_t timeout_ms) {
    return wait_for_teardown(timeout_ms, false);
}

bool dmn_fence_drain(uint32_t timeout_ms) {
    return wait_for_teardown(timeout_ms, true);
}
#endif
