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

#include <functional>
#include <optional>
#include <string>
#include <variant>
#include <vector>

#include "android/cmdline_definitions.h"
#include "android/goldfish/avd.h"
#include "android/goldfish/feature_flags.h"
#include "avd_session_lock.h"
#include "emulator/launcher/check/compatibility_check.h"
#include "emulator/launcher/gpu_info.h"
#include "emulator/launcher/gpu_selection.h"
#include "goldfish/metrics/metrics_reporter.h"

namespace android::goldfish {

inline constexpr int kCompatibleQemuVersion = 10;

struct PrelaunchSession {
    AvdSessionLock avd_lock;
    ::goldfish::gpu::GpuSelection gpu_selection;
};

struct PrelaunchExit {
    int exit_code = 1;
    std::string studio_fatal_message;
};

using PrelaunchResult = std::variant<PrelaunchSession, PrelaunchExit>;

using GpuSelectorFn = std::function<::goldfish::gpu::GpuSelection(
        const Avd&, const AndroidOptions&, const FeatureFlags&,
        std::vector<::goldfish::gpu::VulkanGpuDeviceInfo>,
        std::optional<::goldfish::gpu::VulkanGpuDeviceInfo>)>;

struct PrelaunchInputs {
    Avd& avd;
    const AndroidOptions& opts;
    FeatureFlags& feature_flags;
    ::goldfish::metrics::MetricsReporter& reporter;
    HostEnvironmentProbes host_probes = HostEnvironmentProbes::Default();
    AvdLockOptions lock_options{};
    fs::path tmp_directory{};
    std::vector<::goldfish::gpu::VulkanGpuDeviceInfo> host_gpus{};
    GpuSelectorFn select_gpu_fn = &::goldfish::gpu::SelectGpu;
};

// Runs pre-launch GPU selection, AVD/host compatibility checks, cross-process
// AVD session locking, and writable AVD state preparation in strict order:
// 1. Rejects mutually exclusive `-read-only` + `-wipe-data` (exit code 1) and
//    short-circuits deprecated `-check-snapshot-loadable` (exit code 0).
// 2. Rejects AVDs last run with an incompatible QEMU version when `-wipe-data`
//    is not set, before selecting a GPU, running compatibility checks, or
//    mutating AVD files.
// 3. Applies host GPU feature patterns (`FeatureFlags::ApplyGpuFeaturePatterns`)
//    for the preferred device from `SelectVulkanGpuDevice`, applies post-pattern
//    GPU feature defaults/overrides (`ApplyCliGpuModeOverrides` and
//    `ApplyMinigbmVulkanSnapshotsDefault`), selects the emulator GPU mode,
//    applies the Vulkan memory workarounds (`ApplyVulkanMemoryWorkarounds`:
//    vendor rules and the Windows host memory alignment rule), and runs
//    `EvaluateAvdCompatibility` + `ReportCompatibilityIssues` BEFORE acquiring
//    session locks or mutating AVD files.
// 4. Acquires `AvdSessionLock` BEFORE calling `Avd::PrepareWritableState` and
//    recording `kCompatibleQemuVersion`.
PrelaunchResult PreparePrelaunchSession(PrelaunchInputs inputs);

}  // namespace android::goldfish
