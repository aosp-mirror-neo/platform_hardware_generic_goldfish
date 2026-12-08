// Copyright 2026 The Android Open Source Project
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
// http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>

#include "emulator/launcher/gpu_info.h"
#include "goldfish/storage/storage_capacity.h"
#include "vulkan/vulkan.h"

namespace goldfish::gpu::testing {

using ::android::base::operator""_GiB;

/// Packs an NVIDIA major.minor.patch driver version into VkPhysicalDeviceProperties::driverVersion.
constexpr uint32_t PackNvidiaDriverVersion(uint32_t major, uint32_t minor, uint32_t patch) {
    return ((major & 0x3ffU) << 22) | ((minor & 0xffU) << 14) | ((patch & 0xffU) << 6);
}

constexpr uint32_t PackNvidiaDriverVersion(uint32_t major, uint32_t minor) {
    return PackNvidiaDriverVersion(major, minor, 0U);
}

/// Copies `name` into `dev.properties.deviceName` with NUL termination.
inline void SetVulkanDeviceName(VulkanGpuDeviceInfo& dev, std::string_view name) {
    std::memset(dev.properties.deviceName, 0, sizeof(dev.properties.deviceName));
    const size_t copy_len = std::min(name.size(), sizeof(dev.properties.deviceName) - 1);
    if (copy_len > 0) {
        name.copy(dev.properties.deviceName, copy_len);
    }
}

/// Parameters for constructing a VulkanGpuDeviceInfo in unit tests.
struct TestGpuOptions {
    std::string_view name = "NVIDIA GeForce RTX 4080";
    uint32_t vendor_id = 0x10deU;
    uint32_t device_id = 0x2704U;
    VkPhysicalDeviceType device_type = VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU;
    uint32_t api_version = VK_MAKE_API_VERSION(0, 1, 3, 250);
    uint32_t driver_version = PackNvidiaDriverVersion(553U, 35U);
    ::android::base::StorageCapacity vram = 16_GiB;
    uint32_t max_image_dimension_2d = 16384U;
    uint32_t max_framebuffer_width = 16384U;
    uint32_t max_framebuffer_height = 16384U;
    uint32_t max_memory_allocation_count = 8192U;
    bool has_graphics_queue = true;
    bool has_external_memory = true;
    bool has_swapchain = true;
    bool has_sampler_ycbcr_conversion = true;
};

/// Constructs a VulkanGpuDeviceInfo populated from `opts` (defaults to a capable RTX 4080).
inline VulkanGpuDeviceInfo MakeTestVulkanGpu(const TestGpuOptions& opts) {
    VulkanGpuDeviceInfo dev{};
    dev.properties.apiVersion = opts.api_version;
    dev.properties.driverVersion = opts.driver_version;
    dev.properties.vendorID = opts.vendor_id;
    dev.properties.deviceID = opts.device_id;
    dev.properties.deviceType = opts.device_type;
    SetVulkanDeviceName(dev, opts.name);
    dev.properties.limits.maxImageDimension2D = opts.max_image_dimension_2d;
    dev.properties.limits.maxFramebufferWidth = opts.max_framebuffer_width;
    dev.properties.limits.maxFramebufferHeight = opts.max_framebuffer_height;
    dev.properties.limits.maxMemoryAllocationCount = opts.max_memory_allocation_count;
    dev.device_local_memory_bytes = opts.vram.Bytes();
    dev.has_graphics_queue_family = opts.has_graphics_queue;
    dev.has_external_memory = opts.has_external_memory;
    dev.has_swapchain = opts.has_swapchain;
    dev.has_sampler_ycbcr_conversion = opts.has_sampler_ycbcr_conversion;
    return dev;
}

inline VulkanGpuDeviceInfo MakeTestVulkanGpu() {
    return MakeTestVulkanGpu(TestGpuOptions{});
}

}  // namespace goldfish::gpu::testing
