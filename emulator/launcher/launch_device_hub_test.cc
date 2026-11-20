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
#ifdef _WIN32
#include "goldfish/parsing/utf16.h"
#endif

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

std::filesystem::path MakePathFromUtf8(std::string_view utf8) {
#ifdef _WIN32
    return std::filesystem::path(::goldfish::parsing::Utf8ToUtf16(utf8));
#else
    return std::filesystem::path(utf8);
#endif
}

// Non-ASCII UTF-8 paths expressed with explicit hex escapes so behavior does
// not depend on MSVC source code-page handling.
constexpr std::string_view kNonAsciiBinaryUtf8 =
        "/tmp/t\xC3\xA4st_\xE4\xB8\xAD\xE6\x96\x87_\xF0\x9F\x9A\x80/android-device-hub";
constexpr std::string_view kNonAsciiDiscoveryUtf8 =
        "/tmp/\xE6\xB5\x8B\xE8\xAF\x95_\xF0\x9F\x9A\x80_\xC3\xA9/avd/running";

TEST(LaunchDeviceHubTest, BuildsWindowedConfigWithProtocolV1InheritedEnvAndDiscoveryDir) {
    const std::filesystem::path binary_path = MakePathFromUtf8(kNonAsciiBinaryUtf8);
    const std::filesystem::path discovery_dir = MakePathFromUtf8(kNonAsciiDiscoveryUtf8);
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
    const std::filesystem::path binary_path = MakePathFromUtf8(kNonAsciiBinaryUtf8);
    const std::filesystem::path discovery_dir = MakePathFromUtf8(kNonAsciiDiscoveryUtf8);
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
    constexpr std::string_view kEmuLibUtf8 =
            "/opt/\xE6\xB5\x8B\xE8\xAF\x95_\xF0\x9F\x9A\x80_\xC3\xA9/emulator/lib";
    constexpr std::string_view kEmuLib64Utf8 =
            "/opt/\xE6\xB5\x8B\xE8\xAF\x95_\xF0\x9F\x9A\x80_\xC3\xA9/emulator/lib64";
    constexpr std::string_view kCallerDirA = "/custom/\xE7\x94\xA8\xE6\x88\xB7_\xC3\xA9/libs";
    constexpr std::string_view kCallerDirB = "/usr/local/lib";
    const std::filesystem::path emu_lib = MakePathFromUtf8(kEmuLibUtf8);
    const std::filesystem::path emu_lib64 = MakePathFromUtf8(kEmuLib64Utf8);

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
