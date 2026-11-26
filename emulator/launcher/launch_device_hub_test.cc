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

constexpr std::string_view kNonAsciiBinaryUtf8 = "/tmp/täst_中文_🚀/android-device-hub";
constexpr std::string_view kNonAsciiDiscoveryUtf8 = "/tmp/测试_🚀_é/avd/running";

TEST(LaunchDeviceHubTest, BuildsWindowedConfigWithProtocolV1InheritedEnvAndDiscoveryDir) {
    const std::filesystem::path binary_path(kNonAsciiBinaryUtf8);
    const std::filesystem::path discovery_dir(kNonAsciiDiscoveryUtf8);
    auto config = BuildWindowedLaunchConfig({
        .device_hub_binary = binary_path,
        .serial_number = 5554,
        .discovery_directory = discovery_dir,
    });
    ASSERT_TRUE(config.ok()) << config.status();

    EXPECT_EQ(config->exe_path, binary_path);
    EXPECT_THAT(config->args,
                ElementsAre("--emulator", "--protocol", "v1", "--emulator-serial-port", "5554"));
    EXPECT_TRUE(config->inherit_environment);
    EXPECT_THAT(config->environment, Contains(Pair("AEMU_EXTENDED_CONTROLS", "1")));
    EXPECT_THAT(config->environment,
                Contains(Pair("ANDROID_EMULATOR_DISCOVERY_DIR", kNonAsciiDiscoveryUtf8)));
    EXPECT_TRUE(config->new_process_group);
    EXPECT_EQ(config->stdio_mode, ::goldfish::async::LaunchConfig::StdioMode::kNone);
}

TEST(LaunchDeviceHubTest, BuildsEmbeddedConfigWithStudioEmbeddedModeInheritedEnvAndDiscoveryDir) {
    const std::filesystem::path binary_path(kNonAsciiBinaryUtf8);
    const std::filesystem::path discovery_dir(kNonAsciiDiscoveryUtf8);
    auto config = BuildEmbeddedLaunchConfig({
        .device_hub_binary = binary_path,
        .serial_number = 5554,
        .discovery_directory = discovery_dir,
        .verbose = true,
    });
    ASSERT_TRUE(config.ok()) << config.status();

    EXPECT_EQ(config->exe_path, binary_path);
    EXPECT_THAT(config->args, ElementsAre("--emulator-serial-port", "5554", "--config",
                                          "android-studio-embedded", "--protocol", "v1"));
    EXPECT_TRUE(config->inherit_environment);
    EXPECT_THAT(config->environment, Contains(Pair("AEMU_EXTENDED_CONTROLS", "1")));
    EXPECT_THAT(config->environment,
                Contains(Pair("ANDROID_EMULATOR_DISCOVERY_DIR", kNonAsciiDiscoveryUtf8)));
    EXPECT_TRUE(config->new_process_group);
    EXPECT_EQ(config->stdio_mode, ::goldfish::async::LaunchConfig::StdioMode::kInherit);
}

TEST(LaunchDeviceHubTest, OmitsDiscoveryDirEnvWhenEmpty) {
    auto config = BuildEmbeddedLaunchConfig({
        .device_hub_binary = std::filesystem::path("/bin/adh"),
        .serial_number = 5554,
    });
    ASSERT_TRUE(config.ok()) << config.status();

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

    auto config = BuildEmbeddedLaunchConfig({
        .device_hub_binary = std::filesystem::path("/bin/adh"),
        .serial_number = 5554,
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

    auto config = BuildEmbeddedLaunchConfig({
        .device_hub_binary = std::filesystem::path("/bin/adh"),
        .serial_number = 5554,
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

    auto config = BuildWindowedLaunchConfig({
        .device_hub_binary = std::filesystem::path("/bin/adh"),
        .serial_number = 5554,
        .excluded_library_dirs = {emu_lib, emu_lib64},
    });
    ASSERT_TRUE(config.ok()) << config.status();
    EXPECT_THAT(config->environment, Contains(Pair(lib_var, "")));
}

TEST(LaunchDeviceHubTest, LeavesLibrarySearchPathUntouchedWhenUnsetOrNoMatch) {
    android::base::TestSystem sys("");
    const std::string lib_var = android::base::System::k_library_search_list_env_var_name;
    const std::filesystem::path emu_lib("/opt/emulator/lib");

    auto unset_config = BuildWindowedLaunchConfig({
        .device_hub_binary = std::filesystem::path("/bin/adh"),
        .serial_number = 5554,
        .excluded_library_dirs = {emu_lib},
    });
    ASSERT_TRUE(unset_config.ok()) << unset_config.status();
    EXPECT_THAT(unset_config->environment, Not(Contains(Key(lib_var))));

    sys.EnvSet(lib_var, "/custom/lib");
    auto unmatched_config = BuildWindowedLaunchConfig({
        .device_hub_binary = std::filesystem::path("/bin/adh"),
        .serial_number = 5554,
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

    auto config = BuildEmbeddedLaunchConfig({
        .device_hub_binary = std::filesystem::path(R"(C:\Emulator\android-device-hub.exe)"),
        .serial_number = 5554,
        .excluded_library_dirs = {std::filesystem::path(R"(C:\emulator\lib)"),
                                  std::filesystem::path(R"(C:\EMULATOR\LIB64)")},
    });
    ASSERT_TRUE(config.ok()) << config.status();
    EXPECT_THAT(config->environment, Contains(Pair(lib_var, R"(C:\Windows\System32)")));
}
#endif

TEST(LaunchDeviceHubTest, RejectsInvalidBinaryPathOrSerialPort) {
    EXPECT_THAT(
            BuildWindowedLaunchConfig({.serial_number = 5554}),
            StatusIs(absl::StatusCode::kInvalidArgument, HasSubstr("executable path is empty")));
    EXPECT_THAT(BuildWindowedLaunchConfig({.device_hub_binary = std::filesystem::path("/bin/adh"),
                                           .serial_number = 0}),
                StatusIs(absl::StatusCode::kInvalidArgument, HasSubstr("serial port 0")));
    EXPECT_THAT(BuildWindowedLaunchConfig({.device_hub_binary = std::filesystem::path("/bin/adh"),
                                           .serial_number = 70000}),
                StatusIs(absl::StatusCode::kInvalidArgument, HasSubstr("serial port 70000")));
    EXPECT_THAT(
            BuildEmbeddedLaunchConfig({.serial_number = 5554}),
            StatusIs(absl::StatusCode::kInvalidArgument, HasSubstr("executable path is empty")));
    EXPECT_THAT(BuildEmbeddedLaunchConfig({.device_hub_binary = std::filesystem::path("/bin/adh"),
                                           .serial_number = 0}),
                StatusIs(absl::StatusCode::kInvalidArgument, HasSubstr("serial port 0")));
    EXPECT_THAT(BuildEmbeddedLaunchConfig({.device_hub_binary = std::filesystem::path("/bin/adh"),
                                           .serial_number = 70000}),
                StatusIs(absl::StatusCode::kInvalidArgument, HasSubstr("serial port 70000")));
}

TEST(LaunchDeviceHubTest, ConfiguresPipeCallbackWhenNotVerboseAndIgnoresCallbackWhenVerbose) {
    std::string captured;
    auto piped_config = BuildWindowedLaunchConfig({
        .device_hub_binary = std::filesystem::path(kNonAsciiBinaryUtf8),
        .serial_number = 5554,
        .verbose = false,
        .output_callback = [&](std::string_view chunk) { captured.append(chunk); },
    });
    ASSERT_TRUE(piped_config.ok()) << piped_config.status();
    EXPECT_EQ(piped_config->stdio_mode, ::goldfish::async::LaunchConfig::StdioMode::kPipe);
    EXPECT_TRUE(piped_config->redirect_stderr_to_stdout);
    ASSERT_NE(piped_config->pipe_stdout_callback, nullptr);
    EXPECT_EQ(piped_config->pipe_stderr_callback, nullptr);
    piped_config->pipe_stdout_callback("electron startup error");
    EXPECT_EQ(captured, "electron startup error");

    auto verbose_config = BuildEmbeddedLaunchConfig({
        .device_hub_binary = std::filesystem::path(kNonAsciiBinaryUtf8),
        .serial_number = 5554,
        .verbose = true,
        .output_callback = [&](std::string_view chunk) { captured.append(chunk); },
    });
    ASSERT_TRUE(verbose_config.ok()) << verbose_config.status();
    EXPECT_EQ(verbose_config->stdio_mode, ::goldfish::async::LaunchConfig::StdioMode::kInherit);
    EXPECT_EQ(verbose_config->pipe_stdout_callback, nullptr);
    EXPECT_EQ(verbose_config->pipe_stderr_callback, nullptr);
}

TEST(LaunchDeviceHubTest, ClassifiesWindowedExitOutcomesAndLogsBufferedOutputOnFailure) {
    using Contents = android::goldfish::OutputBuffer::Contents;

    const ExitOutcome during_shutdown = ClassifyWindowedExit(
            /*exit_status=*/1, /*term_signal=*/0, /*shutdown_in_progress=*/true,
            Contents{.text = "ignored during shutdown\n"});
    EXPECT_EQ(during_shutdown.disposition, ExitDisposition::kIgnoredDuringShutdown);
    EXPECT_TRUE(during_shutdown.status.ok());

    const ExitOutcome clean_close = ClassifyWindowedExit(
            /*exit_status=*/0, /*term_signal=*/0, /*shutdown_in_progress=*/false,
            Contents{.text = "ignored on clean close\n"});
    EXPECT_EQ(clean_close.disposition, ExitDisposition::kStopEmulatorCleanly);
    EXPECT_TRUE(clean_close.status.ok());

    absl::ScopedMockLog log(absl::MockLogDefault::kIgnoreUnexpected);
    EXPECT_CALL(log,
                Log(absl::LogSeverity::kError, _,
                    HasSubstr("Android Device Hub UI process exited unexpectedly with status 42")))
            .Times(1);
    EXPECT_CALL(log, Log(absl::LogSeverity::kError, _,
                         HasSubstr("[android-device-hub] ... (earlier output truncated) ...")))
            .Times(1);
    EXPECT_CALL(log, Log(absl::LogSeverity::kError, _,
                         HasSubstr("[android-device-hub] Missing X server or $DISPLAY")))
            .Times(1);
    EXPECT_CALL(log, Log(absl::LogSeverity::kError, _,
                         HasSubstr("terminated unexpectedly with signal 9")))
            .Times(1);
    log.StartCapturingLogs();
    const ExitOutcome non_zero = ClassifyWindowedExit(
            /*exit_status=*/42, /*term_signal=*/0, /*shutdown_in_progress=*/false,
            Contents{.text = "Missing X server or $DISPLAY\r\n", .truncated = true});
    const ExitOutcome signaled = ClassifyWindowedExit(
            /*exit_status=*/0, /*term_signal=*/9, /*shutdown_in_progress=*/false, Contents{});
    log.StopCapturingLogs();

    EXPECT_EQ(non_zero.disposition, ExitDisposition::kUnexpectedFailure);
    EXPECT_THAT(non_zero.status, StatusIs(absl::StatusCode::kInternal, HasSubstr("-no-window")));
    EXPECT_EQ(signaled.disposition, ExitDisposition::kUnexpectedFailure);
    EXPECT_THAT(signaled.status, StatusIs(absl::StatusCode::kInternal, HasSubstr("signal 9")));

    // When output overflows the ring buffer and the retained tail contains only
    // whitespace/newlines, do not emit a header with only a truncation banner.
    absl::ScopedMockLog blank_tail_log(absl::MockLogDefault::kIgnoreUnexpected);
    EXPECT_CALL(blank_tail_log,
                Log(absl::LogSeverity::kError, _,
                    HasSubstr("Android Device Hub UI process exited unexpectedly with status 7")))
            .Times(1);
    EXPECT_CALL(blank_tail_log,
                Log(absl::LogSeverity::kError, _, HasSubstr("Android Device Hub output:")))
            .Times(0);
    EXPECT_CALL(blank_tail_log,
                Log(absl::LogSeverity::kError, _, HasSubstr("earlier output truncated")))
            .Times(0);
    blank_tail_log.StartCapturingLogs();
    const ExitOutcome blank_tail = ClassifyWindowedExit(
            /*exit_status=*/7, /*term_signal=*/0, /*shutdown_in_progress=*/false,
            Contents{.text = "   \r\n\n", .truncated = true});
    blank_tail_log.StopCapturingLogs();
    EXPECT_EQ(blank_tail.disposition, ExitDisposition::kUnexpectedFailure);
}

TEST(LaunchDeviceHubTest,
     LogsWarningAndBufferedOutputOnlyForUnexpectedEmbeddedExitOutsideShutdown) {
    using Contents = android::goldfish::OutputBuffer::Contents;

    absl::ScopedMockLog log(absl::MockLogDefault::kIgnoreUnexpected);
    EXPECT_CALL(log, Log(absl::LogSeverity::kError, _, _)).Times(0);
    EXPECT_CALL(log, Log(absl::LogSeverity::kWarning, _, HasSubstr("ignored"))).Times(0);
    EXPECT_CALL(log, Log(absl::LogSeverity::kWarning, _,
                         HasSubstr("Embedded Android Device Hub helper exited unexpectedly with "
                                   "status 17")))
            .Times(1);
    EXPECT_CALL(log, Log(absl::LogSeverity::kWarning, _,
                         HasSubstr("[android-device-hub] helper crash line")))
            .Times(1);
    EXPECT_CALL(log, Log(absl::LogSeverity::kWarning, _,
                         HasSubstr("Embedded Android Device Hub helper terminated unexpectedly "
                                   "with signal 11")))
            .Times(1);
    log.StartCapturingLogs();
    LogEmbeddedExit(/*exit_status=*/17, /*term_signal=*/0, /*shutdown_in_progress=*/true,
                    Contents{.text = "ignored during shutdown\n"});
    LogEmbeddedExit(/*exit_status=*/0, /*term_signal=*/0, /*shutdown_in_progress=*/false,
                    Contents{.text = "ignored on clean exit\n"});
    LogEmbeddedExit(/*exit_status=*/17, /*term_signal=*/0, /*shutdown_in_progress=*/false,
                    Contents{.text = "helper crash line\n"});
    LogEmbeddedExit(/*exit_status=*/0, /*term_signal=*/11, /*shutdown_in_progress=*/false,
                    Contents{});
    log.StopCapturingLogs();
}

#ifdef _WIN32
TEST(LaunchDeviceHubTest, FormatsWindowsNtStatusExitCodesInHexAlongsideDecimal) {
    using Contents = android::goldfish::OutputBuffer::Contents;
    const ExitOutcome unsigned_outcome = ClassifyWindowedExit(
            /*exit_status=*/0xC0000135LL, /*term_signal=*/0, /*shutdown_in_progress=*/false,
            Contents{});
    EXPECT_THAT(unsigned_outcome.status.message(), HasSubstr("(0xC0000135)"));

    const ExitOutcome signed_outcome = ClassifyWindowedExit(
            /*exit_status=*/static_cast<int32_t>(0xC0000135U), /*term_signal=*/0,
            /*shutdown_in_progress=*/false, Contents{});
    EXPECT_THAT(signed_outcome.status.message(), HasSubstr("(0xC0000135)"));
}
#endif

}  // namespace
}  // namespace goldfish::launcher::device_hub
