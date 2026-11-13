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

#include "scoped_temp_dir.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <utility>

#include "absl/status/status.h"
#include "absl/status/status_matchers.h"

#include "android/base/testing/test_system.h"
#include "android/status/status_matcher_macros.h"
#include "goldfish/file/file.h"

namespace android::goldfish {
namespace {

using ::absl_testing::StatusIs;
using ::android::base::TestSystem;
using ::testing::AllOf;
using ::testing::HasSubstr;

TEST(ScopedTempDirTest, CreatesUniqueDirectoriesAndDeletesOnDestructionAndMoveAssign) {
    TestSystem sys("bin", "home");
    std::filesystem::path dir1_path;
    std::filesystem::path dir2_path;
    {
        ASSERT_OK_AND_ASSIGN(ScopedTempDir dir1, ScopedTempDir::Create("android-emu-ro"));
        ASSERT_OK_AND_ASSIGN(ScopedTempDir dir2, ScopedTempDir::Create("android-emu-ro-测试_🚀_é"));
        dir1_path = dir1.Path();
        dir2_path = dir2.Path();
        EXPECT_NE(dir1_path, dir2_path);
        EXPECT_TRUE(android::base::file::is_dir(dir1_path));
        EXPECT_TRUE(android::base::file::is_dir(dir2_path));

        std::ofstream(dir1_path / "ephemeral.qcow2") << "test";
        EXPECT_TRUE(android::base::file::exists(dir1_path / "ephemeral.qcow2"));

        // Move-assigning dir2 onto dir1 deletes dir1's directory immediately.
        dir1 = std::move(dir2);
        EXPECT_FALSE(android::base::file::exists(dir1_path));
        EXPECT_TRUE(android::base::file::is_dir(dir2_path));
    }
    EXPECT_FALSE(android::base::file::exists(dir2_path));
}

class CustomTempDirSystem : public TestSystem {
  public:
    explicit CustomTempDirSystem(std::filesystem::path temp_dir)
            : TestSystem("bin", "home"), temp_dir_(std::move(temp_dir)) {}
    std::filesystem::path GetTempDir() const override { return temp_dir_; }

  private:
    std::filesystem::path temp_dir_;
};

TEST(ScopedTempDirTest, FailsWithTempRootContextWhenTempRootIsRegularFile) {
    android::base::TestTempDir temp_dir("scoped_temp_dir_bad_root");
    const std::filesystem::path bad_root = temp_dir.Path() / "file_temp_root";
    std::ofstream(bad_root) << "not a directory";
    CustomTempDirSystem sys(bad_root);

    EXPECT_THAT(ScopedTempDir::Create("android-emu-ro"),
                StatusIs(absl::StatusCode::kInternal,
                         AllOf(HasSubstr("Failed to create temporary directory under"),
                               HasSubstr(bad_root.string()), HasSubstr("ANDROID_TMP"))));
}

}  // namespace
}  // namespace android::goldfish
