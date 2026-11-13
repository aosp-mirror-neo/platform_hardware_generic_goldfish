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
#include <vector>

#include "absl/status/status.h"

#include "android/cmdline_definitions.h"
#include "android/goldfish/avd.h"
#include "android/goldfish/feature_flags.h"
#include "emulator/launcher/gpu_info.h"
#include "emulator/launcher/gpu_selection.h"
#include "goldfish/metrics/metrics_reporter.h"
#include "goldfish/metrics/studio_stats_wrapper.h"

namespace android::goldfish {

enum class CompatibilitySeverity : uint8_t {
    kOk = 0,
    kWarning,
    kError,
};

struct HostEnvironmentProbes {
    bool is_apple_silicon = ::goldfish::gpu::DefaultIsAppleSilicon();

    static HostEnvironmentProbes Default();
};

struct CompatibilityContext {
    const Avd& avd;
    const AndroidOptions& opts;
    const FeatureFlags& feature_flags;
    std::string selected_renderer;
    std::optional<::goldfish::gpu::VulkanGpuDeviceInfo> active_host_gpu;
    HostEnvironmentProbes host = HostEnvironmentProbes::Default();
};

struct CompatibilityIssue {
    CompatibilitySeverity severity = CompatibilitySeverity::kOk;
    android_studio::EmulatorCompatibilityInfo::AvdCompatibilityCheck check =
            android_studio::EmulatorCompatibilityInfo::AVD_COMPATIBILITY_CHECK_UNKNOWN;
    std::string user_message;
    std::string metrics_details;
};

// Evaluates all pre-launch AVD compatibility checks without mutating global
// state or writing metrics.
std::vector<CompatibilityIssue> EvaluateAvdCompatibility(const CompatibilityContext& ctx);

// Formats matching issues of `severity` into a single Android Studio banner
// message (joining up to two messages and appending ", and more." if more
// than two issues matched). Returns an empty string if no issues matched.
std::string ConstructCompatibilityIssueString(std::span<const CompatibilityIssue> issues,
                                              CompatibilitySeverity severity);

// Reports all non-OK compatibility issues to Clearcut via `reporter`.
// - If any `kError` issue is present, synchronously flushes `reporter` and
//   returns `absl::FailedPreconditionError` containing the formatted Studio
//   fatal error message (caller is responsible for unwinding RAII guards and
//   calling `ExitWithStudioFatalMessage`).
// - Otherwise, if any `kWarning` issue is present, emits `USER_MESSAGE(WARNING)`
//   and returns `absl::OkStatus()`.
absl::Status ReportCompatibilityIssues(std::span<const CompatibilityIssue> issues,
                                       ::goldfish::metrics::MetricsReporter& reporter);

}  // namespace android::goldfish
