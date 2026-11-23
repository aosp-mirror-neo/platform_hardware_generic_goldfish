// Copyright (C) 2026 The Android Open Source Project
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

#include "goldfish/file/private_dir.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN 1
#include <windows.h>
#undef ERROR
// clang-format off
#include <aclapi.h>
// clang-format on
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <string>

#include "absl/status/status.h"
#include "absl/status/status_matchers.h"

#include "android/base/system.h"
#include "android/base/testing/test_temp_dir.h"
#include "android/status/status_matcher_macros.h"
#include "goldfish/file/file.h"

namespace android::base::file {
namespace {

using ::absl_testing::IsOkAndHolds;
using ::absl_testing::StatusIs;
using ::android::base::TestTempDir;
using ::testing::HasSubstr;

void ExpectPrivateDirectoryPermissions(const std::filesystem::path& dir) {
#ifdef _WIN32
    const std::string dir_str = dir.string();
    PSECURITY_DESCRIPTOR security_descriptor = nullptr;
    ASSERT_EQ(::GetNamedSecurityInfoA(dir_str.c_str(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION,
                                      nullptr, nullptr, nullptr, nullptr, &security_descriptor),
              static_cast<DWORD>(ERROR_SUCCESS));
    SECURITY_DESCRIPTOR_CONTROL control = 0;
    DWORD revision = 0;
    EXPECT_TRUE(::GetSecurityDescriptorControl(security_descriptor, &control, &revision));
    EXPECT_NE(control & SE_DACL_PROTECTED, 0);
    ::LocalFree(security_descriptor);
#else
    struct stat st{};
    ASSERT_EQ(::lstat(dir.c_str(), &st), 0);
    EXPECT_TRUE(S_ISDIR(st.st_mode));
    EXPECT_EQ(st.st_mode & 0777, 0700U);
#endif
}

TEST(PrivateDirTest, StripTrailingSeparatorsPreservesRootsAndStripsDotSuffixes) {
    EXPECT_EQ(StripTrailingSeparators("/"), std::filesystem::path("/"));
    EXPECT_EQ(StripTrailingSeparators("/tmp/foo///"), std::filesystem::path("/tmp/foo"));
    EXPECT_EQ(StripTrailingSeparators("/tmp/foo/./."), std::filesystem::path("/tmp/foo"));
}

TEST(PrivateDirTest, EnsurePrivateDirCreatesNestedDirectoryWithPrivatePermissions) {
    TestTempDir temp_dir("ensure_private_dir_nested");

    const std::filesystem::path ascii_parent = temp_dir.Path() / "nested_parent";
    const std::filesystem::path ascii_nested = ascii_parent / "root";
    ASSERT_OK(EnsurePrivateDir(ascii_nested));
    ASSERT_OK(EnsurePrivateDir(std::filesystem::path(ascii_nested.string() + "/")));
    EXPECT_TRUE(is_dir(ascii_nested));
    ExpectPrivateDirectoryPermissions(ascii_parent);
    ExpectPrivateDirectoryPermissions(ascii_nested);

    EXPECT_THAT(EnsurePrivateDir(std::filesystem::path{}),
                StatusIs(absl::StatusCode::kInvalidArgument));

    const std::filesystem::path regular_file = temp_dir.Path() / "not_a_dir";
    ASSERT_OK(touch(regular_file));
    EXPECT_THAT(EnsurePrivateDir(regular_file), StatusIs(absl::StatusCode::kFailedPrecondition));
    EXPECT_THAT(EnsurePrivateDir(regular_file / "nested_under_file"),
                StatusIs(absl::StatusCode::kFailedPrecondition));

#ifdef _WIN32
    EXPECT_THAT(EnsurePrivateDir(temp_dir.Path().root_path()),
                StatusIs(absl::StatusCode::kFailedPrecondition));
    const std::filesystem::path inherited_dir = temp_dir.Path() / "inherited_dacl_dir";
    ASSERT_NE(::CreateDirectoryA(inherited_dir.string().c_str(), nullptr), 0);
    ASSERT_OK(chmod(inherited_dir, 0055));
    ASSERT_OK(EnsurePrivateDir(inherited_dir));
    ExpectPrivateDirectoryPermissions(inherited_dir);
    EXPECT_THAT(mode(inherited_dir),
                IsOkAndHolds(::testing::Truly([](unsigned m) { return (m & 0700U) == 0700U; })));
#endif

    if (!android::base::System::IsUtf8CodePage()) {
        GTEST_SKIP() << "Requires active UTF-8 code page for non-ASCII paths";
    }

    const std::filesystem::path parent = temp_dir.Path() / "nested_测试_🚀_é";
    const std::filesystem::path nested = parent / "root";
    ASSERT_OK(EnsurePrivateDir(nested));
    ASSERT_OK(EnsurePrivateDir(std::filesystem::path(nested.string() + "/")));
    EXPECT_TRUE(is_dir(nested));
    ExpectPrivateDirectoryPermissions(parent);
    ExpectPrivateDirectoryPermissions(nested);
}

#ifndef _WIN32
TEST(PrivateDirTest, EnsurePrivateDirRejectsSymlinkAndTightensPermissiveOwnedDirOnPosix) {
    TestTempDir temp_dir("ensure_private_dir_posix");
    const std::filesystem::path real_dir = temp_dir.Path() / "real_target_测试_🚀_é";
    const std::filesystem::path symlink_dir = temp_dir.Path() / "symlink_dir_测试_🚀_é";
    ASSERT_EQ(::mkdir(real_dir.c_str(), 0700), 0);
    ASSERT_EQ(::symlink(real_dir.c_str(), symlink_dir.c_str()), 0);

    EXPECT_THAT(EnsurePrivateDir(symlink_dir),
                StatusIs(absl::StatusCode::kFailedPrecondition, HasSubstr("symlink")));
    EXPECT_THAT(EnsurePrivateDir(std::filesystem::path(symlink_dir.string() + "/")),
                StatusIs(absl::StatusCode::kFailedPrecondition, HasSubstr("symlink")));
    EXPECT_THAT(EnsurePrivateDir(symlink_dir / "."),
                StatusIs(absl::StatusCode::kFailedPrecondition, HasSubstr("symlink")));
    EXPECT_THAT(EnsurePrivateDir(symlink_dir / "nested_child"),
                StatusIs(absl::StatusCode::kFailedPrecondition, HasSubstr("symlink")));
    EXPECT_FALSE(file::exists(real_dir / "nested_child"));
    EXPECT_THAT(EnsurePrivateDir(symlink_dir / ".." / "sibling_via_symlink"),
                StatusIs(absl::StatusCode::kFailedPrecondition, HasSubstr("symlink")));
    EXPECT_FALSE(file::exists(temp_dir.Path() / "sibling_via_symlink"));

    EXPECT_OK(EnsurePrivateDir("/tmp"));
    EXPECT_THAT(EnsurePrivateDir("/"), StatusIs(absl::StatusCode::kFailedPrecondition));
    EXPECT_THAT(EnsurePrivateDir("/tmp/.."), StatusIs(absl::StatusCode::kFailedPrecondition));

#if defined(O_PATH) || defined(O_SEARCH)
    const std::filesystem::path traverse_only_parent = temp_dir.Path() / "traverse_only_parent";
    const std::filesystem::path writable_mid = traverse_only_parent / "writable_mid";
    ASSERT_EQ(::mkdir(traverse_only_parent.c_str(), 0700), 0);
    ASSERT_EQ(::mkdir(writable_mid.c_str(), 0700), 0);
    ASSERT_EQ(::chmod(traverse_only_parent.c_str(), 0111), 0);
    bool kernel_supports_traverse_only_open = true;
#if !defined(O_PATH)
    // macOS 13.3 SDK defines O_SEARCH, but macOS 12 (Darwin 21.6) kernels return EACCES.
    const int probe_fd =
            ::open(traverse_only_parent.c_str(), O_SEARCH | O_NOFOLLOW | O_DIRECTORY | O_CLOEXEC);
    kernel_supports_traverse_only_open = probe_fd >= 0;
    if (probe_fd >= 0) {
        ::close(probe_fd);
    }
#endif
    const std::filesystem::path child_under_traverse_only = writable_mid / "child";
    const absl::Status traverse_status = kernel_supports_traverse_only_open
                                                 ? EnsurePrivateDir(child_under_traverse_only)
                                                 : absl::OkStatus();
    ASSERT_EQ(::chmod(traverse_only_parent.c_str(), 0700), 0);
    if (kernel_supports_traverse_only_open) {
        ASSERT_OK(traverse_status);
        ExpectPrivateDirectoryPermissions(child_under_traverse_only);
    }
#endif

    for (mode_t initial_mode :
         {static_cast<mode_t>(0775), static_cast<mode_t>(0770), static_cast<mode_t>(0702),
          static_cast<mode_t>(02700), static_cast<mode_t>(744)}) {
        SCOPED_TRACE(initial_mode);
        ASSERT_EQ(::chmod(real_dir.c_str(), initial_mode), 0);
        ASSERT_OK(EnsurePrivateDir(real_dir));
        struct stat st{};
        ASSERT_EQ(::lstat(real_dir.c_str(), &st), 0);
        EXPECT_EQ(st.st_mode & 07777, 0700U);
    }

    const std::filesystem::path setgid_parent = temp_dir.Path() / "setgid_parent";
    ASSERT_EQ(::mkdir(setgid_parent.c_str(), 0700), 0);
    ASSERT_EQ(::chmod(setgid_parent.c_str(), 02700), 0);
    const std::filesystem::path setgid_child = setgid_parent / "child";
    ASSERT_OK(EnsurePrivateDir(setgid_child));
    struct stat child_st{};
    ASSERT_EQ(::lstat(setgid_child.c_str(), &child_st), 0);
    EXPECT_EQ(child_st.st_mode & 07777, 0700U);

    // Bazel's test-setup.sh creates $TEST_TMPDIR with mode 0777 (non-sticky);
    // nesting a private child directory under it creates a 0700 directory, while
    // repairing an unreadable leaf inside it is refused to prevent TOCTOU.
    const std::filesystem::path bazel_test_tmpdir = temp_dir.Path() / "bazel_tmp_测试_🚀_é";
    ASSERT_EQ(::mkdir(bazel_test_tmpdir.c_str(), 0700), 0);
    ASSERT_EQ(::chmod(bazel_test_tmpdir.c_str(), 0777), 0);
    const std::filesystem::path child_root = bazel_test_tmpdir / "android-tmp";
    ASSERT_OK(EnsurePrivateDir(child_root));
    ExpectPrivateDirectoryPermissions(child_root);

    const std::filesystem::path unreadable_in_world_writable =
            bazel_test_tmpdir / "unreadable_leaf";
    ASSERT_EQ(::mkdir(unreadable_in_world_writable.c_str(), 0700), 0);
    ASSERT_EQ(::chmod(unreadable_in_world_writable.c_str(), 744), 0);
    EXPECT_THAT(EnsurePrivateDir(unreadable_in_world_writable),
                StatusIs(absl::StatusCode::kFailedPrecondition));
    ASSERT_EQ(::chmod(unreadable_in_world_writable.c_str(), 0700), 0);
}
#endif

TEST(PrivateDirTest, CreatePrivateDirExclusiveCreatesPrivateDirAndRejectsCollisions) {
    TestTempDir temp_dir("create_private_dir_exclusive");

    const std::filesystem::path ascii_target = temp_dir.Path() / "exclusive_dir";
    ASSERT_OK(CreatePrivateDirExclusive(ascii_target));
    EXPECT_TRUE(is_dir(ascii_target));
    ExpectPrivateDirectoryPermissions(ascii_target);
    EXPECT_THAT(CreatePrivateDirExclusive(ascii_target),
                StatusIs(absl::StatusCode::kAlreadyExists));
    EXPECT_THAT(CreatePrivateDirExclusive(std::filesystem::path(ascii_target.string() + "/")),
                StatusIs(absl::StatusCode::kAlreadyExists));

    const std::filesystem::path existing_file = temp_dir.Path() / "existing_file";
    std::ofstream(existing_file) << "keep";
    EXPECT_THAT(CreatePrivateDirExclusive(existing_file),
                StatusIs(absl::StatusCode::kAlreadyExists));
    EXPECT_THAT(read_whole_file(existing_file, /*binary=*/false), IsOkAndHolds("keep"));

    const std::filesystem::path missing_parent = temp_dir.Path() / "missing_parent";
    EXPECT_THAT(CreatePrivateDirExclusive(missing_parent / "child"),
                StatusIs(absl::StatusCode::kNotFound));
    EXPECT_FALSE(file::exists(missing_parent));

    EXPECT_THAT(CreatePrivateDirExclusive(std::filesystem::path{}),
                StatusIs(absl::StatusCode::kInvalidArgument));

#ifndef _WIN32
    const std::filesystem::path dangling_target = temp_dir.Path() / "dangling_target";
    const std::filesystem::path dangling_link = temp_dir.Path() / "dangling_link_测试_🚀_é";
    ASSERT_EQ(::symlink(dangling_target.c_str(), dangling_link.c_str()), 0);
    EXPECT_THAT(CreatePrivateDirExclusive(dangling_link),
                StatusIs(absl::StatusCode::kAlreadyExists));
    EXPECT_FALSE(file::exists(dangling_target));
    EXPECT_TRUE(is_link(dangling_link));
#endif

    if (!android::base::System::IsUtf8CodePage()) {
        GTEST_SKIP() << "Requires active UTF-8 code page for non-ASCII paths";
    }

    const std::filesystem::path target = temp_dir.Path() / "exclusive_测试_🚀_é";
    ASSERT_OK(CreatePrivateDirExclusive(target));
    EXPECT_TRUE(is_dir(target));
    ExpectPrivateDirectoryPermissions(target);
    EXPECT_THAT(CreatePrivateDirExclusive(target), StatusIs(absl::StatusCode::kAlreadyExists));
}

}  // namespace
}  // namespace android::base::file
