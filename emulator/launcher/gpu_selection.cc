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
#include "goldfish/storage/storage_capacity.h"
#include "vulkan/vulkan.h"

namespace goldfish::gpu {
namespace {

using ::android::base::operator""_MiB;
using ::android::base::StorageCapacity;
using ::android::base::System;

constexpr uint32_t kVendorNvidia = 0x10deU;
constexpr uint32_t kVendorIntel = 0x8086U;
constexpr uint32_t kVendorAmd = 0x1002U;

struct DecodedVersion {
    uint32_t major = 0U;
    uint32_t minor = 0U;
    uint32_t patch = 0U;
    std::string formatted;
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

std::string FormatDeviceName(const VkPhysicalDeviceProperties& props) {
    std::string name(BoundedCStrView(props.deviceName));
    if (props.vendorID == kVendorNvidia && !absl::StartsWithIgnoreCase(name, "NVIDIA")) {
        return absl::StrCat("NVIDIA ", name);
    }
    if (props.vendorID == kVendorIntel && !absl::StartsWithIgnoreCase(name, "Intel")) {
        return absl::StrCat("Intel ", name);
    }
    if (props.vendorID == kVendorAmd && !absl::StartsWithIgnoreCase(name, "AMD")) {
        return absl::StrCat("AMD ", name);
    }
    return name;
}

DecodedVersion DecodeVulkanVersion(uint32_t packed) {
    const uint32_t major = VK_API_VERSION_MAJOR(packed);
    const uint32_t minor = VK_API_VERSION_MINOR(packed);
    const uint32_t patch = VK_API_VERSION_PATCH(packed);
    return {
        .major = major,
        .minor = minor,
        .patch = patch,
        .formatted = FormatVulkanVersion(packed),
    };
}

DecodedVersion DecodeDriverVersion(uint32_t packed, GpuVendor vendor) {
    if (vendor != GpuVendor::kNvidia) {
        return DecodeVulkanVersion(packed);
    }
    const uint32_t major = (packed >> 22) & 0x3ffU;
    const uint32_t minor = (packed >> 14) & 0xffU;
    const uint32_t patch = (packed >> 6) & 0xffU;
    return {
        .major = major,
        .minor = minor,
        .patch = patch,
        .formatted = absl::StrFormat("%u.%u.%u", major, minor, patch),
    };
}

bool IsSoftwareVulkanDevice(const VulkanGpuDeviceInfo& gpu) {
    return gpu.properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU ||
           absl::StrContainsIgnoreCase(gpu.DeviceName(), "llvmpipe");
}

bool EvaluateGuestAngleCapabilities(const VulkanGpuDeviceInfo& gpu, std::string_view avd_name,
                                    const HostGpuRequirements& requirements,
                                    HostGpuDriverEvaluation& eval) {
    const auto fail_missing = [&](HostGpuDriverStatus status, std::string_view detail) {
        eval.status = status;
        eval.metrics_details = "VulkanFail";
        eval.user_message = absl::StrFormat("GPU driver is not supported to run avd: `%s`. %s",
                                            avd_name, detail);
        return false;
    };

    if (!gpu.has_external_memory) {
        return fail_missing(HostGpuDriverStatus::kMissingExternalMemory,
                            "Missing Vulkan external memory extensions.");
    }
    if (requirements.vulkan_swapchain_enabled && !gpu.has_swapchain) {
        return fail_missing(HostGpuDriverStatus::kMissingSwapchain,
                            "Missing capabilities to support VulkanNativeSwapchain feature.");
    }
    if (!gpu.has_sampler_ycbcr_conversion) {
        return fail_missing(HostGpuDriverStatus::kMissingYcbcrConversion,
                            "Missing capabilities to support YCbCr content.");
    }
    return true;
}

bool EvaluateDriverAndApiFloors(std::string_view avd_name, ::android::base::OsType os_type,
                                const HostGpuRequirements& requirements,
                                const DecodedVersion& api_ver, const DecodedVersion& drv_ver,
                                HostGpuDriverEvaluation& eval) {
    constexpr uint32_t kMinNvidiaDriverMajor = 553U;
    constexpr uint32_t kMinNvidiaDriverMinor = 35U;
    constexpr uint32_t kMinVkMajor = 1U;
    constexpr std::pair<uint32_t, uint32_t> kMinWinAmdVk{3U, 0U};
    constexpr std::pair<uint32_t, uint32_t> kMinWinIntelVk{3U, 240U};
    constexpr std::string_view kLinuxUnsupportedVanGogh = "AMD Custom GPU 0405 (RADV VANGOGH)";

    uint32_t min_drv_major = 0U;
    uint32_t min_drv_minor = 0U;
    std::pair<uint32_t, uint32_t> min_vk{requirements.min_vulkan_minor, 0U};
    bool denylisted_device = false;

    if (requirements.guest_angle_enabled) {
        if (eval.vendor == GpuVendor::kNvidia) {
            min_drv_major = kMinNvidiaDriverMajor;
            min_drv_minor = kMinNvidiaDriverMinor;
        } else if (os_type == ::android::base::OsType::kWindows) {
            if (eval.vendor == GpuVendor::kAmd) {
                min_vk = std::max(min_vk, kMinWinAmdVk);
            } else if (eval.vendor == GpuVendor::kIntel) {
                min_vk = std::max(min_vk, kMinWinIntelVk);
            }
        } else if (os_type == ::android::base::OsType::kLinux) {
            if (eval.vendor == GpuVendor::kAmd &&
                eval.formatted_device_name == kLinuxUnsupportedVanGogh) {
                denylisted_device = true;
            }
        }
    }

    const bool check_api_floor =
            requirements.guest_angle_enabled || requirements.min_vulkan_minor > 0U;
    const bool api_too_old =
            check_api_floor && (std::tie(api_ver.major, api_ver.minor, api_ver.patch) <
                                std::tie(kMinVkMajor, min_vk.first, min_vk.second));
    const bool drv_too_old =
            std::tie(drv_ver.major, drv_ver.minor) < std::tie(min_drv_major, min_drv_minor);

    if (!denylisted_device && !api_too_old && !drv_too_old) {
        return true;
    }

    eval.status = HostGpuDriverStatus::kUnsupportedDriverOrApi;
    eval.metrics_details =
            absl::StrFormat("GPU:%s, API: %s Driver: %s", eval.formatted_device_name,
                            eval.formatted_api_version, eval.formatted_driver_version);
    eval.user_message = absl::StrFormat(
            "GPU driver is not supported to run avd: `%s`. Your `%s` GPU has Vulkan API "
            "version `%s`, driver version `%s` and is not supported for Vulkan.",
            avd_name, eval.formatted_device_name, eval.formatted_api_version,
            eval.formatted_driver_version);
    if (api_too_old) {
        absl::StrAppendFormat(&eval.user_message,
                              " Minimum Vulkan API version required: `%u.%u.%u`.", kMinVkMajor,
                              min_vk.first, min_vk.second);
    }
    if (drv_too_old) {
        absl::StrAppendFormat(&eval.user_message, " Minimum driver version required: `%u.%u.0`.",
                              min_drv_major, min_drv_minor);
    }
    return false;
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

// Whether `avd` uses the virtio-gpu device rather than the legacy goldfish_pipe GPU path.
bool UsesVirtioGpu(const ::android::goldfish::Avd& avd,
                   const ::android::goldfish::FeatureFlags& feature_flags) {
    return ::android::goldfish::UseVirtioGpu(
            avd.ApiLevel(),
            feature_flags.IsEnabled(android_studio::EmulatorFeatureFlagState::MINIGBM));
}

// Evaluates whether the host GPU can be used in `auto` mode. Returns
// `std::nullopt` when host rendering is supported, or a human-readable reason
// and recommendation explaining why software rendering must be used.
std::optional<std::string> AutoModeHostGpuFallbackReason(const GpuSelectionInputs& inputs) {
    if (inputs.avd.DeviceType() == ::android::goldfish::DeviceType::kXr) {
        // XR AVDs always target hardware rendering; startup compatibility checks
        // report any missing GPU capabilities or VRAM directly to the user.
        return std::nullopt;
    }
    const auto os_type = System::Get()->GetOsType();
    if (os_type == ::android::base::OsType::kMac && !inputs.is_apple_silicon) {
        return "Host Vulkan rendering is not supported on Intel Mac. Pass `-gpu software` to "
               "silence this warning.";
    }
    if (!inputs.selected_host_gpu.has_value()) {
        if (!inputs.host_gpus.empty()) {
            return absl::StrFormat(
                    "None of the %zu probed Vulkan GPU(s) expose a graphics queue. Pass `-gpu "
                    "software` to silence this warning.",
                    inputs.host_gpus.size());
        }
        if (os_type == ::android::base::OsType::kMac && GetHostVulkanIcd() == "kosmickrisp") {
            return "Could not detect a Vulkan-capable host GPU via KosmicKrisp (requires "
                   "macOS 26 / Metal 4 or newer). Upgrade macOS or pass `-gpu software` to "
                   "silence this warning.";
        }
        return "Could not detect a Vulkan-capable host GPU. Update your GPU drivers or pass "
               "`-gpu software` to silence this warning.";
    }
    if (ShouldSkipGpuChecks()) {
        return std::nullopt;
    }

    const HostGpuDriverEvaluation eval = EvaluateHostVulkanDriver(
            *inputs.selected_host_gpu, inputs.avd.Name(), os_type,
            HostGpuRequirements::ForAutoMode(inputs.feature_flags,
                                             inputs.vulkan_composition_enabled));
    switch (eval.status) {
    case HostGpuDriverStatus::kSupported:
        return std::nullopt;
    case HostGpuDriverStatus::kSoftwareDevice:
    case HostGpuDriverStatus::kInsufficientMemory:
    case HostGpuDriverStatus::kInsufficientDeviceLimits:
        return absl::StrCat(eval.user_message, " Pass `-gpu software` to silence this warning.");
    case HostGpuDriverStatus::kMissingExternalMemory:
    case HostGpuDriverStatus::kMissingSwapchain:
    case HostGpuDriverStatus::kMissingYcbcrConversion:
    case HostGpuDriverStatus::kUnsupportedDriverOrApi:
        return absl::StrCat(
                eval.user_message,
                " Update your GPU drivers or pass `-gpu software` to silence this warning.");
    }
    return absl::StrCat(eval.user_message, " Pass `-gpu software` to silence this warning.");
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

bool ShouldSkipGpuChecks() {
    return System::Get()->EnvGet("ANDROID_EMU_SKIP_GPU_CHECKS") == "1";
}

::android::goldfish::HostGpuInfo ToHostGpuInfo(const VulkanGpuDeviceInfo& gpu) {
    const auto& props = gpu.properties;
    const std::string_view device_name = gpu.DeviceName();
    return ::android::goldfish::HostGpuInfo{
        .make = absl::StrFormat("0x%04x", props.vendorID),
        .model = std::string(device_name),
        .device_id = absl::StrFormat("0x%04x", props.deviceID),
        .revision_id = absl::StrFormat("0x%x", props.driverVersion),
        .version = FormatVulkanVersion(props.apiVersion),
        .renderer = std::string(device_name),
    };
}

HostGpuRequirements HostGpuRequirements::ForExplicitHostMode(
        const ::android::goldfish::FeatureFlags& feature_flags, bool vulkan_composition_enabled) {
    using S = android_studio::EmulatorFeatureFlagState;
    const bool guest_angle_enabled = feature_flags.IsEnabled(S::GUEST_ANGLE);
    return {
        .guest_angle_enabled = guest_angle_enabled,
        .vulkan_swapchain_enabled = guest_angle_enabled && vulkan_composition_enabled,
    };
}

HostGpuRequirements HostGpuRequirements::ForAutoMode(
        const ::android::goldfish::FeatureFlags& feature_flags, bool vulkan_composition_enabled) {
    HostGpuRequirements requirements =
            ForExplicitHostMode(feature_flags, vulkan_composition_enabled);
    requirements.reject_software_device = true;
    // Require Vulkan 1.3 from the host GPU in auto mode because gfxstream clamps the guest's
    // Vulkan version to the host device's (VkEmulation::applyApiVersionLimits).
    requirements.min_vulkan_minor = 3U;
    // Require 2 GB of device-local memory (2000 MiB to leave margin for memory reserved by
    // the driver) for all AVDs in auto mode, not only XR AVDs.
    requirements.min_device_local_memory = 2000_MiB;
    // gfxstream forwards the host device limits to the guest, which needs the Vulkan core
    // minimums required by the Android Baseline profile. Guest color buffers are display-sized
    // 2D images rejected by VkDecoderGlobalState above maxImageDimension2D and rendered into by
    // CompositorVk as framebuffers.
    requirements.min_image_dimension_2d = 4096U;
    requirements.min_framebuffer_width = 4096U;
    requirements.min_framebuffer_height = 4096U;
    requirements.min_memory_allocation_count = 4096U;
    return requirements;
}

HostGpuDriverEvaluation EvaluateHostVulkanDriver(const VulkanGpuDeviceInfo& gpu,
                                                 std::string_view avd_name,
                                                 ::android::base::OsType os_type,
                                                 const HostGpuRequirements& requirements) {
    const auto& props = gpu.properties;
    const GpuVendor vendor = DetectGpuVendor(props);
    const DecodedVersion drv_ver = DecodeDriverVersion(props.driverVersion, vendor);
    const DecodedVersion api_ver = DecodeVulkanVersion(props.apiVersion);

    HostGpuDriverEvaluation eval{
        .vendor = vendor,
        .formatted_device_name = FormatDeviceName(props),
        .formatted_driver_version = drv_ver.formatted,
        .formatted_api_version = api_ver.formatted,
    };

    if (requirements.reject_software_device && IsSoftwareVulkanDevice(gpu)) {
        eval.status = HostGpuDriverStatus::kSoftwareDevice;
        eval.user_message = absl::StrFormat("Host Vulkan device `%s` is a software rasterizer.",
                                            eval.formatted_device_name);
        eval.metrics_details = "VulkanFail";
        return eval;
    }

    if (requirements.guest_angle_enabled &&
        !EvaluateGuestAngleCapabilities(gpu, avd_name, requirements, eval)) {
        return eval;
    }

    if (!EvaluateDriverAndApiFloors(avd_name, os_type, requirements, api_ver, drv_ver, eval)) {
        return eval;
    }

    if (requirements.min_device_local_memory.Bytes() > 0ULL &&
        StorageCapacity(gpu.device_local_memory_bytes) < requirements.min_device_local_memory) {
        const uint64_t actual_mib = gpu.DeviceLocalMemoryMiB();
        const uint64_t min_mib = requirements.min_device_local_memory.Align(1_MiB).MiB();
        eval.status = HostGpuDriverStatus::kInsufficientMemory;
        eval.metrics_details =
                absl::StrFormat("GPU:%s, deviceMemMiB: %u", eval.formatted_device_name, actual_mib);
        eval.user_message = absl::StrFormat(
                "Host GPU `%s` has %u MiB of device-local memory; at least %u MiB is required.",
                eval.formatted_device_name, actual_mib, min_mib);
        return eval;
    }

    struct LimitCheck {
        std::string_view name;
        uint32_t actual;
        uint32_t min_required;
    };
    const std::array<LimitCheck, 4> limit_checks = {{
        {"maxImageDimension2D", props.limits.maxImageDimension2D,
         requirements.min_image_dimension_2d},
        {"maxFramebufferWidth", props.limits.maxFramebufferWidth,
         requirements.min_framebuffer_width},
        {"maxFramebufferHeight", props.limits.maxFramebufferHeight,
         requirements.min_framebuffer_height},
        {"maxMemoryAllocationCount", props.limits.maxMemoryAllocationCount,
         requirements.min_memory_allocation_count},
    }};
    for (const LimitCheck& check : limit_checks) {
        if (check.min_required > 0U && check.actual < check.min_required) {
            eval.status = HostGpuDriverStatus::kInsufficientDeviceLimits;
            eval.metrics_details = absl::StrFormat("GPU:%s, %s: %u", eval.formatted_device_name,
                                                   check.name, check.actual);
            eval.user_message = absl::StrFormat(
                    "Host GPU `%s` reports %s = %u; at least %u is required.",
                    eval.formatted_device_name, check.name, check.actual, check.min_required);
            return eval;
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

GpuSelection SelectGpu(GpuSelectionInputs inputs) {
    const RequestedGpuMode requested_mode = ResolveRequestedGpuMode(
            inputs.cli_gpu_mode, inputs.avd.Hw().hw_gpu_mode, inputs.feature_flags);
    std::string requested_gpu_mode(RequestedGpuModeToString(requested_mode));

    bool use_host_gpu = false;
    const bool uses_virtio_gpu = UsesVirtioGpu(inputs.avd, inputs.feature_flags);
    switch (requested_mode) {
    case RequestedGpuMode::kHost:
        use_host_gpu = true;
        break;
    case RequestedGpuMode::kAuto:
        if (!uses_virtio_gpu) {
            LOG(WARNING) << "Host GPU rendering is not enabled in auto mode below API "
                         << ::android::goldfish::kVirtioReadyApiLevel
                         << " without Minigbm yet (this AVD is API " << inputs.avd.ApiLevel()
                         << "); falling back to software rendering. Pass `-gpu software` to "
                            "silence this warning.";
            use_host_gpu = false;
        } else if (std::optional<std::string> fallback_reason =
                           AutoModeHostGpuFallbackReason(inputs);
                   fallback_reason.has_value()) {
            LOG(WARNING) << "Falling back to software rendering: " << *fallback_reason;
            use_host_gpu = false;
        } else {
            use_host_gpu = true;
        }
        break;
    case RequestedGpuMode::kSoftware:
        use_host_gpu = false;
        break;
    }

    std::optional<VulkanGpuDeviceInfo> active_vulkan_gpu =
            use_host_gpu ? inputs.selected_host_gpu : std::nullopt;
    return {
        .requested_gpu_mode = std::move(requested_gpu_mode),
        .emu_renderer = use_host_gpu ? "host" : "lavapipe",
        .vulkan_icd = use_host_gpu ? std::string(GetHostVulkanIcd()) : "lavapipe",
        .host_gpus = std::move(inputs.host_gpus),
        .selected_host_gpu = std::move(inputs.selected_host_gpu),
        .active_vulkan_gpu = std::move(active_vulkan_gpu),
    };
}

namespace {

// Vendor-specific workarounds for the selected physical host GPU in host rendering mode.
void ApplyVendorVulkanMemoryWorkarounds(const GpuSelection& selection,
                                        ::android::goldfish::FeatureFlags& feature_flags) {
    if (!selection.UsesHostGpu() || !selection.selected_host_gpu.has_value()) {
        return;
    }

    using S = android_studio::EmulatorFeatureFlagState;
    const GpuVendor vendor = DetectGpuVendor(selection.selected_host_gpu->properties);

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
    const bool is_hardware_gpu = selection.UsesHostGpu() &&
                                 selection.selected_host_gpu.has_value() &&
                                 !IsSoftwareVulkanDevice(*selection.selected_host_gpu);
    return !is_hardware_gpu;
}

}  // namespace goldfish::gpu
