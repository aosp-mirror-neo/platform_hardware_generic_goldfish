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

/// High-level GPU mode requested before capability checks and legacy-API fallbacks.
enum class RequestedGpuMode : uint8_t {
    /// Auto-select host GPU or software rendering based on capabilities and denylists.
    kAuto = 0,
    /// Explicitly request host GPU rendering.
    kHost,
    /// Explicitly request software rendering.
    kSoftware,
};

struct GpuSelection {
    // Effective GPU mode after CLI, AVD config, and ForceGpu* feature flags
    // ("auto", "host", or "software").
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

/// Returns the `-gpu` CLI option as a `std::string_view`, or empty if unset.
inline std::string_view CliGpuMode(const AndroidOptions& opts) noexcept {
    return opts.gpu != nullptr ? std::string_view(opts.gpu) : std::string_view();
}

/// Parses a `-gpu` CLI or `hw.gpu.mode` AVD config string into a typed mode,
/// returning `std::nullopt` for unrecognized non-empty strings.
/// Supported modes: "auto" (or empty), "host", "software", "lavapipe", plus
/// legacy software aliases ("swiftshader", "swiftshader_indirect", "swangle",
/// "swangle_indirect", "guest", "off").
std::optional<RequestedGpuMode> ParseGpuMode(std::string_view gpu_mode);

/// Resolves the effective requested GPU mode with explicit precedence:
/// 1. Explicit non-auto CLI `-gpu <mode>` (`host`, `software`, or legacy aliases)
/// 2. Active `ForceGpuSoftware` / `ForceGpuHost` feature flag (reconciled by
///    ApplyCliGpuModeOverrides() so at most one is enabled)
/// 3. Explicit CLI `-gpu auto` (overrides AVD `hw.gpu.mode` while respecting
///    `ForceGpu*` feature flags)
/// 4. AVD config `hw.gpu.mode`
/// 5. Default `kAuto`
///
/// Logs a warning and falls back to `kAuto` on an unrecognized `avd_gpu_mode`;
/// unknown `cli_gpu_mode` values are logged once by ApplyCliGpuModeOverrides()
/// so Prelaunch does not double-warn.
RequestedGpuMode ResolveRequestedGpuMode(std::string_view cli_gpu_mode,
                                         std::string_view avd_gpu_mode,
                                         const ::android::goldfish::FeatureFlags& feature_flags);

/// Applies explicit non-auto CLI `-gpu <mode>` overrides to
/// `ForceGpuHost`/`ForceGpuSoftware` in `feature_flags` (for Clearcut telemetry
/// and to clear conflicting GPU flags) and reconciles any simultaneous
/// `ForceGpuHost` + `ForceGpuSoftware` flags so at most one remains enabled.
/// Explicit `-gpu auto` preserves server patterns and explicit `ForceGpu*`
/// overrides (only reconciling conflicts if both are enabled).
/// Logs a warning once and falls back to `kAuto` if `cli_gpu_mode` is
/// unrecognized.
/// Call once after host and GPU server feature patterns have been applied.
void ApplyCliGpuModeOverrides(std::string_view cli_gpu_mode,
                              ::android::goldfish::FeatureFlags& feature_flags);

/// Defaults `VulkanSnapshots` on when `Minigbm` is enabled (unless explicitly
/// overridden). Call once after host and GPU server feature patterns have been
/// applied.
void ApplyMinigbmVulkanSnapshotsDefault(::android::goldfish::FeatureFlags& feature_flags);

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
