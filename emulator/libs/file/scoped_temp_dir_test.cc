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

#include "goldfish/file/scoped_temp_dir.h"

#ifndef _WIN32
#include <sys/stat.h>
#endif

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <string>
#include <utility>

#include "absl/status/status.h"
#include "absl/status/status_matchers.h"
#include "absl/status/statusor.h"

#include "android/base/system.h"
#include "android/base/testing/test_temp_dir.h"
#include "android/status/status_matcher_macros.h"
#include "goldfish/file/file.h"
#include "goldfish/file/private_dir.h"

namespace android::base::file {
namespace {

using ::absl_testing::StatusIs;
using ::android::base::TestTempDir;
using ::testing::AllOf;
using ::testing::HasSubstr;

TEST(ScopedTempDirTest, CreatesUniqueDirectoriesAndDeletesOnDestructionMoveCtorAndMoveAssign) {
    TestTempDir temp_dir("scoped_temp_dir_lifecycle");
    const std::filesystem::path root = temp_dir.Path();

    std::filesystem::path dir1_path;
    std::filesystem::path dir2_path;
    {
        ASSERT_OK_AND_ASSIGN(ScopedTempDir dir1, ScopedTempDir::Create(root, "android-emu-ro"));
        ASSERT_OK_AND_ASSIGN(ScopedTempDir dir2, ScopedTempDir::Create(root, "android-emu-ro-2"));
        dir1_path = dir1.Path();
        dir2_path = dir2.Path();
        EXPECT_NE(dir1_path, dir2_path);
        EXPECT_EQ(dir1_path.parent_path(), root);
        EXPECT_EQ(dir2_path.parent_path(), root);
        EXPECT_TRUE(file::is_dir(dir1_path));
        EXPECT_TRUE(file::is_dir(dir2_path));

        std::ofstream(dir1_path / "ephemeral.qcow2") << "test";
        EXPECT_TRUE(file::exists(dir1_path / "ephemeral.qcow2"));

        // Move-constructing transfers ownership without deleting dir2's directory.
        ScopedTempDir moved_dir2(std::move(dir2));
        EXPECT_EQ(moved_dir2.Path(), dir2_path);
        EXPECT_TRUE(file::is_dir(dir2_path));

        // Move-assigning moved_dir2 onto dir1 deletes dir1's directory immediately.
        dir1 = std::move(moved_dir2);
        EXPECT_EQ(dir1.Path(), dir2_path);
        EXPECT_FALSE(file::exists(dir1_path));
        EXPECT_TRUE(file::is_dir(dir2_path));
    }
    EXPECT_FALSE(file::exists(dir2_path));
}

TEST(ScopedTempDirTest, ValidatesPrefixAndExistingExplicitRoot) {
    TestTempDir temp_dir("scoped_temp_dir_explicit");
    const std::filesystem::path ascii_root = temp_dir.Path() / "explicit_root";
    ASSERT_OK(EnsurePrivateDir(ascii_root));

    ASSERT_OK_AND_ASSIGN(ScopedTempDir dir, ScopedTempDir::Create(ascii_root, "android-emu-ro"));
    EXPECT_EQ(dir.Path().parent_path(), ascii_root);
    EXPECT_TRUE(is_dir(dir.Path()));

    ASSERT_OK_AND_ASSIGN(ScopedTempDir empty_prefix_dir, ScopedTempDir::Create(ascii_root, ""));
    EXPECT_EQ(empty_prefix_dir.Path().parent_path(), ascii_root);
    EXPECT_TRUE(is_dir(empty_prefix_dir.Path()));

    EXPECT_THAT(ScopedTempDir::Create(ascii_root, "../escape"),
                StatusIs(absl::StatusCode::kInvalidArgument));
    EXPECT_THAT(ScopedTempDir::Create(ascii_root, "sub/escape"),
                StatusIs(absl::StatusCode::kInvalidArgument));
    EXPECT_THAT(ScopedTempDir::Create(ascii_root, "sub\\escape"),
                StatusIs(absl::StatusCode::kInvalidArgument));
    EXPECT_THAT(ScopedTempDir::Create(ascii_root, "."),
                StatusIs(absl::StatusCode::kInvalidArgument));
    EXPECT_THAT(ScopedTempDir::Create(ascii_root, ".."),
                StatusIs(absl::StatusCode::kInvalidArgument));
    EXPECT_THAT(ScopedTempDir::Create(std::filesystem::path{}, "android-emu-ro"),
                StatusIs(absl::StatusCode::kInvalidArgument));

    if (!android::base::System::IsUtf8CodePage()) {
        GTEST_SKIP() << "Requires active UTF-8 code page for non-ASCII paths";
    }

    const std::filesystem::path non_ascii_root = temp_dir.Path() / "explicit_测试_🚀_é";
    ASSERT_OK(EnsurePrivateDir(non_ascii_root));
    ASSERT_OK_AND_ASSIGN(ScopedTempDir non_ascii_dir,
                         ScopedTempDir::Create(non_ascii_root, "android-emu-ro-测试_🚀_é"));
    EXPECT_EQ(non_ascii_dir.Path().parent_path(), non_ascii_root);
    EXPECT_TRUE(is_dir(non_ascii_dir.Path()));
}

TEST(ScopedTempDirTest, FailsWithTempRootContextWhenTempRootMissingOrRegularFile) {
    TestTempDir temp_dir("scoped_temp_dir_bad_root");
    const std::filesystem::path missing_root = temp_dir.Path() / "missing_temp_root";
    EXPECT_THAT(ScopedTempDir::Create(missing_root, "android-emu-ro"),
                StatusIs(absl::StatusCode::kNotFound,
                         AllOf(HasSubstr("Failed to create temporary directory under"),
                               HasSubstr(missing_root.string()), HasSubstr("permissions"))));
    EXPECT_FALSE(file::exists(missing_root));

    const std::filesystem::path bad_root = temp_dir.Path() / "file_temp_root";
    std::ofstream(bad_root) << "not a directory";
    const absl::StatusOr<ScopedTempDir> bad_result =
            ScopedTempDir::Create(bad_root, "android-emu-ro");
    ASSERT_FALSE(bad_result.ok());
    EXPECT_THAT(bad_result.status().message(),
                AllOf(HasSubstr("Failed to create temporary directory under"),
                      HasSubstr(bad_root.string()), HasSubstr("permissions")));
}

#ifndef _WIN32
TEST(ScopedTempDirTest, CreatesPrivate0700DirectoriesOnPosix) {
    TestTempDir temp_dir("scoped_temp_dir_posix_0700");
    const std::filesystem::path root = temp_dir.Path() / "root_测试_🚀_é";
    ASSERT_OK(EnsurePrivateDir(root));

    ASSERT_OK_AND_ASSIGN(ScopedTempDir dir, ScopedTempDir::Create(root, "android-emu-ro"));

    struct stat candidate_st{};
    ASSERT_EQ(::lstat(dir.Path().c_str(), &candidate_st), 0);
    EXPECT_TRUE(S_ISDIR(candidate_st.st_mode));
    EXPECT_EQ(candidate_st.st_mode & 0777, 0700U);
}
#endif

}  // namespace
}  // namespace android::base::file
