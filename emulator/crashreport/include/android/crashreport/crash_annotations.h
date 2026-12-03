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

#include <optional>
#include <string>
#include <string_view>

#include "absl/container/flat_hash_map.h"

#include "android/crashreport/crash_reporter.h"

namespace android::crashreport {

// Shared Crashpad annotation key names attached by the Launcher and QEMU plugin
// processes. (`kAnnotationProcessType` and `kAnnotationSessionId` are defined
// in `crash_system.h` alongside `CrashSystem::Config`.)
inline constexpr std::string_view kAnnotationCoreVersion = "core_version";
inline constexpr std::string_view kAnnotationUpdateChannel = "update_channel";
inline constexpr std::string_view kAnnotationHostArch = "host_arch";
inline constexpr std::string_view kAnnotationCpuBrand = "cpu_brand";
inline constexpr std::string_view kAnnotationHostEnv = "host_env";
// Crashpad annotation key for the sanitized process command line (`argv`).
inline constexpr std::string_view kAnnotationCmdlineFlags = "cmdline_flags";
inline constexpr std::string_view kAnnotationAvdSummary = "avd_summary";
inline constexpr std::string_view kAnnotationSystemImageBuild = "system_image_build";
inline constexpr std::string_view kAnnotationHypervisor = "hypervisor";
inline constexpr std::string_view kAnnotationGpuMode = "gpu_mode";
inline constexpr std::string_view kAnnotationVulkanIcd = "vulkan_icd";
inline constexpr std::string_view kAnnotationActiveVulkanGpu = "active_vulkan_gpu";
inline constexpr std::string_view kAnnotationHostGpus = "host_gpus";
inline constexpr std::string_view kAnnotationSnapshots = "snapshots";
inline constexpr std::string_view kAnnotationSessionPhase = "session_phase";
inline constexpr std::string_view kAnnotationExitStarted = "exit_started";
inline constexpr std::string_view kAnnotationGuestBootCompleted = "guest_boot_completed";

// Environment variables used to forward Launcher-populated Crashpad annotations
// into the child QEMU process so the plugin attaches identical host, AVD, and
// GPU context immediately at startup.
inline constexpr std::string_view kCrashCoreVersionEnvVar = "AEMU_CRASH_CORE_VERSION";
inline constexpr std::string_view kCrashUpdateChannelEnvVar = "AEMU_CRASH_UPDATE_CHANNEL";
inline constexpr std::string_view kCrashHostArchEnvVar = "AEMU_CRASH_HOST_ARCH";
inline constexpr std::string_view kCrashCpuBrandEnvVar = "AEMU_CRASH_CPU_BRAND";
inline constexpr std::string_view kCrashHostEnvVar = "AEMU_CRASH_HOST_ENV";
inline constexpr std::string_view kCrashHypervisorEnvVar = "AEMU_CRASH_HYPERVISOR";
inline constexpr std::string_view kCrashAvdSummaryEnvVar = "AEMU_CRASH_AVD_SUMMARY";
inline constexpr std::string_view kCrashSystemImageBuildEnvVar = "AEMU_CRASH_SYSTEM_IMAGE_BUILD";
inline constexpr std::string_view kCrashGpuModeEnvVar = "AEMU_CRASH_GPU_MODE";
inline constexpr std::string_view kCrashVulkanIcdEnvVar = "AEMU_CRASH_VULKAN_ICD";
inline constexpr std::string_view kCrashActiveGpuEnvVar = "AEMU_CRASH_ACTIVE_GPU";
inline constexpr std::string_view kCrashHostGpusEnvVar = "AEMU_CRASH_HOST_GPUS";

// Session-level non-PII Crashpad annotations populated once in the Launcher,
// attached directly to the Launcher's CrashReporter, forwarded to the QEMU
// plugin via environment variables, and read back by the plugin onto its
// CrashReporter.
struct SessionCrashAnnotations {
    std::string core_version;
    std::string update_channel;
    std::string host_arch;
    std::string cpu_brand;
    std::string host_env;
    std::string hypervisor;
    std::string avd_summary;
    std::string system_image_build;
    std::string gpu_mode;
    std::string vulkan_icd;
    std::string active_vulkan_gpu;
    std::string host_gpus;

    // Reads populated `AEMU_CRASH_*` fields from `System::Get()->EnvGet()`.
    // Normalizes `vulkan_icd` via `FormatVulkanIcdForCrashAnnotation()`,
    // falling back to `ANDROID_EMU_VK_ICD` when `AEMU_CRASH_VULKAN_ICD` is
    // unset.
    static SessionCrashAnnotations FromEnv();

    // Attaches all non-empty fields to `crash_reporter` (defaulting to
    // `CrashReporter::Get()`).
    void AttachToCrashReporter(CrashReporter& crash_reporter = CrashReporter::Get()) const;

    // Writes all non-empty fields into `env` keyed by their `AEMU_CRASH_*`
    // environment variable names.
    void InsertIntoEnv(absl::flat_hash_map<std::string, std::string>& env) const;

    friend bool operator==(const SessionCrashAnnotations&,
                           const SessionCrashAnnotations&) = default;
};

// Normalizes the active Vulkan ICD name ("host_default" when empty or
// "host_default", built-in ICD names preserved, and unrecognized values mapped
// to "custom").
std::string FormatVulkanIcdForCrashAnnotation(std::string_view vk_icd);

struct SnapshotsCrashAnnotation {
    bool enabled = false;
    int snapshot_version = 0;
    std::optional<bool> quickboot = std::nullopt;
    std::string_view last_op = "";
    std::optional<bool> last_op_ok = std::nullopt;
    std::optional<bool> config_mismatch = std::nullopt;
};

// Formats snapshot configuration and most recent save/load outcome consistently
// across Launcher and QEMU ("enabled=... [quickboot=...] snapshot_version=... ...").
std::string FormatSnapshotsForCrashAnnotation(const SnapshotsCrashAnnotation& info);

}  // namespace android::crashreport
