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
#include <string>
#include <string_view>

#include "absl/base/log_severity.h"
#include "absl/log/scoped_mock_log.h"
#include "absl/status/status.h"
#include "absl/status/status_matchers.h"
#include "absl/strings/str_cat.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

#include "android/base/system.h"
#include "android/base/testing/test_system.h"
#include "goldfish/async/launch_config.h"
#include "output_buffer.h"

namespace goldfish::launcher::device_hub {
namespace {

using ::absl_testing::StatusIs;
using ::testing::_;
using ::testing::Contains;
using ::testing::ElementsAre;
using ::testing::HasSubstr;
using ::testing::Key;
using ::testing::Not;
using ::testing::Pair;

#ifdef _WIN32
constexpr char kPathSep[] = ";";
#else
constexpr char kPathSep[] = ":";
#endif

constexpr std::string_view kNonAsciiBinaryUtf8 = "/tmp/täst_中文_🚀/bin/android";
constexpr std::string_view kNonAsciiSdkUtf8 = "/tmp/测试_🚀_é/sdk";
constexpr std::string_view kNonAsciiDiscoveryUtf8 = "/tmp/测试_🚀_é/avd/running";

TEST(LaunchDeviceHubTest, BuildsConfigWithSdkNoMetricsInheritedEnvAndDiscoveryDir) {
    const std::filesystem::path binary_path(kNonAsciiBinaryUtf8);
    const std::filesystem::path sdk_dir(kNonAsciiSdkUtf8);
    const std::filesystem::path discovery_dir(kNonAsciiDiscoveryUtf8);
    auto config = BuildLaunchConfig({
        .android_cli_binary = binary_path,
        .sdk_directory = sdk_dir,
        .discovery_directory = discovery_dir,
        .disable_metrics = true,
    });
    ASSERT_TRUE(config.ok()) << config.status();

    EXPECT_EQ(config->exe_path, binary_path);
    EXPECT_THAT(config->args,
                ElementsAre("--sdk", sdk_dir.string(), "--no-metrics", "device", "hub"));
    EXPECT_TRUE(config->inherit_environment);
    EXPECT_THAT(config->environment, Contains(Pair("AEMU_EXTENDED_CONTROLS", "1")));
    EXPECT_THAT(config->environment,
                Contains(Pair("ANDROID_EMULATOR_DISCOVERY_DIR", discovery_dir.string())));
    EXPECT_TRUE(config->new_process_group);
    EXPECT_EQ(config->stdio_mode, ::goldfish::async::LaunchConfig::StdioMode::kNone);
}

TEST(LaunchDeviceHubTest, OmitsOptionalSdkNoMetricsAndDiscoveryDirWhenUnset) {
    auto config = BuildLaunchConfig({
        .android_cli_binary = std::filesystem::path("/bin/android"),
    });
    ASSERT_TRUE(config.ok()) << config.status();

    EXPECT_THAT(config->args, ElementsAre("device", "hub"));
    EXPECT_TRUE(config->inherit_environment);
    EXPECT_THAT(config->environment, Contains(Pair("AEMU_EXTENDED_CONTROLS", "1")));
    EXPECT_THAT(config->environment, Not(Contains(Key("ANDROID_EMULATOR_DISCOVERY_DIR"))));
    EXPECT_EQ(config->stdio_mode, ::goldfish::async::LaunchConfig::StdioMode::kNone);
}

TEST(LaunchDeviceHubTest, StripsExcludedLibraryDirsAndPreservesCallerEntries) {
    android::base::TestSystem sys("");
    const std::string lib_var = android::base::System::k_library_search_list_env_var_name;
    constexpr std::string_view kEmuLibUtf8 = "/opt/测试_🚀_é/emulator/lib";
    constexpr std::string_view kEmuLib64Utf8 = "/opt/测试_🚀_é/emulator/lib64";
    constexpr std::string_view kCallerDirA = "/custom/用户_é/libs";
    constexpr std::string_view kCallerDirB = "/usr/local/lib";
    const std::filesystem::path emu_lib(kEmuLibUtf8);
    const std::filesystem::path emu_lib64(kEmuLib64Utf8);

    // Trailing slash variant on emu_lib should still be stripped.
    sys.EnvSet(lib_var, absl::StrCat(kEmuLib64Utf8, kPathSep, kEmuLibUtf8, "/", kPathSep,
                                     kCallerDirA, kPathSep, kCallerDirB));

    auto config = BuildLaunchConfig({
        .android_cli_binary = std::filesystem::path("/bin/android"),
        .excluded_library_dirs = {emu_lib, emu_lib64},
    });
    ASSERT_TRUE(config.ok()) << config.status();
    EXPECT_THAT(config->environment,
                Contains(Pair(lib_var, absl::StrCat(kCallerDirA, kPathSep, kCallerDirB))));
}

TEST(LaunchDeviceHubTest, PreservesMalformedNonUtf8LibrarySearchEntryWithoutCrashing) {
    android::base::TestSystem sys("");
    const std::string lib_var = android::base::System::k_library_search_list_env_var_name;
#ifdef _WIN32
    const std::filesystem::path emu_lib64(R"(C:\emulator\lib64)");
    const std::string non_utf8_dir = "C:\\Users\\Jos\xE9\\bin";
#else
    const std::filesystem::path emu_lib64("/opt/emulator/lib64");
    const std::string non_utf8_dir = "/opt/Jos\xE9/lib";
#endif
    sys.EnvSet(lib_var, absl::StrCat(emu_lib64.string(), kPathSep, non_utf8_dir));

    auto config = BuildLaunchConfig({
        .android_cli_binary = std::filesystem::path("/bin/android"),
        .excluded_library_dirs = {emu_lib64},
    });
    ASSERT_TRUE(config.ok()) << config.status();
    EXPECT_THAT(config->environment, Contains(Pair(lib_var, non_utf8_dir)));
}

TEST(LaunchDeviceHubTest, ClearsLibrarySearchPathWhenOnlyExcludedDirsPresent) {
    android::base::TestSystem sys("");
    const std::string lib_var = android::base::System::k_library_search_list_env_var_name;
    const std::filesystem::path emu_lib("/opt/emulator/lib");
    const std::filesystem::path emu_lib64("/opt/emulator/lib64");

    sys.EnvSet(lib_var, absl::StrCat(emu_lib64.string(), kPathSep, emu_lib.string()));

    auto config = BuildLaunchConfig({
        .android_cli_binary = std::filesystem::path("/bin/android"),
        .excluded_library_dirs = {emu_lib, emu_lib64},
    });
    ASSERT_TRUE(config.ok()) << config.status();
    EXPECT_THAT(config->environment, Contains(Pair(lib_var, "")));
}

TEST(LaunchDeviceHubTest, LeavesLibrarySearchPathUntouchedWhenUnsetOrNoMatch) {
    android::base::TestSystem sys("");
    const std::string lib_var = android::base::System::k_library_search_list_env_var_name;
    const std::filesystem::path emu_lib("/opt/emulator/lib");

    auto unset_config = BuildLaunchConfig({
        .android_cli_binary = std::filesystem::path("/bin/android"),
        .excluded_library_dirs = {emu_lib},
    });
    ASSERT_TRUE(unset_config.ok()) << unset_config.status();
    EXPECT_THAT(unset_config->environment, Not(Contains(Key(lib_var))));

    sys.EnvSet(lib_var, "/custom/lib");
    auto unmatched_config = BuildLaunchConfig({
        .android_cli_binary = std::filesystem::path("/bin/android"),
        .excluded_library_dirs = {emu_lib},
    });
    ASSERT_TRUE(unmatched_config.ok()) << unmatched_config.status();
    EXPECT_THAT(unmatched_config->environment, Not(Contains(Key(lib_var))));
}

#ifdef _WIN32
TEST(LaunchDeviceHubTest, StripsExcludedLibraryDirsCaseInsensitivelyOnWindows) {
    android::base::TestSystem sys("");
    const std::string lib_var = android::base::System::k_library_search_list_env_var_name;
    sys.EnvSet(lib_var, R"("C:\Emulator\Lib64";c:/emulator/lib;C:\Windows\System32)");

    auto config = BuildLaunchConfig({
        .android_cli_binary = std::filesystem::path(R"(C:\Emulator\bin\android.exe)"),
        .excluded_library_dirs = {std::filesystem::path(R"(C:\emulator\lib)"),
                                  std::filesystem::path(R"(C:\EMULATOR\LIB64)")},
    });
    ASSERT_TRUE(config.ok()) << config.status();
    EXPECT_THAT(config->environment, Contains(Pair(lib_var, R"(C:\Windows\System32)")));
}
#endif

TEST(LaunchDeviceHubTest, RejectsEmptyBinaryPath) {
    EXPECT_THAT(BuildLaunchConfig({}), StatusIs(absl::StatusCode::kInvalidArgument,
                                                HasSubstr("Android CLI executable path is empty")));
}

TEST(LaunchDeviceHubTest, ConfiguresPipeCallbackWhenNotVerboseAndIgnoresCallbackWhenVerbose) {
    std::string captured;
    auto piped_config = BuildLaunchConfig({
        .android_cli_binary = std::filesystem::path(kNonAsciiBinaryUtf8),
        .verbose = false,
        .output_callback = [&](std::string_view chunk) { captured.append(chunk); },
    });
    ASSERT_TRUE(piped_config.ok()) << piped_config.status();
    EXPECT_EQ(piped_config->stdio_mode, ::goldfish::async::LaunchConfig::StdioMode::kPipe);
    EXPECT_TRUE(piped_config->redirect_stderr_to_stdout);
    ASSERT_NE(piped_config->pipe_stdout_callback, nullptr);
    EXPECT_EQ(piped_config->pipe_stderr_callback, nullptr);
    piped_config->pipe_stdout_callback("android-cli download error");
    EXPECT_EQ(captured, "android-cli download error");

    auto verbose_config = BuildLaunchConfig({
        .android_cli_binary = std::filesystem::path(kNonAsciiBinaryUtf8),
        .verbose = true,
        .output_callback = [&](std::string_view chunk) { captured.append(chunk); },
    });
    ASSERT_TRUE(verbose_config.ok()) << verbose_config.status();
    EXPECT_EQ(verbose_config->stdio_mode, ::goldfish::async::LaunchConfig::StdioMode::kInherit);
    EXPECT_EQ(verbose_config->pipe_stdout_callback, nullptr);
    EXPECT_EQ(verbose_config->pipe_stderr_callback, nullptr);
}

TEST(LaunchDeviceHubTest, LogsWarningAndBufferedOutputOnlyForUnexpectedExitOutsideShutdown) {
    using Contents = android::goldfish::OutputBuffer::Contents;
    const std::filesystem::path cli_binary(kNonAsciiBinaryUtf8);

    absl::ScopedMockLog log(absl::MockLogDefault::kIgnoreUnexpected);
    EXPECT_CALL(log, Log(absl::LogSeverity::kError, _, _)).Times(0);
    EXPECT_CALL(log, Log(absl::LogSeverity::kWarning, _, HasSubstr("ignored"))).Times(0);
    EXPECT_CALL(log,
                Log(absl::LogSeverity::kInfo, _,
                    HasSubstr("Closing the Android Device Hub window does not stop the emulator")))
            .Times(1);
    EXPECT_CALL(log,
                Log(absl::LogSeverity::kWarning, _,
                    testing::AllOf(HasSubstr("Failed to start Android Device Hub via"),
                                   HasSubstr("exited unexpectedly with status 42"),
                                   HasSubstr("Network access is required to download Android CLI "
                                             "and Android Device Hub"),
                                   HasSubstr("-no-window"))))
            .Times(1);
    EXPECT_CALL(log, Log(absl::LogSeverity::kWarning, _,
                         HasSubstr("[android-cli] ... (earlier output truncated) ...")))
            .Times(1);
    EXPECT_CALL(log, Log(absl::LogSeverity::kWarning, _,
                         HasSubstr("[android-cli] Failed to download from https://")))
            .Times(1);
    EXPECT_CALL(log, Log(absl::LogSeverity::kWarning, _,
                         testing::AllOf(HasSubstr("Failed to start Android Device Hub via"),
                                        HasSubstr("terminated unexpectedly with signal 9"))))
            .Times(1);
    log.StartCapturingLogs();
    LogLaunchExit(/*exit_status=*/1, /*term_signal=*/0, /*shutdown_in_progress=*/true, cli_binary,
                  Contents{.text = "ignored during shutdown\n"});
    LogLaunchExit(/*exit_status=*/0, /*term_signal=*/0, /*shutdown_in_progress=*/false, cli_binary,
                  Contents{.text = "ignored on clean hand-off\n"});
    LogLaunchExit(/*exit_status=*/42, /*term_signal=*/0, /*shutdown_in_progress=*/false, cli_binary,
                  Contents{.text = "Failed to download from https://dl.google.com\r\n",
                           .truncated = true});
    LogLaunchExit(/*exit_status=*/0, /*term_signal=*/9, /*shutdown_in_progress=*/false, cli_binary,
                  Contents{});
    log.StopCapturingLogs();

    // When output overflows the ring buffer and the retained tail contains only
    // whitespace/newlines, do not emit a header with only a truncation banner.
    absl::ScopedMockLog blank_tail_log(absl::MockLogDefault::kIgnoreUnexpected);
    EXPECT_CALL(blank_tail_log,
                Log(absl::LogSeverity::kWarning, _, HasSubstr("exited unexpectedly with status 7")))
            .Times(1);
    EXPECT_CALL(blank_tail_log,
                Log(absl::LogSeverity::kWarning, _, HasSubstr("Android CLI output:")))
            .Times(0);
    EXPECT_CALL(blank_tail_log,
                Log(absl::LogSeverity::kWarning, _, HasSubstr("earlier output truncated")))
            .Times(0);
    blank_tail_log.StartCapturingLogs();
    LogLaunchExit(/*exit_status=*/7, /*term_signal=*/0, /*shutdown_in_progress=*/false, cli_binary,
                  Contents{.text = "   \r\n\n", .truncated = true});
    blank_tail_log.StopCapturingLogs();
}

#ifdef _WIN32
TEST(LaunchDeviceHubTest, FormatsWindowsNtStatusExitCodesInHexAlongsideDecimal) {
    using Contents = android::goldfish::OutputBuffer::Contents;
    absl::ScopedMockLog log(absl::MockLogDefault::kIgnoreUnexpected);
    EXPECT_CALL(log, Log(absl::LogSeverity::kWarning, _, HasSubstr("(0xC0000135)"))).Times(2);
    log.StartCapturingLogs();
    const std::filesystem::path cli_binary(R"(C:\Emulator\bin\android.exe)");
    LogLaunchExit(/*exit_status=*/0xC0000135LL, /*term_signal=*/0, /*shutdown_in_progress=*/false,
                  cli_binary, Contents{});
    LogLaunchExit(/*exit_status=*/static_cast<int32_t>(0xC0000135U), /*term_signal=*/0,
                  /*shutdown_in_progress=*/false, cli_binary, Contents{});
    log.StopCapturingLogs();
}
#endif

}  // namespace
}  // namespace goldfish::launcher::device_hub
