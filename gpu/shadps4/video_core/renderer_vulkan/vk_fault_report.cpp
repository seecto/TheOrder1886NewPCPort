// SPDX-FileCopyrightText: Copyright 2026 The Order 1886 port contributors
// SPDX-License-Identifier: GPL-2.0-or-later
// Two-query method: Khronos Vulkan-Samples c46e611e, extensions/device_fault.
// Original implementation; no intentional-fault or restricted SDK code.
#include "video_core/renderer_vulkan/vk_instance.h"
#include <cstdio>
#include <vector>

namespace Vulkan {
void Instance::ReportDeviceFault(vk::Result result, const char* site) const {
    if (result != vk::Result::eErrorDeviceLost)
        return;
    std::fprintf(stderr, "GPU fault: DEVICE_LOST at %s; EXT report enabled=%u\n", site,
                 unsigned(device_fault_reporting));
    if (!device_fault_reporting) {
        std::fflush(stderr);
        return;
    }
    const auto query = reinterpret_cast<PFN_vkGetDeviceFaultInfoEXT>(
        GetDevice().getProcAddr("vkGetDeviceFaultInfoEXT"));
    if (!query) {
        std::fprintf(stderr, "GPU fault: enabled function unavailable\n");
        std::fflush(stderr);
        return;
    }
    VkDeviceFaultCountsEXT counts{VK_STRUCTURE_TYPE_DEVICE_FAULT_COUNTS_EXT};
    const auto first = query(VkDevice{GetDevice()}, &counts, nullptr);
    if (first != VK_SUCCESS || counts.addressInfoCount > 4096 || counts.vendorInfoCount > 4096) {
        std::fprintf(stderr,
                     "GPU fault: count query result=%d addresses=%u vendor=%u; no allocation\n",
                     int(first), counts.addressInfoCount, counts.vendorInfoCount);
        std::fflush(stderr);
        return;
    }
    std::vector<VkDeviceFaultAddressInfoEXT> addresses(counts.addressInfoCount);
    std::vector<VkDeviceFaultVendorInfoEXT> vendors(counts.vendorInfoCount);
    VkDeviceFaultInfoEXT info{VK_STRUCTURE_TYPE_DEVICE_FAULT_INFO_EXT};
    info.pAddressInfos = addresses.data();
    info.pVendorInfos = vendors.data();
    // deviceFaultVendorBinary is never enabled. Do not request opaque binaries.
    const auto second = query(VkDevice{GetDevice()}, &counts, &info);
    std::fprintf(stderr, "GPU fault: info query=%d description=%.256s\n", int(second),
                 info.description);
    if (second == VK_SUCCESS || second == VK_INCOMPLETE) {
        for (size_t i = 0; i < addresses.size() && i < counts.addressInfoCount; ++i) {
            const auto& a = addresses[i];
            std::fprintf(stderr, "GPU fault: address type=%u value=0x%llx precision=%llu\n",
                         unsigned(a.addressType),
                         static_cast<unsigned long long>(a.reportedAddress),
                         static_cast<unsigned long long>(a.addressPrecision));
        }
        for (size_t i = 0; i < vendors.size() && i < counts.vendorInfoCount; ++i) {
            const auto& v = vendors[i];
            std::fprintf(stderr, "GPU fault: vendor description=%.256s code=0x%llx data=0x%llx\n",
                         v.description, static_cast<unsigned long long>(v.vendorFaultCode),
                         static_cast<unsigned long long>(v.vendorFaultData));
        }
    }
    std::fflush(stderr);
}
} // namespace Vulkan
