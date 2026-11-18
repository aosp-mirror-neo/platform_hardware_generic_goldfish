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

#include "launch_device_hub.h"

#include <cstdint>
#include <filesystem>

#include "absl/base/log_severity.h"
#include "absl/log/scoped_mock_log.h"
#include "absl/status/status.h"
#include "absl/status/status_matchers.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

#include "goldfish/async/launch_config.h"

namespace goldfish::launcher::device_hub {
namespace {

using ::absl_testing::StatusIs;
using ::testing::_;
using ::testing::Contains;
using ::testing::ElementsAre;
using ::testing::HasSubstr;
using ::testing::Pair;

TEST(LaunchDeviceHubTest, BuildsWindowedConfigWithProtocolV1AndExtendedControlsEnv) {
    const std::filesystem::path binary_path("/tmp/täst_中文_🚀/android-device-hub");
    auto config = BuildWindowedLaunchConfig(binary_path, 5554);
    ASSERT_TRUE(config.ok()) << config.status();

    EXPECT_EQ(config->exe_path, binary_path);
    EXPECT_THAT(config->args,
                ElementsAre("--emulator", "--protocol", "v1", "--emulator-serial-port", "5554"));
    EXPECT_THAT(config->environment, Contains(Pair("AEMU_EXTENDED_CONTROLS", "1")));
    EXPECT_TRUE(config->new_process_group);
    EXPECT_EQ(config->stdio_mode, ::goldfish::async::LaunchConfig::StdioMode::kNone);
}

TEST(LaunchDeviceHubTest, BuildsEmbeddedConfigWithStudioEmbeddedModeProtocolV1AndExtendedControls) {
    const std::filesystem::path binary_path("/tmp/täst_中文_🚀/android-device-hub");
    auto config = BuildEmbeddedLaunchConfig(binary_path, 5554);
    ASSERT_TRUE(config.ok()) << config.status();

    EXPECT_EQ(config->exe_path, binary_path);
    EXPECT_THAT(config->args, ElementsAre("--emulator-serial-port", "5554", "--config",
                                          "android-studio-embedded", "--protocol", "v1"));
    EXPECT_THAT(config->environment, Contains(Pair("AEMU_EXTENDED_CONTROLS", "1")));
    EXPECT_TRUE(config->new_process_group);
    EXPECT_EQ(config->stdio_mode, ::goldfish::async::LaunchConfig::StdioMode::kNone);
}

TEST(LaunchDeviceHubTest, RejectsInvalidBinaryPathOrSerialPort) {
    EXPECT_THAT(BuildWindowedLaunchConfig(std::filesystem::path(), 5554),
                StatusIs(absl::StatusCode::kInvalidArgument, HasSubstr("executable path is empty")));
    EXPECT_THAT(BuildWindowedLaunchConfig(std::filesystem::path("/bin/adh"), 0),
                StatusIs(absl::StatusCode::kInvalidArgument, HasSubstr("serial port 0")));
    EXPECT_THAT(BuildWindowedLaunchConfig(std::filesystem::path("/bin/adh"), 70000),
                StatusIs(absl::StatusCode::kInvalidArgument, HasSubstr("serial port 70000")));
    EXPECT_THAT(BuildEmbeddedLaunchConfig(std::filesystem::path(), 5554),
                StatusIs(absl::StatusCode::kInvalidArgument, HasSubstr("executable path is empty")));
    EXPECT_THAT(BuildEmbeddedLaunchConfig(std::filesystem::path("/bin/adh"), 0),
                StatusIs(absl::StatusCode::kInvalidArgument, HasSubstr("serial port 0")));
    EXPECT_THAT(BuildEmbeddedLaunchConfig(std::filesystem::path("/bin/adh"), 70000),
                StatusIs(absl::StatusCode::kInvalidArgument, HasSubstr("serial port 70000")));
}

TEST(LaunchDeviceHubTest, ClassifiesWindowedExitOutcomes) {
    const ExitOutcome during_shutdown = ClassifyWindowedExit(
            /*exit_status=*/1, /*term_signal=*/0, /*shutdown_in_progress=*/true);
    EXPECT_EQ(during_shutdown.disposition, ExitDisposition::kIgnoredDuringShutdown);
    EXPECT_TRUE(during_shutdown.status.ok());

    const ExitOutcome clean_close = ClassifyWindowedExit(
            /*exit_status=*/0, /*term_signal=*/0, /*shutdown_in_progress=*/false);
    EXPECT_EQ(clean_close.disposition, ExitDisposition::kStopEmulatorCleanly);
    EXPECT_TRUE(clean_close.status.ok());

    absl::ScopedMockLog log(absl::MockLogDefault::kIgnoreUnexpected);
    EXPECT_CALL(log, Log(absl::LogSeverity::kError, _,
                         HasSubstr("Android Device Hub UI process exited unexpectedly with status 42")))
            .Times(1);
    EXPECT_CALL(log, Log(absl::LogSeverity::kError, _,
                         HasSubstr("terminated unexpectedly with signal 9")))
            .Times(1);
    log.StartCapturingLogs();
    const ExitOutcome non_zero = ClassifyWindowedExit(
            /*exit_status=*/42, /*term_signal=*/0, /*shutdown_in_progress=*/false);
    const ExitOutcome signaled = ClassifyWindowedExit(
            /*exit_status=*/0, /*term_signal=*/9, /*shutdown_in_progress=*/false);
    log.StopCapturingLogs();

    EXPECT_EQ(non_zero.disposition, ExitDisposition::kUnexpectedFailure);
    EXPECT_THAT(non_zero.status, StatusIs(absl::StatusCode::kInternal, HasSubstr("-no-window")));
    EXPECT_EQ(signaled.disposition, ExitDisposition::kUnexpectedFailure);
    EXPECT_THAT(signaled.status, StatusIs(absl::StatusCode::kInternal, HasSubstr("signal 9")));
}

TEST(LaunchDeviceHubTest, LogsWarningOnlyForUnexpectedEmbeddedExitOutsideShutdown) {
    absl::ScopedMockLog log(absl::MockLogDefault::kIgnoreUnexpected);
    EXPECT_CALL(log, Log(absl::LogSeverity::kError, _, _)).Times(0);
    EXPECT_CALL(log, Log(absl::LogSeverity::kWarning, _,
                         HasSubstr("Embedded Android Device Hub helper exited unexpectedly with "
                                   "status 17")))
            .Times(1);
    EXPECT_CALL(log, Log(absl::LogSeverity::kWarning, _,
                         HasSubstr("Embedded Android Device Hub helper terminated unexpectedly "
                                   "with signal 11")))
            .Times(1);
    log.StartCapturingLogs();
    LogEmbeddedExit(/*exit_status=*/17, /*term_signal=*/0, /*shutdown_in_progress=*/true);
    LogEmbeddedExit(/*exit_status=*/0, /*term_signal=*/0, /*shutdown_in_progress=*/false);
    LogEmbeddedExit(/*exit_status=*/17, /*term_signal=*/0, /*shutdown_in_progress=*/false);
    LogEmbeddedExit(/*exit_status=*/0, /*term_signal=*/11, /*shutdown_in_progress=*/false);
    log.StopCapturingLogs();
}

#ifdef _WIN32
TEST(LaunchDeviceHubTest, FormatsWindowsNtStatusExitCodesInHexAlongsideDecimal) {
    const ExitOutcome unsigned_outcome = ClassifyWindowedExit(
            /*exit_status=*/0xC0000135LL, /*term_signal=*/0, /*shutdown_in_progress=*/false);
    EXPECT_THAT(unsigned_outcome.status.message(), HasSubstr("(0xC0000135)"));

    const ExitOutcome signed_outcome = ClassifyWindowedExit(
            /*exit_status=*/static_cast<int32_t>(0xC0000135U), /*term_signal=*/0,
            /*shutdown_in_progress=*/false);
    EXPECT_THAT(signed_outcome.status.message(), HasSubstr("(0xC0000135)"));
}
#endif

}  // namespace
}  // namespace goldfish::launcher::device_hub
