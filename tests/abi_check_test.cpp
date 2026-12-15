/*
 * Known-answer test for dmn_vindex (dmn_hook.h): the Itanium member-pointer
 * decoding that every vtable patch relies on. IUnknown's slots are fixed by
 * the COM contract (QI/AddRef/Release = 0/1/2); the derived-interface slots
 * are hand-counted from the vendored headers' declaration order and cover the
 * inheritance-chain accumulation, including SetPrivateDataInterface — the
 * slot the eviction sentinel machinery depends on.
 *
 * This checks the compiler's member-pointer encoding on each architecture.
 * It runs without loading D3DMetal or patching any vtables.
 *
 * Prints "ABI: PASS" and exits 0 on success.
 */

#include <cstdio>

#include <windows.h>
#include <d3d11_4.h>
#include <d3d12.h>

#include "dmn_hook.h"
#include "dmn_d3d12_up.h"

#if defined(__aarch64__)
static constexpr const char* kArch = "arm64";
#elif defined(__x86_64__)
static constexpr const char* kArch = "x86_64";
#endif

#define CHECK_SLOT(expr, want)                                               \
    do {                                                                     \
        const size_t got_ = (expr);                                          \
        checks++;                                                            \
        if (got_ != (size_t)(want)) {                                        \
            fprintf(stderr, "ABI: %s %s expected %d, actual %zu\n",          \
                    kArch, #expr, want, got_);                               \
            failures++;                                                      \
        }                                                                    \
    } while (0)

int main() {
    int checks = 0, failures = 0;

    /* COM contract: every interface starts with these three. */
    CHECK_SLOT(dmn_vindex_qi(), 0);
    CHECK_SLOT(dmn_vindex(&IUnknown::AddRef), 1);
    CHECK_SLOT(dmn_vindex(&IUnknown::Release), 2);

    /* d3d11.h declaration order on ID3D11DeviceChild. */
    CHECK_SLOT(dmn_vindex(&ID3D11DeviceChild::GetDevice), 3);
    CHECK_SLOT(dmn_vindex(&ID3D11DeviceChild::GetPrivateData), 4);
    CHECK_SLOT(dmn_vindex(&ID3D11DeviceChild::SetPrivateData), 5);
    CHECK_SLOT(dmn_vindex(&ID3D11DeviceChild::SetPrivateDataInterface), 6);

    /* d3d12.h declaration order on ID3D12Object. */
    CHECK_SLOT(dmn_vindex(&ID3D12Object::GetPrivateData), 3);
    CHECK_SLOT(dmn_vindex(&ID3D12Object::SetPrivateData), 4);
    CHECK_SLOT(dmn_vindex(&ID3D12Object::SetPrivateDataInterface), 5);
    CHECK_SLOT(dmn_vindex(&ID3D12Object::SetName), 6);

    /* Later device slots used by the hook installer. Select the virtual
     * explicit-return overload, as in dmn_hooks_after_d3d12_device(). */
    CHECK_SLOT(dmn_vindex(&ID3D11Device::OpenSharedResource), 28);
    using Grai = D3D12_RESOURCE_ALLOCATION_INFO* (STDMETHODCALLTYPE ID3D12Device::*)(
        D3D12_RESOURCE_ALLOCATION_INFO*, UINT, UINT, const D3D12_RESOURCE_DESC*);
    CHECK_SLOT(dmn_vindex(static_cast<Grai>(&ID3D12Device::GetResourceAllocationInfo)), 25);

    /* These aggregate returns and the Device3 import are probed at runtime. */
    using ResourceDesc = D3D12_RESOURCE_DESC* (STDMETHODCALLTYPE ID3D12Resource::*)(
        D3D12_RESOURCE_DESC*);
    using HeapDesc = D3D12_HEAP_DESC* (STDMETHODCALLTYPE ID3D12Heap::*)(
        D3D12_HEAP_DESC*);
    using CpuHandle = D3D12_CPU_DESCRIPTOR_HANDLE* (STDMETHODCALLTYPE ID3D12DescriptorHeap::*)(
        D3D12_CPU_DESCRIPTOR_HANDLE*);
    /* ID3D12Resource adds Map and Unmap at 8 and 9 before GetDesc. */
    CHECK_SLOT(dmn_vindex(static_cast<ResourceDesc>(&ID3D12Resource::GetDesc)), 10);
    CHECK_SLOT(dmn_vindex(static_cast<HeapDesc>(&ID3D12Heap::GetDesc)), 8);
    CHECK_SLOT(dmn_vindex(static_cast<CpuHandle>(
        &ID3D12DescriptorHeap::GetCPUDescriptorHandleForHeapStart)), 9);
    CHECK_SLOT(dmn_vindex(&ID3D12Device3::OpenExistingHeapFromAddress), 48);

    if (failures) {
        fprintf(stderr, "ABI: FAIL (%s, %d/%d slot checks passed)\n",
                kArch, checks - failures, checks);
        return 1;
    }
    printf("ABI: %s, %d/%d slot checks passed\n", kArch, checks, checks);
    printf("ABI: PASS\n");
    return 0;
}
