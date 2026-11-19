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

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "android/base/system.h"
#include "android/cmdline_option.h"
#include "android/goldfish/avd.h"
#include "android/goldfish/feature_flags.h"
#include "emulator/launcher/gpu_info.h"

namespace goldfish::gpu {

enum class HostGpuDriverStatus : uint8_t {
    kSupported = 0,
    kMissingExternalMemory,
    kMissingSwapchain,
    kMissingYcbcrConversion,
    kUnsupportedDriverOrApi,
};

struct HostGpuDriverEvaluation {
    HostGpuDriverStatus status = HostGpuDriverStatus::kSupported;
    std::string formatted_device_name;
    std::string formatted_driver_version;
    std::string formatted_api_version;
    std::string user_message;
    std::string metrics_details;
    bool is_nvidia = false;
    bool is_amd = false;
    bool is_intel = false;
};

struct HostVulkanDriverEvalOptions {
    bool guest_angle_enabled = false;
    bool vulkan_swapchain_enabled = false;
};

struct GpuSelection {
    // Effective GPU mode after CLI, AVD config, and ForceGpu* feature flags
    // ("auto", "host", "lavapipe", etc.).
    std::string chosen_gpu_mode;
    // ANDROID_EMU_RENDERER value passed to QEMU ("host" or "lavapipe").
    std::string emu_renderer;
    // ANDROID_EMU_VK_ICD value passed to QEMU ("" for system default, "lavapipe",
    // "kosmickrisp", or "moltenvk").
    std::string vulkan_icd;
    // Physical/virtual GPU devices probed from the host Vulkan ICD.
    std::vector<VulkanGpuDeviceInfo> host_gpus;
    // The Vulkan device that QEMU will execute on (populated by SelectGpu in host
    // mode, or by probing the chosen software ICD in software mode).
    std::optional<VulkanGpuDeviceInfo> selected_gpu;
    // Best physical/virtual host GPU probed before fallback, if any (populated
    // even when auto mode falls back to software rendering).
    std::optional<VulkanGpuDeviceInfo> probed_host_gpu;
};

// Converts probed Vulkan device properties into the HostGpuInfo representation
// matched by server feature flag patterns.
::android::goldfish::HostGpuInfo ToHostGpuInfo(const VulkanGpuDeviceInfo& gpu);

HostVulkanDriverEvalOptions MakeHostVulkanDriverEvalOptions(
        const AndroidOptions& opts, const ::android::goldfish::FeatureFlags& feature_flags);

HostGpuDriverEvaluation EvaluateHostVulkanDriver(const VulkanGpuDeviceInfo& gpu,
                                                 std::string_view avd_name,
                                                 ::android::base::OsType os_type,
                                                 const HostVulkanDriverEvalOptions& eval_opts);

inline constexpr bool DefaultIsAppleSilicon() noexcept {
#if defined(__aarch64__) || defined(__arm64__)
    return true;
#else
    return false;
#endif
}

// Selects the preferred graphics-capable Vulkan device from `devices`, honoring
// `ANDROID_EMU_VK_SELECT_GPU` when multiple devices are present.
std::optional<VulkanGpuDeviceInfo> SelectVulkanGpuDevice(
        std::span<const VulkanGpuDeviceInfo> devices);

// Selects the emulator GPU mode and Vulkan ICD from already-probed `host_gpus`
// and a pre-selected `probed_host_gpu` from `SelectVulkanGpuDevice(host_gpus)`.
GpuSelection SelectGpu(const ::android::goldfish::Avd& avd, const AndroidOptions& opts,
                       const ::android::goldfish::FeatureFlags& feature_flags,
                       std::vector<VulkanGpuDeviceInfo> host_gpus,
                       std::optional<VulkanGpuDeviceInfo> probed_host_gpu);

// Applies the Vulkan memory feature flag workarounds, unless the user overrode the flags:
// the vendor-specific ones for the selected physical host GPU when running in host rendering
// mode, and VulkanAllocateHostMemory when NeedsVulkanAllocateHostMemoryForAlignment() says so.
void ApplyVulkanMemoryWorkarounds(const GpuSelection& selection,
                                  const ::android::goldfish::Avd& avd,
                                  ::android::goldfish::FeatureFlags& feature_flags);

// Whether gfxstream has to allocate host visible Vulkan memory itself (the
// VulkanAllocateHostMemory feature) so that it is page aligned when it is mapped into the
// guest. That is the case on Windows when `avd` uses the virtio-gpu device (see UseVirtioGpu)
// unless a hardware GPU was selected: the pointers that software renderers such as lavapipe
// return from vkMapMemory are not page aligned. A selected hardware GPU only follows the
// vendor rules of ApplyVulkanMemoryWorkarounds.
bool NeedsVulkanAllocateHostMemoryForAlignment(
        const GpuSelection& selection, const ::android::goldfish::Avd& avd,
        const ::android::goldfish::FeatureFlags& feature_flags);

}  // namespace goldfish::gpu
