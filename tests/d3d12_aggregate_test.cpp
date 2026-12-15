/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * Exercise the explicit D3D12 aggregate-return ABI before trusting the
 * by-value helpers, which dereference the pointer returned by the virtual.
 * Run each mode in its own process: the device hooks patch class vtables.
 */

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <limits.h>

#include "d3dmetal_native.h"
#include "dmn_hook.h"
#include "common/aggregate.h"
#include "common/dx12.h"

#define T_TAG "D3D12-AGGREGATE"
#include "common/check.h"

namespace {

bool same_image(const char* a, const char* b) {
    char lhs[PATH_MAX], rhs[PATH_MAX];
    return a && b && realpath(a, lhs) && realpath(b, rhs) && !strcmp(lhs, rhs);
}

bool same_desc(const D3D12_RESOURCE_DESC& a, const D3D12_RESOURCE_DESC& b) {
    return a.Dimension == b.Dimension && a.Alignment == b.Alignment &&
           a.Width == b.Width && a.Height == b.Height &&
           a.DepthOrArraySize == b.DepthOrArraySize && a.MipLevels == b.MipLevels &&
           a.Format == b.Format && a.SampleDesc.Count == b.SampleDesc.Count &&
           a.SampleDesc.Quality == b.SampleDesc.Quality &&
           a.Layout == b.Layout && a.Flags == b.Flags;
}

int run(PFN_D3D12_CREATE_DEVICE create, bool direct) {
    Dl_info entry{}, wrapper{};
    EXPECT(create && dladdr(reinterpret_cast<void*>(create), &entry) &&
           dladdr(reinterpret_cast<void*>(&dmn_init), &wrapper),
           "could not identify device entry point or wrapper");
    printf(T_TAG ": D3D12CreateDevice image=%s\n", entry.dli_fname);
    EXPECT(direct ? same_image(entry.dli_fname, dmn_framework_path())
                  : entry.dli_fbase == wrapper.dli_fbase,
           "D3D12CreateDevice resolved to the wrong image");

    Com<ID3D12Device> dev;
    CK(create(nullptr, D3D_FEATURE_LEVEL_11_0, __uuidof(ID3D12Device),
              (void**)&dev), "D3D12CreateDevice");
    EXPECT(dev, "D3D12CreateDevice returned a null device");

    using Grai = D3D12_RESOURCE_ALLOCATION_INFO* (STDMETHODCALLTYPE ID3D12Device::*)(
        D3D12_RESOURCE_ALLOCATION_INFO*, UINT, UINT, const D3D12_RESOURCE_DESC*);
    const size_t slot = dmn_vindex(static_cast<Grai>(&ID3D12Device::GetResourceAllocationInfo));
    EXPECT(slot == 25, "unexpected GetResourceAllocationInfo slot");
    void** vt = *reinterpret_cast<void***>(dev.ptr());
    Dl_info method{};
    EXPECT(dladdr(vt[slot], &method), "could not identify GetResourceAllocationInfo owner");
    printf(T_TAG ": GetResourceAllocationInfo slot=%zu image=%s\n", slot, method.dli_fname);
    EXPECT(method.dli_fbase == entry.dli_fbase, "unexpected allocation method owner");

    D3D12_DESCRIPTOR_HEAP_DESC hd{};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    hd.NumDescriptors = 2;
    Com<ID3D12DescriptorHeap> heap;
    CK(dev->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), (void**)&heap),
       "CreateDescriptorHeap(RTV)");
    EXPECT(heap, "CreateDescriptorHeap returned a null heap");
    const UINT stride = dev->GetDescriptorHandleIncrementSize(hd.Type);
    GuardedOutput<D3D12_CPU_DESCRIPTOR_HANDLE> handle;
    auto* h = heap->GetCPUDescriptorHandleForHeapStart(&handle.value);
    EXPECT(handle.valid(h), "CPU handle return pointer or bounds failed");
    printf(T_TAG ": CPU handle=0x%zx increment=%u\n", h->ptr, stride);
    EXPECT(h->ptr && h->ptr != 0xa5a5a5a5a5a5a5a5ull &&
           stride && h->ptr <= SIZE_MAX - stride, "invalid CPU handle or stride");
    EXPECT(heap->GetCPUDescriptorHandleForHeapStart().ptr == h->ptr,
           "by-value CPU handle differs");

    // The logical width, aligned allocation size and alignment must all differ.
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
    rd.Width = 68 * 1024;
    rd.Height = rd.DepthOrArraySize = rd.MipLevels = 1;
    rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

    GuardedOutput<D3D12_RESOURCE_ALLOCATION_INFO> allocation;
    auto* ai = dev->GetResourceAllocationInfo(&allocation.value, 0, 1, &rd);
    EXPECT(allocation.valid(ai), "allocation info return pointer or bounds failed");
    printf(T_TAG ": width=%llu allocation=%llu alignment=%llu\n",
           rd.Width, ai->SizeInBytes, ai->Alignment);
    EXPECT(ai->SizeInBytes == 128 * 1024 && ai->Alignment == rd.Alignment,
           "expected a 128 KiB allocation with 64 KiB alignment");
    const auto info = dev->GetResourceAllocationInfo(0, 1, &rd);
    EXPECT(info.SizeInBytes == ai->SizeInBytes && info.Alignment == ai->Alignment,
           "by-value allocation info differs");

    D3D12_HEAP_PROPERTIES props{};
    props.Type = D3D12_HEAP_TYPE_DEFAULT;
    Com<ID3D12Resource> buffer;
    CK(dev->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &rd,
                                     D3D12_RESOURCE_STATE_COMMON, nullptr,
                                     __uuidof(ID3D12Resource), (void**)&buffer),
       "CreateCommittedResource(buffer)");
    EXPECT(buffer, "CreateCommittedResource returned a null buffer");
    GuardedOutput<D3D12_RESOURCE_DESC> desc;
    auto* got = buffer->GetDesc(&desc.value);
    EXPECT(desc.valid(got), "GetDesc return pointer or bounds failed");
    printf(T_TAG ": GetDesc width=%llu height=%u alignment=%llu layout=%u\n",
           got->Width, got->Height, got->Alignment, (unsigned)got->Layout);
    EXPECT(same_desc(*got, rd), "GetDesc differs from the creation descriptor");
    EXPECT(same_desc(buffer->GetDesc(), *got), "by-value GetDesc differs");
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc != 2 || (strcmp(argv[1], "--direct") && strcmp(argv[1], "--wrapped"))) {
        fprintf(stderr, "Usage: %s --direct | --wrapped\n", argv[0]);
        return 1;
    }
    const bool direct = !strcmp(argv[1], "--direct");
    printf(T_TAG ": mode=%s\n", argv[1] + 2);
    EXPECT(dmn_init(nullptr) == DMN_SUCCESS && dmn_framework_path(), "dmn_init failed");
    printf(T_TAG ": framework=%s\n", dmn_framework_path());

    PFN_D3D12_CREATE_DEVICE create = &D3D12CreateDevice;
    void* image = nullptr;
    if (direct) {
        image = dlopen(dmn_framework_path(), RTLD_NOW | RTLD_LOCAL | RTLD_NOLOAD | RTLD_FIRST);
        if (!image) {
            fprintf(stderr, T_TAG ": re-dlopen failed: %s\n", dlerror());
            return 1;
        }
        create = reinterpret_cast<PFN_D3D12_CREATE_DEVICE>(dlsym(image, "D3D12CreateDevice"));
    }
    int rc = run(create, direct);
    if (image)
        dlclose(image);
    if (!rc)
        T_PASS();
    return rc;
}
