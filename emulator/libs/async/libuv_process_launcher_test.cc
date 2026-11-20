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

#include "goldfish/async/libuv_process_launcher.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "absl/base/log_severity.h"
#include "absl/cleanup/cleanup.h"
#include "absl/log/scoped_mock_log.h"
#include "absl/status/status_matchers.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_join.h"
#include "absl/strings/str_split.h"
#include "absl/synchronization/notification.h"
#include "absl/time/clock.h"
#include "absl/time/time.h"

#include "android/base/bazel_info.h"
#include "android/base/system.h"
#include "android/base/testing/test_temp_dir.h"
#include "goldfish/async/launch_config.h"
#include "goldfish/async/libuv_event_loop.h"
#include "goldfish/async/process_launcher.h"
#include "goldfish/file/file.h"
#include "uv.h"

namespace goldfish::async {
namespace {

using ::testing::_;
using ::testing::ElementsAre;
using ::testing::HasSubstr;

constexpr absl::Duration kExitTimeout = absl::Seconds(10);

#ifdef _WIN32
constexpr std::string_view kExeSuffix = ".exe";
#else
constexpr std::string_view kExeSuffix = "";
#endif

std::filesystem::path GetSleepExePath() {
    if (android::base::Bazel::InBazel()) {
        return std::filesystem::path(android::base::Bazel::RunfilesPath(
                absl::StrCat("goldfish+/emulator/libs/process/sleep_emu", kExeSuffix)));
    }
    return std::filesystem::path(android::base::System::Get()->EnvGet("SLEEP_EMU_PATH"));
}

TEST(LibuvProcessLauncherTest, PipedChildDestroyedAfterLoopShutdownClosesCleanly) {
    const std::filesystem::path sleep_exe = GetSleepExePath();
    ASSERT_FALSE(sleep_exe.empty());
    ASSERT_TRUE(android::base::file::exists(sleep_exe));

    android::base::TestTempDir temp_dir("process_launcher_test");
    const std::filesystem::path stdout_path =
            temp_dir.MakeSubPath(std::filesystem::path(std::u8string_view(u8"stdout-テスト.log")));

    auto loop = LibuvEventLoop::Create("ProcessLauncherTest");
    auto launcher = std::make_unique<UvProcessLauncher>(*loop);
    std::thread runner([&]() { (void)loop->Run(); });

    absl::Notification exited;
    std::atomic<int64_t> exit_code{-1};

    absl::StatusOr<std::unique_ptr<ManagedProcess>> child = loop->PostAndWait([&]() {
        LaunchConfig config;
        config.exe_path = sleep_exe;
        config.args = {"--sleep=10ms", "--msg_std_out=hello-テスト"};
        config.daemon = false;
        config.stdio_mode = LaunchConfig::StdioMode::kPipe;
        config.pipe_stdout_path = stdout_path;
        return launcher->Launch(config, [&](int64_t status, int /*term_signal*/) {
            exit_code.store(status);
            exited.Notify();
        });
    });
    ASSERT_THAT(child, absl_testing::IsOk());

    ASSERT_TRUE(exited.WaitForNotificationWithTimeout(kExitTimeout));
    EXPECT_EQ(exit_code.load(), 0);

    ASSERT_THAT(loop->ShutdownAndWait(EventLoop::kDefaultShutdownTimeout), absl_testing::IsOk());
    runner.join();

    // Mirror Launcher teardown order: ManagedProcess and UvProcessLauncher are
    // destroyed after Run() has exited, then LibuvEventLoop is destroyed.
    child->reset();
    launcher.reset();
    EXPECT_TRUE(android::base::file::exists(stdout_path));

    absl::ScopedMockLog log(absl::MockLogDefault::kIgnoreUnexpected);
    EXPECT_CALL(log, Log(absl::LogSeverity::kWarning, _, HasSubstr("Failed to close uv_loop")))
            .Times(0);
    log.StartCapturingLogs();

    loop.reset();

    log.StopCapturingLogs();
}

TEST(LibuvProcessLauncherTest, DetachedProcessDestroyedAfterLoopShutdownClosesCleanly) {
    const std::filesystem::path sleep_exe = GetSleepExePath();
    ASSERT_FALSE(sleep_exe.empty());
    ASSERT_TRUE(android::base::file::exists(sleep_exe));

    auto loop = LibuvEventLoop::Create("DetachedProcessTest");
    auto launcher = std::make_unique<UvProcessLauncher>(*loop);
    std::thread runner([&]() { (void)loop->Run(); });

    absl::StatusOr<std::unique_ptr<ManagedProcess>> child =
            loop->PostAndWait([&]() -> absl::StatusOr<std::unique_ptr<ManagedProcess>> {
                LaunchConfig config;
                config.exe_path = sleep_exe;
                config.args = {"--sleep=50ms"};
                config.daemon = true;
                config.stdio_mode = LaunchConfig::StdioMode::kPipe;
                auto process = launcher->Launch(config, [](int64_t /*status*/, int /*signal*/) {});
                if (process.ok()) {
                    launcher->ForgetProcess(**process);
                }
                return process;
            });
    ASSERT_THAT(child, absl_testing::IsOk());

    ASSERT_THAT(loop->ShutdownAndWait(EventLoop::kDefaultShutdownTimeout), absl_testing::IsOk());
    runner.join();

    child->reset();
    launcher.reset();

    absl::ScopedMockLog log(absl::MockLogDefault::kIgnoreUnexpected);
    EXPECT_CALL(log, Log(absl::LogSeverity::kWarning, _, HasSubstr("Failed to close uv_loop")))
            .Times(0);
    log.StartCapturingLogs();

    loop.reset();

    log.StopCapturingLogs();
}

TEST(LibuvProcessLauncherTest, LoopDestroyedBeforeDetachedProcessAndLauncherClosesCleanly) {
    const std::filesystem::path sleep_exe = GetSleepExePath();
    ASSERT_FALSE(sleep_exe.empty());
    ASSERT_TRUE(android::base::file::exists(sleep_exe));

    auto loop = LibuvEventLoop::Create("ReverseTeardownTest");
    auto launcher = std::make_unique<UvProcessLauncher>(*loop);
    std::thread runner([&]() { (void)loop->Run(); });

    absl::StatusOr<std::unique_ptr<ManagedProcess>> child =
            loop->PostAndWait([&]() -> absl::StatusOr<std::unique_ptr<ManagedProcess>> {
                LaunchConfig config;
                config.exe_path = sleep_exe;
                config.args = {"--sleep=50ms"};
                config.daemon = true;
                config.stdio_mode = LaunchConfig::StdioMode::kPipe;
                auto process = launcher->Launch(config, [](int64_t /*status*/, int /*signal*/) {});
                if (process.ok()) {
                    launcher->ForgetProcess(**process);
                }
                return process;
            });
    ASSERT_THAT(child, absl_testing::IsOk());

    ASSERT_THAT(loop->ShutdownAndWait(EventLoop::kDefaultShutdownTimeout), absl_testing::IsOk());
    runner.join();

    absl::ScopedMockLog log(absl::MockLogDefault::kIgnoreUnexpected);
    EXPECT_CALL(log, Log(absl::LogSeverity::kWarning, _, HasSubstr("Failed to close uv_loop")))
            .Times(0);
    log.StartCapturingLogs();

    loop.reset();

    log.StopCapturingLogs();

    child->reset();
    launcher.reset();
}

std::vector<std::string> RunAndCapturePrintedEnv(LaunchConfig config,
                                                 const std::vector<std::string>& env_names,
                                                 const std::filesystem::path& stdout_path) {
    config.exe_path = GetSleepExePath();
    config.args = {"--sleep=10ms", absl::StrCat("--print_env=", absl::StrJoin(env_names, ","))};
    config.daemon = false;
    config.stdio_mode = LaunchConfig::StdioMode::kPipe;
    config.pipe_stdout_path = stdout_path;

    auto loop = LibuvEventLoop::Create("EnvLaunchTest");
    auto launcher = std::make_unique<UvProcessLauncher>(*loop);
    std::thread runner([&]() { (void)loop->Run(); });

    absl::Notification exited;
    std::atomic<int64_t> exit_code{-1};

    auto child = loop->PostAndWait([&]() {
        return launcher->Launch(config, [&](int64_t status, int /*term_signal*/) {
            exit_code.store(status);
            exited.Notify();
        });
    });
    EXPECT_THAT(child, absl_testing::IsOk());
    if (child.ok()) {
        EXPECT_TRUE(exited.WaitForNotificationWithTimeout(kExitTimeout));
        EXPECT_EQ(exit_code.load(), 0);

        // Wait for all piped stdout/stderr streams to reach EOF and close on
        // the event loop thread before calling ShutdownAndWait(), since libuv
        // can dispatch process exit_cb before the final pipe read / EOF event.
        const absl::Time deadline = absl::Now() + kExitTimeout;
        while (absl::Now() < deadline) {
            auto has_active_pipes =
                    loop->PostAndWait([&]() { return launcher->HasActivePipesForTesting(); });
            if (!has_active_pipes.ok() || !*has_active_pipes) {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        auto remaining_pipes =
                loop->PostAndWait([&]() { return launcher->HasActivePipesForTesting(); });
        EXPECT_THAT(remaining_pipes, absl_testing::IsOkAndHolds(false));
    }

    EXPECT_THAT(loop->ShutdownAndWait(EventLoop::kDefaultShutdownTimeout), absl_testing::IsOk());
    runner.join();

    if (child.ok()) {
        child->reset();
    }
    launcher.reset();
    loop.reset();

    if (!child.ok()) {
        return {};
    }

    auto content = android::base::file::read_whole_file(stdout_path, /*binary=*/true);
    EXPECT_THAT(content, absl_testing::IsOk());
    if (!content.ok()) {
        return {};
    }
    return absl::StrSplit(*content, absl::ByAnyChar("\r\n"), absl::SkipEmpty());
}

TEST(LibuvProcessLauncherTest, InheritEnvironmentMergesParentAndOverrides) {
    constexpr const char* kParentOnlyVar = "GOLDFISH_TEST_PARENT_ONLY";
    constexpr const char* kOverriddenVar = "GOLDFISH_TEST_OVERRIDDEN";
    constexpr const char* kChildOnlyVar = "GOLDFISH_TEST_CHILD_ONLY";
    const std::string utf8_override =
            std::string(reinterpret_cast<const char*>(u8"/tmp/测试_🚀_é/avd/running"));

    ASSERT_EQ(uv_os_setenv(kParentOnlyVar, "inherited_value"), 0);
    ASSERT_EQ(uv_os_setenv(kOverriddenVar, "parent_original"), 0);
    const absl::Cleanup restore_env = [&]() {
        uv_os_unsetenv(kParentOnlyVar);
        uv_os_unsetenv(kOverriddenVar);
        uv_os_unsetenv(kChildOnlyVar);
    };

    android::base::TestTempDir temp_dir("inherit_env_test");
    const std::filesystem::path stdout_path = temp_dir.MakeSubPath("env_out.txt");

    LaunchConfig config;
    config.inherit_environment = true;
    config.environment = {
        {kOverriddenVar, utf8_override},
        {kChildOnlyVar, "added_value"},
    };

    const std::vector<std::string> lines = RunAndCapturePrintedEnv(
            std::move(config), {kParentOnlyVar, kOverriddenVar, kChildOnlyVar}, stdout_path);
    EXPECT_THAT(lines, ElementsAre(absl::StrCat(kParentOnlyVar, "=inherited_value"),
                                   absl::StrCat(kOverriddenVar, "=", utf8_override),
                                   absl::StrCat(kChildOnlyVar, "=added_value")));
}

TEST(LibuvProcessLauncherTest, NonEmptyEnvironmentWithoutInheritReplacesParentEnvironment) {
    constexpr const char* kParentOnlyVar = "GOLDFISH_TEST_ISOLATED_PARENT";
    constexpr const char* kChildOnlyVar = "GOLDFISH_TEST_ISOLATED_CHILD";

    ASSERT_EQ(uv_os_setenv(kParentOnlyVar, "should_not_leak"), 0);
    const absl::Cleanup restore_env = [&]() {
        uv_os_unsetenv(kParentOnlyVar);
        uv_os_unsetenv(kChildOnlyVar);
    };

    android::base::TestTempDir temp_dir("replace_env_test");
    const std::filesystem::path stdout_path = temp_dir.MakeSubPath("env_out.txt");

    LaunchConfig config;
    config.inherit_environment = false;
    config.environment = {{kChildOnlyVar, "only_child"}};

    const std::vector<std::string> lines = RunAndCapturePrintedEnv(
            std::move(config), {kParentOnlyVar, kChildOnlyVar}, stdout_path);
    EXPECT_THAT(lines, ElementsAre(absl::StrCat(kParentOnlyVar, "=<unset>"),
                                   absl::StrCat(kChildOnlyVar, "=only_child")));
}

TEST(LibuvProcessLauncherTest, EmptyEnvironmentInheritsParentUnchanged) {
    constexpr const char* kParentOnlyVar = "GOLDFISH_TEST_EMPTY_ENV_PARENT";

    ASSERT_EQ(uv_os_setenv(kParentOnlyVar, "still_present"), 0);
    const absl::Cleanup restore_env = [&]() { uv_os_unsetenv(kParentOnlyVar); };

    android::base::TestTempDir temp_dir("empty_env_test");
    const std::filesystem::path stdout_path = temp_dir.MakeSubPath("env_out.txt");

    LaunchConfig config;
    config.inherit_environment = false;

    const std::vector<std::string> lines =
            RunAndCapturePrintedEnv(std::move(config), {kParentOnlyVar}, stdout_path);
    EXPECT_THAT(lines, ElementsAre(absl::StrCat(kParentOnlyVar, "=still_present")));
}

#ifdef _WIN32
TEST(LibuvProcessLauncherTest, InheritEnvironmentOverridesCaseInsensitivelyOnWindows) {
    // Exercise both lower->UPPER and UPPER->lower overrides so duplicate
    // inherited entries would fail regardless of sort tie-breaking order.
    constexpr const char* kLowerParentVar = "goldfish_test_case_a";
    constexpr const char* kUpperOverrideVar = "GOLDFISH_TEST_CASE_A";
    constexpr const char* kUpperParentVar = "GOLDFISH_TEST_CASE_B";
    constexpr const char* kLowerOverrideVar = "goldfish_test_case_b";

    ASSERT_EQ(uv_os_setenv(kLowerParentVar, "parent_lower"), 0);
    ASSERT_EQ(uv_os_setenv(kUpperParentVar, "parent_upper"), 0);
    const absl::Cleanup restore_env = [&]() {
        uv_os_unsetenv(kLowerParentVar);
        uv_os_unsetenv(kUpperOverrideVar);
        uv_os_unsetenv(kUpperParentVar);
        uv_os_unsetenv(kLowerOverrideVar);
    };

    android::base::TestTempDir temp_dir("inherit_env_case_win_test");
    const std::filesystem::path stdout_path = temp_dir.MakeSubPath("env_out.txt");

    LaunchConfig config;
    config.inherit_environment = true;
    config.environment = {
        {kUpperOverrideVar, "override_upper"},
        {kLowerOverrideVar, "override_lower"},
    };

    const std::vector<std::string> lines = RunAndCapturePrintedEnv(
            std::move(config),
            {kLowerParentVar, kUpperOverrideVar, kUpperParentVar, kLowerOverrideVar}, stdout_path);
    EXPECT_THAT(lines, ElementsAre(absl::StrCat(kLowerParentVar, "=override_upper"),
                                   absl::StrCat(kUpperOverrideVar, "=override_upper"),
                                   absl::StrCat(kUpperParentVar, "=override_lower"),
                                   absl::StrCat(kLowerOverrideVar, "=override_lower")));
}
#else
TEST(LibuvProcessLauncherTest, InheritEnvironmentPreservesDistinctCaseOnPosix) {
    constexpr const char* kLowerVar = "goldfish_test_case_var";
    constexpr const char* kUpperVar = "GOLDFISH_TEST_CASE_VAR";

    ASSERT_EQ(uv_os_setenv(kLowerVar, "parent_lower"), 0);
    const absl::Cleanup restore_env = [&]() {
        uv_os_unsetenv(kLowerVar);
        uv_os_unsetenv(kUpperVar);
    };

    android::base::TestTempDir temp_dir("inherit_env_case_posix_test");
    const std::filesystem::path stdout_path = temp_dir.MakeSubPath("env_out.txt");

    LaunchConfig config;
    config.inherit_environment = true;
    config.environment = {{kUpperVar, "child_upper"}};

    const std::vector<std::string> lines =
            RunAndCapturePrintedEnv(std::move(config), {kLowerVar, kUpperVar}, stdout_path);
    EXPECT_THAT(lines, ElementsAre(absl::StrCat(kLowerVar, "=parent_lower"),
                                   absl::StrCat(kUpperVar, "=child_upper")));
}
#endif

}  // namespace
}  // namespace goldfish::async
