/* SPDX-License-Identifier: MIT
 * CPU-only failure injection. Compile in place of the fence implementation
 * so its private submission and retirement functions need no test exports.
 * No framework initialization, hooked vtables or background reaper.
 */
#include "dmn_fence_d3d.cpp"
#define T_TAG "FENCE-CONTROLS"
#include "common/check.h"

namespace {

// Minimal COM objects. The tests drive the local and drain timelines by hand.
struct Fake {
    void** vtable = slots;
    void* slots[128]{};
    UINT64 value = 0;

    template<class Method, class Fn>
    void bind(Method method, Fn fn) {
        slots[dmn_vindex(method)] = reinterpret_cast<void*>(fn);
    }
    template<class T> T* as() { return reinterpret_cast<T*>(this); }
};

enum Fault { None, AllocReset, ListReset, CloseList, QueueWait, FirstMarker, BothMarkers };
struct Calls {
    Fault fault;
    unsigned resets, waits, executes, signals;
    bool unsafe;
    Fake* active;
    UINT64 completed;
} calls;

UINT64 STDMETHODCALLTYPE completed(ID3D12Fence* f) {
    return reinterpret_cast<Fake*>(f)->value;
}
HRESULT STDMETHODCALLTYPE reset_alloc(ID3D12CommandAllocator* a) {
    ++calls.resets;
    if (reinterpret_cast<Fake*>(a)->value > calls.completed)
        calls.unsafe = true;
    return calls.fault == AllocReset ? E_FAIL : S_OK;
}
HRESULT STDMETHODCALLTYPE reset_list(ID3D12GraphicsCommandList*, ID3D12CommandAllocator* a,
                                     ID3D12PipelineState*) {
    calls.active = reinterpret_cast<Fake*>(a);
    return calls.fault == ListReset ? E_FAIL : S_OK;
}
void STDMETHODCALLTYPE store(ID3D12GraphicsCommandList2*, UINT,
                             const D3D12_WRITEBUFFERIMMEDIATE_PARAMETER*,
                             const D3D12_WRITEBUFFERIMMEDIATE_MODE*) {}
HRESULT STDMETHODCALLTYPE close_list(ID3D12GraphicsCommandList*) {
    return calls.fault == CloseList ? E_FAIL : S_OK;
}
HRESULT STDMETHODCALLTYPE queue_wait(ID3D12CommandQueue*, ID3D12Fence*, UINT64) {
    ++calls.waits;
    return calls.fault == QueueWait ? E_FAIL : S_OK;
}
void STDMETHODCALLTYPE execute(ID3D12CommandQueue*, UINT, ID3D12CommandList* const*) {
    ++calls.executes;
}
HRESULT STDMETHODCALLTYPE signal_marker(ID3D12CommandQueue*, ID3D12Fence*, UINT64 value) {
    ++calls.signals;
    if (calls.fault == BothMarkers || (calls.fault == FirstMarker && calls.signals == 1))
        return E_FAIL;
    calls.active->value = value;
    return S_OK;
}

struct Fixture {
    Fake queue, list, real, drain, alloc[GpuFence::kRing];
    GpuFence gf;

    explicit Fixture(Fault fault = None) {
        calls = {};
        calls.fault = fault;
        real.bind(&ID3D12Fence::GetCompletedValue, completed);
        drain.bind(&ID3D12Fence::GetCompletedValue, completed);
        queue.bind(&ID3D12CommandQueue::Wait, queue_wait);
        queue.bind(&ID3D12CommandQueue::ExecuteCommandLists, execute);
        queue.bind(&ID3D12CommandQueue::Signal, signal_marker);
        list.bind(&ID3D12GraphicsCommandList::Reset, reset_list);
        list.bind(&ID3D12GraphicsCommandList::Close, close_list);
        list.bind(&ID3D12GraphicsCommandList2::WriteBufferImmediate, store);
        gf.is_d3d12 = true;
        gf.realFence = real.as<ID3D12Fence>();
        gf.drainF = drain.as<ID3D12Fence>();
        gf.helperQ = queue.as<ID3D12CommandQueue>();
        gf.helperList = list.as<ID3D12GraphicsCommandList2>();
        for (int i = 0; i < GpuFence::kRing; ++i) {
            alloc[i].bind(&ID3D12CommandAllocator::Reset, reset_alloc);
            gf.helperAlloc[i] = alloc[i].as<ID3D12CommandAllocator>();
        }
    }
};

int ring() {
    Fixture f;
    constexpr unsigned n = GpuFence::kRing * 4;
    DrainMarker markers[n]{};
    for (unsigned i = 0; i < n; ++i) {
        // Keep a backlog longer than the ring. Older slots must still be
        // reclaimed safely once their own completion comes through.
        calls.completed = f.drain.value = i > 12 ? i - 12 : 0;
        CK(gpufence_signal_d3d12(&f.gf, i + 1, markers[i]), "burst");
        EXPECT(markers[i].value == i + 1 && markers[i].fence == f.gf.drainF,
               "wrong submission marker");
    }
    EXPECT(!calls.unsafe && calls.resets > GpuFence::kRing && g_fence_counts.ring_busy > 0,
           "allocator reset too early or no reclamation");
    PendingSignal early{f.gf.realFence, n - 1, true, markers[n - 2]};
    PendingSignal late{f.gf.realFence, n, true, markers[n - 1]};
    f.drain.value = n - 1;
    EXPECT(!pending_done(early), "missed local dependency");
    f.real.value = n;
    EXPECT(pending_done(early) && !pending_done(late), "wrong per-signal retirement");
    f.drain.value = n;
    EXPECT(pending_done(late), "last marker did not retire");
    return 0;
}

} // namespace

int main() {
    EXPECT(dmn_fence_drain(0), "empty drain");
    ++g_fence_counts.producers_created;
    EXPECT(!dmn_fence_drain(0) && g_fence_counts.timeouts == 1, "live producer timeout");
    ++g_fence_counts.producers_released;
    EXPECT(ring() == 0 && !g_fence_counts.errors, "busy ring");
    for (Fault fault : {AllocReset, ListReset, CloseList, QueueWait}) {
        Fixture f(fault);
        DrainMarker marker;
        EXPECT(FAILED(gpufence_signal_d3d12(&f.gf, 1, marker)) && !marker.fence &&
               !f.gf.drainSeq && !calls.executes && !calls.signals &&
               calls.waits == unsigned(fault == QueueWait), "submitted after preparation failure");
    }
    for (Fault fault : {FirstMarker, BothMarkers}) {
        Fixture f(fault);
        DrainMarker marker;
        HRESULT hr = gpufence_signal_d3d12(&f.gf, 1, marker);
        EXPECT(calls.executes == 1 && calls.signals == 2 && marker.fence == f.gf.drainF,
               "incorrect recovery submission");
        PendingSignal p{f.gf.realFence, 1, true, marker};
        f.real.value = f.drain.value = 1;
        if (fault == FirstMarker) {
            EXPECT(SUCCEEDED(hr) && f.gf.drainSeq == 1 && marker.value == 1 && pending_done(p),
                   "recovery marker failed");
        } else {
            EXPECT(FAILED(hr) && !f.gf.drainSeq && !marker.value && f.gf.unmarked &&
                   !pending_done(p), "unmarked work escaped quarantine");
            DrainMarker second;
            EXPECT(FAILED(gpufence_signal_d3d12(&f.gf, 2, second)) && calls.executes == 1,
                   "submitted more work after quarantine");
        }
    }
    for (bool local : {true, false}) {
        Fixture f;
        f.real.value = local ? UINT64_MAX : 1;
        f.drain.value = local ? 1 : UINT64_MAX;
        PendingSignal p{f.gf.realFence, 1, true, {f.gf.drainF, 1}};
        EXPECT(!pending_done(p) && p.removed, "device removal retired a signal");
        if (!local) {
            DrainMarker marker;
            EXPECT(gpufence_signal_d3d12(&f.gf, 1, marker) == DXGI_ERROR_DEVICE_REMOVED &&
                   !calls.resets && !calls.executes, "used a removed helper");
        }
    }
    EXPECT(g_fence_counts.errors == 11, "missing or duplicate injected errors");
    T_PASS();
    return 0;
}
