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

#include "emulator/plugin/vminterface/snapshot_thp_guard.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <cerrno>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/base/log_severity.h"
#include "absl/cleanup/cleanup.h"
#include "absl/log/scoped_mock_log.h"

#include "android/base/testing/test_temp_dir.h"

#if defined(__linux__)
#include <sys/prctl.h>
#endif

namespace android {
namespace goldfish {
namespace {

using ::android::base::TestTempDir;
using ::testing::_;
using ::testing::ElementsAre;
using ::testing::HasSubstr;
using ::testing::IsEmpty;

struct FakeThpEnv {
    bool zero_page_disabled = true;
    int get_result = 0;
    int get_errno = 0;
    int set_result = 0;
    int set_errno = 0;
    int host_checks = 0;
    int get_calls = 0;
    std::vector<bool> set_calls;

    SnapshotThpOps MakeOps() {
        return SnapshotThpOps{
            .host_disables_thp_zero_page =
                    [this]() {
                        ++host_checks;
                        return zero_page_disabled;
                    },
            .get_thp_disable =
                    [this]() {
                        ++get_calls;
                        if (get_result < 0) {
                            errno = get_errno;
                        }
                        return get_result;
                    },
            .set_thp_disable =
                    [this](bool disable) {
                        set_calls.push_back(disable);
                        if (set_result != 0) {
                            errno = set_errno;
                        }
                        return set_result;
                    },
        };
    }
};

void WriteTextFile(const std::filesystem::path& path, std::string_view content) {
    std::filesystem::create_directories(path.parent_path());
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    ASSERT_TRUE(file.is_open());
    file.write(content.data(), static_cast<std::streamsize>(content.size()));
    ASSERT_TRUE(file.good());
}

TEST(HostDisablesThpZeroPageTest, ParsesSysfsValues) {
    TestTempDir temp_dir("thp_zero_page");

    const auto disabled_newline = temp_dir.Path() / "disabled_newline";
    WriteTextFile(disabled_newline, "0\n");
    EXPECT_TRUE(HostDisablesThpZeroPage(disabled_newline));

    const auto disabled_bare = temp_dir.Path() / "disabled_bare";
    WriteTextFile(disabled_bare, "0");
    EXPECT_TRUE(HostDisablesThpZeroPage(disabled_bare));

    const auto disabled_spaces = temp_dir.Path() / "disabled_spaces";
    WriteTextFile(disabled_spaces, "  0 \r\n");
    EXPECT_TRUE(HostDisablesThpZeroPage(disabled_spaces));

    const auto enabled = temp_dir.Path() / "enabled";
    WriteTextFile(enabled, "1\n");
    EXPECT_FALSE(HostDisablesThpZeroPage(enabled));

    const auto empty = temp_dir.Path() / "empty";
    WriteTextFile(empty, "");
    EXPECT_FALSE(HostDisablesThpZeroPage(empty));

    const auto unexpected = temp_dir.Path() / "unexpected";
    WriteTextFile(unexpected, "invalid\n");
    EXPECT_FALSE(HostDisablesThpZeroPage(unexpected));

    const auto multiline = temp_dir.Path() / "multiline";
    WriteTextFile(multiline, "0\nextra\n");
    EXPECT_TRUE(HostDisablesThpZeroPage(multiline));

    EXPECT_FALSE(HostDisablesThpZeroPage(temp_dir.Path() / "does_not_exist"));

    const auto unicode_path =
            temp_dir.Path() / std::u8string_view(u8"thp_日本語") / "use_zero_page";
    WriteTextFile(unicode_path, "0\n");
    EXPECT_TRUE(HostDisablesThpZeroPage(unicode_path));
}

TEST(SnapshotThpGuardTest, DisablesAndRestoresWhenHostDisablesZeroPage) {
    FakeThpEnv env;
    SnapshotThpGuard guard(env.MakeOps());

    EXPECT_FALSE(guard.IsActive());
    guard.Begin();
    EXPECT_TRUE(guard.IsActive());
    EXPECT_EQ(env.host_checks, 1);
    EXPECT_EQ(env.get_calls, 1);
    EXPECT_THAT(env.set_calls, ElementsAre(true));

    // Repeated Begin() while active is a no-op.
    guard.Begin();
    EXPECT_EQ(env.host_checks, 1);
    EXPECT_EQ(env.get_calls, 1);
    EXPECT_THAT(env.set_calls, ElementsAre(true));

    guard.End();
    EXPECT_FALSE(guard.IsActive());
    EXPECT_THAT(env.set_calls, ElementsAre(true, false));

    // Repeated End() while inactive is a no-op.
    guard.End();
    EXPECT_THAT(env.set_calls, ElementsAre(true, false));
}

TEST(SnapshotThpGuardTest, NoOpWhenHostZeroPageEnabled) {
    FakeThpEnv env;
    env.zero_page_disabled = false;
    SnapshotThpGuard guard(env.MakeOps());

    guard.Begin();
    EXPECT_FALSE(guard.IsActive());
    EXPECT_EQ(env.host_checks, 1);
    EXPECT_EQ(env.get_calls, 0);
    EXPECT_THAT(env.set_calls, IsEmpty());

    guard.End();
    EXPECT_THAT(env.set_calls, IsEmpty());
}

TEST(SnapshotThpGuardTest, PreservesCallerDisabledThpState) {
    FakeThpEnv env;
    env.get_result = 1;
    SnapshotThpGuard guard(env.MakeOps());

    guard.Begin();
    EXPECT_FALSE(guard.IsActive());
    EXPECT_EQ(env.get_calls, 1);
    EXPECT_THAT(env.set_calls, IsEmpty());

    guard.End();
    EXPECT_THAT(env.set_calls, IsEmpty());
}

TEST(SnapshotThpGuardTest, HandlesPrctlErrorsGracefully) {
    FakeThpEnv get_err_env;
    get_err_env.get_result = -1;
    get_err_env.get_errno = EPERM;
    {
        absl::ScopedMockLog mock_log(absl::MockLogDefault::kIgnoreUnexpected);
        EXPECT_CALL(mock_log, Log(absl::LogSeverity::kWarning, _,
                                  HasSubstr("PR_GET_THP_DISABLE); leaving THP unchanged")))
                .Times(1);
        mock_log.StartCapturingLogs();

        SnapshotThpGuard guard(get_err_env.MakeOps());
        guard.Begin();
        EXPECT_FALSE(guard.IsActive());
        EXPECT_THAT(get_err_env.set_calls, IsEmpty());
        guard.End();
        EXPECT_THAT(get_err_env.set_calls, IsEmpty());

        mock_log.StopCapturingLogs();
    }

    FakeThpEnv set_err_env;
    set_err_env.set_result = -1;
    set_err_env.set_errno = EPERM;
    {
        absl::ScopedMockLog mock_log(absl::MockLogDefault::kIgnoreUnexpected);
        EXPECT_CALL(mock_log,
                    Log(absl::LogSeverity::kWarning, _,
                        HasSubstr("PR_SET_THP_DISABLE=1); continuing snapshot with THP enabled")))
                .Times(1);
        mock_log.StartCapturingLogs();

        SnapshotThpGuard guard(set_err_env.MakeOps());
        guard.Begin();
        EXPECT_FALSE(guard.IsActive());
        EXPECT_THAT(set_err_env.set_calls, ElementsAre(true));
        guard.End();
        EXPECT_THAT(set_err_env.set_calls, ElementsAre(true));

        mock_log.StopCapturingLogs();
    }

    FakeThpEnv restore_err_env;
    {
        absl::ScopedMockLog mock_log(absl::MockLogDefault::kIgnoreUnexpected);
        EXPECT_CALL(
                mock_log,
                Log(absl::LogSeverity::kWarning, _,
                    HasSubstr("PR_SET_THP_DISABLE=0); THP will remain disabled for this process")))
                .Times(1);
        mock_log.StartCapturingLogs();

        SnapshotThpGuard guard(restore_err_env.MakeOps());
        guard.Begin();
        ASSERT_TRUE(guard.IsActive());
        restore_err_env.set_result = -1;
        restore_err_env.set_errno = EPERM;
        guard.End();
        EXPECT_FALSE(guard.IsActive());
        EXPECT_THAT(restore_err_env.set_calls, ElementsAre(true, false));
        // Repeated End() does not retry after restore failure.
        guard.End();
        EXPECT_THAT(restore_err_env.set_calls, ElementsAre(true, false));

        mock_log.StopCapturingLogs();
    }
}

TEST(SnapshotThpGuardTest, DestructorRestoresActiveGuard) {
    FakeThpEnv env;
    {
        SnapshotThpGuard guard(env.MakeOps());
        guard.Begin();
        ASSERT_TRUE(guard.IsActive());
    }
    EXPECT_THAT(env.set_calls, ElementsAre(true, false));
}

TEST(SnapshotThpGuardTest, ReevaluatesHostPolicyAcrossCycles) {
    FakeThpEnv env;
    SnapshotThpGuard guard(env.MakeOps());

    guard.Begin();
    guard.End();
    EXPECT_THAT(env.set_calls, ElementsAre(true, false));

    env.zero_page_disabled = false;
    guard.Begin();
    EXPECT_FALSE(guard.IsActive());
    guard.End();
    EXPECT_THAT(env.set_calls, ElementsAre(true, false));

    env.zero_page_disabled = true;
    guard.Begin();
    EXPECT_TRUE(guard.IsActive());
    guard.End();
    EXPECT_THAT(env.set_calls, ElementsAre(true, false, true, false));
}

#if defined(__linux__) && defined(PR_GET_THP_DISABLE) && defined(PR_SET_THP_DISABLE)
TEST(SnapshotThpGuardTest, LinuxPrctlTogglesProcessThpState) {
    const int initial = prctl(PR_GET_THP_DISABLE, 0, 0, 0, 0);
    if (initial < 0) {
        GTEST_SKIP() << "PR_GET_THP_DISABLE unsupported on this kernel: " << std::strerror(errno);
    }
    if (initial != 0) {
        GTEST_SKIP() << "Process already has PR_SET_THP_DISABLE set.";
    }
    auto restore = absl::MakeCleanup([]() { prctl(PR_SET_THP_DISABLE, 0UL, 0, 0, 0); });

    SnapshotThpOps ops = DefaultSnapshotThpOps();
    ops.host_disables_thp_zero_page = []() { return true; };

    SnapshotThpGuard guard(std::move(ops));
    guard.Begin();
    EXPECT_TRUE(guard.IsActive());
    EXPECT_EQ(prctl(PR_GET_THP_DISABLE, 0, 0, 0, 0), 1);

    guard.End();
    EXPECT_FALSE(guard.IsActive());
    EXPECT_EQ(prctl(PR_GET_THP_DISABLE, 0, 0, 0, 0), 0);
}
#endif

}  // namespace
}  // namespace goldfish
}  // namespace android
