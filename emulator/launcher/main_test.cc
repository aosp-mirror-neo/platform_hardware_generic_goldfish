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

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <array>
#include <csignal>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iostream>
#include <memory>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "absl/base/log_severity.h"
#include "absl/cleanup/cleanup.h"
#include "absl/log/globals.h"
#include "absl/log/scoped_mock_log.h"
#include "absl/status/status_matchers.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"

#include "android/base/system.h"
#include "android/base/testing/test_system.h"
#include "android/base/testing/test_temp_dir.h"
#include "android/status/status_matcher_macros.h"
#include "emulator/launcher/launch_qemu/snapshot_device.h"
#include "goldfish/file/file.h"
#include "main_lib.h"

namespace android::goldfish {
namespace {

namespace fs = std::filesystem;

using ::testing::AllOf;
using ::testing::HasSubstr;
using ::testing::IsEmpty;
using ::testing::Not;

void ResetAbslLogState() {
    absl::SetMinLogLevel(absl::LogSeverityAtLeast::kWarning);
    absl::SetStderrThreshold(absl::LogSeverityAtLeast::kWarning);
    absl::SetGlobalVLogLevel(0);
}

// Saves and restores signal handlers modified by absl::InstallFailureSignalHandler()
// so in-process RunMain() calls do not chain the handler onto itself across tests.
class ScopedSignalHandlers {
  public:
    ScopedSignalHandlers() {
        for (size_t i = 0; i < kSignals.size(); ++i) {
#ifdef _WIN32
            prev_[i] = std::signal(kSignals[i], SIG_DFL);
            if (prev_[i] != SIG_ERR) {
                std::signal(kSignals[i], prev_[i]);
            }
#else
            saved_[i] = (::sigaction(kSignals[i], nullptr, &prev_[i]) == 0);
#endif
        }
    }

    ~ScopedSignalHandlers() {
        for (size_t i = 0; i < kSignals.size(); ++i) {
#ifdef _WIN32
            if (prev_[i] != SIG_ERR) {
                std::signal(kSignals[i], prev_[i]);
            }
#else
            if (saved_[i]) {
                ::sigaction(kSignals[i], &prev_[i], nullptr);
            }
#endif
        }
    }

  private:
#ifdef _WIN32
    static constexpr std::array<int, 5> kSignals = {SIGSEGV, SIGILL, SIGFPE, SIGABRT, SIGTERM};
    std::array<void (*)(int), kSignals.size()> prev_{};
#else
    static constexpr std::array<int, 7> kSignals = {SIGSEGV, SIGILL, SIGFPE, SIGABRT,
                                                    SIGTERM, SIGBUS, SIGTRAP};
    std::array<struct sigaction, kSignals.size()> prev_{};
    std::array<bool, kSignals.size()> saved_{};
#endif
};

class CrashDisabledTestSystem : public android::base::TestSystem {
  public:
    using TestSystem::TestSystem;
    bool GetEnableCrashReporting() const override { return false; }
};

class MainTest : public ::testing::Test {
  protected:
    void SetUp() override {
        orig_launcher_dir_ =
                android::base::System::GetEnvironmentVariable("ANDROID_EMULATOR_LAUNCHER_DIR");
        orig_no_log_sink_ = android::base::System::GetEnvironmentVariable("AEMU_NO_LOG_SINK");
        android::base::System::SetEnvironmentVariable("AEMU_NO_LOG_SINK", "TRUE");
        ResetAbslLogState();

        sys_ = std::make_unique<CrashDisabledTestSystem>("/ignored", "/home");
#ifdef _WIN32
        sys_->SetOsType(android::base::OsType::kWindows);
#elif defined(__APPLE__)
        sys_->SetOsType(android::base::OsType::kMac);
#else
        sys_->SetOsType(android::base::OsType::kLinux);
#endif
        tmp_ = sys_->GetTempRoot();

        sdk_root_ = tmp_->Path() / "sdk";
        launcher_dir_ = sdk_root_ / "emulators" / "preview";
        user_dir_ = tmp_->Path() / "user_home";
        avd_root_ = tmp_->Path() / "avd_root";
        runtime_dir_ = tmp_->Path() / "runtime";
        tmp_dir_ = tmp_->Path() / "tmp";
        local_app_data_dir_ = tmp_->Path() / "local_app_data";

        ASSERT_OK(android::base::file::mkdir_recursive(launcher_dir_ / "bin", 0755));
        ASSERT_OK(android::base::file::mkdir_recursive(launcher_dir_ / "lib" / "qemu", 0755));
        ASSERT_OK(android::base::file::mkdir_recursive(launcher_dir_ / "lib64", 0755));
        ASSERT_OK(android::base::file::mkdir_recursive(launcher_dir_ / "share" / "qemu", 0755));
        ASSERT_OK(android::base::file::mkdir_recursive(sdk_root_ / "platforms", 0755));
        ASSERT_OK(android::base::file::mkdir_recursive(sdk_root_ / "platform-tools", 0755));
        ASSERT_OK(android::base::file::mkdir_recursive(user_dir_, 0755));
        ASSERT_OK(android::base::file::mkdir_recursive(avd_root_, 0755));
        ASSERT_OK(android::base::file::mkdir_recursive(runtime_dir_, 0755));
        ASSERT_OK(android::base::file::mkdir_recursive(tmp_dir_, 0700));
        ASSERT_OK(android::base::file::mkdir_recursive(local_app_data_dir_ / "Temp", 0700));

        ASSERT_OK_AND_ASSIGN(launcher_dir_, android::base::file::make_canonical(launcher_dir_));
        ASSERT_OK_AND_ASSIGN(sdk_root_, android::base::file::make_canonical(sdk_root_));

        std::string suffix;
#ifdef _WIN32
        suffix = ".exe";
#endif
        WriteToFile(launcher_dir_ / "bin" / ("qemu-system-x86_64" + suffix), "");
        WriteToFile(launcher_dir_ / "bin" / ("qemu-system-aarch64" + suffix), "");
        WriteToFile(launcher_dir_ / "bin" / ("netsimd" + suffix), "");
        WriteToFile(launcher_dir_ / "bin" / ("crashpad_handler" + suffix), "");
        WriteToFile(launcher_dir_ / "lib" / "advancedFeatures.ini", "");
        WriteToFile(launcher_dir_ / "lib" / "emu-original-feature-flags.protobuf", "");
        android_cli_binary_ = launcher_dir_ / "bin" / ("android" + suffix);
        WriteToFile(android_cli_binary_, "mock_android_cli_binary");

        android::base::System::SetEnvironmentVariable("ANDROID_EMULATOR_LAUNCHER_DIR",
                                                      launcher_dir_.string());
        sys_->EnvSet("ANDROID_EMULATOR_HOME", user_dir_.string());
        sys_->EnvSet("ANDROID_AVD_HOME", avd_root_.string());
        sys_->EnvSet("ANDROID_HOME", sdk_root_.string());
        sys_->EnvSet("ANDROID_TMP", tmp_dir_.string());
        sys_->EnvSet("HOME", user_dir_.string());
        sys_->EnvSet("LOCALAPPDATA", local_app_data_dir_.string());
        sys_->EnvSet("TMPDIR", runtime_dir_.string());
        sys_->EnvSet("XDG_RUNTIME_DIR", runtime_dir_.string());
    }

    void TearDown() override {
        ResetAbslLogState();
        android::base::System::SetEnvironmentVariable("ANDROID_EMULATOR_LAUNCHER_DIR",
                                                      orig_launcher_dir_);
        android::base::System::SetEnvironmentVariable("AEMU_NO_LOG_SINK", orig_no_log_sink_);
    }

    static void WriteToFile(const fs::path& path, std::string_view text) {
        android::base::file::mkdir_recursive(path.parent_path(), 0755).IgnoreError();
        std::ofstream ofs(path, std::ios::trunc | std::ios::binary);
        ofs << text;
    }

    void CreateLegacyAvd(const std::string& name, int api_level) {
#if defined(__aarch64__) || defined(__arm64__)
        constexpr std::string_view kHostAbi = "arm64-v8a";
#else
        constexpr std::string_view kHostAbi = "x86_64";
#endif
        const fs::path sysimg = sdk_root_ / "sysimg";
        ASSERT_OK(android::base::file::mkdir_recursive(sysimg / "data", 0755));
        WriteToFile(sysimg / "build.prop", absl::StrCat("ro.system.build.version.sdk=", api_level,
                                                        "\nro.product.cpu.abi=", kHostAbi));
        WriteToFile(sysimg / "advancedFeatures.ini", "");
        WriteToFile(sysimg / "VerifiedBootParams.textproto", "");
        WriteToFile(sysimg / "kernel_cmdline.txt", "");
        WriteToFile(sysimg / "kernel-ranchu", "");
        WriteToFile(sysimg / "ramdisk.img", "");
        WriteToFile(sysimg / "system.img", "");
        WriteToFile(sysimg / "vendor.img", "");
        WriteToFile(sysimg / "encryptionkey.img", "");

        const fs::path avd_dir = avd_root_ / (name + ".avd");
        ASSERT_OK(android::base::file::mkdir_recursive(avd_dir, 0755));
        WriteToFile(avd_root_ / (name + ".ini"), absl::StrCat("path=", avd_dir.string()));
        WriteToFile(avd_dir / "config.ini",
                    absl::StrCat("target=android-", api_level, "\nimage.sysdir.1=sysimg"));
    }

    static MainResult InvokeRunMain(std::initializer_list<std::string_view> args) {
        ScopedSignalHandlers restore_signals;
        const auto reset_logging = absl::MakeCleanup(ResetAbslLogState);
        std::vector<std::string> storage;
        storage.reserve(args.size() + 1);
        storage.emplace_back("emulator");
        for (std::string_view arg : args) {
            storage.emplace_back(arg);
        }
        std::vector<char*> argv;
        argv.reserve(storage.size() + 1);
        for (std::string& s : storage) {
            argv.push_back(s.data());
        }
        argv.push_back(nullptr);
        return RunMain(static_cast<int>(storage.size()), argv.data());
    }

    std::string orig_launcher_dir_;
    std::string orig_no_log_sink_;
    std::unique_ptr<android::base::TestSystem> sys_;
    android::base::TestTempDir* tmp_ = nullptr;
    fs::path sdk_root_;
    fs::path launcher_dir_;
    fs::path user_dir_;
    fs::path avd_root_;
    fs::path runtime_dir_;
    fs::path tmp_dir_;
    fs::path local_app_data_dir_;
    fs::path android_cli_binary_;
};

TEST_F(MainTest, NonFatalHelpAndListingCommandsLeaveStudioFatalMessageEmpty) {
    {
        const MainResult res = InvokeRunMain({"-help"});
        EXPECT_EQ(res.exit_code, 0);
        EXPECT_THAT(res.studio_fatal_message, IsEmpty());
    }
    {
        const MainResult res = InvokeRunMain({"-list-avds"});
        EXPECT_EQ(res.exit_code, 0);
        EXPECT_THAT(res.studio_fatal_message, IsEmpty());
    }
    {
        const MainResult res = InvokeRunMain({"-snapshot-list"});
        EXPECT_EQ(res.exit_code, 0);
        EXPECT_THAT(res.studio_fatal_message, IsEmpty());
    }
}

TEST_F(MainTest, MetricsUserIdPersistedPrivatelyAndReusedAcrossInvocations) {
    fs::path active_user_dir = user_dir_;
    if (android::base::System::IsUtf8CodePage()) {
        active_user_dir = tmp_->Path() / fs::path(std::u8string_view(u8"用户_🚀_é"));
        ASSERT_OK(android::base::file::mkdir_recursive(active_user_dir, 0755));
        sys_->EnvSet("ANDROID_EMULATOR_HOME", active_user_dir.string());
    }
    const fs::path userid_path = active_user_dir / "userid";
    EXPECT_FALSE(android::base::file::exists(userid_path));

    const MainResult first = InvokeRunMain({"-no-window", "-no-metrics", "-feature", "Vulkan",
                                            "-feature", "GuestAngle", "@missing_avd"});
    EXPECT_EQ(first.exit_code, 1);
    ASSERT_TRUE(android::base::file::exists(userid_path));

    ASSERT_OK_AND_ASSIGN(const std::string first_id,
                         android::base::file::read_whole_file(userid_path, /*binary=*/false));
    EXPECT_THAT(first_id, Not(IsEmpty()));
#ifndef _WIN32
    EXPECT_THAT(android::base::file::mode(userid_path), ::absl_testing::IsOkAndHolds(0600U));
#endif
    for (const fs::path& entry : android::base::file::scan_dir(active_user_dir)) {
        EXPECT_FALSE(absl::StartsWith(entry.filename().string(), "userid.tmp."))
                << "leftover temp file: " << entry.string();
    }

    // A second invocation reuses the persisted userid cleanly (and verifies signal handler
    // cleanup and android_free_options() across repeated in-process calls).
    const MainResult second =
            InvokeRunMain({"-no-window", "-no-metrics", "-feature", "Vulkan", "@missing_avd"});
    EXPECT_EQ(second.exit_code, 1);
    ASSERT_OK_AND_ASSIGN(const std::string second_id,
                         android::base::file::read_whole_file(userid_path, /*binary=*/false));
    EXPECT_EQ(second_id, first_id);
}

TEST_F(MainTest, ListSnapshotsVerboseFormatsMiB) {
    CreateLegacyAvd("snap_list_avd", /*api_level=*/37);
    const fs::path snap_dir = avd_root_ / "snap_list_avd.avd" / "snapshots" / kDefaultSnapshotName;
    const std::string version_text = absl::StrCat(kSnapshotVersion);
    constexpr size_t kRendererBlobBytes = 2 * 1024 * 1024;
    WriteToFile(snap_dir / "version.txt", version_text);
    WriteToFile(snap_dir / "renderer" / "gfxstream" / "blob",
                std::string(kRendererBlobBytes, '\0'));

    std::ostringstream captured_out;
    std::streambuf* orig_buf = std::cout.rdbuf(captured_out.rdbuf());
    const auto restore_cout = absl::MakeCleanup([&] { std::cout.rdbuf(orig_buf); });

    const MainResult res = InvokeRunMain({"-snapshot-list", "-verbose"});
    EXPECT_EQ(res.exit_code, 0);
    EXPECT_THAT(res.studio_fatal_message, IsEmpty());
    EXPECT_THAT(
            captured_out.str(),
            AllOf(HasSubstr("AVD: snap_list_avd"), HasSubstr("Snapshot: default_boot"),
                  HasSubstr(absl::StrCat("Size: 2 MB (", kRendererBlobBytes + version_text.size(),
                                         " bytes)"))));
}

TEST_F(MainTest, WindowedModeFailsBeforeAvdLookupWhenAndroidCliIsMissing) {
    std::error_code ec;
    ASSERT_TRUE(fs::remove(android_cli_binary_, ec)) << ec.message();

    absl::ScopedMockLog log(absl::MockLogDefault::kIgnoreUnexpected);
    EXPECT_CALL(log, Log(absl::LogSeverity::kError, ::testing::_,
                         AllOf(HasSubstr("Android CLI launcher binary is missing"),
                               HasSubstr("-no-window"))))
            .Times(1);
    log.StartCapturingLogs();

    const MainResult res = InvokeRunMain({"-no-metrics", "@missing_avd"});
    log.StopCapturingLogs();

    EXPECT_EQ(res.exit_code, 1);
    EXPECT_FALSE(android::base::file::exists(user_dir_ / "userid"));
}

TEST_F(MainTest, WindowedModeFailsBeforeAvdLookupWhenNoGrpcIsSet) {
    absl::ScopedMockLog log(absl::MockLogDefault::kIgnoreUnexpected);
    EXPECT_CALL(log, Log(absl::LogSeverity::kError, ::testing::_,
                         AllOf(HasSubstr("Cannot launch Android Device Hub with '-no-grpc'"),
                               HasSubstr("-no-window"))))
            .Times(1);
    log.StartCapturingLogs();

    const MainResult res = InvokeRunMain({"-no-grpc", "-no-metrics", "@missing_avd"});
    log.StopCapturingLogs();

    EXPECT_EQ(res.exit_code, 1);
    EXPECT_FALSE(android::base::file::exists(user_dir_ / "userid"));
}

TEST_F(MainTest, QtHideWindowSkipsAndroidCliAndNoGrpcChecks) {
    std::error_code ec;
    ASSERT_TRUE(fs::remove(android_cli_binary_, ec)) << ec.message();

    absl::ScopedMockLog log(absl::MockLogDefault::kIgnoreUnexpected);
    EXPECT_CALL(log, Log(absl::LogSeverity::kError, ::testing::_,
                         HasSubstr("Android CLI launcher binary is missing")))
            .Times(0);
    EXPECT_CALL(log, Log(absl::LogSeverity::kError, ::testing::_,
                         HasSubstr("Cannot launch Android Device Hub with '-no-grpc'")))
            .Times(0);
    log.StartCapturingLogs();

    const MainResult res =
            InvokeRunMain({"-qt-hide-window", "-no-grpc", "-no-metrics", "@missing_avd"});
    log.StopCapturingLogs();

    // Fails later on AVD lookup after persisting userid, proving prelaunch UI checks were skipped.
    EXPECT_EQ(res.exit_code, 1);
    EXPECT_TRUE(android::base::file::exists(user_dir_ / "userid"));
}

}  // namespace
}  // namespace android::goldfish
