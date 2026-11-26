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

#include "emulator/launcher/launcher_crash_annotations.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

#include "absl/strings/str_cat.h"
#include "absl/strings/str_format.h"
#include "absl/strings/str_join.h"
#include "absl/strings/str_replace.h"

#include "android/base/system.h"
#include "android/cpu/cpu_accelerator.h"
#include "android/crashreport/crash_annotations.h"
#include "android/goldfish/avd.h"
#include "android/goldfish/device_type.h"
#include "android/goldfish/hardware_config.h"
#include "emulator/launcher/gpu_info.h"
#include "emulator/launcher/gpu_selection.h"
#include "emulator/launcher/host_info.h"
#include "goldfish/metrics/studio_config.h"
#include "qemu-version.h"
#include "studio_stats.pb.h"
#include "vulkan/vulkan.h"

namespace android::goldfish {
namespace {

std::string_view NormalizeGpuModeForCrashAnnotation(std::string_view raw_mode) {
    if (raw_mode.empty()) {
        return "auto";
    }
    if (::goldfish::gpu::ParseGpuMode(raw_mode).has_value()) {
        return raw_mode;
    }
    // Legacy modes no longer accepted by ParseGpuMode() but still safe to log unredacted.
    constexpr std::array<std::string_view, 6> kLegacyKnownGpuModes = {
        "auto-no-window", "on", "mesa", "vulkan", "angle", "angle_indirect",
    };
    if (std::ranges::find(kLegacyKnownGpuModes, raw_mode) != kLegacyKnownGpuModes.end()) {
        return raw_mode;
    }
    return "custom";
}

std::string BuildHostEnvSummary() {
    const HostInfo host_info = QueryHostInfo();
    const int virt = host_info.virt_support ? 1 : 0;
    const int vm = host_info.running_in_vm ? 1 : 0;
    const int ci = IsRunningInCi() ? 1 : 0;
    const int container = IsRunningInContainer() ? 1 : 0;
    const int cli = IsAndroidCliDefined() ? 1 : 0;
    const int admin = android::base::System::CurrentProcessHasElevatedPrivileges() ? 1 : 0;
    return absl::StrFormat("virt=%d vm=%d ci=%d container=%d cli=%d admin=%d", virt, vm, ci,
                           container, cli, admin);
}

}  // namespace

void PopulateHostCrashAnnotations(android::crashreport::SessionCrashAnnotations& annotations) {
    annotations.core_version = QEMU_FULL_VERSION;
    annotations.update_channel = std::string(
            FormatUpdateChannelForCrashAnnotation(::goldfish::metrics::studio::GetUpdateChannel()));
    annotations.host_arch = std::string(GetHostCpuArch());
    annotations.cpu_brand = std::string(GetHostCpuBrandName());
    annotations.host_env = BuildHostEnvSummary();
}

void PopulateAvdAndGpuCrashAnnotations(android::crashreport::SessionCrashAnnotations& annotations,
                                       const Avd& avd,
                                       const ::goldfish::gpu::GpuSelection& gpu_selection) {
    annotations.hypervisor = android::CpuAcceleratorToString(android::GetCurrentCpuAccelerator());
    annotations.avd_summary = FormatAvdSummaryForCrashAnnotation(avd);
    annotations.system_image_build = FormatSystemImageBuildForCrashAnnotation(avd);
    annotations.gpu_mode = FormatGpuModeForCrashAnnotation(avd, gpu_selection);
    annotations.vulkan_icd =
            android::crashreport::FormatVulkanIcdForCrashAnnotation(gpu_selection.vulkan_icd);
    if (gpu_selection.selected_gpu.has_value()) {
        annotations.active_vulkan_gpu =
                FormatVulkanGpuForCrashAnnotation(*gpu_selection.selected_gpu);
    } else {
        annotations.active_vulkan_gpu.clear();
    }
    annotations.host_gpus = FormatHostGpusForCrashAnnotation(gpu_selection.host_gpus);
}

std::string_view FormatUpdateChannelForCrashAnnotation(
        ::goldfish::metrics::studio::UpdateChannel channel) {
    using ::goldfish::metrics::studio::UpdateChannel;
    switch (channel) {
    case UpdateChannel::kStable:
        return "stable";
    case UpdateChannel::kBeta:
        return "beta";
    case UpdateChannel::kDev:
        return "dev";
    case UpdateChannel::kCanary:
        return "canary";
    case UpdateChannel::kUnknown:
        return "unknown";
    }
    return "unknown";
}

std::string_view FormatDeviceTypeForCrashAnnotation(DeviceType type) {
    switch (type) {
        using enum DeviceType;
    case kPhone:
        return "phone";
    case kTv:
        return "tv";
    case kWear:
        return "wear";
    case kAndroidAuto:
        return "automotive";
    case kDesktop:
        return "desktop";
    case kXr:
        return "xr";
    case kGlasses:
        return "glasses";
    case kUnknown:
        return "unknown";
    }
    return "unknown";
}

std::string FormatAvdSummaryForCrashAnnotation(const Avd& avd) {
    const HardwareConfig& hw = avd.Hw();
    std::string device_name = "unknown";
    if (!hw.hw_device_name.empty()) {
        if (IsKnownEmulatorDeviceName(hw.hw_device_name)) {
            device_name = absl::StrReplaceAll(hw.hw_device_name, {{" ", "_"}});
        } else {
            device_name = "custom";
        }
    }
    const std::string_view image_kind =
            android_studio::EmulatorAvdInfo::EmulatorAvdImageKind_Name(avd.ImageKind());
    std::string summary = absl::StrFormat(
            "api=%d abi=%s arch=%s type=%s device=%s", avd.ApiLevel(), avd.Abi(), hw.hw_cpu_arch,
            FormatDeviceTypeForCrashAnnotation(avd.GetDeviceType()), device_name);
    if (!image_kind.empty()) {
        absl::StrAppendFormat(&summary, " image=%s", image_kind);
    }
    return summary;
}

std::string FormatSystemImageBuildForCrashAnnotation(const Avd& avd) {
    return absl::StrFormat("sdk=%s build_id=%s flavor=%s fingerprint=%s", avd.BuildSdk(),
                           avd.BuildId(), avd.BuildFlavor(), avd.BuildFingerprint());
}

std::string FormatGpuModeForCrashAnnotation(const Avd& avd,
                                            const ::goldfish::gpu::GpuSelection& gpu_selection) {
    const HardwareConfig& hw = avd.Hw();
    const std::string_view raw_mode = !gpu_selection.chosen_gpu_mode.empty()
                                              ? std::string_view(gpu_selection.chosen_gpu_mode)
                                              : std::string_view(hw.hw_gpu_mode);
    const std::string_view mode = NormalizeGpuModeForCrashAnnotation(raw_mode);
    if (!gpu_selection.emu_renderer.empty()) {
        return absl::StrFormat("%s (renderer=%s enabled=%s)", mode, gpu_selection.emu_renderer,
                               hw.hw_gpu_enabled ? "true" : "false");
    }
    return absl::StrFormat("%s (enabled=%s)", mode, hw.hw_gpu_enabled ? "true" : "false");
}

std::string FormatVulkanGpuForCrashAnnotation(const ::goldfish::gpu::VulkanGpuDeviceInfo& gpu) {
    const auto& props = gpu.properties;
    const std::string_view device_name = gpu.DeviceName();
    const uint64_t vram_mb = gpu.device_local_memory_bytes / (1024ULL * 1024ULL);
    return absl::StrFormat(
            "%s (vendor=0x%04x device=0x%04x type=%d driver=0x%x api=%u.%u.%u "
            "vram_mb=%llu)",
            device_name, props.vendorID, props.deviceID, static_cast<int>(props.deviceType),
            props.driverVersion, VK_API_VERSION_MAJOR(props.apiVersion),
            VK_API_VERSION_MINOR(props.apiVersion), VK_API_VERSION_PATCH(props.apiVersion),
            static_cast<unsigned long long>(vram_mb));
}

std::string FormatHostGpusForCrashAnnotation(
        std::span<const ::goldfish::gpu::VulkanGpuDeviceInfo> host_gpus) {
    return absl::StrJoin(host_gpus, "\n",
                         [](std::string* out, const ::goldfish::gpu::VulkanGpuDeviceInfo& gpu) {
                             absl::StrAppend(out, FormatVulkanGpuForCrashAnnotation(gpu));
                         });
}

}  // namespace android::goldfish
