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
#ifndef _WIN32
#include <csignal>
#endif
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "absl/base/log_severity.h"
#include "absl/cleanup/cleanup.h"
#include "absl/log/scoped_mock_log.h"
#include "absl/status/status.h"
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

class LibuvProcessLauncherTest : public ::testing::Test {
  protected:
    struct ExitCapture {
        int64_t exit_status = -1;
        int term_signal = 0;
        std::string stdout_text;
        std::string stderr_text;
    };

    void SetUp() override {
        sleep_exe_ = GetSleepExePath();
        ASSERT_FALSE(sleep_exe_.empty());
        ASSERT_TRUE(android::base::file::exists(sleep_exe_));
        loop_ = LibuvEventLoop::Create("ProcessLauncherTest");
        launcher_ = std::make_unique<UvProcessLauncher>(*loop_);
        runner_ = std::thread([this] { (void)loop_->Run(); });
    }

    void TearDown() override {
        StopLoop();
        launcher_.reset();
        VerifyLoopClosesCleanly();
    }

    void StopLoop() {
        if (runner_.joinable()) {
            EXPECT_THAT(loop_->ShutdownAndWait(EventLoop::kDefaultShutdownTimeout),
                        absl_testing::IsOk());
            runner_.join();
        }
    }

    void VerifyLoopClosesCleanly() {
        if (!loop_) {
            return;
        }
        absl::ScopedMockLog log(absl::MockLogDefault::kIgnoreUnexpected);
        EXPECT_CALL(log, Log(absl::LogSeverity::kWarning, _, HasSubstr("Failed to close uv_loop")))
                .Times(0);
        log.StartCapturingLogs();
        loop_.reset();
        log.StopCapturingLogs();
    }

    absl::StatusOr<std::unique_ptr<ManagedProcess>> LaunchDetachedDaemon() {
        return loop_->PostAndWait([this]() -> absl::StatusOr<std::unique_ptr<ManagedProcess>> {
            LaunchConfig config;
            config.exe_path = sleep_exe_;
            config.args = {"--sleep=50ms"};
            config.daemon = true;
            config.stdio_mode = LaunchConfig::StdioMode::kPipe;
            auto process = launcher_->Launch(config, [](int64_t /*status*/, int /*signal*/) {});
            if (process.ok()) {
                launcher_->ForgetProcess(**process);
            }
            return process;
        });
    }

    // Launches `config` with `StdioMode::kPipe`, destroys `ManagedProcess` inside
    // `ExitCallback` (mirroring `Launcher::device_hub_exit`), and returns output
    // captured prior to `ExitCallback`.
    absl::StatusOr<ExitCapture> RunPipedToExit(LaunchConfig config) {
        absl::Notification exited;
        ExitCapture result;
        std::string live_stdout;
        std::string live_stderr;
        std::unique_ptr<ManagedProcess> active_child;

        config.stdio_mode = LaunchConfig::StdioMode::kPipe;
        config.pipe_stdout_callback = [&](std::string_view chunk) { live_stdout.append(chunk); };
        if (!config.redirect_stderr_to_stdout) {
            config.pipe_stderr_callback = [&](std::string_view chunk) {
                live_stderr.append(chunk);
            };
        }

        absl::Status launch_status = loop_->PostAndWait([&]() -> absl::Status {
            auto proc = launcher_->Launch(config, [&](int64_t status, int signal) {
                result = {
                    .exit_status = status,
                    .term_signal = signal,
                    .stdout_text = live_stdout,
                    .stderr_text = live_stderr,
                };
                active_child.reset();
                exited.Notify();
            });
            if (!proc.ok()) {
                return proc.status();
            }
            active_child = *std::move(proc);
            return absl::OkStatus();
        });
        if (!launch_status.ok()) {
            return launch_status;
        }
        if (!exited.WaitForNotificationWithTimeout(kExitTimeout)) {
            StopLoop();
            active_child.reset();
            return absl::DeadlineExceededError("Timed out waiting for child exit");
        }
        return result;
    }

    std::vector<std::string> RunAndCapturePrintedEnv(LaunchConfig config,
                                                     const std::vector<std::string>& env_names,
                                                     const std::filesystem::path& stdout_path) {
        config.exe_path = sleep_exe_;
        config.args = {"--sleep=10ms", absl::StrCat("--print_env=", absl::StrJoin(env_names, ","))};
        config.daemon = false;
        config.stdio_mode = LaunchConfig::StdioMode::kPipe;
        config.pipe_stdout_path = stdout_path;

        auto result = RunPipedToExit(std::move(config));
        EXPECT_THAT(result, absl_testing::IsOk());
        if (!result.ok()) {
            return {};
        }
        EXPECT_EQ(result->exit_status, 0);

        auto content = android::base::file::read_whole_file(stdout_path, /*binary=*/true);
        EXPECT_THAT(content, absl_testing::IsOk());
        if (!content.ok()) {
            return {};
        }
        return absl::StrSplit(*content, absl::ByAnyChar("\r\n"), absl::SkipEmpty());
    }

    std::filesystem::path sleep_exe_;
    std::unique_ptr<LibuvEventLoop> loop_;
    std::unique_ptr<UvProcessLauncher> launcher_;
    std::thread runner_;
};

TEST_F(LibuvProcessLauncherTest, PipedChildDestroyedAfterLoopShutdownClosesCleanly) {
    android::base::TestTempDir temp_dir("process_launcher_test");
    const std::filesystem::path stdout_path =
            temp_dir.MakeSubPath(std::filesystem::path(std::u8string_view(u8"stdout-テスト.log")));

    absl::Notification exited;
    std::atomic<int64_t> exit_code{-1};

    absl::StatusOr<std::unique_ptr<ManagedProcess>> child = loop_->PostAndWait([&]() {
        LaunchConfig config;
        config.exe_path = sleep_exe_;
        config.args = {"--sleep=10ms", "--msg_std_out=hello-テスト"};
        config.daemon = false;
        config.stdio_mode = LaunchConfig::StdioMode::kPipe;
        config.pipe_stdout_path = stdout_path;
        return launcher_->Launch(config, [&](int64_t status, int /*term_signal*/) {
            exit_code.store(status);
            exited.Notify();
        });
    });
    ASSERT_THAT(child, absl_testing::IsOk());
    ASSERT_TRUE(exited.WaitForNotificationWithTimeout(kExitTimeout));
    EXPECT_EQ(exit_code.load(), 0);

    // Mirror Launcher teardown order: ManagedProcess and UvProcessLauncher are
    // destroyed after Run() has exited, then LibuvEventLoop is destroyed.
    StopLoop();
    child->reset();
    launcher_.reset();
    EXPECT_TRUE(android::base::file::exists(stdout_path));
    VerifyLoopClosesCleanly();
}

TEST_F(LibuvProcessLauncherTest, DetachedProcessDestroyedAfterLoopShutdownClosesCleanly) {
    absl::StatusOr<std::unique_ptr<ManagedProcess>> child = LaunchDetachedDaemon();
    ASSERT_THAT(child, absl_testing::IsOk());

    StopLoop();
    child->reset();
    launcher_.reset();
    VerifyLoopClosesCleanly();
}

TEST_F(LibuvProcessLauncherTest, LoopDestroyedBeforeDetachedProcessAndLauncherClosesCleanly) {
    absl::StatusOr<std::unique_ptr<ManagedProcess>> child = LaunchDetachedDaemon();
    ASSERT_THAT(child, absl_testing::IsOk());

    StopLoop();
    VerifyLoopClosesCleanly();
    child->reset();
    launcher_.reset();
}

TEST_F(LibuvProcessLauncherTest, InheritEnvironmentMergesParentAndOverrides) {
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

TEST_F(LibuvProcessLauncherTest, NonEmptyEnvironmentWithoutInheritReplacesParentEnvironment) {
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

TEST_F(LibuvProcessLauncherTest, EmptyEnvironmentInheritsParentUnchanged) {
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
TEST_F(LibuvProcessLauncherTest, InheritEnvironmentOverridesCaseInsensitivelyOnWindows) {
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
TEST_F(LibuvProcessLauncherTest, InheritEnvironmentPreservesDistinctCaseOnPosix) {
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

TEST_F(LibuvProcessLauncherTest, PipeOutputCallbackDeliversAllOutputBeforeExitCallback) {
    // Windows Server 2019 CI bots (build 10.0.17763) predate Windows 10 1903
    // <activeCodePage>UTF-8</activeCodePage> manifest support and convert
    // narrow argv via the legacy ANSI code page.
    const std::string_view stdout_payload =
            android::base::System::IsUtf8CodePage() ? "stdout-测试_🚀_é" : "stdout-ascii-fallback";
    constexpr std::string_view kStderrPayload = "stderr-fatal-error";

    for (int iter = 0; iter < 15; ++iter) {
        LaunchConfig config;
        config.exe_path = sleep_exe_;
        config.args = {
            "--sleep=0ms",
            "--exit=7",
            absl::StrCat("--msg_std_out=", stdout_payload, "\n"),
            absl::StrCat("--msg_std_err=", kStderrPayload, "\n"),
        };
        config.redirect_stderr_to_stdout = true;

        auto result = RunPipedToExit(std::move(config));
        ASSERT_THAT(result, absl_testing::IsOk()) << "iter=" << iter;
        EXPECT_EQ(result->exit_status, 7) << "iter=" << iter;
        // Match without trailing '\n' because `sleep_emu` writes in text mode
        // (`\r\n` on Windows, `\n` on POSIX).
        EXPECT_THAT(result->stdout_text, HasSubstr(stdout_payload)) << "iter=" << iter;
        EXPECT_THAT(result->stdout_text, HasSubstr(kStderrPayload)) << "iter=" << iter;
    }
}

TEST_F(LibuvProcessLauncherTest, SeparateStdoutAndStderrCallbacksReceiveDistinctStreams) {
    const std::string_view stdout_payload =
            android::base::System::IsUtf8CodePage() ? "only-stdout-测试_🚀_é" : "only-stdout-ascii";
    constexpr std::string_view kStderrPayload = "only-stderr-diagnostic";

    LaunchConfig config;
    config.exe_path = sleep_exe_;
    config.args = {
        "--sleep=0ms",
        "--exit=3",
        absl::StrCat("--msg_std_out=", stdout_payload, "\n"),
        absl::StrCat("--msg_std_err=", kStderrPayload, "\n"),
    };
    config.redirect_stderr_to_stdout = false;

    auto result = RunPipedToExit(std::move(config));
    ASSERT_THAT(result, absl_testing::IsOk());
    EXPECT_EQ(result->exit_status, 3);
    EXPECT_THAT(result->stdout_text, HasSubstr(stdout_payload));
    EXPECT_THAT(result->stdout_text, testing::Not(HasSubstr(kStderrPayload)));
    EXPECT_THAT(result->stderr_text, HasSubstr(kStderrPayload));
    EXPECT_THAT(result->stderr_text, testing::Not(HasSubstr(stdout_payload)));
}

TEST_F(LibuvProcessLauncherTest,
       DestroyingManagedProcessBeforeExitStopsPipeCallbackAndCleansUpPipes) {
    absl::Notification saw_initial_output;
    std::atomic<bool> destroyed{false};
    std::atomic<int> callbacks_after_destroy{0};
    std::atomic<int> exit_callbacks{0};
    std::unique_ptr<ManagedProcess> active_child;

    absl::Status launch_status = loop_->PostAndWait([&]() -> absl::Status {
        LaunchConfig config;
        config.exe_path = sleep_exe_;
        config.args = {"--sleep=2s", "--msg_std_out=initial-line\n"};
        config.stdio_mode = LaunchConfig::StdioMode::kPipe;
        config.redirect_stderr_to_stdout = true;
        config.pipe_stdout_callback = [&](std::string_view /*chunk*/) {
            if (destroyed.load(std::memory_order_acquire)) {
                callbacks_after_destroy.fetch_add(1);
            }
            if (!saw_initial_output.HasBeenNotified()) {
                saw_initial_output.Notify();
            }
        };
        auto proc = launcher_->Launch(
                config, [&](int64_t /*status*/, int /*signal*/) { exit_callbacks.fetch_add(1); });
        if (!proc.ok()) {
            return proc.status();
        }
        active_child = *std::move(proc);
        return absl::OkStatus();
    });
    ASSERT_THAT(launch_status, absl_testing::IsOk());
    ASSERT_TRUE(saw_initial_output.WaitForNotificationWithTimeout(kExitTimeout));

    ASSERT_THAT(loop_->PostAndWait([&]() {
        active_child->Kill(SIGTERM);
        destroyed.store(true, std::memory_order_release);
        active_child.reset();
    }),
                absl_testing::IsOk());

    StopLoop();
    EXPECT_EQ(callbacks_after_destroy.load(), 0);
    EXPECT_EQ(exit_callbacks.load(), 0);
}

TEST_F(LibuvProcessLauncherTest, SpawnFailureWithPipeModeCleansUpHandlesCleanly) {
    android::base::TestTempDir temp_dir("spawn_failure_test");
    const std::filesystem::path missing_exe = temp_dir.MakeSubPath("does_not_exist_binary");

    LaunchConfig config;
    config.exe_path = missing_exe;
    EXPECT_FALSE(RunPipedToExit(std::move(config)).ok());
}

#ifndef _WIN32
TEST_F(LibuvProcessLauncherTest, DrainTimeoutDeliversExitWhenGrandchildHoldsPipeOpen) {
    ASSERT_TRUE(android::base::file::exists("/bin/sh"));

    int child_pid = 0;
    absl::Cleanup kill_group = [&]() {
        if (child_pid > 0) {
            // Reap the detached process group so the grandchild sleep does not outlive the test.
            kill(-child_pid, SIGKILL);
        }
    };

    absl::Notification saw_parent_output;
    absl::Notification exited;
    int64_t observed_status = -1;
    std::string collected_output;
    std::string output_at_exit;
    std::unique_ptr<ManagedProcess> active_child;
    const absl::Time launch_start = absl::Now();

    absl::Status launch_status = loop_->PostAndWait([&]() -> absl::Status {
        LaunchConfig config;
        config.exe_path = "/bin/sh";
        // Spawn a background grandchild inheriting stdout/stderr for 5s (without
        // reopening `/dev/stdout`, which fails with `ENXIO` on Linux socketpairs),
        // write output from the shell, and exit immediately with status 9.
        config.args = {
            "-c",
            "(\"$0\" --sleep=5s; printf 'after-timeout\\n') & "
            "printf 'parent-before-timeout\\n'; exit 9",
            sleep_exe_.string(),
        };
        config.new_process_group = true;
        config.stdio_mode = LaunchConfig::StdioMode::kPipe;
        config.redirect_stderr_to_stdout = true;
        config.pipe_stdout_callback = [&](std::string_view chunk) {
            collected_output.append(chunk);
            if (!saw_parent_output.HasBeenNotified() &&
                collected_output.find("parent-before-timeout\n") != std::string::npos) {
                saw_parent_output.Notify();
            }
        };
        auto proc = launcher_->Launch(config, [&](int64_t status, int /*term_signal*/) {
            observed_status = status;
            output_at_exit = collected_output;
            active_child.reset();
            exited.Notify();
        });
        if (!proc.ok()) {
            return proc.status();
        }
        active_child = *std::move(proc);
        child_pid = active_child->GetPid();
        return absl::OkStatus();
    });
    ASSERT_THAT(launch_status, absl_testing::IsOk());
    ASSERT_TRUE(saw_parent_output.WaitForNotificationWithTimeout(kExitTimeout));

    // Wait until the shell process itself has exited and been reaped by libuv
    // while the grandchild still holds the pipe open, then verify `Kill()`
    // during the 200 ms pipe drain window is a safe no-op on the reaped PID.
    const absl::Time reap_deadline = absl::Now() + kExitTimeout;
    while (kill(child_pid, 0) == 0 && !exited.HasBeenNotified() && absl::Now() < reap_deadline) {
        absl::SleepFor(absl::Milliseconds(2));
    }
    ASSERT_THAT(loop_->PostAndWait([&]() {
        if (active_child != nullptr) {
            active_child->Kill(SIGTERM);
        }
    }),
                absl_testing::IsOk());

    // The 200 ms drain timer must deliver exit well before the 5s grandchild finishes.
    ASSERT_TRUE(exited.WaitForNotificationWithTimeout(absl::Seconds(2)));
    const absl::Duration elapsed = absl::Now() - launch_start;
    EXPECT_GE(elapsed, absl::Milliseconds(150));
    EXPECT_EQ(observed_status, 9);
    EXPECT_THAT(output_at_exit, HasSubstr("parent-before-timeout\n"));
    EXPECT_THAT(output_at_exit, testing::Not(HasSubstr("after-timeout")));

    if (child_pid > 0) {
        kill(-child_pid, SIGKILL);
        child_pid = 0;
    }
}
#endif

}  // namespace
}  // namespace goldfish::async
