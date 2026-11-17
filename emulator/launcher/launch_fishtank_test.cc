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

#include "launch_fishtank.h"

#include <cstdint>
#include <filesystem>

#include "absl/base/log_severity.h"
#include "absl/log/scoped_mock_log.h"
#include "absl/status/status.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

#include "android/cmdline_definitions.h"
#include "goldfish/async/launch_config.h"

namespace goldfish::launcher::fishtank {
namespace {

using ::testing::_;
using ::testing::ElementsAre;
using ::testing::HasSubstr;

TEST(LaunchFishtankTest, ConfiguresArgsAndStdioModeFromOptions) {
    AndroidOptions opts{};
    opts.qt_hide_window = true;

    auto default_config =
            LaunchConfig(std::filesystem::path("/tmp/测试_🚀_é/fishtank"), "Pixel_9", 5554, opts);
    ASSERT_TRUE(default_config.ok()) << default_config.status();
    EXPECT_THAT(default_config->args,
                ElementsAre("@Pixel_9", "-fishtank", "5554", "-verbose", "-qt-hide-window"));
    EXPECT_EQ(default_config->stdio_mode, ::goldfish::async::LaunchConfig::StdioMode::kNone);

    opts.fishtank_stdout = true;
    auto inherit_config =
            LaunchConfig(std::filesystem::path("/tmp/fishtank"), "<build>", 5554, opts);
    ASSERT_TRUE(inherit_config.ok()) << inherit_config.status();
    EXPECT_THAT(inherit_config->args,
                ElementsAre("-fishtank", "5554", "-verbose", "-qt-hide-window"));
    EXPECT_EQ(inherit_config->stdio_mode, ::goldfish::async::LaunchConfig::StdioMode::kInherit);
}

TEST(LaunchFishtankTest,
     CheckAndLogFishtankExitReturnsOkOnExpectedOrCleanExitAndLogsFailureOtherwise) {
    EXPECT_TRUE(CheckAndLogFishtankExit(/*exit_status=*/1, /*term_signal=*/0,
                                        /*shutdown_in_progress=*/true)
                        .ok());
    EXPECT_TRUE(CheckAndLogFishtankExit(/*exit_status=*/0, /*term_signal=*/0,
                                        /*shutdown_in_progress=*/false)
                        .ok());

    absl::ScopedMockLog log(absl::MockLogDefault::kIgnoreUnexpected);
    EXPECT_CALL(log, Log(absl::LogSeverity::kError, _,
                         HasSubstr("Fishtank (UI) exited unexpectedly with status 42")))
            .Times(1);
    log.StartCapturingLogs();
    const absl::Status status = CheckAndLogFishtankExit(/*exit_status=*/42, /*term_signal=*/0,
                                                        /*shutdown_in_progress=*/false);
    log.StopCapturingLogs();
    EXPECT_TRUE(absl::IsInternal(status)) << status;
}

#ifdef _WIN32
TEST(LaunchFishtankTest, FormatsWindowsNtStatusExitCodesInHexAlongsideDecimal) {
    const absl::Status unsigned_status = CheckAndLogFishtankExit(
            /*exit_status=*/0xC0000135LL, /*term_signal=*/0, /*shutdown_in_progress=*/false);
    EXPECT_THAT(unsigned_status.message(), HasSubstr("(0xC0000135)"));

    const absl::Status signed_status = CheckAndLogFishtankExit(
            /*exit_status=*/static_cast<int32_t>(0xC0000135U), /*term_signal=*/0,
            /*shutdown_in_progress=*/false);
    EXPECT_THAT(signed_status.message(), HasSubstr("(0xC0000135)"));
}
#endif

}  // namespace
}  // namespace goldfish::launcher::fishtank
