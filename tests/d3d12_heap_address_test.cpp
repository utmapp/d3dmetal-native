/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * Exercise D3DMetal's own OpenExistingHeapFromAddress. Unlike the synthetic
 * fd import, this call receives no size. With GFXT allocation v2 it must
 * discover the allocation boundaries from the process's VM map.
 */

#include <cstdint>
#include <cstdio>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <sys/mman.h>
#include <unistd.h>

#include "d3dmetal_native.h"
#include "dmn_d3d12_up.h"
#include "common/aggregate.h"
#include "common/dx12.h"

#define T_TAG "HEAPADDR"
#include "common/check.h"
#include "common/skip.h"

namespace {

constexpr size_t kAlign = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;

struct Region {
    const size_t bytes;
    void* reservation = MAP_FAILED;
    void* base = nullptr;

    explicit Region(size_t size) : bytes(size) {}
    Region(const Region&) = delete;
    Region& operator=(const Region&) = delete;

    ~Region() {
        if (reservation != MAP_FAILED && munmap(reservation, bytes + 3 * kAlign))
            perror(T_TAG ": munmap");
    }

    bool prepare() {
        // Keep at least one alignment unit inaccessible on each side so the
        // kernel cannot coalesce the payload with another writable mapping.
        reservation = mmap(nullptr, bytes + 3 * kAlign, PROT_NONE,
                           MAP_PRIVATE | MAP_ANON, -1, 0);
        if (reservation == MAP_FAILED) {
            perror(T_TAG ": mmap");
            return false;
        }
        uintptr_t start = reinterpret_cast<uintptr_t>(reservation) + kAlign;
        start = (start + kAlign - 1) & ~(kAlign - 1);
        base = reinterpret_cast<void*>(start);
        if (mprotect(base, bytes, PROT_READ | PROT_WRITE)) {
            perror(T_TAG ": mprotect");
            return false;
        }

        mach_vm_address_t addr = start;
        mach_vm_size_t size = 0;
        vm_region_basic_info_data_64_t info{};
        mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64;
        mach_port_t object = MACH_PORT_NULL;
        kern_return_t kr = mach_vm_region(mach_task_self(), &addr, &size,
            VM_REGION_BASIC_INFO_64, reinterpret_cast<vm_region_info_t>(&info),
            &count, &object);
        if (MACH_PORT_VALID(object))
            mach_port_deallocate(mach_task_self(), object);
        if (kr != KERN_SUCCESS) {
            fprintf(stderr, T_TAG ": mach_vm_region(%p) failed (%d)\n", base, kr);
            return false;
        }
        printf(T_TAG ": requested base=%p bytes=%zu, VM base=%p bytes=%llu prot=0x%x\n",
               base, bytes, reinterpret_cast<void*>(addr), (unsigned long long)size,
               (unsigned)info.protection);
        if (addr != start || size != bytes ||
            info.protection != (VM_PROT_READ | VM_PROT_WRITE)) {
            fprintf(stderr, T_TAG ": expected a single isolated read/write region\n");
            return false;
        }
        return true;
    }
};

int check_object(const char* call, HRESULT hr, void* object, bool allow_skip = true) {
    printf(T_TAG ": %s hr=0x%08x object=%p\n", call, (unsigned)hr, object);
    if (allow_skip && (t_unimplemented(hr) || hr == E_NOINTERFACE)) {
        // Return instead of T_SKIP's exit() so live COM objects and mappings unwind.
        printf(T_TAG ": SKIP — %s unsupported by this D3DMetal\n", call);
        return T_SKIP_CODE;
    }
    if (hr != S_OK || !object) {
        fprintf(stderr, T_TAG ": %s expected S_OK and a non-null object\n", call);
        return 1;
    }
    return 0;
}

bool check_size(ID3D12Heap* heap, size_t expected) {
    GuardedOutput<D3D12_HEAP_DESC> out;
    D3D12_HEAP_DESC* ret = heap->GetDesc(&out.value);
    printf(T_TAG ": GetDesc heap=%p expected=%zu actual=%llu\n",
           (void*)heap, expected, (unsigned long long)out.value.SizeInBytes);
    if (!out.valid(ret)) {
        fprintf(stderr, T_TAG ": GetDesc returned the wrong pointer or damaged a guard\n");
        return false;
    }
    if (out.value.SizeInBytes != expected) {
        fprintf(stderr, T_TAG ": imported heap size differs from the mapped payload\n");
        return false;
    }
    return true;
}

int run() {
    EXPECT(dmn_init(nullptr) == DMN_SUCCESS, "dmn_init failed");
    T_SKIP_WITHOUT("D3D12CreateDevice");
    const int page = getpagesize();
    printf(T_TAG ": page size=%d alignment=%zu\n", page, kAlign);
    EXPECT(page > 0 && kAlign % page == 0, "page size incompatible with heap alignment");

    // The caller owns both mappings. Keep them alive through device teardown.
    Region regions[] = {Region(kAlign), Region(3 * kAlign)};
    Com<ID3D12Device> device;
    HRESULT hr = make_d3d12_device(device);
    int rc = check_object("D3D12CreateDevice", hr, device.ptr());
    if (rc) return rc;
    Com<ID3D12Device3> dev3;
    hr = device->QueryInterface(__uuidof(ID3D12Device3), (void**)&dev3);
    rc = check_object("QueryInterface(ID3D12Device3)", hr, dev3.ptr());
    if (rc) return rc;

    Com<ID3D12Heap> heaps[2];
    for (int i = 0; i < 2; ++i) {
        if (!regions[i].prepare()) return 1;
        hr = dev3->OpenExistingHeapFromAddress(regions[i].base, __uuidof(ID3D12Heap),
                                                (void**)&heaps[i]);
        // Once the entry point works, failure on a different size is a regression.
        rc = check_object("OpenExistingHeapFromAddress", hr, heaps[i].ptr(), i == 0);
        if (rc) return rc;
        if (!check_size(heaps[i].ptr(), regions[i].bytes)) return 1;
    }
    // The second import must not change the first live heap's description.
    return check_size(heaps[0].ptr(), regions[0].bytes) ? 0 : 1;
}

} // namespace

int main() {
    setvbuf(stdout, nullptr, _IOLBF, 0);
    int rc = run();
    if (rc == 0) T_PASS();
    return rc;
}
