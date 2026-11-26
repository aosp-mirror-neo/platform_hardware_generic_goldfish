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

#include "emulator/launcher/gpu_selection.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include "absl/log/log.h"
#include "absl/strings/ascii.h"
#include "absl/strings/match.h"
#include "absl/strings/numbers.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_format.h"

#include "android/base/system.h"
#include "android/cpu/cpu_accelerator.h"
#include "android/goldfish/constants.h"
#include "android/goldfish/device_type.h"
#include "android/goldfish/hardware_config.h"
#include "goldfish/metrics/studio_stats_wrapper.h"
#include "vulkan/vulkan.h"

namespace goldfish::gpu {
namespace {

using ::android::base::System;

constexpr uint32_t kVendorNvidia = 0x10deU;
constexpr uint32_t kVendorIntel = 0x8086U;
constexpr uint32_t kVendorAmd = 0x1002U;

enum class GpuVendor : uint8_t {
    kUnknown,
    kNvidia,
    kIntel,
    kAmd,
};

GpuVendor DetectGpuVendor(const VkPhysicalDeviceProperties& props) {
    const std::string_view device_name = BoundedCStrView(props.deviceName);
    if (props.vendorID == kVendorNvidia || absl::StrContainsIgnoreCase(device_name, "NVIDIA")) {
        return GpuVendor::kNvidia;
    }
    if (props.vendorID == kVendorIntel || absl::StrContainsIgnoreCase(device_name, "Intel")) {
        return GpuVendor::kIntel;
    }
    if (props.vendorID == kVendorAmd || absl::StartsWithIgnoreCase(device_name, "AMD") ||
        absl::StrContainsIgnoreCase(device_name, "Radeon")) {
        return GpuVendor::kAmd;
    }
    return GpuVendor::kUnknown;
}

// Keep the GPU selection algorithm in sync with VkEmulation::getSelectedGpuIndex
// in gfxstream (vk_common_operations.cpp) so the reported active GPU matches
// the device selected by gfxstream at runtime.
std::optional<size_t> SelectVulkanGpuDeviceIndex(std::span<const VulkanGpuDeviceInfo> devices) {
    if (devices.empty()) {
        return std::nullopt;
    }

    // ANDROID_EMU_VK_SELECT_GPU is ignored when there is only one physical device,
    // matching VkEmulation::getSelectedGpuIndex in vk_common_operations.cpp.
    if (devices.size() == 1) {
        return devices[0].has_graphics_queue_family ? std::optional<size_t>(0) : std::nullopt;
    }

    const std::string enforced_gpu = System::Get()->EnvGet("ANDROID_EMU_VK_SELECT_GPU");
    if (!enforced_gpu.empty()) {
        std::optional<size_t> enforced_index;
        if (size_t parsed_index = 0; absl::SimpleAtoi(enforced_gpu, &parsed_index)) {
            if (parsed_index < devices.size()) {
                enforced_index = parsed_index;
            }
        } else {
            const std::string lowered_target = absl::AsciiStrToLower(enforced_gpu);
            for (size_t i = 0; i < devices.size(); ++i) {
                const std::string_view raw_name = devices[i].DeviceName();
                if (absl::StrContains(absl::AsciiStrToLower(raw_name), lowered_target)) {
                    enforced_index = i;
                }
            }
        }

        if (enforced_index.has_value() && devices[*enforced_index].has_graphics_queue_family) {
            return enforced_index;
        }
        LOG(WARNING) << "Could not select GPU with ANDROID_EMU_VK_SELECT_GPU=" << enforced_gpu;
    }

    auto score_device = [](const VulkanGpuDeviceInfo& device) -> uint32_t {
        if (!device.has_graphics_queue_family) {
            return 0;
        }

        constexpr std::array<uint32_t, 5> kDeviceTypeScoreTable = {
            100,   // VK_PHYSICAL_DEVICE_TYPE_OTHER = 0
            1000,  // VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU = 1
            2000,  // VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU = 2
            500,   // VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU = 3
            600,   // VK_PHYSICAL_DEVICE_TYPE_CPU = 4
        };

        uint32_t score = 0;
        const uint32_t device_type = static_cast<uint32_t>(device.properties.deviceType);
        if (device_type < kDeviceTypeScoreTable.size()) {
            score += kDeviceTypeScoreTable[device_type];
        }

        const uint32_t major = VK_API_VERSION_MAJOR(device.properties.apiVersion);
        const uint32_t minor = VK_API_VERSION_MINOR(device.properties.apiVersion);
        const uint32_t patch = VK_API_VERSION_PATCH(device.properties.apiVersion);
        score += major * 5000U + std::min(minor, 10U) * 500U + std::min(patch, 400U);
        return score;
    };

    uint32_t max_score = 0;
    std::optional<size_t> selected_index;
    for (size_t i = 0; i < devices.size(); ++i) {
        const uint32_t score = score_device(devices[i]);
        if (score > max_score) {
            max_score = score;
            selected_index = i;
        }
    }
    return selected_index;
}

bool IsHostGpuDenyListed(std::span<const VulkanGpuDeviceInfo> host_gpus,
                         const std::optional<VulkanGpuDeviceInfo>& selected_host_gpu) {
    // TODO(b/520445586) Check server side gpu list and driver capabilities using |host_gpus| and
    // |selected_host_gpu| to determine if host is denylisted for GPU. Using software rendering by
    // default for now.
    (void)host_gpus;
    (void)selected_host_gpu;
    return true;
}

// Whether `avd` uses the virtio-gpu device rather than the legacy goldfish_pipe GPU path.
bool UsesVirtioGpu(const ::android::goldfish::Avd& avd,
                   const ::android::goldfish::FeatureFlags& feature_flags) {
    return ::android::goldfish::UseVirtioGpu(
            avd.ApiLevel(),
            feature_flags.IsEnabled(android_studio::EmulatorFeatureFlagState::MINIGBM));
}

std::string_view RequestedGpuModeToString(RequestedGpuMode mode) {
    switch (mode) {
    case RequestedGpuMode::kAuto:
        return "auto";
    case RequestedGpuMode::kHost:
        return "host";
    case RequestedGpuMode::kSoftware:
        return "software";
    }
    LOG(WARNING) << "Unknown RequestedGpuMode value " << static_cast<int>(mode)
                 << "; defaulting to 'auto'.";
    return "auto";
}

RequestedGpuMode ParseGpuModeOrWarn(std::string_view raw_mode, std::string_view source) {
    if (const std::optional<RequestedGpuMode> parsed = ParseGpuMode(raw_mode); parsed.has_value()) {
        return *parsed;
    }
    LOG(WARNING) << "Unknown " << source << " '" << raw_mode
                 << "'; falling back to auto. Supported modes: auto, host, software.";
    return RequestedGpuMode::kAuto;
}

}  // namespace

std::optional<RequestedGpuMode> ParseGpuMode(std::string_view gpu_mode) {
    if (gpu_mode.empty() || gpu_mode == "auto") {
        return RequestedGpuMode::kAuto;
    }
    if (gpu_mode == "host") {
        return RequestedGpuMode::kHost;
    }
    constexpr std::array<std::string_view, 8> kSoftwareGpuModes = {
        "software", "lavapipe",         "swiftshader", "swiftshader_indirect",
        "swangle",  "swangle_indirect", "guest",       "off",
    };
    if (std::ranges::find(kSoftwareGpuModes, gpu_mode) != kSoftwareGpuModes.end()) {
        return RequestedGpuMode::kSoftware;
    }
    return std::nullopt;
}

RequestedGpuMode ResolveRequestedGpuMode(std::string_view cli_gpu_mode,
                                         std::string_view avd_gpu_mode,
                                         const ::android::goldfish::FeatureFlags& feature_flags) {
    using S = android_studio::EmulatorFeatureFlagState;

    // 1. Explicit non-auto CLI `-gpu <mode>` takes highest precedence.
    if (!cli_gpu_mode.empty()) {
        const RequestedGpuMode cli_mode =
                ParseGpuMode(cli_gpu_mode).value_or(RequestedGpuMode::kAuto);
        if (cli_mode != RequestedGpuMode::kAuto) {
            return cli_mode;
        }
    }

    // 2. Active ForceGpu* feature flag (ApplyCliGpuModeOverrides reconciles any
    //    conflict so at most one is enabled; if both are set by a direct caller,
    //    ForceGpuSoftware wins conservatively).
    if (feature_flags.IsEnabled(S::FORCE_GPU_SOFTWARE)) {
        return RequestedGpuMode::kSoftware;
    }
    if (feature_flags.IsEnabled(S::FORCE_GPU_HOST)) {
        return RequestedGpuMode::kHost;
    }

    // 3. Explicit CLI `-gpu auto` (or unknown `-gpu` falling back to auto) overrides AVD
    //    `hw.gpu.mode`.
    if (!cli_gpu_mode.empty()) {
        return RequestedGpuMode::kAuto;
    }

    // 4. AVD config (`hw.gpu.mode`), defaulting to auto.
    if (!avd_gpu_mode.empty()) {
        return ParseGpuModeOrWarn(avd_gpu_mode, "AVD hw.gpu.mode");
    }
    return RequestedGpuMode::kAuto;
}

void ApplyCliGpuModeOverrides(std::string_view cli_gpu_mode,
                              ::android::goldfish::FeatureFlags& feature_flags) {
    using S = android_studio::EmulatorFeatureFlagState;
    const auto sync_flag = [&](::android::goldfish::EmulatorFeatureFlag flag, bool target) {
        if (target) {
            feature_flags.SetEnabledOverride(flag, true);
        } else if (feature_flags.IsEnabled(flag)) {
            feature_flags.SetEnabledOverride(flag, false);
        }
    };

    if (!cli_gpu_mode.empty()) {
        const RequestedGpuMode mode = ParseGpuModeOrWarn(cli_gpu_mode, "-gpu mode");
        if (mode != RequestedGpuMode::kAuto) {
            sync_flag(S::FORCE_GPU_HOST, mode == RequestedGpuMode::kHost);
            sync_flag(S::FORCE_GPU_SOFTWARE, mode == RequestedGpuMode::kSoftware);
            return;
        }
    }

    // Reconcile simultaneous ForceGpuHost + ForceGpuSoftware so at most one GPU-forcing
    // feature flag stays active after server/host patterns run:
    // - An explicit user/AVD/env/-feature override beats a non-overridden server/INI flag.
    // - If both are explicitly overridden on, ForceGpuHost wins.
    // - If both are non-overridden server/INI defaults, ForceGpuSoftware (denylist) wins.
    if (feature_flags.IsEnabled(S::FORCE_GPU_HOST) &&
        feature_flags.IsEnabled(S::FORCE_GPU_SOFTWARE)) {
        const bool host_overridden = feature_flags.IsOverridden(S::FORCE_GPU_HOST);
        const bool sw_overridden = feature_flags.IsOverridden(S::FORCE_GPU_SOFTWARE);
        if (host_overridden) {
            feature_flags.SetEnabledOverride(S::FORCE_GPU_SOFTWARE, false);
        } else if (sw_overridden) {
            feature_flags.SetEnabledOverride(S::FORCE_GPU_HOST, false);
        } else {
            feature_flags.SetIfNotOverridden(S::FORCE_GPU_HOST, false);
        }
    }
}

void ApplyMinigbmVulkanSnapshotsDefault(::android::goldfish::FeatureFlags& feature_flags) {
    using S = android_studio::EmulatorFeatureFlagState;
    if (feature_flags.IsEnabled(S::MINIGBM)) {
        feature_flags.SetIfNotOverridden(S::VULKAN_SNAPSHOTS, true);
    }
}

::android::goldfish::HostGpuInfo ToHostGpuInfo(const VulkanGpuDeviceInfo& gpu) {
    const auto& props = gpu.properties;
    const std::string_view device_name = gpu.DeviceName();
    return ::android::goldfish::HostGpuInfo{
        .make = absl::StrFormat("0x%04x", props.vendorID),
        .model = std::string(device_name),
        .device_id = absl::StrFormat("0x%04x", props.deviceID),
        .revision_id = absl::StrFormat("0x%x", props.driverVersion),
        .version = absl::StrFormat("%d.%d.%d", VK_API_VERSION_MAJOR(props.apiVersion),
                                   VK_API_VERSION_MINOR(props.apiVersion),
                                   VK_API_VERSION_PATCH(props.apiVersion)),
        .renderer = std::string(device_name),
    };
}

HostVulkanDriverEvalOptions MakeHostVulkanDriverEvalOptions(
        const AndroidOptions& opts, const ::android::goldfish::FeatureFlags& feature_flags) {
    using S = android_studio::EmulatorFeatureFlagState;
    const bool guest_angle_enabled = feature_flags.IsEnabled(S::GUEST_ANGLE);
    return {
        .guest_angle_enabled = guest_angle_enabled,
        .vulkan_swapchain_enabled = guest_angle_enabled && !opts.no_vulkan_composition,
    };
}

HostGpuDriverEvaluation EvaluateHostVulkanDriver(const VulkanGpuDeviceInfo& gpu,
                                                 std::string_view avd_name,
                                                 ::android::base::OsType os_type,
                                                 const HostVulkanDriverEvalOptions& eval_opts) {
    constexpr uint32_t kMinNvidiaDriverMajor = 553U;
    constexpr uint32_t kMinNvidiaDriverMinor = 35U;
    constexpr uint32_t kMinWinAmdVkMinor = 3U;
    constexpr uint32_t kMinWinIntelVkMinor = 3U;
    constexpr uint32_t kMinWinIntelVkPatch = 240U;
    constexpr std::string_view kLinuxUnsupportedVanGogh = "AMD Custom GPU 0405 (RADV VANGOGH)";

    const auto& props = gpu.properties;
    const std::string_view raw_name = gpu.DeviceName();
    const GpuVendor vendor = DetectGpuVendor(props);

    HostGpuDriverEvaluation eval;
    eval.formatted_device_name = std::string(raw_name);
    if (props.vendorID == kVendorNvidia &&
        !absl::StartsWithIgnoreCase(eval.formatted_device_name, "NVIDIA")) {
        eval.formatted_device_name = absl::StrCat("NVIDIA ", eval.formatted_device_name);
    } else if (props.vendorID == kVendorIntel &&
               !absl::StartsWithIgnoreCase(eval.formatted_device_name, "Intel")) {
        eval.formatted_device_name = absl::StrCat("Intel ", eval.formatted_device_name);
    } else if (props.vendorID == kVendorAmd &&
               !absl::StartsWithIgnoreCase(eval.formatted_device_name, "AMD")) {
        eval.formatted_device_name = absl::StrCat("AMD ", eval.formatted_device_name);
    }

    eval.is_nvidia = (vendor == GpuVendor::kNvidia);
    eval.is_intel = (vendor == GpuVendor::kIntel);
    eval.is_amd = (vendor == GpuVendor::kAmd);

    uint32_t drv_major = VK_API_VERSION_MAJOR(props.driverVersion);
    uint32_t drv_minor = VK_API_VERSION_MINOR(props.driverVersion);
    uint32_t drv_patch = VK_API_VERSION_PATCH(props.driverVersion);
    if (eval.is_nvidia) {
        drv_major = (props.driverVersion >> 22) & 0x3ffU;
        drv_minor = (props.driverVersion >> 14) & 0xffU;
        drv_patch = (props.driverVersion >> 6) & 0xffU;
    }
    eval.formatted_driver_version = absl::StrFormat("%u.%u.%u", drv_major, drv_minor, drv_patch);

    const uint32_t api_major = VK_API_VERSION_MAJOR(props.apiVersion);
    const uint32_t api_minor = VK_API_VERSION_MINOR(props.apiVersion);
    const uint32_t api_patch = VK_API_VERSION_PATCH(props.apiVersion);
    eval.formatted_api_version = absl::StrFormat("%u.%u.%u", api_major, api_minor, api_patch);

    if (!eval_opts.guest_angle_enabled) {
        return eval;
    }

    if (!gpu.has_external_memory) {
        eval.status = HostGpuDriverStatus::kMissingExternalMemory;
        eval.metrics_details = "VulkanFail";
        eval.user_message = absl::StrFormat(
                "GPU driver is not supported to run avd: `%s`. Missing Vulkan external memory "
                "extensions.",
                avd_name);
        return eval;
    }

    if (eval_opts.vulkan_swapchain_enabled && !gpu.has_swapchain) {
        eval.status = HostGpuDriverStatus::kMissingSwapchain;
        eval.metrics_details = "VulkanFail";
        eval.user_message = absl::StrFormat(
                "GPU driver is not supported to run avd: `%s`. Missing capabilities to support "
                "VulkanNativeSwapchain feature.",
                avd_name);
        return eval;
    }

    if (eval_opts.guest_angle_enabled && !gpu.has_sampler_ycbcr_conversion) {
        eval.status = HostGpuDriverStatus::kMissingYcbcrConversion;
        eval.metrics_details = "VulkanFail";
        eval.user_message = absl::StrFormat(
                "GPU driver is not supported to run avd: `%s`. Missing capabilities to support "
                "YCbCr content.",
                avd_name);
        return eval;
    }

    uint32_t min_drv_major = 0;
    uint32_t min_drv_minor = 0;
    constexpr uint32_t kMinVkMajor = 1U;
    uint32_t min_vk_minor = 0;
    uint32_t min_vk_patch = 0;
    bool unsupported_driver = false;

    if (eval.is_nvidia) {
        min_drv_major = kMinNvidiaDriverMajor;
        min_drv_minor = kMinNvidiaDriverMinor;
    } else if (os_type == ::android::base::OsType::kWindows) {
        if (eval.is_amd) {
            min_vk_minor = kMinWinAmdVkMinor;
        } else if (eval.is_intel) {
            min_vk_minor = kMinWinIntelVkMinor;
            min_vk_patch = kMinWinIntelVkPatch;
        }
    } else if (os_type == ::android::base::OsType::kLinux) {
        if (eval.is_amd && eval.formatted_device_name == kLinuxUnsupportedVanGogh) {
            unsupported_driver = true;
        }
    }

    if (std::tie(api_major, api_minor, api_patch) <
        std::tie(kMinVkMajor, min_vk_minor, min_vk_patch)) {
        unsupported_driver = true;
    }
    if (std::tie(drv_major, drv_minor) < std::tie(min_drv_major, min_drv_minor)) {
        unsupported_driver = true;
    }

    if (unsupported_driver) {
        eval.status = HostGpuDriverStatus::kUnsupportedDriverOrApi;
        eval.metrics_details =
                absl::StrFormat("GPU:%s, API: %s Driver: %s", eval.formatted_device_name,
                                eval.formatted_api_version, eval.formatted_driver_version);
        eval.user_message = absl::StrFormat(
                "GPU driver is not supported to run avd: `%s`. Your `%s` GPU has Vulkan API "
                "version `%s`, driver version `%s` and is not supported for Vulkan.",
                avd_name, eval.formatted_device_name, eval.formatted_api_version,
                eval.formatted_driver_version);
        if (min_vk_minor != 0) {
            absl::StrAppendFormat(&eval.user_message,
                                  " Minimum Vulkan API version required: `%u.%u.%u`.", kMinVkMajor,
                                  min_vk_minor, min_vk_patch);
        }
        if (min_drv_major != 0) {
            absl::StrAppendFormat(&eval.user_message,
                                  " Minimum driver version required: `%u.%u.0`.", min_drv_major,
                                  min_drv_minor);
        }
    }

    return eval;
}

std::optional<VulkanGpuDeviceInfo> SelectVulkanGpuDevice(
        std::span<const VulkanGpuDeviceInfo> devices) {
    const std::optional<size_t> index = SelectVulkanGpuDeviceIndex(devices);
    if (!index.has_value()) {
        return std::nullopt;
    }
    return devices[*index];
}

GpuSelection SelectGpu(const ::android::goldfish::Avd& avd, const AndroidOptions& opts,
                       const ::android::goldfish::FeatureFlags& feature_flags,
                       std::vector<VulkanGpuDeviceInfo> host_gpus,
                       std::optional<VulkanGpuDeviceInfo> probed_host_gpu) {
    const RequestedGpuMode requested_mode =
            ResolveRequestedGpuMode(CliGpuMode(opts), avd.Hw().hw_gpu_mode, feature_flags);
    std::string chosen_gpu_mode(RequestedGpuModeToString(requested_mode));

    // XR AVDs always target hardware rendering; startup compatibility checks
    // report any missing GPU capabilities or VRAM directly to the user.
    bool use_host_gpu = false;
    switch (requested_mode) {
    case RequestedGpuMode::kHost:
        use_host_gpu = true;
        break;
    case RequestedGpuMode::kAuto:
        use_host_gpu = (avd.GetDeviceType() == ::android::goldfish::DeviceType::kXr) ||
                       !IsHostGpuDenyListed(host_gpus, probed_host_gpu);
        break;
    case RequestedGpuMode::kSoftware:
        use_host_gpu = false;
        break;
    }
    if (use_host_gpu && !UsesVirtioGpu(avd, feature_flags)) {
        // The legacy goldfish_pipe path cannot drive the host GPU yet; every
        // software mode on this emulator resolves to lavapipe (SwiftShader is
        // being removed, b/570473107), so fall back to it instead of silently
        // picking a different renderer than the one that was asked for.
        LOG(WARNING) << "Host GPU rendering is not available below API "
                     << ::android::goldfish::kVirtioReadyApiLevel << " without Minigbm yet (this "
                     << "AVD is API " << avd.ApiLevel() << "); requested GPU mode '"
                     << chosen_gpu_mode << "' falls back to lavapipe.";
        use_host_gpu = false;
    }

    std::string chosen_emu_renderer;
    std::string chosen_vulkan_icd;
    std::optional<VulkanGpuDeviceInfo> selected_gpu;
    if (use_host_gpu) {
        chosen_emu_renderer = "host";
        chosen_vulkan_icd = std::string(GetHostVulkanIcd());
        selected_gpu = probed_host_gpu;
    } else {
        // Use lavapipe for software or invalid modes.
        chosen_emu_renderer = "lavapipe";
        chosen_vulkan_icd = "lavapipe";
    }

    return {
        .chosen_gpu_mode = std::move(chosen_gpu_mode),
        .emu_renderer = std::move(chosen_emu_renderer),
        .vulkan_icd = std::move(chosen_vulkan_icd),
        .host_gpus = std::move(host_gpus),
        .selected_gpu = std::move(selected_gpu),
        .probed_host_gpu = std::move(probed_host_gpu),
    };
}

namespace {

// Vendor-specific workarounds for the selected physical host GPU in host rendering mode.
void ApplyVendorVulkanMemoryWorkarounds(const GpuSelection& selection,
                                        ::android::goldfish::FeatureFlags& feature_flags) {
    if (selection.emu_renderer != "host" || !selection.selected_gpu.has_value()) {
        return;
    }

    using S = android_studio::EmulatorFeatureFlagState;
    const GpuVendor vendor = DetectGpuVendor(selection.selected_gpu->properties);

    const auto os_type = System::Get()->GetOsType();
    if (os_type == ::android::base::OsType::kLinux) {
        if (vendor == GpuVendor::kAmd) {
            feature_flags.SetIfNotOverridden(S::VULKAN_ALLOCATE_DEVICE_MEMORY_ONLY, true);
        }
        // b/324086743: Turn on Host memory allocation when using Linux with Intel/AMD.
        if (vendor == GpuVendor::kIntel || vendor == GpuVendor::kAmd) {
            feature_flags.SetIfNotOverridden(S::VULKAN_ALLOCATE_HOST_MEMORY, true);
        }
    } else if (os_type == ::android::base::OsType::kWindows) {
        if (vendor == GpuVendor::kAmd) {
            feature_flags.SetIfNotOverridden(S::VULKAN_ALLOCATE_DEVICE_MEMORY_ONLY, true);
        }
        // b/382621412: Turn on Host memory allocation when using Windows with NVIDIA and AEHD.
        if (vendor == GpuVendor::kNvidia &&
            ::android::GetCurrentCpuAccelerator() == ::android::CPU_ACCELERATOR_AEHD) {
            feature_flags.SetIfNotOverridden(S::VULKAN_ALLOCATE_HOST_MEMORY, true);
        }
    }
}

}  // namespace

void ApplyVulkanMemoryWorkarounds(const GpuSelection& selection,
                                  const ::android::goldfish::Avd& avd,
                                  ::android::goldfish::FeatureFlags& feature_flags) {
    ApplyVendorVulkanMemoryWorkarounds(selection, feature_flags);

    using S = android_studio::EmulatorFeatureFlagState;
    if (!feature_flags.IsEnabled(S::VULKAN_ALLOCATE_HOST_MEMORY) &&
        NeedsVulkanAllocateHostMemoryForAlignment(selection, avd, feature_flags)) {
        feature_flags.SetIfNotOverridden(S::VULKAN_ALLOCATE_HOST_MEMORY, true);
        if (feature_flags.IsEnabled(S::VULKAN_ALLOCATE_HOST_MEMORY)) {
            LOG(INFO) << "Enabling VulkanAllocateHostMemory to keep host visible memory page "
                         "aligned with the '"
                      << selection.emu_renderer << "' renderer.";
        }
    }
}

bool NeedsVulkanAllocateHostMemoryForAlignment(
        const GpuSelection& selection, const ::android::goldfish::Avd& avd,
        const ::android::goldfish::FeatureFlags& feature_flags) {
    if (System::Get()->GetOsType() != ::android::base::OsType::kWindows) {
        // TODO: optimize host visible allocations on the guest side to avoid getting
        // out of memory cases with lavapipe on other platforms.
        return false;
    }
    // The legacy goldfish_pipe path runs gfxstream with VirtioGpuNext disabled: host visible
    // memory is not mapped into the guest as virtio-gpu blobs there.
    if (!UsesVirtioGpu(avd, feature_flags)) {
        return false;
    }
    const bool is_hardware_gpu =
            selection.emu_renderer == "host" && selection.selected_gpu.has_value() &&
            selection.selected_gpu->properties.deviceType != VK_PHYSICAL_DEVICE_TYPE_CPU;
    return !is_hardware_gpu;
}

}  // namespace goldfish::gpu
