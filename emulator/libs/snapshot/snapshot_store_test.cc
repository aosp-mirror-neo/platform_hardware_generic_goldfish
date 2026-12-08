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
#include "goldfish/snapshot/snapshot_store.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <system_error>

#include "absl/cleanup/cleanup.h"
#include "absl/status/status.h"
#include "absl/status/status_matchers.h"
#include "absl/strings/str_cat.h"

#include "android/base/testing/test_temp_dir.h"
#include "android/status/status_matcher_macros.h"
#include "goldfish/file/file.h"

namespace goldfish::snapshot {
namespace {

using ::absl_testing::IsOkAndHolds;
using ::absl_testing::StatusIs;
using ::android::base::TestTempDir;
using ::testing::AllOf;
using ::testing::Eq;
using ::testing::HasSubstr;

// An arbitrary version for the store under test; the real value is composed
// by the launcher from kSnapshotVersionBase, the gfxstream version and the
// selected virtio-gpu device.
constexpr int kTestGfxstreamVersion = 7;
constexpr int kTestVersion =
        MakeSnapshotVersion(kTestGfxstreamVersion, SnapshotGpuDevice::kGfxstream);
static_assert(kTestVersion == ((7 << 16) | (static_cast<int>(SnapshotGpuDevice::kGfxstream) << 14) |
                               kSnapshotVersionBase));

class SnapshotStoreTest : public ::testing::Test {
  protected:
    void WriteFile(const std::filesystem::path& path, std::string_view contents) {
        ASSERT_OK(android::base::file::mkdir_recursive(path.parent_path(), 0755));
        std::ofstream ofs(path);
        ofs << contents;
    }

    TestTempDir temp_dir_{"snapshot_store_test"};
    FileSnapshotStore store_{temp_dir_.Path(), kTestVersion};
};

TEST(MakeSnapshotVersionTest, LayoutAndHistory) {
    EXPECT_EQ(MakeSnapshotVersion(1, SnapshotGpuDevice::kGfxstream) & 0x3FFF, kSnapshotVersionBase);
    EXPECT_EQ(MakeSnapshotVersion(1, SnapshotGpuDevice::kGfxstream) >> 16, 1);
    EXPECT_GT(MakeSnapshotVersion(1, SnapshotGpuDevice::kGfxstream), 0);
    EXPECT_GT(MakeSnapshotVersion((1 << 15) - 1, SnapshotGpuDevice::kGfxstream), 0)
            << "bit 31 must stay clear";
    // History: 2 -> 3 for the snapshots/<name>/renderer layout (b/574891578),
    // 3 -> 4 for the VM state moving to snapshots.qcow2 (b/576262656),
    // 4 -> 5 for Location::accuracy in avd_info VMState,
    // 5 -> 6 for virtio-serial-pci max_ports capped from 31 to 8,
    // 6 -> 7 for hw.ramSize and vm.heapSize changing from int32 to StorageCapacity (b/586653613),
    // 7 -> 8 for VulkanSnapshots enabled on legacy goldfish_gpu (b/583831442),
    // 8 -> 9 for the null sdcard drive removed when hw.sdCard=no (b/593248618).
    EXPECT_EQ(kSnapshotVersionBase, 9);
}

TEST(MakeSnapshotVersionTest, GpuDeviceField) {
    // Snapshots written before the field existed read as legacy virtio-gpu-rutabaga
    // (device 0), while MakeSnapshotVersion defaults to virtio-gpu-gfxstream (device 1).
    constexpr int kLegacy = (7 << 16) | kSnapshotVersionBase;
    EXPECT_EQ(MakeSnapshotVersion(7, SnapshotGpuDevice::kRutabaga), kLegacy);
    EXPECT_EQ(SnapshotVersionGpuDevice(kLegacy), SnapshotGpuDevice::kRutabaga);

    constexpr int kGfx = MakeSnapshotVersion(7, SnapshotGpuDevice::kGfxstream);
    EXPECT_EQ(MakeSnapshotVersion(7, SnapshotGpuDevice::kGfxstream), kGfx);
    EXPECT_NE(kGfx, kLegacy);
    EXPECT_EQ(SnapshotVersionGpuDevice(kGfx), SnapshotGpuDevice::kGfxstream);
    EXPECT_EQ(SnapshotVersionBase(kGfx), kSnapshotVersionBase);
    EXPECT_EQ(SnapshotVersionGfxstream(kGfx), 7);
    EXPECT_EQ(kGfx & 0xC000, 0x4000) << "device lives in bits 15..14";
    EXPECT_GT(MakeSnapshotVersion((1 << 15) - 1, SnapshotGpuDevice::kGfxstream), 0);

    EXPECT_EQ(SnapshotGpuDeviceName(SnapshotGpuDevice::kRutabaga), "virtio-gpu-rutabaga");
    EXPECT_EQ(SnapshotGpuDeviceName(SnapshotGpuDevice::kGfxstream), "virtio-gpu-gfxstream");
}

TEST(DescribeSnapshotVersionMismatchTest, NamesTheDifferingFields) {
    constexpr int kRutabaga = MakeSnapshotVersion(7, SnapshotGpuDevice::kRutabaga);
    constexpr int kGfx = MakeSnapshotVersion(7, SnapshotGpuDevice::kGfxstream);
    EXPECT_EQ(DescribeSnapshotVersionMismatch(kGfx, kGfx), "");
    EXPECT_EQ(DescribeSnapshotVersionMismatch(kGfx, kRutabaga),
              "saved with virtio-gpu-gfxstream but this emulator uses virtio-gpu-rutabaga");
    EXPECT_EQ(DescribeSnapshotVersionMismatch(kRutabaga, kGfx),
              "saved with virtio-gpu-rutabaga but this emulator uses virtio-gpu-gfxstream");
    EXPECT_EQ(
            DescribeSnapshotVersionMismatch(MakeSnapshotVersion(6, SnapshotGpuDevice::kGfxstream),
                                            MakeSnapshotVersion(7, SnapshotGpuDevice::kGfxstream)),
            "gfxstream snapshot version 6 != 7");
    EXPECT_EQ(DescribeSnapshotVersionMismatch(
                      MakeSnapshotVersion(7, SnapshotGpuDevice::kGfxstream) - 1,
                      MakeSnapshotVersion(7, SnapshotGpuDevice::kGfxstream)),
              absl::StrCat("snapshot format version ", kSnapshotVersionBase - 1,
                           " != ", kSnapshotVersionBase));
    EXPECT_EQ(
            DescribeSnapshotVersionMismatch(MakeSnapshotVersion(6, SnapshotGpuDevice::kRutabaga),
                                            MakeSnapshotVersion(7, SnapshotGpuDevice::kGfxstream)),
            "saved with virtio-gpu-rutabaga but this emulator uses virtio-gpu-gfxstream; "
            "gfxstream snapshot version 6 != 7");
}

TEST(IsValidSnapshotNameTest, AcceptsPlainNames) {
    EXPECT_TRUE(IsValidSnapshotName("default_boot"));
    EXPECT_TRUE(IsValidSnapshotName("snap_20260101_120000_1"));
    EXPECT_TRUE(IsValidSnapshotName("a"));
    EXPECT_TRUE(IsValidSnapshotName("with.dot"));
    EXPECT_TRUE(IsValidSnapshotName("with space"));
    EXPECT_TRUE(IsValidSnapshotName("快照_2026"));
}

TEST(IsValidSnapshotNameTest, RejectsEmptyAndPathLikeNames) {
    EXPECT_FALSE(IsValidSnapshotName(""));
    EXPECT_FALSE(IsValidSnapshotName("."));
    EXPECT_FALSE(IsValidSnapshotName("a/b"));
    EXPECT_FALSE(IsValidSnapshotName("a\\b"));
    EXPECT_FALSE(IsValidSnapshotName(".."));
    EXPECT_FALSE(IsValidSnapshotName("../x"));
    EXPECT_FALSE(IsValidSnapshotName("x.."));
    EXPECT_FALSE(IsValidSnapshotName("/abs"));
    for (const char* name : {"a:b", "a*b", "a?b", "a\"b", "a<b", "a>b", "a|b"}) {
        SCOPED_TRACE(name);
        EXPECT_FALSE(IsValidSnapshotName(name));
    }
}

TEST(ValidateSnapshotNameTest, ExplainsTheRules) {
    EXPECT_OK(ValidateSnapshotName("default_boot"));
    for (const char* name :
         {"", ".", "..", "a/b", "a\\b", "a:b", "a*b", "a?b", "a\"b", "a<b", "a>b", "a|b"}) {
        SCOPED_TRACE(name);
        const absl::Status s = ValidateSnapshotName(name);
        EXPECT_THAT(s, StatusIs(absl::StatusCode::kInvalidArgument));
        EXPECT_THAT(s.message(), ::testing::AllOf(::testing::HasSubstr("Invalid snapshot name"),
                                                  ::testing::HasSubstr("not '.'"),
                                                  ::testing::HasSubstr("'..'")));
    }
}

TEST_F(SnapshotStoreTest, PathsAreNestedUnderSnapshotsRoot) {
    EXPECT_EQ(store_.Root(), temp_dir_.Path() / "snapshots");
    EXPECT_EQ(store_.Dir("foo"), temp_dir_.Path() / "snapshots" / "foo");
}

TEST_F(SnapshotStoreTest, VmStateImageIsNextToSnapshotsRoot) {
    EXPECT_EQ(store_.VmStateImage(), temp_dir_.Path() / "snapshots.qcow2");
}

TEST_F(SnapshotStoreTest, ReadVersionNotFoundWithoutVersionFile) {
    EXPECT_FALSE(store_.Exists("foo"));
    EXPECT_THAT(store_.ReadVersion("foo"), StatusIs(absl::StatusCode::kNotFound));
    EXPECT_FALSE(store_.IsCompatible("foo"));

    // A directory without version.txt is "present" but not compatible.
    ASSERT_OK(store_.Prepare("foo"));
    EXPECT_TRUE(store_.Exists("foo"));
    EXPECT_THAT(store_.ReadVersion("foo"), StatusIs(absl::StatusCode::kNotFound));
    EXPECT_FALSE(store_.IsCompatible("foo"));
}

TEST_F(SnapshotStoreTest, WriteVersionCreatesDirectoryAndRecordsCurrentVersion) {
    ASSERT_OK(store_.WriteVersion("foo"));
    EXPECT_TRUE(android::base::file::is_dir(store_.Dir("foo")));
    EXPECT_TRUE(android::base::file::is_file(store_.Dir("foo") / "version.txt"));
    EXPECT_THAT(store_.ReadVersion("foo"), IsOkAndHolds(kTestVersion));
    EXPECT_TRUE(store_.IsCompatible("foo"));
}

TEST_F(SnapshotStoreTest, WriteAndReadVersionWithUnicodeSnapshotName) {
    constexpr std::string_view kUnicodeName = "快照_2026";
    EXPECT_THAT(store_.ReadVersion(kUnicodeName), StatusIs(absl::StatusCode::kNotFound));
    ASSERT_OK(store_.WriteVersion(kUnicodeName));
    EXPECT_TRUE(store_.Exists(kUnicodeName));
    EXPECT_THAT(store_.ReadVersion(kUnicodeName), IsOkAndHolds(kTestVersion));
    EXPECT_TRUE(store_.IsCompatible(kUnicodeName));
    ASSERT_OK(store_.Remove(kUnicodeName));
    EXPECT_FALSE(store_.Exists(kUnicodeName));
}

TEST_F(SnapshotStoreTest, WriteVersionOverwritesStaleVersion) {
    WriteFile(store_.Dir("foo") / "version.txt", "1");
    EXPECT_THAT(store_.ReadVersion("foo"), IsOkAndHolds(1));
    EXPECT_FALSE(store_.IsCompatible("foo"));

    ASSERT_OK(store_.WriteVersion("foo"));
    EXPECT_THAT(store_.ReadVersion("foo"), IsOkAndHolds(kTestVersion));
    EXPECT_TRUE(store_.IsCompatible("foo"));
}

TEST_F(SnapshotStoreTest, ReadVersionToleratesTrailingWhitespace) {
    WriteFile(store_.Dir("foo") / "version.txt", "42\n");
    EXPECT_THAT(store_.ReadVersion("foo"), IsOkAndHolds(42));
}

TEST_F(SnapshotStoreTest, ReadVersionReportsUnparsableFile) {
    WriteFile(store_.Dir("foo") / "version.txt", "not-a-number");
    EXPECT_THAT(store_.ReadVersion("foo"), StatusIs(absl::StatusCode::kDataLoss));
    EXPECT_FALSE(store_.IsCompatible("foo"));
}

TEST_F(SnapshotStoreTest, IncompatibleWhenBaseOrGfxstreamVersionDiffers) {
    WriteFile(store_.Dir("base") / "version.txt", std::to_string(kTestVersion + 1));
    EXPECT_FALSE(store_.IsCompatible("base"));

    WriteFile(store_.Dir("gpu") / "version.txt",
              std::to_string(
                      MakeSnapshotVersion(kTestGfxstreamVersion, SnapshotGpuDevice::kRutabaga)));
    EXPECT_FALSE(store_.IsCompatible("gpu"));

    WriteFile(store_.Dir("gfx") / "version.txt",
              std::to_string(MakeSnapshotVersion(kTestGfxstreamVersion - 1,
                                                 SnapshotGpuDevice::kGfxstream)));
    EXPECT_FALSE(store_.IsCompatible("gfx"));
    EXPECT_EQ(store_.Version(), kTestVersion);
}

TEST_F(SnapshotStoreTest, RemoveDeletesWholeSnapshotTreeAndOnlyThat) {
    ASSERT_OK(store_.WriteVersion("foo"));
    ASSERT_OK(store_.WriteVersion("bar"));
    WriteFile(store_.Dir("foo") / "renderer" / "gfxstream" / "blob", "x");

    ASSERT_OK(store_.Remove("foo"));
    EXPECT_FALSE(android::base::file::exists(store_.Dir("foo")));
    EXPECT_FALSE(store_.Exists("foo"));
    EXPECT_TRUE(store_.Exists("bar"));
    EXPECT_TRUE(store_.IsCompatible("bar"));
    EXPECT_TRUE(android::base::file::is_dir(store_.Root()));
}

TEST_F(SnapshotStoreTest, RemoveIsIdempotent) {
    EXPECT_OK(store_.Remove("missing"));
    ASSERT_OK(store_.WriteVersion("foo"));
    EXPECT_OK(store_.Remove("foo"));
    EXPECT_OK(store_.Remove("foo"));
}

TEST_F(SnapshotStoreTest, RemoveOfDotDoesNotDeleteTheSnapshotsRoot) {
    ASSERT_OK(store_.WriteVersion("keep"));
    EXPECT_THAT(store_.Remove("."), StatusIs(absl::StatusCode::kInvalidArgument));
    EXPECT_THAT(store_.Remove(".."), StatusIs(absl::StatusCode::kInvalidArgument));
    EXPECT_TRUE(store_.IsCompatible("keep"));
    EXPECT_TRUE(android::base::file::is_dir(store_.Root()));
}

TEST_F(SnapshotStoreTest, InvalidNamesAreRejectedBeforeTouchingTheFileSystem) {
    for (const char* name : {"", ".", "..", "../escape", "a/b", "a\\b", "a:b", "a*b", "a?b",
                             "a\"b", "a<b", "a>b", "a|b"}) {
        SCOPED_TRACE(name);
        EXPECT_FALSE(store_.Exists(name));
        EXPECT_THAT(store_.ReadVersion(name), StatusIs(absl::StatusCode::kInvalidArgument));
        EXPECT_FALSE(store_.IsCompatible(name));
        EXPECT_THAT(store_.Prepare(name), StatusIs(absl::StatusCode::kInvalidArgument));
        EXPECT_THAT(store_.WriteVersion(name), StatusIs(absl::StatusCode::kInvalidArgument));
        EXPECT_THAT(store_.Remove(name), StatusIs(absl::StatusCode::kInvalidArgument));
    }
    // Nothing escaped the root: the parent of <tmp>/snapshots has only the
    // temp dir itself, and the root was never created.
    EXPECT_FALSE(android::base::file::exists(store_.Root()));
    EXPECT_FALSE(android::base::file::exists(temp_dir_.Path() / "escape"));
}

TEST_F(SnapshotStoreTest, RemoveIncompatibleSnapshotsDeletesIncompatibleAndKeepsCompatible) {
    // Legacy QEMU-now style snapshot directories (no version.txt).
    WriteFile(store_.Dir("default_boot") / "screenshot.png", "png");
    WriteFile(store_.Dir("default_boot") / "hardware.ini", "ini");
    WriteFile(store_.Dir("default_boot") / "ram.bin", "ram");
    WriteFile(store_.Dir("default_boot") / "textures.bin", "tex");
    WriteFile(store_.Dir("default_boot") / "snapshot.pb", "pb");
    WriteFile(store_.Dir("default_boot") / "compatible.pb", "compat");
    WriteFile(store_.Dir("snap_2026-11-19_23-08-03") / "ram.bin", "ram");
    constexpr std::string_view kUnicodeLegacyName = "测试_🚀_é_legacy";
    WriteFile(store_.Dir(kUnicodeLegacyName) / "ram.bin", "ram");
    // A directory named version.txt is not a regular version file.
    ASSERT_OK(
            android::base::file::mkdir_recursive(store_.Dir("dir_version") / "version.txt", 0755));

    // Incompatible QEMU-next snapshot directories (older version, mismatched GPU device, and
    // unparsable version.txt).
    WriteFile(store_.Dir("older_next") / "version.txt", "1");
    WriteFile(store_.Dir("older_next") / "renderer" / "gfxstream" / "gfxstream_renderer.bin", "r");
    WriteFile(store_.Dir("wrong_gpu_next") / "version.txt",
              std::to_string(
                      MakeSnapshotVersion(kTestGfxstreamVersion, SnapshotGpuDevice::kRutabaga)));
    WriteFile(store_.Dir("corrupt_next") / "version.txt", "not-a-number");

    // Compatible QEMU-next snapshot directories (current version, ASCII and non-ASCII).
    ASSERT_OK(store_.WriteVersion("current_next"));
    WriteFile(store_.Dir("current_next") / "renderer" / "gfxstream" / "gfxstream_renderer.bin",
              "r");
    constexpr std::string_view kUnicodeKeepName = "测试_🚀_é_keep";
    ASSERT_OK(store_.WriteVersion(kUnicodeKeepName));

    // Non-directory entry under snapshots/ must be preserved.
    const std::filesystem::path stray_file = store_.Root() / "keep_file.txt";
    WriteFile(stray_file, "keep");

    // A symlink to an external directory without version.txt must never be followed or deleted.
    const std::filesystem::path outside_dir = temp_dir_.Path() / "outside_dir";
    WriteFile(outside_dir / "important.txt", "do not delete");
    const std::filesystem::path dir_symlink = store_.Root() / "symlink_snap";
    std::error_code symlink_ec;
    std::filesystem::create_directory_symlink(outside_dir, dir_symlink, symlink_ec);

    ASSERT_OK(store_.RemoveIncompatibleSnapshots());

    EXPECT_FALSE(android::base::file::exists(store_.Dir("default_boot")));
    EXPECT_FALSE(android::base::file::exists(store_.Dir("snap_2026-11-19_23-08-03")));
    EXPECT_FALSE(android::base::file::exists(store_.Dir(kUnicodeLegacyName)));
    EXPECT_FALSE(android::base::file::exists(store_.Dir("dir_version")));
    EXPECT_FALSE(android::base::file::exists(store_.Dir("older_next")));
    EXPECT_FALSE(android::base::file::exists(store_.Dir("wrong_gpu_next")));
    EXPECT_FALSE(android::base::file::exists(store_.Dir("corrupt_next")));

    EXPECT_TRUE(store_.IsCompatible("current_next"));
    EXPECT_TRUE(android::base::file::is_file(store_.Dir("current_next") / "renderer" / "gfxstream" /
                                             "gfxstream_renderer.bin"));
    EXPECT_TRUE(store_.IsCompatible(kUnicodeKeepName));
    EXPECT_TRUE(android::base::file::is_file(stray_file));
    EXPECT_TRUE(android::base::file::is_dir(store_.Root()));
    if (!symlink_ec) {
        EXPECT_TRUE(android::base::file::is_link(dir_symlink));
        EXPECT_TRUE(android::base::file::is_file(outside_dir / "important.txt"));
    }
}

TEST_F(SnapshotStoreTest, RemoveIncompatibleSnapshotsIsNoOpWhenAvdPathEmptyOrMissing) {
    // Missing <avd>/snapshots directory is a clean no-op.
    ASSERT_FALSE(android::base::file::exists(store_.Root()));
    EXPECT_OK(store_.RemoveIncompatibleSnapshots());
    EXPECT_FALSE(android::base::file::exists(store_.Root()));

    // Empty AVD content path must not scan or delete ./snapshots in the current working directory.
    const std::filesystem::path cwd_dir = temp_dir_.Path() / "cwd_guard";
    const std::filesystem::path cwd_legacy_ram =
            cwd_dir / "snapshots" / "legacy_in_cwd" / "ram.bin";
    WriteFile(cwd_legacy_ram, "ram");

    std::error_code ec;
    const std::filesystem::path original_cwd = std::filesystem::current_path(ec);
    ASSERT_FALSE(ec);
    std::filesystem::current_path(cwd_dir, ec);
    ASSERT_FALSE(ec);
    const absl::Cleanup restore_cwd = [&original_cwd] {
        std::error_code restore_ec;
        std::filesystem::current_path(original_cwd, restore_ec);
    };

    FileSnapshotStore empty_store(std::filesystem::path{}, kTestVersion);
    EXPECT_OK(empty_store.RemoveIncompatibleSnapshots());
    EXPECT_TRUE(android::base::file::is_file(cwd_legacy_ram));
}

TEST_F(SnapshotStoreTest, RemoveIncompatibleSnapshotsReturnsErrorWhenSnapshotsRootIsFile) {
    WriteFile(store_.Root(), "not a directory");
    EXPECT_THAT(store_.RemoveIncompatibleSnapshots(), StatusIs(absl::StatusCode::kInternal));
    EXPECT_TRUE(android::base::file::is_file(store_.Root()));
}

TEST_F(SnapshotStoreTest, RemoveIncompatibleSnapshotsContinuesPastRemovalError) {
    const std::filesystem::path probe_dir = temp_dir_.Path() / "perm_probe";
    const std::filesystem::path probe_file = probe_dir / "file.txt";
    WriteFile(probe_file, "probe");
    const absl::Cleanup restore_probe = [&probe_dir] {
        android::base::file::chmod(probe_dir, 0755).IgnoreError();
    };
    ASSERT_OK(android::base::file::chmod(probe_dir, 0555));
    if (android::base::file::rm(probe_file).ok()) {
        GTEST_SKIP() << "Filesystem allows deleting files inside a read-only directory";
    }

    const std::filesystem::path locked_first = store_.Dir("a_locked");
    const std::filesystem::path removable_middle = store_.Dir("b_removable");
    const std::filesystem::path locked_last = store_.Dir("c_locked");
    WriteFile(locked_first / "ram.bin", "ram");
    WriteFile(removable_middle / "ram.bin", "ram");
    WriteFile(locked_last / "ram.bin", "ram");

    const absl::Cleanup restore_locked = [&locked_first, &locked_last] {
        android::base::file::chmod(locked_first, 0755).IgnoreError();
        android::base::file::chmod(locked_last, 0755).IgnoreError();
    };
    ASSERT_OK(android::base::file::chmod(locked_first, 0555));
    ASSERT_OK(android::base::file::chmod(locked_last, 0555));

    EXPECT_THAT(store_.RemoveIncompatibleSnapshots(),
                StatusIs(absl::StatusCode::kInternal,
                         AllOf(HasSubstr("a_locked"), HasSubstr("c_locked"))));
    EXPECT_TRUE(android::base::file::exists(locked_first));
    EXPECT_FALSE(android::base::file::exists(removable_middle));
    EXPECT_TRUE(android::base::file::exists(locked_last));
}

}  // namespace
}  // namespace goldfish::snapshot
