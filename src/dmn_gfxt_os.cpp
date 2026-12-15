/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * DmnGFXT — the GFXTOSInterface root D3DMetal receives via
 * GFXT_Initialize. Sub-interfaces are process-lifetime singletons
 * (matching libd3dshared's behavior); swapchain interfaces are created
 * per call and owned by D3DMetal.
 */

#include <optional>

#include "dmn_gfxt.h"
#include "dmn_log.h"

static void log_interface_version(const char* factory,
                                  GFXTInterfaceVersion requested,
                                  GFXTInterfaceVersion supplied,
                                  std::optional<void*> mtlDevice = {}) {
    if (mtlDevice)
        DMN_INFO("%s(requested=%u, supplied=%u, mtlDevice=%p)",
                 factory, requested.version, supplied.version, *mtlDevice);
    else
        DMN_INFO("%s(requested=%u, supplied=%u)",
                 factory, requested.version, supplied.version);
    if (requested.version > supplied.version)
        DMN_WARN("%s requested version %u is newer than supplied version %u",
                 factory, requested.version, supplied.version);
}

DmnGFXT::DmnGFXT()
    : events_(new DmnGFXTEvent()),
      monitor_(new DmnGFXTMonitor()),
      registry_(new DmnGFXTRegistry()),
      adapters_(new DmnGFXTAdapter()),
      paths_(new DmnGFXTPath()),
      allocations_(new DmnGFXTAllocation()),
      libraries_(new DmnGFXTLibrary()) {}

DmnGFXT::~DmnGFXT() = default;

GFXTMonitorInterface*
DmnGFXT::CreateMonitorInterface(const GFXTInterfaceVersion& v) {
    log_interface_version(__func__, v, monitor_->Version());
    return monitor_.get();
}

GFXTRegistryInterface*
DmnGFXT::CreateRegistryInterface(const GFXTInterfaceVersion& v) {
    log_interface_version(__func__, v, registry_->Version());
    return registry_.get();
}

GFXTEventInterface*
DmnGFXT::CreateEventInterface(const GFXTInterfaceVersion& v) {
    log_interface_version(__func__, v, events_->Version());
    return events_.get();
}

GFXTSwapchainInterface*
DmnGFXT::CreateSwapchainInterface(const GFXTInterfaceVersion& v,
                                  void* mtlDevice) {
    auto* swapchain = new DmnGFXTSwapchain(mtlDevice);
    log_interface_version(__func__, v, swapchain->Version(), mtlDevice);
    return swapchain;
}

GFXTAdapterInterface*
DmnGFXT::CreateAdapterInterface(const GFXTInterfaceVersion& v) {
    log_interface_version(__func__, v, adapters_->Version());
    return adapters_.get();
}

GFXTPathInterface*
DmnGFXT::CreatePathInterface(const GFXTInterfaceVersion& v) {
    log_interface_version(__func__, v, paths_->Version());
    return paths_.get();
}

GFXTAllocationInterface*
DmnGFXT::CreateAllocationInterface(const GFXTInterfaceVersion& v) {
    log_interface_version(__func__, v, allocations_->Version());
    return allocations_.get();
}

GFXTLibraryInterface*
DmnGFXT::CreateLibraryInterface(const GFXTInterfaceVersion& v) {
    log_interface_version(__func__, v, libraries_->Version());
    return libraries_.get();
}
