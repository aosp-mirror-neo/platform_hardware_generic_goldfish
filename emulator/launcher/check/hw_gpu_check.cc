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

#include <cstdint>
#include <string>
#include <vector>

#include "absl/strings/str_format.h"

#include "android/base/system.h"
#include "android/goldfish/device_type.h"
#include "emulator/launcher/check/checks_internal.h"
#include "emulator/launcher/gpu_selection.h"
#include "goldfish/storage/storage_capacity.h"

namespace android::goldfish::internal {

std::vector<CompatibilityIssue> CheckHardwareGpu(const CompatibilityContext& ctx) {
    auto* sys = android::base::System::Get();
    const std::string avd_name = ctx.avd.Name();

    if (sys->EnvGet("ANDROID_EMU_SKIP_GPU_CHECKS") == "1") {
        return {{
            .severity = CompatibilitySeverity::kWarning,
            .check = android_studio::EmulatorCompatibilityInfo::
                    AVD_COMPATIBILITY_CHECK_GPU_CHECK_SKIP,
            .user_message = "GPU compatibility checks are disabled",
            .metrics_details = "GpuSkip",
        }};
    }

    const bool is_xr = (ctx.avd.GetDeviceType() == DeviceType::kXr);
    const bool hw_gpu_requested = is_xr || (ctx.selected_renderer == "host");
    if (!hw_gpu_requested) {
        return {};
    }

    if (is_xr && ctx.selected_renderer != "host") {
        return {{
            .severity = CompatibilitySeverity::kError,
            .check = android_studio::EmulatorCompatibilityInfo::
                    AVD_COMPATIBILITY_CHECK_GPU_CHECK_DISABLED,
            .user_message = absl::StrFormat(
                    "Hardware GPU acceleration (-gpu host) is required to run XR avd: `%s`",
                    avd_name),
            .metrics_details = absl::StrFormat("Renderer: %s", ctx.selected_renderer),
        }};
    }

    const auto os_type = sys->GetOsType();
    if (os_type == android::base::OsType::kMac) {
        if (is_xr && !ctx.host.is_apple_silicon) {
            return {{
                .severity = CompatibilitySeverity::kError,
                .check = android_studio::EmulatorCompatibilityInfo::
                        AVD_COMPATIBILITY_CHECK_SYSTEM_CORE,
                .user_message = absl::StrFormat(
                        "`%s` is not supported to run on Mac with Intel processors", avd_name),
                .metrics_details = "MacIntel on Xr",
            }};
        }
        return {};
    }

    const ::goldfish::gpu::HostVulkanDriverEvalOptions eval_opts =
            ::goldfish::gpu::MakeHostVulkanDriverEvalOptions(ctx.opts, ctx.feature_flags);
    if (!eval_opts.guest_angle_enabled) {
        return {};
    }

    if (!ctx.active_host_gpu.has_value()) {
        return {{
            .severity = CompatibilitySeverity::kError,
            .check = android_studio::EmulatorCompatibilityInfo::
                    AVD_COMPATIBILITY_CHECK_GPU_CHECK_NO_VULKAN,
            .user_message =
                    "Could not detect GPU for Vulkan compatibility checks. Please try updating "
                    "your GPU Drivers",
            .metrics_details = "VulkanFail",
        }};
    }

    const ::goldfish::gpu::HostGpuDriverEvaluation eval = ::goldfish::gpu::EvaluateHostVulkanDriver(
            *ctx.active_host_gpu, avd_name, os_type, eval_opts);
    if (eval.status != ::goldfish::gpu::HostGpuDriverStatus::kSupported) {
        return {{
            .severity = CompatibilitySeverity::kError,
            .check = android_studio::EmulatorCompatibilityInfo::
                    AVD_COMPATIBILITY_CHECK_GPU_CHECK_UNSUPPORTED_VULKAN_VERSION,
            .user_message = eval.user_message,
            .metrics_details = eval.metrics_details,
        }};
    }

    std::vector<CompatibilityIssue> issues;
    using ::android::base::operator""_MiB;
    const uint64_t bytes_per_mib = (1_MiB).Bytes();

    if (is_xr) {
        // Note: 2000/4000/8000 MiB thresholds and "MB" wording intentionally match legacy
        // emu-main-dev XR GPU checks.
        const uint64_t device_mem_mib =
                ctx.active_host_gpu->device_local_memory_bytes / bytes_per_mib;
        const uint64_t min_gpu_mem_mib = eval.is_amd ? 4000ULL : 2000ULL;
        const uint64_t suggested_gpu_mem_mib = eval.is_amd ? 8000ULL : 4000ULL;

        if (device_mem_mib < min_gpu_mem_mib) {
            return {{
                .severity = CompatibilitySeverity::kError,
                .check = android_studio::EmulatorCompatibilityInfo::
                        AVD_COMPATIBILITY_CHECK_GPU_CHECK_INSUFFICIENT_MEMORY,
                .user_message = absl::StrFormat(
                        "Not enough GPU memory available to run avd: `%s`. Available: %u MB, "
                        "minimum required: %u MB",
                        avd_name, device_mem_mib, min_gpu_mem_mib),
                .metrics_details = absl::StrFormat("GPU:%s, deviceMemMiB: %u",
                                                   eval.formatted_device_name, device_mem_mib),
            }};
        }

        if (device_mem_mib < suggested_gpu_mem_mib) {
            issues.push_back({
                .severity = CompatibilitySeverity::kWarning,
                .check = android_studio::EmulatorCompatibilityInfo::
                        AVD_COMPATIBILITY_CHECK_GPU_CHECK_INSUFFICIENT_MEMORY,
                .user_message = absl::StrFormat(
                        "GPU memory available (%u MB) to run avd: `%s` is below the suggested "
                        "level (%u MB)",
                        device_mem_mib, avd_name, suggested_gpu_mem_mib),
                .metrics_details = absl::StrFormat("GPU:%s, deviceMemMiB: %u",
                                                   eval.formatted_device_name, device_mem_mib),
            });
        }

        if (!(eval.is_amd || eval.is_nvidia)) {
            issues.push_back({
                .severity = CompatibilitySeverity::kWarning,
                .check = android_studio::EmulatorCompatibilityInfo::
                        AVD_COMPATIBILITY_CHECK_GPU_CHECK_UNSUPPORTED_VULKAN_VERSION,
                .user_message = absl::StrFormat(
                        "GPU vendor `%s` is not fully supported yet to run avd: `%s`. You may "
                        "experience crashes or poor performance",
                        eval.formatted_device_name, avd_name),
                .metrics_details =
                        absl::StrFormat("GPU:%s, API: %s Driver: %s", eval.formatted_device_name,
                                        eval.formatted_api_version, eval.formatted_driver_version),
            });
        }
    }

    const uint32_t max_allocs = ctx.active_host_gpu->properties.limits.maxMemoryAllocationCount;
    const uint32_t suggested_allocs = is_xr ? (eval.is_amd ? 8192U : 4096U) : 4096U;
    if (max_allocs < suggested_allocs) {
        issues.push_back({
            .severity = CompatibilitySeverity::kWarning,
            .check = android_studio::EmulatorCompatibilityInfo::
                    AVD_COMPATIBILITY_CHECK_GPU_CHECK_INSUFFICIENT_MEMORY,
            .user_message = absl::StrFormat(
                    "GPU `%s` does not support the memory properties required to run avd: `%s`. "
                    "Available allocations: %u, suggested: %u",
                    eval.formatted_device_name, avd_name, max_allocs, suggested_allocs),
            .metrics_details = absl::StrFormat("GPU:%s, driver:%s maxMemoryAllocationCount: %u",
                                               eval.formatted_device_name,
                                               eval.formatted_driver_version, max_allocs),
        });
    }

    return issues;
}

}  // namespace android::goldfish::internal
