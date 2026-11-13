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

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <iostream>
#include <memory>
#include <sstream>
#include <utility>
#include <vector>

#include "absl/cleanup/cleanup.h"
#include "absl/status/status.h"
#include "absl/status/status_matchers.h"
#include "absl/synchronization/mutex.h"
#include "absl/time/clock.h"
#include "absl/time/time.h"

#include "android/base/studio_log_sink.h"
#include "android/base/system.h"
#include "android/base/testing/test_system.h"
#include "android/cmdline_definitions.h"
#include "android/goldfish/device_type.h"
#include "android/goldfish/feature_flags.h"
#include "android/goldfish/mock_avd.h"
#include "android/status/status_matcher_macros.h"
#include "goldfish/metrics/metrics_reporter.h"
#include "goldfish/metrics/studio_stats_wrapper.h"
#include "goldfish/metrics/testing/fake_metrics_writer.h"

namespace android::goldfish {
namespace {

using ::absl_testing::StatusIs;
using ::testing::HasSubstr;
using ::testing::IsEmpty;
using ::testing::NiceMock;
using ::testing::Return;

using CompatInfo = android_studio::EmulatorCompatibilityInfo;
using ::goldfish::metrics::testing::FakeMetricsWriter;

class DelayedMetricsWriter : public FakeMetricsWriter {
  public:
    explicit DelayedMetricsWriter(absl::Duration write_delay) : write_delay_(write_delay) {}

    void Write(::goldfish::metrics::MetricsEvent event) override {
        absl::SleepFor(write_delay_);
        FakeMetricsWriter::Write(std::move(event));
    }

  private:
    absl::Duration write_delay_;
};

class CompatibilityCheckTest : public ::testing::Test {
  protected:
    CompatibilityCheckTest()
            : sys_("")
            , feature_flags_(FeatureFlags::CreateForTesting({
                  android_studio::EmulatorFeatureFlagState::GUEST_ANGLE,
              })) {
        sys_.SetOsType(android::base::OsType::kLinux);
        sys_.SetCpuCoreCount(8);
        ON_CALL(avd_, Name()).WillByDefault(Return("Pixel_9_API_36"));
        ON_CALL(avd_, GetDeviceType()).WillByDefault(Return(DeviceType::kPhone));
        ON_CALL(avd_, ApiLevel()).WillByDefault(Return(36));
        ON_CALL(avd_, Arch()).WillByDefault(Return(Avd::CpuArchitecture::kArm));
    }

    CompatibilityContext DefaultContext() const {
        return {
            .avd = avd_,
            .opts = opts_,
            .feature_flags = feature_flags_,
            .selected_renderer = "lavapipe",
            .host = HostEnvironmentProbes::Default(),
        };
    }

    android::base::TestSystem sys_;
    NiceMock<MockAvd> avd_;
    AndroidOptions opts_{};
    FeatureFlags feature_flags_;
};

TEST_F(CompatibilityCheckTest, HealthySystemProducesNoIssues) {
    auto ctx = DefaultContext();
    EXPECT_THAT(EvaluateAvdCompatibility(ctx), IsEmpty());
}

TEST_F(CompatibilityCheckTest, ConstructCompatibilityIssueStringJoinsAndTruncates) {
    const std::vector<CompatibilityIssue> issues = {
        {.severity = CompatibilitySeverity::kWarning, .user_message = "First warning."},
        {.severity = CompatibilitySeverity::kError, .user_message = "Only error"},
        {.severity = CompatibilitySeverity::kWarning, .user_message = "Second warning"},
        {.severity = CompatibilitySeverity::kWarning, .user_message = "Third warning"},
    };
    EXPECT_EQ(ConstructCompatibilityIssueString(issues, CompatibilitySeverity::kError),
              "Only error.");
    EXPECT_EQ(ConstructCompatibilityIssueString(issues, CompatibilitySeverity::kWarning),
              "First warning, Second warning, and more.");
    EXPECT_EQ(ConstructCompatibilityIssueString({}, CompatibilitySeverity::kError), "");
}

TEST_F(CompatibilityCheckTest,
       ReportCompatibilityIssuesEmitsStudioWarningAndFlushesMetricsOnError) {
    // 1. Warning path emits USER_WARNING | to StudioLogSink and returns OK.
    {
        std::ostringstream captured_studio_log;
        android::base::SetStudioLogStreamForTesting(&captured_studio_log);
        const auto restore_studio_log =
                absl::MakeCleanup([] { android::base::SetStudioLogStreamForTesting(&std::cout); });
        ::goldfish::metrics::MetricsReporter reporter;
        auto writer = std::make_unique<FakeMetricsWriter>();
        auto* writer_ptr = writer.get();
        reporter.SetWriter(std::move(writer));

        const std::vector<CompatibilityIssue> warnings = {{
            .severity = CompatibilitySeverity::kWarning,
            .check = CompatInfo::AVD_COMPATIBILITY_CHECK_SYSTEM_CORE,
            .user_message = "Low CPU core count",
            .metrics_details = "Cores: 2",
        }};
        EXPECT_OK(ReportCompatibilityIssues(warnings, reporter));
        reporter.Flush();

        EXPECT_THAT(captured_studio_log.str(), HasSubstr("USER_WARNING | Low CPU core count."));
        const absl::MutexLock lock(writer_ptr->mutex);
        ASSERT_EQ(writer_ptr->events.size(), 1U);
        EXPECT_EQ(writer_ptr->events[0].emulator_details().emu_compat_info().status(),
                  CompatInfo::AVD_COMPATIBILITY_STATUS_WARNING);
        EXPECT_EQ(writer_ptr->events[0].emulator_details().emu_compat_info().check(),
                  CompatInfo::AVD_COMPATIBILITY_CHECK_SYSTEM_CORE);
        EXPECT_EQ(writer_ptr->events[0].emulator_details().emu_compat_info().details(), "Cores: 2");
    }

    // 2. Error path synchronously flushes MetricsReporter BEFORE returning FailedPreconditionError,
    // even when MetricsWriter has a 25ms write latency.
    {
        ::goldfish::metrics::MetricsReporter reporter;
        auto writer = std::make_unique<DelayedMetricsWriter>(absl::Milliseconds(25));
        auto* writer_ptr = writer.get();
        reporter.SetWriter(std::move(writer));

        const std::vector<CompatibilityIssue> errors = {
            {
                .severity = CompatibilitySeverity::kWarning,
                .check = CompatInfo::AVD_COMPATIBILITY_CHECK_SYSTEM_CORE,
                .user_message = "Low CPU core count",
                .metrics_details = "Cores: 2",
            },
            {
                .severity = CompatibilitySeverity::kError,
                .check = CompatInfo::AVD_COMPATIBILITY_CHECK_INSUFFICIENT_DISK_SPACE,
                .user_message = "Your device does not have enough disk space to run avd: `Pixel`",
                .metrics_details = "1048576",
            },
        };
        const absl::Status status = ReportCompatibilityIssues(errors, reporter);
        EXPECT_THAT(status, StatusIs(absl::StatusCode::kFailedPrecondition,
                                     "Your device does not have enough disk space to run avd: "
                                     "`Pixel`."));

        // Must already be written before ReportCompatibilityIssues returned (without extra
        // Flush()).
        const absl::MutexLock lock(writer_ptr->mutex);
        ASSERT_EQ(writer_ptr->events.size(), 2U);
        EXPECT_EQ(writer_ptr->events[1].emulator_details().emu_compat_info().status(),
                  CompatInfo::AVD_COMPATIBILITY_STATUS_ERROR);
        EXPECT_EQ(writer_ptr->events[1].emulator_details().emu_compat_info().check(),
                  CompatInfo::AVD_COMPATIBILITY_CHECK_INSUFFICIENT_DISK_SPACE);
    }
}

}  // namespace
}  // namespace android::goldfish
