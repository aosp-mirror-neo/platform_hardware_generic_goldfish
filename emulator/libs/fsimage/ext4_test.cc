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

#include "goldfish/fsimage/ext4.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <ios>
#include <span>
#include <system_error>

#include "absl/status/status_matchers.h"

#include "android/base/testing/test_temp_dir.h"
#include "goldfish/file/file.h"
#include "goldfish/storage/storage_capacity.h"

namespace goldfish::fsimage {
namespace {

using ::absl_testing::IsOk;
using ::android::base::TestTempDir;
using ::android::base::operator""_MiB;

constexpr size_t kExt4MagicOffset = 0x438U;
constexpr std::array<uint8_t, 4> kAndroidSparseMagicLe = {0x3AU, 0xFFU, 0x26U, 0xEDU};
constexpr std::array<uint8_t, 2> kBigEndianExt4Magic = {0xEFU, 0x53U};

void WriteBytesAt(const fs::path& path, size_t offset, std::span<const uint8_t> bytes,
                  size_t total_size) {
    ASSERT_THAT(android::base::file::touch(path), IsOk());
    std::error_code ec;
    fs::resize_file(path, total_size, ec);
    ASSERT_FALSE(ec) << ec.message();
    std::fstream stream(path, std::ios_base::in | std::ios_base::out | std::ios_base::binary);
    ASSERT_TRUE(stream.good());
    stream.seekp(static_cast<std::streamoff>(offset));
    stream.write(reinterpret_cast<const char*>(bytes.data()),
                 static_cast<std::streamsize>(bytes.size()));
    ASSERT_TRUE(stream.good());
}

TEST(IsExt4FileImageTest, RejectsMissingPathAndDirectory) {
    TestTempDir temp_dir("ext4_test");
    EXPECT_FALSE(IsExt4FileImage(temp_dir.Path() / "missing.img"));

    const fs::path dir_path = temp_dir.Path() / "dir.img";
    ASSERT_THAT(android::base::file::mkdir(dir_path, 0755), IsOk());
    EXPECT_FALSE(IsExt4FileImage(dir_path));
}

TEST(IsExt4FileImageTest, RejectsEmptyAndTruncatedFiles) {
    TestTempDir temp_dir("ext4_test");

    const fs::path empty_img = temp_dir.Path() / "empty.img";
    ASSERT_THAT(android::base::file::touch(empty_img), IsOk());
    EXPECT_FALSE(IsExt4FileImage(empty_img));

    const fs::path before_magic_img = temp_dir.Path() / "truncated_1080.img";
    ASSERT_THAT(android::base::file::touch(before_magic_img), IsOk());
    std::error_code ec;
    fs::resize_file(before_magic_img, kExt4MagicOffset, ec);
    ASSERT_FALSE(ec) << ec.message();
    EXPECT_FALSE(IsExt4FileImage(before_magic_img));

    constexpr std::array<uint8_t, 1> kSingleMagicByte = {0x53U};
    const fs::path half_magic_img = temp_dir.Path() / "truncated_1081.img";
    WriteBytesAt(half_magic_img, kExt4MagicOffset, kSingleMagicByte, kExt4MagicOffset + 1U);
    EXPECT_FALSE(IsExt4FileImage(half_magic_img));
}

TEST(IsExt4FileImageTest, RejectsZeroFilledSparseHeaderAndWrongEndianMagic) {
    TestTempDir temp_dir("ext4_test");

    const fs::path zero_placeholder = temp_dir.Path() / "zero_1mib.img";
    ASSERT_THAT(android::base::file::touch(zero_placeholder), IsOk());
    std::error_code ec;
    fs::resize_file(zero_placeholder, (1_MiB).Bytes(), ec);
    ASSERT_FALSE(ec) << ec.message();
    EXPECT_FALSE(IsExt4FileImage(zero_placeholder));

    const fs::path sparse_img = temp_dir.Path() / "sparse_userdata.img";
    WriteBytesAt(sparse_img, 0U, kAndroidSparseMagicLe, (1_MiB).Bytes());
    EXPECT_FALSE(IsExt4FileImage(sparse_img));

    const fs::path wrong_endian_img = temp_dir.Path() / "wrong_endian.img";
    WriteBytesAt(wrong_endian_img, kExt4MagicOffset, kBigEndianExt4Magic, 4096U);
    EXPECT_FALSE(IsExt4FileImage(wrong_endian_img));
}

TEST(IsExt4FileImageTest, AcceptsValidExt4ImagesAndUnicodePaths) {
    TestTempDir temp_dir("ext4_test");

    const fs::path empty_ext4 = temp_dir.Path() / "empty_ext4.img";
    ASSERT_THAT(CreateEmptyExt4Image(empty_ext4, 8_MiB, "data"), IsOk());
    EXPECT_TRUE(IsExt4FileImage(empty_ext4));

    const fs::path src_dir = temp_dir.Path() / "src_data";
    ASSERT_THAT(android::base::file::mkdir_recursive(src_dir, 0755), IsOk());
    ASSERT_THAT(android::base::file::touch(src_dir / "marker.txt"), IsOk());
    const fs::path populated_ext4 = temp_dir.Path() / "populated_ext4.img";
    ASSERT_THAT(CreateExt4ImageFromDir(populated_ext4, src_dir, 8_MiB, "data"), IsOk());
    EXPECT_TRUE(IsExt4FileImage(populated_ext4));

    const fs::path unicode_dir = temp_dir.Path() / "ext4_测试_🚀_é";
    ASSERT_THAT(android::base::file::mkdir_recursive(unicode_dir, 0755), IsOk());
    const fs::path unicode_ext4 = unicode_dir / "userdata.img";
    ASSERT_THAT(android::base::file::cp_file(empty_ext4, unicode_ext4, /*overwrite=*/true), IsOk());
    EXPECT_TRUE(IsExt4FileImage(unicode_ext4));
}

}  // namespace
}  // namespace goldfish::fsimage
