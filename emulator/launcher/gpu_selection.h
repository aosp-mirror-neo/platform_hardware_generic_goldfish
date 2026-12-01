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
#include "android/goldfish/avd.h"
#include "android/goldfish/feature_flags.h"
#include "emulator/launcher/gpu_info.h"
#include "goldfish/storage/storage_capacity.h"

namespace goldfish::gpu {

/// Recognized host GPU vendor categories used for driver policy and workarounds.
enum class GpuVendor : uint8_t {
    kUnknown = 0,
    kNvidia,
    kIntel,
    kAmd,
};

/// Result status from EvaluateHostVulkanDriver().
enum class HostGpuDriverStatus : uint8_t {
    /// Device satisfies all requested Vulkan driver and hardware requirements.
    kSupported = 0,
    /// Device is a software rasterizer (CPU deviceType or llvmpipe) rejected by policy.
    kSoftwareDevice,
    /// Missing required Vulkan external memory extensions.
    kMissingExternalMemory,
    /// Missing Vulkan swapchain capability while Vulkan swapchain composition is enabled.
    kMissingSwapchain,
    /// Missing sampler YCbCr conversion capability required by GuestAngle.
    kMissingYcbcrConversion,
    /// Unsupported Vulkan API version, vendor driver version, or denylisted device.
    kUnsupportedDriverOrApi,
    /// Device-local VRAM is below `HostGpuRequirements::min_device_local_memory`.
    kInsufficientMemory,
    /// One or more `VkPhysicalDeviceLimits` fall below required minimums.
    kInsufficientDeviceLimits,
};

/// Formatted host GPU metadata and evaluation outcome from EvaluateHostVulkanDriver().
struct HostGpuDriverEvaluation {
    HostGpuDriverStatus status = HostGpuDriverStatus::kSupported;
    GpuVendor vendor = GpuVendor::kUnknown;
    std::string formatted_device_name;
    std::string formatted_driver_version;
    std::string formatted_api_version;
    std::string user_message;
    std::string metrics_details;
};

/// Capability and hardware-limit requirements checked by EvaluateHostVulkanDriver().
struct HostGpuRequirements {
    /// When true, enforces GuestAngle Vulkan extensions/features and vendor/OS driver floors.
    bool guest_angle_enabled = false;
    /// When true (with `guest_angle_enabled`), requires Vulkan swapchain support.
    bool vulkan_swapchain_enabled = false;
    /// When true, rejects CPU/llvmpipe software rasterizers.
    bool reject_software_device = false;
    /// Minimum Vulkan `1.<min_vulkan_minor>.0` API version across all vendors/OSes
    /// (0 = enforce vendor/OS floors only).
    uint32_t min_vulkan_minor = 0U;
    /// Minimum device-local memory (0 = not enforced).
    ::android::base::StorageCapacity min_device_local_memory{};
    /// Minimum `VkPhysicalDeviceLimits` thresholds (0 = not enforced).
    uint32_t min_image_dimension_2d = 0U;
    uint32_t min_framebuffer_width = 0U;
    uint32_t min_framebuffer_height = 0U;
    uint32_t min_memory_allocation_count = 0U;

    /// Returns requirements enforced for explicit `-gpu host` and XR compatibility checks.
    static HostGpuRequirements ForExplicitHostMode(
            const ::android::goldfish::FeatureFlags& feature_flags,
            bool vulkan_composition_enabled);

    /// Returns additional requirements enforced when deciding whether to use the host GPU in
    /// `auto` mode.
    static HostGpuRequirements ForAutoMode(const ::android::goldfish::FeatureFlags& feature_flags,
                                           bool vulkan_composition_enabled);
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

/// Compile-time default for whether the current build targets ARM64 (used on macOS to
/// distinguish Apple Silicon from Intel Macs).
inline constexpr bool DefaultIsAppleSilicon() noexcept {
#if defined(__aarch64__) || defined(__arm64__)
    return true;
#else
    return false;
#endif
}

/// Inputs to SelectGpu(). References (`avd`, `feature_flags`) and `cli_gpu_mode` must remain
/// valid for the duration of the SelectGpu() call.
struct GpuSelectionInputs {
    const ::android::goldfish::Avd& avd;
    const ::android::goldfish::FeatureFlags& feature_flags;
    /// Raw `-gpu` CLI flag value (empty if unset).
    std::string_view cli_gpu_mode{};
    /// Whether Vulkan host composition is enabled (false when `-no-vulkan-composition` is set).
    bool vulkan_composition_enabled = true;
    /// All physical/virtual Vulkan devices probed from the host ICD.
    std::vector<VulkanGpuDeviceInfo> host_gpus{};
    /// Preferred graphics-capable host GPU from `SelectVulkanGpuDevice(host_gpus)`, if any.
    std::optional<VulkanGpuDeviceInfo> selected_host_gpu{};
    /// macOS host architecture probe (ignored on non-macOS hosts).
    bool is_apple_silicon = DefaultIsAppleSilicon();
};

struct GpuSelection {
    /// Requested GPU mode after CLI, AVD config, and ForceGpu* feature flags
    /// ("auto", "host", or "software").
    std::string requested_gpu_mode;
    /// ANDROID_EMU_RENDERER value passed to QEMU ("host" or "lavapipe").
    std::string emu_renderer;
    /// ANDROID_EMU_VK_ICD value passed to QEMU ("" for system default, "lavapipe",
    /// "kosmickrisp", or "moltenvk").
    std::string vulkan_icd;
    /// Physical/virtual GPU devices probed from the host Vulkan ICD.
    std::vector<VulkanGpuDeviceInfo> host_gpus;
    /// Preferred physical/virtual host GPU selected from `host_gpus`, if any
    /// (populated even when falling back to software rendering).
    std::optional<VulkanGpuDeviceInfo> selected_host_gpu;
    /// The Vulkan device that QEMU will execute on (populated by SelectGpu in host
    /// mode, or by probing the chosen software ICD in software mode).
    std::optional<VulkanGpuDeviceInfo> active_vulkan_gpu;

    /// Returns true when QEMU will render on the host GPU (`emu_renderer == "host"`).
    [[nodiscard]] bool UsesHostGpu() const { return emu_renderer == "host"; }
};

/// Returns true when `ANDROID_EMU_SKIP_GPU_CHECKS=1` is set in the environment.
bool ShouldSkipGpuChecks();

/// Converts probed Vulkan device properties into the HostGpuInfo representation
/// matched by server feature flag patterns.
::android::goldfish::HostGpuInfo ToHostGpuInfo(const VulkanGpuDeviceInfo& gpu);

/// Evaluates `gpu` against `requirements` for `avd_name` on `os_type`, populating
/// formatted vendor/version metadata and failure diagnostics when `status != kSupported`.
HostGpuDriverEvaluation EvaluateHostVulkanDriver(const VulkanGpuDeviceInfo& gpu,
                                                 std::string_view avd_name,
                                                 ::android::base::OsType os_type,
                                                 const HostGpuRequirements& requirements);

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

/// Selects the emulator GPU mode and Vulkan ICD from already-probed `host_gpus`
/// and a pre-selected `selected_host_gpu` from `SelectVulkanGpuDevice(host_gpus)`.
/// In `auto` mode, uses the host GPU when it meets `HostGpuRequirements::ForAutoMode()`
/// and falls back to software rendering with a warning otherwise.
GpuSelection SelectGpu(GpuSelectionInputs inputs);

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
