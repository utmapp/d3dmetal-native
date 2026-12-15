/*
 * Phase 5D. One workload per invocation. F08 re-execs this binary for the
 * importing device. F10 uses the framework's own device and queue vtables.
 */
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <libproc.h>
#include <limits.h>
#include <mach/mach.h>
#include <sys/mman.h>
#include <thread>
#include <vector>
#include <unistd.h>

#include <d3d11_4.h>
#include <d3d12.h>
#include <windows.h>

#include "d3dmetal_native.h"
#include "dmn_fence_diag.h"
#include "dmn_hook.h"
#define T_TAG "FENCE"
#include "common/check.h"
#include "common/com.h"
#include "common/dx12.h"
#include "common/gpu.h"
#include "common/ipc.h"

namespace {

constexpr int kWarm = 8;
constexpr int kRing = 8;
constexpr int kBurst = kRing * 2 + 1;
constexpr unsigned kTimeout = 5000;

struct Options {
    int id = 0;
    int iterations = 0;
    bool gate = false;
    bool submit = false;
    bool child = false;
    int socket = -1;
    bool batch = false;
    bool series = false;
};

bool sample(const char* role, const char* stage) {
    // Capture all descriptors in a single syscall. Never accept a full
    // buffer, since the OS may then have truncated the list.
    proc_fdinfo list[4096];
    int size = proc_pidinfo(getpid(), PROC_PIDLISTFDS, 0, list, sizeof(list));
    task_vm_info_data_t vm{};
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
    if (size <= 0 || size_t(size) >= sizeof(list) || size % sizeof(list[0]) ||
        task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&vm, &count) != KERN_SUCCESS ||
        count < TASK_VM_INFO_REV1_COUNT || vm.phys_footprint == 0)
        return false;
    dmn_fence_snapshot(role, stage, int(size / sizeof(list[0])), vm.phys_footprint);
    return true;
}

template<class T, class Method>
bool native_method(T* object, Method method, const char* name, const void* image) {
    auto table = *reinterpret_cast<void***>(object);
    Dl_info info{};
    if (!dladdr(table[dmn_vindex(method)], &info) || info.dli_fbase != image)
        return false;
    printf("FENCE-DIRECT %s image=%s\n", name, info.dli_fname);
    return true;
}

int native_device(Com<ID3D12Device>& dev, Com<ID3D12CommandQueue>& queue) {
    void* lib = dlopen(dmn_framework_path(), RTLD_NOW | RTLD_LOCAL | RTLD_NOLOAD | RTLD_FIRST);
    EXPECT(lib, "framework not loaded");
    auto create = reinterpret_cast<PFN_D3D12_CREATE_DEVICE>(dlsym(lib, "D3D12CreateDevice"));
    Dl_info entry{};
    char actual[PATH_MAX], expected[PATH_MAX];
    EXPECT(create && dladdr(reinterpret_cast<void*>(create), &entry) &&
           realpath(entry.dli_fname, actual) && realpath(dmn_framework_path(), expected) &&
           !strcmp(actual, expected), "wrong native device provider");
    printf("FENCE-DIRECT D3D12CreateDevice image=%s\n", entry.dli_fname);
    CK(create(nullptr, D3D_FEATURE_LEVEL_11_0, __uuidof(ID3D12Device), (void**)&dev),
       "native D3D12CreateDevice");
    dlclose(lib); // dmn_init retains the framework for the process lifetime.
    EXPECT(dev && native_method(dev.ptr(), &ID3D12Device::CreateCommandQueue,
                                "CreateCommandQueue", entry.dli_fbase),
           "unexpected CreateCommandQueue provider");
    CK(make_d3d12_queue(dev.ptr(), queue), "native queue");
    EXPECT(queue && native_method(queue.ptr(), &ID3D12CommandQueue::Release, "Release", entry.dli_fbase) &&
           native_method(queue.ptr(), &ID3D12CommandQueue::Signal, "Signal", entry.dli_fbase),
           "unexpected queue method provider");
    return 0;
}

// Validate the exported descriptor, perform the selected operation while
// the fd is owned, then close even if validation or the operation failed.
template<class Operation>
bool use_handle(HRESULT hr, HANDLE handle, Operation op) {
    if (!handle)
        return false;
    auto* pod = static_cast<const dxn_shared_fence*>(handle);
    bool ok = SUCCEEDED(hr) && dxn_shared_check(pod, DXN_SHARED_FENCE_MAGIC, sizeof(*pod)) &&
              pod->fd >= 0 && op(*pod);
    return dmn_shared_handle_close(handle) == DMN_SUCCESS && ok;
}

template<class Read>
bool reached(Read read, uint64_t target) {
    const uint64_t deadline = now_ms() + kTimeout;
    do {
        uint64_t value = read();
        if (value >= target)
            return value == target; // Also rejects UINT64_MAX on device removal.
        usleep(100);
    } while (now_ms() < deadline);
    return false;
}

// A local GetCompletedValue can include the app queue's signal before the
// helper has written the slot. Check the actual exported storage for F07.
bool slot_reached(const dxn_shared_fence& pod) {
    void* map = mmap(nullptr, sizeof(uint64_t), PROT_READ, MAP_SHARED, pod.fd, 0);
    if (map == MAP_FAILED)
        return false;
    bool ok = reached([&] { return *static_cast<const volatile uint64_t*>(map); }, kBurst);
    return munmap(map, sizeof(uint64_t)) == 0 && ok;
}

int burst(ID3D12Device* dev, ID3D12CommandQueue* q, ID3D12Fence* producer, bool gated) {
    // Optional deterministic pressure on the first wrapped allocator. The
    // gate is CPU-released independently of the ninth Signal returning.
    Com<ID3D12Fence> gate;
    if (gated) {
        CK(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), (void**)&gate),
           "gate CreateFence");
        EXPECT(gate, "null gate");
        CK(q->Wait(gate.ptr(), 1), "gate Wait");
    }
    HRESULT gate_result = S_OK, result = S_OK;
    std::thread unblock;
    for (int v = 1; v <= kBurst; ++v) {
        if (gated && v == kRing + 1) {
            unblock = std::thread([&] {
                sleep_ms(20);
                gate_result = gate->Signal(1);
            });
        }
        result = q->Signal(producer, v);
        if (FAILED(result))
            break;
    }
    if (unblock.joinable())
        unblock.join();
    else if (gated)
        gate_result = gate->Signal(1); // Early submission error.
    CK(gate_result, "release gate");
    CK(result, "burst Signal");
    HANDLE h = nullptr;
    HRESULT hr = dev->CreateSharedHandle(producer, nullptr, 0, nullptr, &h);
    EXPECT(use_handle(hr, h, slot_reached), "final shared burst value or handle failed");
    return 0;
}

int import_round(int sock, ID3D12Device* dev, ID3D12CommandQueue* q) {
    dxn_shared_fence pod{};
    int fd = -1;
    EXPECT(recv_with_fd(sock, &pod, sizeof(pod), &fd) && fd >= 0, "receive export");
    pod.fd = fd;
    Com<ID3D12Fence> imported;
    HRESULT hr = dev->OpenSharedHandle(&pod, __uuidof(ID3D12Fence), (void**)&imported);
    EXPECT(close(fd) == 0, "close received fd");
    CK(hr, "OpenSharedHandle");
    EXPECT(imported && imported->GetCompletedValue() == 0, "wrong initial import value");
    EXPECT(write(sock, "R", 1) == 1, "acknowledge import");
    EXPECT(reached([&] { return imported->GetCompletedValue(); }, 1), "missing producer value");
    CK(q->Signal(imported.ptr(), 2), "import signal-back");
    return 0;
}

int d12_round(const Options& opt, ID3D12Device* dev, ID3D12CommandQueue* q,
              std::vector<Com<ID3D12CommandQueue>>& batch) {
    if (opt.child)
        return import_round(opt.socket, dev, q);
    if (opt.id == 10) {
        Com<ID3D12CommandQueue> native;
        CK(make_d3d12_queue(dev, native), "F10 CreateCommandQueue");
        EXPECT(native, "null F10 queue");
        if (opt.submit)
            EXPECT(t_gpu_queue_alive_d3d12(dev, native.ptr(), kTimeout), "F10 submission");
        if (opt.batch) {
            // Match the overlap seen during immediate release. Bound the
            // number of live queues independently of the iteration count.
            batch.push_back(std::move(native));
            if (batch.size() == 96)
                batch.clear();
        }
        return 0;
    }

    Com<ID3D12Fence> fence;
    CK(dev->CreateFence(0, opt.id == 1 ? D3D12_FENCE_FLAG_NONE : D3D12_FENCE_FLAG_SHARED,
                        __uuidof(ID3D12Fence), (void**)&fence), "CreateFence");
    EXPECT(fence, "null D3D12 fence");
    switch (opt.id) {
    case 1:
    case 2:
        break;
    case 3:
    case 8: {
        HANDLE h = nullptr;
        HRESULT hr = dev->CreateSharedHandle(fence.ptr(), nullptr, 0, nullptr, &h);
        EXPECT(use_handle(hr, h, [&](const dxn_shared_fence& pod) {
            return opt.id == 3 || send_with_fd(opt.socket, &pod, sizeof(pod), pod.fd);
        }), "export, send or close failed");
        if (opt.id == 8) {
            char ready = 0;
            EXPECT(read(opt.socket, &ready, 1) == 1 && ready == 'R', "import failed");
            CK(q->Signal(fence.ptr(), 1), "producer Signal");
            EXPECT(reached([&] { return fence->GetCompletedValue(); }, 2), "missing signal-back");
        }
        break;
    }
    case 4:
        CK(fence->Signal(1), "CPU Signal");
        EXPECT(fence->GetCompletedValue() == 1, "wrong CPU value");
        break;
    case 5:
        EXPECT(t_gpu_signal_and_wait_d3d12(q, fence.ptr(), 1, kTimeout), "GPU Signal");
        break;
    case 6:
        CK(q->Signal(fence.ptr(), 1), "immediate-release Signal");
        break; // Com releases the app reference with no intervening wait.
    case 7:
        return burst(dev, q, fence.ptr(), opt.gate);
    default:
        return 1;
    }
    return 0;
}

int d11_round(ID3D11Device5* dev, ID3D11DeviceContext4* ctx) {
    Com<ID3D11Fence> fence;
    CK(dev->CreateFence(0, D3D11_FENCE_FLAG_SHARED, __uuidof(ID3D11Fence), (void**)&fence),
       "D3D11 CreateFence");
    EXPECT(fence, "null D3D11 fence");
    HANDLE h = nullptr;
    HRESULT hr = fence->CreateSharedHandle(nullptr, 0, nullptr, &h);
    EXPECT(use_handle(hr, h, [](const dxn_shared_fence&) { return true; }), "D3D11 export or close");
    CK(ctx->Signal(fence.ptr(), 1), "D3D11 Signal");
    return 0;
}

// Issue real unshared copy work on the original queue. Queue signals
// alone do not advance deferred releases in D3DMetal's command buffers.
int progress(ID3D12Device* dev, ID3D12CommandQueue* queue) {
    Com<ID3D12Resource> src, dst;
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = 4096;
    rd.Height = rd.DepthOrArraySize = rd.MipLevels = rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    CK(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
        D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, __uuidof(ID3D12Resource), (void**)&src),
        "progress source");
    void* bytes = nullptr;
    CK(src->Map(0, nullptr, &bytes), "upload map");
    memset(bytes, 0x5a, rd.Width);
    src->Unmap(0, nullptr);
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    CK(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
        D3D12_RESOURCE_STATE_COPY_DEST, nullptr, __uuidof(ID3D12Resource), (void**)&dst),
        "progress destination");
    Com<ID3D12CommandAllocator> alloc;
    Com<ID3D12GraphicsCommandList> list;
    Com<ID3D12Fence> done;
    CK(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator),
                                   (void**)&alloc), "progress allocator");
    CK(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.ptr(), nullptr,
                              __uuidof(ID3D12GraphicsCommandList), (void**)&list), "progress list");
    CK(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), (void**)&done),
       "progress fence");
    list->CopyBufferRegion(dst.ptr(), 0, src.ptr(), 0, rd.Width);
    CK(list->Close(), "progress close");
    ID3D12CommandList* lists[] = {list.ptr()};
    for (unsigned i = 1; i <= 64; ++i) {
        queue->ExecuteCommandLists(1, lists);
        CK(queue->Signal(done.ptr(), i), "progress signal");
        EXPECT(reached([&] { return done->GetCompletedValue(); }, i), "progress completion");
        if (!(i % 8))
            printf("FENCE-PROGRESS %u released=%llu/%llu\n", i,
                   g_fence_counts.backings_released.load(), g_fence_counts.backings_created.load());
    }
    return 0;
}

int run(const Options& opt) {
    EXPECT(dmn_init(nullptr) == DMN_SUCCESS && dmn_framework_path(), "dmn_init");
    const char* role = opt.child ? "child" : "parent";
    Com<ID3D11Device5> d11;
    Com<ID3D11DeviceContext4> ctx;
    Com<ID3D12Device> d12;
    Com<ID3D12CommandQueue> queue;
    if (opt.id == 9) {
        Com<ID3D11Device> dev;
        Com<ID3D11DeviceContext> immediate;
        D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_1, got{};
        CK(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                             D3D11_CREATE_DEVICE_BGRA_SUPPORT, &fl, 1, D3D11_SDK_VERSION,
                             &dev, &got, &immediate), "D3D11CreateDevice");
        EXPECT(dev && immediate, "null D3D11 device/context");
        CK(dev->QueryInterface(__uuidof(ID3D11Device5), (void**)&d11), "ID3D11Device5");
        CK(immediate->QueryInterface(__uuidof(ID3D11DeviceContext4), (void**)&ctx),
           "ID3D11DeviceContext4");
        EXPECT(d11 && ctx, "null device5/context4");
    } else if (opt.id == 10) {
        EXPECT(native_device(d12, queue) == 0, "F10 framework entry");
    } else {
        CK(make_d3d12_device(d12), "D3D12CreateDevice");
        EXPECT(d12, "null D3D12 device");
        CK(make_d3d12_queue(d12.ptr(), queue), "CreateCommandQueue");
        EXPECT(queue, "null D3D12 queue");
    }

    for (int round = 0; round <= (opt.series ? 12 : 1); ++round) {
        const bool warm = round == 0;
        const int count = warm ? kWarm : opt.iterations;
        std::vector<Com<ID3D12CommandQueue>> batch;
        for (int i = 0; i < count; ++i) {
            int rc = opt.id == 9 ? d11_round(d11.ptr(), ctx.ptr())
                                 : d12_round(opt, d12.ptr(), queue.ptr(), batch);
            if (rc) {
                fprintf(stderr, "FENCE: %s %s failed at iteration %d\n", role,
                        warm ? "warmup" : "measurement", i + 1);
                return 1;
            }
        }
        batch.clear();
        if (!warm)
            EXPECT(sample(role, "immediate"), "missing immediate counters");

        // Submit a fresh marker on the original app queue, then wait for
        // ownership to balance. Include the marker itself in the drain.
        bool alive = opt.id == 9
            ? t_gpu_queue_alive_d3d11(d11.ptr(), ctx.ptr(), kTimeout) &&
                d11->GetDeviceRemovedReason() == S_OK
            : t_gpu_queue_alive_d3d12(d12.ptr(), queue.ptr(), kTimeout) &&
                d12->GetDeviceRemovedReason() == S_OK;
        if (alive && !opt.child && opt.id >= 5 && opt.id <= 8) {
            EXPECT(dmn_fence_wait_for_helpers(15000), "helper teardown");
            EXPECT(!progress(d12.ptr(), queue.ptr()), "queue progress");
        }
        bool drained = dmn_fence_drain(15000);
        EXPECT(sample(role, warm ? "warm" : "drained"), "missing teardown counters");
        EXPECT(alive && drained, "queue liveness or drain failed");
    }
    printf("FENCE-PASS id=F%02d iterations=%d role=%s\n", opt.id, opt.iterations, role);
    return 0;
}

int iterations;
int producer(int sock) {
    EXPECT(write(sock, &iterations, sizeof(iterations)) == sizeof(iterations), "send iterations");
    return run({8, iterations, false, false, false, sock});
}

} // namespace

int main(int argc, char** argv) {
    if (argc == 3 && !strcmp(argv[1], "--consumer")) {
        setvbuf(stdout, nullptr, _IONBF, 0);
        int sock = atoi(argv[2]);
        EXPECT(read(sock, &iterations, sizeof(iterations)) == sizeof(iterations) &&
               iterations > 0, "receive iterations");
        return run({8, iterations, false, false, true, sock});
    }
    Options opt;
    char trailing;
    if ((argc != 3 && argc != 4) || strlen(argv[1]) != 3 ||
        strspn(argv[1] + 1, "0123456789") != 2 ||
        sscanf(argv[1], "F%2d", &opt.id) != 1 || opt.id < 1 || opt.id > 10 ||
        sscanf(argv[2], "%d%c", &opt.iterations, &trailing) != 1 || opt.iterations <= 0)
        return 2;
    if (argc == 4) {
        opt.gate = opt.id == 7 && !strcmp(argv[3], "--gate");
        opt.submit = opt.id == 10 && !strcmp(argv[3], "--submit");
        opt.batch = opt.id == 10 && !strcmp(argv[3], "--batch");
        opt.series = (opt.id == 5 || opt.id == 6) && !strcmp(argv[3], "--series");
        if (!opt.gate && !opt.submit && !opt.batch && !opt.series)
            return 2;
    }
    if (opt.id == 8) {
        iterations = opt.iterations;
        return run_exec_pair(T_TAG, argv[0], "--consumer", producer);
    }
    setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc == 4)
        printf("FENCE-CONTROL %s\n", argv[3] + 2);
    return run(opt);
}
