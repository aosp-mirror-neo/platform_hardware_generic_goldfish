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

#include "prelaunch.h"

#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "absl/log/log.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"

namespace android::goldfish {

PrelaunchResult PreparePrelaunchSession(PrelaunchInputs inputs) {
    if (inputs.opts.read_only && inputs.opts.wipe_data) {
        LOG(ERROR) << "-read-only and -wipe-data cannot be used together. Omit -read-only to "
                      "reset persistent AVD data with -wipe-data, or omit -wipe-data to launch a "
                      "temporary -read-only session.";
        return PrelaunchExit{.exit_code = 1};
    }

    if (inputs.opts.check_snapshot_loadable != nullptr) {
        LOG(WARNING) << "-check-snapshot-loadable is deprecated and ignored; use "
                        "-force-snapshot-load or SnapshotService gRPC instead.";
        return PrelaunchExit{.exit_code = 0};
    }

    bool set_qemu_version = true;
    if (!inputs.opts.wipe_data) {
        const absl::StatusOr<std::optional<int>> last_run_qemu_version =
                inputs.avd.GetLastRunQemuVersion();
        if (!last_run_qemu_version.ok()) {
            LOG(ERROR) << "Error reading last used QEMU version for AVD " << inputs.avd.Name()
                       << " due to " << last_run_qemu_version.status().message();
        } else if (last_run_qemu_version->has_value()) {
            if (**last_run_qemu_version != kCompatibleQemuVersion) {
                LOG(ERROR) << "AVD " << inputs.avd.Name()
                           << " is not compatible with this emulator. Last run QEMU version: "
                           << **last_run_qemu_version
                           << ", compatible QEMU version: " << kCompatibleQemuVersion
                           << ". Use -wipe-data"
                           << (inputs.opts.read_only ? " (without -read-only)" : "")
                           << " option to reset the AVD data and use this emulator.";
                return PrelaunchExit{.exit_code = 1};
            }
            VLOG(1) << "AVD last run QEMU version is compatible.";
            set_qemu_version = false;
        }
    }

    std::optional<::goldfish::gpu::VulkanGpuDeviceInfo> selected_host_gpu =
            ::goldfish::gpu::SelectVulkanGpuDevice(inputs.host_gpus);
    if (selected_host_gpu.has_value()) {
        inputs.feature_flags.ApplyGpuFeaturePatterns(
                ::goldfish::gpu::ToHostGpuInfo(*selected_host_gpu));
    }
    const std::string_view cli_gpu_mode =
            inputs.opts.gpu != nullptr ? std::string_view(inputs.opts.gpu) : std::string_view();
    ::goldfish::gpu::ApplyCliGpuModeOverrides(cli_gpu_mode, inputs.feature_flags);
    ::goldfish::gpu::ApplyMinigbmVulkanSnapshotsDefault(inputs.feature_flags);

    ::goldfish::gpu::GpuSelection gpu_selection = inputs.select_gpu_fn({
        .avd = inputs.avd,
        .feature_flags = inputs.feature_flags,
        .cli_gpu_mode = cli_gpu_mode,
        .vulkan_composition_enabled = !inputs.opts.no_vulkan_composition,
        .host_gpus = std::move(inputs.host_gpus),
        .selected_host_gpu = std::move(selected_host_gpu),
        .is_apple_silicon = inputs.host_probes.is_apple_silicon,
    });
    ::goldfish::gpu::ApplyVulkanMemoryWorkarounds(gpu_selection, inputs.avd, inputs.feature_flags);

    const std::vector<CompatibilityIssue> compat_issues = EvaluateAvdCompatibility({
        .avd = inputs.avd,
        .opts = inputs.opts,
        .feature_flags = inputs.feature_flags,
        .gpu_selection = gpu_selection,
        .host = inputs.host_probes,
    });
    if (const absl::Status compat_status =
                ReportCompatibilityIssues(compat_issues, inputs.reporter);
        !compat_status.ok()) {
        return PrelaunchExit{
            .exit_code = 1,
            .studio_fatal_message = std::string(compat_status.message()),
        };
    }

    inputs.lock_options.read_only = inputs.lock_options.read_only || (inputs.opts.read_only != 0);
    absl::StatusOr<AvdSessionLock> avd_lock = AvdSessionLock::Acquire(
            inputs.avd.GetContentPath(), inputs.avd.Name(), inputs.lock_options);
    if (!avd_lock.ok()) {
        if (absl::IsUnavailable(avd_lock.status())) {
            return PrelaunchExit{
                .exit_code = 1,
                .studio_fatal_message = std::string(avd_lock.status().message()),
            };
        }
        LOG(ERROR) << "Failed to acquire AVD session lock: " << avd_lock.status();
        return PrelaunchExit{.exit_code = 1};
    }

    if (const absl::Status prep_status = inputs.avd.PrepareWritableState(
                AvdWritableOptions::From(inputs.opts, std::move(inputs.tmp_directory)));
        !prep_status.ok()) {
        LOG(ERROR) << "Failed to prepare "
                   << (inputs.opts.read_only ? "read-only session" : "writable state")
                   << " for AVD '" << inputs.avd.Name() << "': " << prep_status;
        return PrelaunchExit{.exit_code = 1};
    }

    if (!inputs.opts.read_only && set_qemu_version) {
        LOG(INFO) << "Setting AVD last run compatible QEMU version to " << kCompatibleQemuVersion;
        if (const absl::Status s = inputs.avd.SetLastRunQemuVersion(kCompatibleQemuVersion);
            !s.ok()) {
            LOG(ERROR) << "Could not save last run QEMU version, error: " << s;
        }
    }

    return PrelaunchSession{
        .avd_lock = *std::move(avd_lock),
        .gpu_selection = std::move(gpu_selection),
    };
}

}  // namespace android::goldfish
