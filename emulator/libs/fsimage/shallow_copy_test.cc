// Copyright 2026 The Android Open Source Project
//
// This software is licensed under the terms of the GNU General Public
// License version 2, as published by the Free Software Foundation, and
// may be copied, distributed, and modified under those terms.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License for more details.

#include "goldfish/fsimage/shallow_copy.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <system_error>

#include "absl/status/status.h"
#include "absl/status/status_matchers.h"

#include "android/base/testing/test_temp_dir.h"
#include "goldfish/file/file.h"
#include "goldfish/fsimage/qcow2.h"
#include "goldfish/storage/storage_capacity.h"

namespace goldfish::fsimage {
namespace {

namespace fs = std::filesystem;

using ::absl_testing::IsOk;
using ::absl_testing::IsOkAndHolds;
using ::absl_testing::StatusIs;
using ::android::base::TestTempDir;
using ::android::base::operator""_MiB;
using ::testing::AllOf;
using ::testing::HasSubstr;

void WriteBytes(const fs::path& path, std::string_view content) {
    std::ofstream ofs(path, std::ios_base::binary | std::ios_base::trunc);
    ASSERT_TRUE(ofs.good());
    ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
    ASSERT_TRUE(ofs.good());
}

TEST(ShallowCopyDirectoryTest, StacksQcow2OverlaysSkipsImgAndCopiesRegularFiles) {
    TestTempDir temp_dir("shallow_copy_test");
    const fs::path temp_root = fs::weakly_canonical(temp_dir.Path());
    const fs::path src_dir = temp_root / "src_测试_🚀_é";
    const fs::path dst_dir = temp_root / "dst_测试_🚀_é";
    ASSERT_THAT(android::base::file::mkdir_recursive(src_dir / "nested", 0755), IsOk());
    // Pre-create `dst_dir / "nested"` to verify existing subdirectories succeed.
    ASSERT_THAT(android::base::file::mkdir_recursive(dst_dir / "nested", 0755), IsOk());

    WriteBytes(src_dir / "config.ini", "AvdId=Test\n");
    WriteBytes(src_dir / "userdata.img", std::string(4096, 'u'));
    WriteBytes(src_dir / "SDCARD.IMG", std::string(4096, 's'));
    ASSERT_THAT(CreateQcow2Overlay(src_dir / "userdata.img.qcow2", src_dir / "userdata.img"),
                IsOk());
    WriteBytes(src_dir / "nested" / "meta.txt", "nested_value");
    WriteBytes(src_dir / "nested" / "ram.img", "raw_ram");

    // Pass a relative path to verify backing paths in stacked overlays are still absolute.
    const fs::path rel_src = fs::relative(src_dir, fs::current_path());
    ASSERT_THAT(ShallowCopyDirectory(rel_src, dst_dir), IsOk());

    EXPECT_THAT(android::base::file::read_whole_file(dst_dir / "config.ini", /*binary=*/true),
                IsOkAndHolds("AvdId=Test\n"));
    EXPECT_THAT(
            android::base::file::read_whole_file(dst_dir / "nested" / "meta.txt", /*binary=*/true),
            IsOkAndHolds("nested_value"));

    EXPECT_FALSE(android::base::file::exists(dst_dir / "userdata.img"));
    EXPECT_FALSE(android::base::file::exists(dst_dir / "SDCARD.IMG"));
    EXPECT_FALSE(android::base::file::exists(dst_dir / "nested" / "ram.img"));

    ASSERT_THAT(android::base::file::make_absolute(rel_src / "userdata.img.qcow2"),
                IsOkAndHolds(::testing::_));
    const fs::path expected_backing =
            android::base::file::make_absolute(rel_src / "userdata.img.qcow2")->lexically_normal();
    EXPECT_TRUE(IsValidQcow2Image(dst_dir / "userdata.img.qcow2"));
    EXPECT_THAT(ReadQcow2BackingPath(dst_dir / "userdata.img.qcow2"),
                IsOkAndHolds(expected_backing));
}

TEST(ShallowCopyDirectoryTest, FilterSkipsExcludedFilesDirectoriesAndSymlinks) {
    TestTempDir temp_dir("shallow_copy_filter_test");
    const fs::path src_dir = temp_dir.Path() / "src";
    const fs::path dst_dir = temp_dir.Path() / "dst";
    ASSERT_THAT(android::base::file::mkdir_recursive(src_dir / "snapshots", 0755), IsOk());
    ASSERT_THAT(android::base::file::mkdir_recursive(dst_dir, 0755), IsOk());

    WriteBytes(src_dir / "keep.txt", "keep");
    WriteBytes(src_dir / "skip.lock", "lock");
    WriteBytes(src_dir / "snapshots" / "version.txt", "1");

    std::error_code ec;
    fs::create_symlink(src_dir / "keep.txt", src_dir / "link.txt", ec);
    const bool symlink_created = !ec;

    ASSERT_THAT(ShallowCopyDirectory(src_dir, dst_dir,
                                     [](const fs::path& path, fs::file_type type) {
                                         return type == fs::file_type::regular &&
                                                path.extension() != ".lock";
                                     }),
                IsOk());

    EXPECT_TRUE(android::base::file::exists(dst_dir / "keep.txt"));
    EXPECT_FALSE(android::base::file::exists(dst_dir / "skip.lock"));
    EXPECT_FALSE(android::base::file::exists(dst_dir / "snapshots"));
    if (symlink_created) {
        EXPECT_FALSE(android::base::file::exists(dst_dir / "link.txt"));

        // Without filtering out symlinks, ShallowCopyDirectory rejects them with a clear message.
        const fs::path unfiltered_dst = temp_dir.Path() / "unfiltered_dst";
        ASSERT_THAT(android::base::file::mkdir_recursive(unfiltered_dst, 0755), IsOk());
        EXPECT_THAT(
                ShallowCopyDirectory(src_dir, unfiltered_dst),
                StatusIs(absl::StatusCode::kInvalidArgument,
                         AllOf(HasSubstr("symlink"), HasSubstr("regular files and directories"))));
    }
}

TEST(ShallowCopyDirectoryTest,
     StacksMultiHopAndStandaloneQcow2OverlaysAndCaseInsensitiveExtensions) {
    TestTempDir temp_dir("shallow_copy_chain_test");
    const fs::path src_dir = temp_dir.Path() / "src";
    const fs::path clone1_dir = temp_dir.Path() / "clone1";
    const fs::path clone2_dir = temp_dir.Path() / "clone2";
    ASSERT_THAT(android::base::file::mkdir_recursive(src_dir, 0755), IsOk());
    ASSERT_THAT(android::base::file::mkdir_recursive(clone1_dir, 0755), IsOk());
    ASSERT_THAT(android::base::file::mkdir_recursive(clone2_dir, 0755), IsOk());

    WriteBytes(src_dir / "userdata.img", std::string(4096, 'u'));
    ASSERT_THAT(CreateQcow2Overlay(src_dir / "userdata.img.QCOW2", src_dir / "userdata.img"),
                IsOk());
    // Standalone VM-state qcow2 image (empty backing path).
    ASSERT_THAT(CreateQcow2Overlay(src_dir / "snapshots.qcow2", /*raw_size=*/0_MiB), IsOk());

    ASSERT_THAT(ShallowCopyDirectory(src_dir, clone1_dir), IsOk());
    EXPECT_FALSE(android::base::file::exists(clone1_dir / "userdata.img"));
    EXPECT_TRUE(IsValidQcow2Image(clone1_dir / "userdata.img.QCOW2"));
    EXPECT_TRUE(IsValidQcow2Image(clone1_dir / "snapshots.qcow2"));

    // Second shallow copy on top of a qcow2-only clone directory.
    ASSERT_THAT(ShallowCopyDirectory(clone1_dir, clone2_dir), IsOk());
    const fs::path expected_clone1 =
            android::base::file::make_absolute(clone1_dir / "userdata.img.QCOW2")
                    ->lexically_normal();
    EXPECT_TRUE(IsValidQcow2Image(clone2_dir / "userdata.img.QCOW2"));
    EXPECT_THAT(ReadQcow2BackingPath(clone2_dir / "userdata.img.QCOW2"),
                IsOkAndHolds(expected_clone1));
}

TEST(ShallowCopyDirectoryTest, MissingSourceDirectoryReturnsError) {
    TestTempDir temp_dir("shallow_copy_missing_src_test");
    const fs::path dst_dir = temp_dir.Path() / "dst";
    ASSERT_THAT(android::base::file::mkdir_recursive(dst_dir, 0755), IsOk());

    EXPECT_FALSE(ShallowCopyDirectory(temp_dir.Path() / "does_not_exist", dst_dir).ok());
}

TEST(ShallowCopyDirectoryTest, PropagatesCorruptQcow2Error) {
    TestTempDir temp_dir("shallow_copy_corrupt_test");
    const fs::path src_dir = temp_dir.Path() / "src";
    const fs::path dst_dir = temp_dir.Path() / "dst";
    ASSERT_THAT(android::base::file::mkdir_recursive(src_dir, 0755), IsOk());
    ASSERT_THAT(android::base::file::mkdir_recursive(dst_dir, 0755), IsOk());

    WriteBytes(src_dir / "broken.qcow2", "QFI\xFB");
    EXPECT_THAT(ShallowCopyDirectory(src_dir, dst_dir),
                StatusIs(absl::StatusCode::kInvalidArgument));

    ASSERT_THAT(android::base::file::rm(src_dir / "broken.qcow2"), IsOk());
    WriteBytes(src_dir / "not_qcow2.qcow2", "plain raw bytes");
    EXPECT_THAT(ShallowCopyDirectory(src_dir, dst_dir),
                StatusIs(absl::StatusCode::kInvalidArgument));

    ASSERT_THAT(android::base::file::rm(src_dir / "not_qcow2.qcow2"), IsOk());
    WriteBytes(src_dir / "backing.img", std::string(4096, 'b'));
    ASSERT_THAT(CreateQcow2Overlay(src_dir / "dangling.qcow2", src_dir / "backing.img"), IsOk());
    ASSERT_THAT(android::base::file::rm(src_dir / "backing.img"), IsOk());
    EXPECT_THAT(ShallowCopyDirectory(src_dir, dst_dir),
                StatusIs(absl::StatusCode::kInvalidArgument));
}

}  // namespace
}  // namespace goldfish::fsimage
