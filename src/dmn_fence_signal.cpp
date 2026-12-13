/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * A CPU signal of a D3D11 fence (dmn_d3d11_fence_signal).
 *
 * D3D11 has none, and a context Signal is queued behind whatever that
 * context holds: D3DMetal encodes ID3D11DeviceContext4::Wait as a GPU wait
 * on the fence's MTLSharedEvent, and a Signal on the waiting context is
 * encoded after it.  A raise of the event itself from the CPU lets the wait
 * go.  D3DMetal gives no way to the event, so every D3D11 fence's event is
 * taken when the fence is made (dmn_share_event_capture_begin around its
 * GetCompletedValue) and kept, retained, until the fence is destroyed
 * (dmn_fence_signal_forget, from the eviction sentinel).
 *
 * D3DMetal makes the event with an option under which a CPU set of
 * signaledValue may go DOWN (newSharedEventWithOptions: with bit 0 set takes
 * 10 then 5 as 5).  So a raise reads and sets under a lock of the fence's
 * own: two raises at once leave it at the higher.  A GPU Signal of the fence
 * that lands between the read and the set is not covered: an embedder does
 * not raise a fence a context also signals.
 *
 * MS-ABI TU (built against the vendored DirectX headers), like the hooks.
 */

#include <memory>
#include <mutex>
#include <unordered_map>

#include <d3d11_4.h>

#include "d3dmetal_native.h"
#include "dmn_fence_d3d.h"
#include "dmn_fence_signal.h"
#include "dmn_hook.h"
#include "dmn_log.h"
#include "dmn_share.h"

namespace {

/* A fence's event, retained, and the lock its raises take. */
struct Tracked {
    void* event;
    std::mutex mtx;
    explicit Tracked(void* ev) : event(ev) {}
    ~Tracked() { dmn_share_event_release(event); }
    Tracked(const Tracked&) = delete;
    Tracked& operator=(const Tracked&) = delete;
};

std::mutex g_event_mtx;
std::unordered_map<void*, std::shared_ptr<Tracked>> g_events; /* by identity */

/* Drop a reference on the reaper: the last one releases the event, which
 * must not happen inside the framework's fence destructor (it holds the
 * fence's lock there, and an event's release can wait on Metal). */
void drop_deferred(std::shared_ptr<Tracked> t) {
    if (t)
        dmn_fd3d_defer([t = std::move(t)]() mutable { t.reset(); });
}

} // namespace

bool dmn_fence_signal_track(ID3D11Fence* fence, uint64_t initial) {
    void* id = dmn_com_identity(fence);
    dmn_share_event_capture_begin();
    const uint64_t completed = fence->GetCompletedValue();
    uint64_t read = 0;
    bool several = false;
    void* ev = dmn_share_event_capture_end(&read, &several);
    /* Exactly one event read, and it holds the value the fence was made
     * with: anything else (a device or queue timeline read first, say) is
     * not the fence's, and a raise of it would release nothing. */
    const bool ok = ev && !several && read == initial && completed == initial;
    if (!ok) {
        DMN_ERROR("fence: %s behind a D3D11 fence (initial %llu, read %llu, "
                  "completed %llu); it cannot be raised from the CPU",
                  !ev ? "no MTLSharedEvent" :
                  several ? "more than one MTLSharedEvent read" :
                  "an MTLSharedEvent which does not hold its value",
                  (unsigned long long)initial, (unsigned long long)read,
                  (unsigned long long)completed);
        if (ev)
            dmn_share_event_release(ev);
    }
    std::shared_ptr<Tracked> old;
    {
        std::lock_guard<std::mutex> lk(g_event_mtx);
        auto it = g_events.find(id);
        if (it != g_events.end()) {
            /* A dead fence's, whose identity this one reuses. */
            old = std::move(it->second);
            g_events.erase(it);
        }
        if (ok)
            g_events.emplace(id, std::make_shared<Tracked>(ev));
    }
    drop_deferred(std::move(old));
    return ok;
}

void dmn_fence_signal_forget(void* identity) {
    std::shared_ptr<Tracked> t;
    {
        std::lock_guard<std::mutex> lk(g_event_mtx);
        auto it = g_events.find(identity);
        if (it == g_events.end())
            return;
        t = std::move(it->second);
        g_events.erase(it);
    }
    drop_deferred(std::move(t));
}

HRESULT dmn_fence_signal_raise(IUnknown* fence, uint64_t value) {
    if (!fence)
        return E_INVALIDARG;
    void* id = dmn_com_identity(fence);
    std::shared_ptr<Tracked> t;
    {
        std::lock_guard<std::mutex> lk(g_event_mtx);
        auto it = g_events.find(id);
        if (it != g_events.end())
            t = it->second;
    }
    if (!t)
        return E_INVALIDARG;
    /* The last reference may be this one, when the fence went meanwhile: the
     * event is then released here, on the raising thread, which holds no
     * framework lock. */
    std::lock_guard<std::mutex> lk(t->mtx);
    dmn_share_event_raise(t->event, value);
    return S_OK;
}

extern "C" int32_t dmn_d3d11_fence_signal(void* d3d11_fence,
                                          uint64_t value) {
    IUnknown* fence = reinterpret_cast<IUnknown*>(d3d11_fence);
    const HRESULT hr = dmn_fence_signal_raise(fence, value);
    /* A shared fence's value reaches its importers (and an opened one's its
     * producer) through the shared slot, which a CPU raise of the local
     * event never touches. */
    if (SUCCEEDED(hr))
        dmn_fd3d_on_cpu_signal(fence, value);
    return (int32_t)hr;
}
