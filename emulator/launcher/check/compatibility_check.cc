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

#include "emulator/launcher/check/compatibility_check.h"

#include <algorithm>
#include <cstddef>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/log/log.h"
#include "absl/status/status.h"
#include "absl/strings/ascii.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_join.h"
#include "absl/strings/strip.h"

#include "android/base/studio_log_sink.h"
#include "emulator/launcher/check/checks_internal.h"

namespace android::goldfish {
namespace {

void AppendIssues(std::string_view check_name, std::vector<CompatibilityIssue>&& check_issues,
                  std::vector<CompatibilityIssue>& out) {
    if (check_issues.empty()) {
        VLOG(1) << "AVD compatibility check [" << check_name << "]: OK";
        return;
    }
    for (auto& issue : check_issues) {
        if (issue.severity == CompatibilitySeverity::kError) {
            LOG(WARNING) << "AVD compatibility check [" << check_name
                         << "] error: " << issue.user_message;
        } else if (issue.severity == CompatibilitySeverity::kWarning) {
            LOG(INFO) << "AVD compatibility check [" << check_name
                      << "] warning: " << issue.user_message;
        }
        out.push_back(std::move(issue));
    }
}

}  // namespace

HostEnvironmentProbes HostEnvironmentProbes::Default() {
    return {};
}

std::vector<CompatibilityIssue> EvaluateAvdCompatibility(const CompatibilityContext& ctx) {
    std::vector<CompatibilityIssue> issues;
    AppendIssues("hw_gpu", internal::CheckHardwareGpu(ctx), issues);
    return issues;
}

std::string ConstructCompatibilityIssueString(std::span<const CompatibilityIssue> issues,
                                              CompatibilitySeverity severity) {
    std::vector<std::string_view> matching;
    for (const auto& issue : issues) {
        if (issue.severity != severity) {
            continue;
        }
        std::string_view cleaned = absl::StripAsciiWhitespace(issue.user_message);
        while (absl::ConsumeSuffix(&cleaned, ".")) {
            cleaned = absl::StripTrailingAsciiWhitespace(cleaned);
        }
        if (!cleaned.empty()) {
            matching.push_back(cleaned);
        }
    }

    if (matching.empty()) {
        return "";
    }

    constexpr size_t kMaxDisplayedIssues = 2U;
    const size_t shown = std::min(matching.size(), kMaxDisplayedIssues);
    std::string combined = absl::StrJoin(std::span(matching).first(shown), ", ");
    if (matching.size() > kMaxDisplayedIssues) {
        absl::StrAppend(&combined, ", and more");
    }
    absl::StrAppend(&combined, ".");
    return combined;
}

absl::Status ReportCompatibilityIssues(std::span<const CompatibilityIssue> issues,
                                       ::goldfish::metrics::MetricsReporter& reporter) {
    bool has_error = false;
    bool has_warning = false;
    for (const auto& issue : issues) {
        if (issue.severity == CompatibilitySeverity::kOk) {
            continue;
        }
        const auto proto_status =
                (issue.severity == CompatibilitySeverity::kError)
                        ? android_studio::EmulatorCompatibilityInfo::AVD_COMPATIBILITY_STATUS_ERROR
                        : android_studio::EmulatorCompatibilityInfo::
                                  AVD_COMPATIBILITY_STATUS_WARNING;
        if (issue.severity == CompatibilitySeverity::kError) {
            has_error = true;
        } else if (issue.severity == CompatibilitySeverity::kWarning) {
            has_warning = true;
        }
        reporter.Report([proto_status, check = issue.check, details = issue.metrics_details](
                                android_studio::AndroidStudioEvent& event) {
            auto* compat = event.mutable_emulator_details()->mutable_emu_compat_info();
            compat->set_status(proto_status);
            compat->set_check(check);
            compat->set_details(details);
        });
    }

    if (has_error) {
        reporter.Flush();
        return absl::FailedPreconditionError(
                ConstructCompatibilityIssueString(issues, CompatibilitySeverity::kError));
    }

    if (has_warning) {
        const std::string warning_msg =
                ConstructCompatibilityIssueString(issues, CompatibilitySeverity::kWarning);
        if (!warning_msg.empty()) {
            USER_MESSAGE(WARNING) << warning_msg;
        }
    }

    return absl::OkStatus();
}

}  // namespace android::goldfish
