// Copyright 2014 The Android Open Source Project
//
// This software is licensed under the terms of the GNU General Public
// License version 2, as published by the Free Software Foundation, and
// may be copied, distributed, and modified under those terms.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License for more details.

#include "disk_drive.h"

#include <gtest/gtest.h>
#include <unistd.h>

#include <filesystem>
#include <fstream>
#include <memory>

#include "absl/cleanup/cleanup.h"
#include "absl/status/status_matchers.h"
#include "absl/strings/str_cat.h"
#include "gmock/gmock.h"

#include "android/base/testing/test_system.h"
#include "android/cpu/cpu_accelerator.h"
#include "android/goldfish/hardware_config.h"
#include "android/status/status_matcher_macros.h"
#include "cpu_device.h"
#include "fake_emulator.h"
#include "goldfish/file/file.h"
#include "goldfish/fsimage/qcow2.h"

using ::absl_testing::IsOk;
using ::absl_testing::IsOkAndHolds;
using ::absl_testing::StatusIs;

namespace android::goldfish::test {

namespace {

std::unique_ptr<CpuDevice> CreateTestCpuDevice(CpuAccelerator accel, Avd::CpuArchitecture arch) {
    const auto initial_accel = GetCurrentCpuAccelerator();
    absl::Cleanup cleanup = [initial_accel] {
        CpuDevice::forceHostArch_TestOnly(Avd::CpuArchitecture::kUnknown);
        ResetCurrentCpuAccelerator(initial_accel);
    };

    HardwareConfig hw{};
    hw.hw_cpu_ncore = 4;
    FakeEmulator emu;
    EXPECT_CALL(emu.mock_avd(), Hw()).WillRepeatedly(testing::ReturnRef(hw));
    EXPECT_CALL(emu.mock_avd(), ApiLevel()).WillRepeatedly(testing::Return(36));
    EXPECT_CALL(emu.mock_avd(), Arch()).WillRepeatedly(testing::Return(arch));
    CpuDevice::forceHostArch_TestOnly(arch);
    SetCurrentCpuAcceleratorForTesting(accel,
                                       AndroidCpuAcceleration::ANDROID_CPU_ACCELERATION_READY, "");

    auto cpu_device = std::make_unique<CpuDevice>();
    EXPECT_OK(cpu_device->initialize(emu.config()));
    return cpu_device;
}

}  // namespace

TEST(NullDrive, Basic_x86) {
    FakeEmulator emu;
    EXPECT_CALL(emu.mock_avd(), Arch())
            .Times(1)
            .WillRepeatedly(testing::Return(Avd::CpuArchitecture::kX86));

    NullDrive dev("cache", "04.0");
    EXPECT_OK(dev.initialize(emu.config()));
    EXPECT_THAT(dev.getQemuParameters(emu.config()),
                testing::ElementsAre(
                        testing::Eq("-device"), testing::Eq("virtio-blk-pci,addr=04.0,drive=cache"),
                        testing::Eq("-blockdev"),
                        testing::Eq("driver=null-co,node-name=cache,read-only=on,read-zeroes=on")));
}

TEST(NullDrive, Basic_arm64) {
    FakeEmulator emu;
    EXPECT_CALL(emu.mock_avd(), Arch())
            .Times(1)
            .WillRepeatedly(testing::Return(Avd::CpuArchitecture::kArm));

    NullDrive dev("cache", "04.0");
    EXPECT_OK(dev.initialize(emu.config()));
    EXPECT_THAT(dev.getQemuParameters(emu.config()),
                testing::ElementsAre(
                        testing::Eq("-device"), testing::Eq("virtio-blk-device,drive=cache"),
                        testing::Eq("-blockdev"),
                        testing::Eq("driver=null-co,node-name=cache,read-only=on,read-zeroes=on")));
}

TEST(NullDrive, ExplicitVirtioMmioBus_arm64) {
    FakeEmulator emu;
    EXPECT_CALL(emu.mock_avd(), Arch())
            .Times(1)
            .WillRepeatedly(testing::Return(Avd::CpuArchitecture::kArm));

    NullDrive dev("cache", "virtio-mmio-bus.26");
    EXPECT_OK(dev.initialize(emu.config()));
    EXPECT_THAT(
            dev.getQemuParameters(emu.config()),
            testing::ElementsAre(
                    testing::Eq("-device"),
                    testing::Eq("virtio-blk-device,bus=virtio-mmio-bus.26,drive=cache"),
                    testing::Eq("-blockdev"),
                    testing::Eq("driver=null-co,node-name=cache,read-only=on,read-zeroes=on")));
}

TEST(RoDrive, Basic_x86) {
    base::TestSystem sys("");
    auto launcher_path = sys.GetTempRoot()->Path();
    auto image_file = launcher_path / "disk-image";

    std::ofstream{image_file};

    FakeEmulator emu;
    EXPECT_CALL(emu.mock_avd(), Arch())
            .Times(1)
            .WillRepeatedly(testing::Return(Avd::CpuArchitecture::kX86));

    auto cpu_device =
            CreateTestCpuDevice(CpuAccelerator::CPU_ACCELERATOR_HVF, Avd::CpuArchitecture::kX86);
    RoDrive dev("system", "03.0", image_file, *cpu_device);
    EXPECT_OK(dev.initialize(emu.config()));
    EXPECT_THAT(
            dev.getQemuParameters(emu.config()),
            testing::ElementsAre(
                    testing::Eq("-device"), testing::Eq("virtio-blk-pci,addr=03.0,drive=system"),
                    testing::Eq("-blockdev"),
                    testing::Eq(absl::StrCat("driver=raw,node-name=system,read-only=on,"
                                             "file.driver=file,file.filename=",
                                             image_file.string(), ",file.locking=off"))));
}

TEST(RoDrive, Basic_arm64) {
    base::TestSystem sys("");
    auto launcher_path = sys.GetTempRoot()->Path();
    auto image_file = launcher_path / "disk-image";

    // TODO(whollins): clean-up created files and directories.
    std::ofstream{image_file};

    FakeEmulator emu;
    EXPECT_CALL(emu.mock_avd(), Arch())
            .Times(1)
            .WillRepeatedly(testing::Return(Avd::CpuArchitecture::kArm));

    auto cpu_device =
            CreateTestCpuDevice(CpuAccelerator::CPU_ACCELERATOR_HVF, Avd::CpuArchitecture::kArm);
    RoDrive dev("system", "03.0", image_file, *cpu_device);
    EXPECT_OK(dev.initialize(emu.config()));
    EXPECT_THAT(dev.getQemuParameters(emu.config()),
                testing::ElementsAre(
                        testing::Eq("-device"), testing::Eq("virtio-blk-device,drive=system"),
                        testing::Eq("-blockdev"),
                        testing::Eq(absl::StrCat("driver=raw,node-name=system,read-only=on,"
                                                 "file.driver=file,file.filename=",
                                                 image_file.string(), ",file.locking=off"))));
}

TEST(RoDrive, MissingImage) {
    base::TestSystem sys("");
    auto launcher_path = sys.GetTempRoot()->Path();
    auto image_file = launcher_path / "disk-image-not-found";

    FakeEmulator emu;

    auto cpu_device =
            CreateTestCpuDevice(CpuAccelerator::CPU_ACCELERATOR_HVF, Avd::CpuArchitecture::kX86);
    RoDrive dev("system", "03.0", image_file, *cpu_device);
    EXPECT_THAT(dev.initialize(emu.config()), StatusIs(absl::StatusCode::kInvalidArgument));
}

TEST(RoDrive, EscapesCommasInImagePath) {
    base::TestSystem sys("");
    auto image_dir = sys.GetTempRoot()->Path() / "dir,with,comma";
    ASSERT_OK(base::file::mkdir_recursive(image_dir, 0755));
    auto image_file = image_dir / "disk,image.img";
    ASSERT_OK(base::file::touch(image_file));

    FakeEmulator emu;
    EXPECT_CALL(emu.mock_avd(), Arch()).WillRepeatedly(testing::Return(Avd::CpuArchitecture::kX86));

    auto cpu_device =
            CreateTestCpuDevice(CpuAccelerator::CPU_ACCELERATOR_HVF, Avd::CpuArchitecture::kX86);
    RoDrive dev("system", "03.0", image_file, *cpu_device);
    EXPECT_OK(dev.initialize(emu.config()));
    EXPECT_THAT(
            dev.getQemuParameters(emu.config()),
            testing::ElementsAre(
                    testing::Eq("-device"), testing::Eq("virtio-blk-pci,addr=03.0,drive=system"),
                    testing::Eq("-blockdev"),
                    testing::Eq(absl::StrCat("driver=raw,node-name=system,read-only=on,"
                                             "file.driver=file,file.filename=",
                                             Device::EscapeQemuOptionValue(image_file.string()),
                                             ",file.locking=off"))));
}

TEST(WritableImgDrive, Basic_x86) {
    base::TestSystem sys("");
    auto launcher_path = sys.GetTempRoot()->Path();
    auto userData = launcher_path / "userdata.img";
    auto qcow2Image = launcher_path / "userdata.img.qcow2";
    std::ofstream(userData).close();
    ASSERT_OK(::goldfish::fsimage::CreateQcow2Overlay(qcow2Image, userData));

    FakeEmulator emu;
    EXPECT_CALL(emu.mock_avd(), Arch()).WillRepeatedly(testing::Return(Avd::CpuArchitecture::kX86));

    auto cpu_device =
            CreateTestCpuDevice(CpuAccelerator::CPU_ACCELERATOR_HVF, Avd::CpuArchitecture::kX86);
    WritableImgDrive dev("userdata", "04.0", userData, qcow2Image, *cpu_device);
    EXPECT_OK(dev.initialize(emu.config()));
    EXPECT_THAT(
            dev.getQemuParameters(emu.config()),
            testing::ElementsAre(
                    "-device", "virtio-blk-pci,addr=04.0,drive=userdata,write-cache=on",
                    "-blockdev",
                    absl::StrCat("driver=qcow2,node-name=userdata,file.driver=file,file.filename=",
                                 qcow2Image.string(),
                                 ",overlap-check=none,cache.direct=off,cache.no-flush=on")));
}

TEST(WritableImgDrive, Basic_arm) {
    base::TestSystem sys("");
    auto launcher_path = sys.GetTempRoot()->Path();
    auto userData = launcher_path / "userdata.img";
    auto qcow2Image = launcher_path / "userdata.img.qcow2";
    std::ofstream(userData).close();
    ASSERT_OK(::goldfish::fsimage::CreateQcow2Overlay(qcow2Image, userData));

    FakeEmulator emu;
    EXPECT_CALL(emu.mock_avd(), Arch()).WillRepeatedly(testing::Return(Avd::CpuArchitecture::kArm));

    auto cpu_device =
            CreateTestCpuDevice(CpuAccelerator::CPU_ACCELERATOR_HVF, Avd::CpuArchitecture::kArm);
    WritableImgDrive dev("userdata", "04.0", userData, qcow2Image, *cpu_device);
    EXPECT_OK(dev.initialize(emu.config()));
    EXPECT_THAT(
            dev.getQemuParameters(emu.config()),
            testing::ElementsAre(
                    "-device", "virtio-blk-device,drive=userdata,write-cache=on", "-blockdev",
                    absl::StrCat("driver=qcow2,node-name=userdata,file.driver=file,file.filename=",
                                 qcow2Image.string(),
                                 ",overlap-check=none,cache.direct=off,cache.no-flush=on")));
}

TEST(WritableImgDrive, CreatesQcow2OverlayWhenMissing) {
    base::TestSystem sys("");
    auto launcher_path = sys.GetTempRoot()->Path();
    auto userData = launcher_path / "userdata.img";
    auto qcow2Image = launcher_path / "userdata.img.qcow2";
    std::ofstream(userData).close();

    auto cpu_device =
            CreateTestCpuDevice(CpuAccelerator::CPU_ACCELERATOR_HVF, Avd::CpuArchitecture::kX86);
    FakeEmulator emu;
    WritableImgDrive dev("userdata", "04.0", userData, qcow2Image, *cpu_device);
    EXPECT_OK(dev.initialize(emu.config()));
    EXPECT_TRUE(::goldfish::fsimage::IsValidQcow2Image(qcow2Image));
    EXPECT_THAT(::goldfish::fsimage::ReadQcow2BackingPath(qcow2Image),
                IsOkAndHolds(std::filesystem::path("userdata.img")));
}

TEST(WritableImgDrive, RecreatesQcow2OverlayWhenInvalid) {
    base::TestSystem sys("");
    auto launcher_path = sys.GetTempRoot()->Path();
    auto userData = launcher_path / "userdata.img";
    auto qcow2Image = launcher_path / "userdata.img.qcow2";
    std::ofstream(userData).close();
    std::ofstream(qcow2Image).close();

    auto cpu_device =
            CreateTestCpuDevice(CpuAccelerator::CPU_ACCELERATOR_HVF, Avd::CpuArchitecture::kX86);
    FakeEmulator emu;
    WritableImgDrive dev("userdata", "04.0", userData, qcow2Image, *cpu_device);
    EXPECT_OK(dev.initialize(emu.config()));
    EXPECT_TRUE(::goldfish::fsimage::IsValidQcow2Image(qcow2Image));
    EXPECT_THAT(::goldfish::fsimage::ReadQcow2BackingPath(qcow2Image),
                IsOkAndHolds(std::filesystem::path("userdata.img")));
}

TEST(WritableImgDrive, UsesExistingValidQcow2WhenBackingImageMissing) {
    base::TestSystem sys("");
    auto launcher_path = sys.GetTempRoot()->Path();
    auto otherBacking = launcher_path / "other.img";
    auto userData = launcher_path / "userdata.img";
    auto qcow2Image = launcher_path / "userdata.img.qcow2";
    std::ofstream(otherBacking).close();
    ASSERT_OK(::goldfish::fsimage::CreateQcow2Overlay(qcow2Image, otherBacking));

    auto cpu_device =
            CreateTestCpuDevice(CpuAccelerator::CPU_ACCELERATOR_HVF, Avd::CpuArchitecture::kX86);
    FakeEmulator emu;
    WritableImgDrive dev("userdata", "04.0", userData, qcow2Image, *cpu_device);
    EXPECT_OK(dev.initialize(emu.config()));
    EXPECT_FALSE(base::file::exists(userData));
    EXPECT_THAT(::goldfish::fsimage::ReadQcow2BackingPath(qcow2Image),
                IsOkAndHolds(std::filesystem::path("other.img")));
}

TEST(WritableImgDrive, EscapesCommasInQcow2ImagePath) {
    base::TestSystem sys("");
    auto image_dir = sys.GetTempRoot()->Path() / "dir,with,comma";
    ASSERT_OK(base::file::mkdir_recursive(image_dir, 0755));
    auto userData = image_dir / "userdata,base.img";
    auto qcow2Image = image_dir / "userdata,overlay.img.qcow2";
    ASSERT_OK(base::file::touch(userData));
    ASSERT_OK(::goldfish::fsimage::CreateQcow2Overlay(qcow2Image, userData));

    FakeEmulator emu;
    EXPECT_CALL(emu.mock_avd(), Arch()).WillRepeatedly(testing::Return(Avd::CpuArchitecture::kX86));

    auto cpu_device =
            CreateTestCpuDevice(CpuAccelerator::CPU_ACCELERATOR_HVF, Avd::CpuArchitecture::kX86);
    WritableImgDrive dev("userdata", "04.0", userData, qcow2Image, *cpu_device);
    EXPECT_OK(dev.initialize(emu.config()));
    EXPECT_THAT(
            dev.getQemuParameters(emu.config()),
            testing::ElementsAre(
                    "-device", "virtio-blk-pci,addr=04.0,drive=userdata,write-cache=on",
                    "-blockdev",
                    absl::StrCat("driver=qcow2,node-name=userdata,file.driver=file,file.filename=",
                                 Device::EscapeQemuOptionValue(qcow2Image.string()),
                                 ",overlap-check=none,cache.direct=off,cache.no-flush=on")));
}

TEST(BlankWritableDrive, Basic_x86) {
    base::TestSystem sys("");
    auto launcher_path = sys.GetTempRoot()->Path();
    auto userData = launcher_path / "userdata.img";
    auto qcow2Image = launcher_path / "userdata.img.qcow2";
    std::ofstream(userData).close();
    ASSERT_OK(::goldfish::fsimage::CreateQcow2Overlay(qcow2Image, userData));

    FakeEmulator emu;
    EXPECT_CALL(emu.mock_avd(), Arch()).WillRepeatedly(testing::Return(Avd::CpuArchitecture::kX86));

    auto cpu_device =
            CreateTestCpuDevice(CpuAccelerator::CPU_ACCELERATOR_HVF, Avd::CpuArchitecture::kX86);
    BlankWritableDrive dev("userdata", "04.0", userData, qcow2Image, 1024, *cpu_device);
    EXPECT_OK(dev.initialize(emu.config()));
    EXPECT_THAT(
            dev.getQemuParameters(emu.config()),
            testing::ElementsAre(
                    "-device", "virtio-blk-pci,addr=04.0,drive=userdata,write-cache=on",
                    "-blockdev",
                    absl::StrCat("driver=qcow2,node-name=userdata,file.driver=file,file.filename=",
                                 qcow2Image.string(),
                                 ",overlap-check=none,cache.direct=off,cache.no-flush=on")));
}

TEST(BlankWritableDrive, Basic_arm) {
    base::TestSystem sys("");
    auto launcher_path = sys.GetTempRoot()->Path();
    auto userData = launcher_path / "userdata.img";
    auto qcow2Image = launcher_path / "userdata.img.qcow2";
    std::ofstream(userData).close();
    ASSERT_OK(::goldfish::fsimage::CreateQcow2Overlay(qcow2Image, userData));

    FakeEmulator emu;
    EXPECT_CALL(emu.mock_avd(), Arch()).WillRepeatedly(testing::Return(Avd::CpuArchitecture::kArm));

    auto cpu_device =
            CreateTestCpuDevice(CpuAccelerator::CPU_ACCELERATOR_HVF, Avd::CpuArchitecture::kArm);
    BlankWritableDrive dev("userdata", "04.0", userData, qcow2Image, 1024, *cpu_device);
    EXPECT_OK(dev.initialize(emu.config()));
    EXPECT_THAT(
            dev.getQemuParameters(emu.config()),
            testing::ElementsAre(
                    "-device", "virtio-blk-device,drive=userdata,write-cache=on", "-blockdev",
                    absl::StrCat("driver=qcow2,node-name=userdata,file.driver=file,file.filename=",
                                 qcow2Image.string(),
                                 ",overlap-check=none,cache.direct=off,cache.no-flush=on")));
}

TEST(BlankWritableDrive, UsesExistingValidQcow2WhenBackingImageMissing) {
    base::TestSystem sys("");
    auto launcher_path = sys.GetTempRoot()->Path();
    auto otherBacking = launcher_path / "other.img";
    auto userData = launcher_path / "userdata.img";
    auto qcow2Image = launcher_path / "userdata.img.qcow2";
    std::ofstream(otherBacking).close();
    ASSERT_OK(::goldfish::fsimage::CreateQcow2Overlay(qcow2Image, otherBacking));

    auto cpu_device =
            CreateTestCpuDevice(CpuAccelerator::CPU_ACCELERATOR_HVF, Avd::CpuArchitecture::kX86);
    FakeEmulator emu;
    BlankWritableDrive dev("userdata", "04.0", userData, qcow2Image, 1024, *cpu_device);
    EXPECT_OK(dev.initialize(emu.config()));
    EXPECT_FALSE(base::file::exists(userData));
    EXPECT_THAT(::goldfish::fsimage::ReadQcow2BackingPath(qcow2Image),
                IsOkAndHolds(std::filesystem::path("other.img")));
}

TEST(BlankWritableDrive, RecreatesQcow2WhenInvalidAndBackingImageExists) {
    base::TestSystem sys("");
    auto launcher_path = sys.GetTempRoot()->Path();
    auto userData = launcher_path / "userdata.img";
    auto qcow2Image = launcher_path / "userdata.img.qcow2";
    std::ofstream(userData).close();
    std::ofstream(qcow2Image).close();

    auto cpu_device =
            CreateTestCpuDevice(CpuAccelerator::CPU_ACCELERATOR_HVF, Avd::CpuArchitecture::kX86);
    FakeEmulator emu;
    BlankWritableDrive dev("userdata", "04.0", userData, qcow2Image, 1024, *cpu_device);
    EXPECT_OK(dev.initialize(emu.config()));
    EXPECT_TRUE(::goldfish::fsimage::IsValidQcow2Image(qcow2Image));
    EXPECT_THAT(::goldfish::fsimage::ReadQcow2BackingPath(qcow2Image),
                IsOkAndHolds(std::filesystem::path("userdata.img")));
}

TEST(BlankWritableDrive, CreatesBackingAndQcow2ImagesWhenBothMissing) {
    base::TestSystem sys("");
    auto launcher_path = sys.GetTempRoot()->Path();
    auto userData = launcher_path / "userdata.img";
    auto qcow2Image = launcher_path / "userdata.img.qcow2";

    auto cpu_device =
            CreateTestCpuDevice(CpuAccelerator::CPU_ACCELERATOR_HVF, Avd::CpuArchitecture::kX86);
    FakeEmulator emu;
    BlankWritableDrive dev("userdata", "04.0", userData, qcow2Image, 8 * 1024 * 1024, *cpu_device);
    EXPECT_OK(dev.initialize(emu.config()));
    EXPECT_TRUE(base::file::exists(userData));
    EXPECT_TRUE(::goldfish::fsimage::IsValidQcow2Image(qcow2Image));
    EXPECT_THAT(::goldfish::fsimage::ReadQcow2BackingPath(qcow2Image),
                IsOkAndHolds(std::filesystem::path("userdata.img")));
}

TEST(WritableDirectoryDrive, Basic_x86) {
    base::TestSystem sys("");
    auto launcher_path = sys.GetTempRoot()->Path();
    auto userData = launcher_path / "userdata.img";
    auto qcow2Image = launcher_path / "userdata.img.qcow2";
    auto srcDir = launcher_path / "data";
    std::ofstream(userData).close();
    ASSERT_OK(::goldfish::fsimage::CreateQcow2Overlay(qcow2Image, userData));

    FakeEmulator emu;
    EXPECT_CALL(emu.mock_avd(), Arch()).WillRepeatedly(testing::Return(Avd::CpuArchitecture::kX86));

    auto cpu_device =
            CreateTestCpuDevice(CpuAccelerator::CPU_ACCELERATOR_HVF, Avd::CpuArchitecture::kX86);
    WritableDirectoryDrive dev("userdata", "04.0", userData, qcow2Image, srcDir, 1024, *cpu_device);
    EXPECT_OK(dev.initialize(emu.config()));
    EXPECT_THAT(
            dev.getQemuParameters(emu.config()),
            testing::ElementsAre(
                    "-device", "virtio-blk-pci,addr=04.0,drive=userdata,write-cache=on",
                    "-blockdev",
                    absl::StrCat("driver=qcow2,node-name=userdata,file.driver=file,file.filename=",
                                 qcow2Image.string(),
                                 ",overlap-check=none,cache.direct=off,cache.no-flush=on")));
}

TEST(WritableDirectoryDrive, Basic_arm) {
    base::TestSystem sys("");
    auto launcher_path = sys.GetTempRoot()->Path();
    auto userData = launcher_path / "userdata.img";
    auto qcow2Image = launcher_path / "userdata.img.qcow2";
    auto srcDir = launcher_path / "data";
    std::ofstream(userData).close();
    ASSERT_OK(::goldfish::fsimage::CreateQcow2Overlay(qcow2Image, userData));

    FakeEmulator emu;
    EXPECT_CALL(emu.mock_avd(), Arch()).WillRepeatedly(testing::Return(Avd::CpuArchitecture::kArm));

    auto cpu_device =
            CreateTestCpuDevice(CpuAccelerator::CPU_ACCELERATOR_HVF, Avd::CpuArchitecture::kArm);
    WritableDirectoryDrive dev("userdata", "04.0", userData, qcow2Image, srcDir, 1024, *cpu_device);
    EXPECT_OK(dev.initialize(emu.config()));
    EXPECT_THAT(
            dev.getQemuParameters(emu.config()),
            testing::ElementsAre(
                    "-device", "virtio-blk-device,drive=userdata,write-cache=on", "-blockdev",
                    absl::StrCat("driver=qcow2,node-name=userdata,file.driver=file,file.filename=",
                                 qcow2Image.string(),
                                 ",overlap-check=none,cache.direct=off,cache.no-flush=on")));
}

TEST(WritableDirectoryDrive, UsesExistingValidQcow2WhenBackingImageMissing) {
    base::TestSystem sys("");
    auto launcher_path = sys.GetTempRoot()->Path();
    auto otherBacking = launcher_path / "other.img";
    auto userData = launcher_path / "userdata.img";
    auto qcow2Image = launcher_path / "userdata.img.qcow2";
    auto srcDir = launcher_path / "data";
    std::ofstream(otherBacking).close();
    ASSERT_OK(::goldfish::fsimage::CreateQcow2Overlay(qcow2Image, otherBacking));

    auto cpu_device =
            CreateTestCpuDevice(CpuAccelerator::CPU_ACCELERATOR_HVF, Avd::CpuArchitecture::kX86);
    FakeEmulator emu;
    WritableDirectoryDrive dev("userdata", "04.0", userData, qcow2Image, srcDir, 1024, *cpu_device);
    EXPECT_OK(dev.initialize(emu.config()));
    EXPECT_FALSE(base::file::exists(userData));
    EXPECT_THAT(::goldfish::fsimage::ReadQcow2BackingPath(qcow2Image),
                IsOkAndHolds(std::filesystem::path("other.img")));
}

TEST(WritableDirectoryDrive, RecreatesQcow2WhenInvalidAndBackingImageExists) {
    base::TestSystem sys("");
    auto launcher_path = sys.GetTempRoot()->Path();
    auto userData = launcher_path / "userdata.img";
    auto qcow2Image = launcher_path / "userdata.img.qcow2";
    auto srcDir = launcher_path / "data";
    std::ofstream(userData).close();
    std::ofstream(qcow2Image).close();

    auto cpu_device =
            CreateTestCpuDevice(CpuAccelerator::CPU_ACCELERATOR_HVF, Avd::CpuArchitecture::kX86);
    FakeEmulator emu;
    WritableDirectoryDrive dev("userdata", "04.0", userData, qcow2Image, srcDir, 1024, *cpu_device);
    EXPECT_OK(dev.initialize(emu.config()));
    EXPECT_TRUE(::goldfish::fsimage::IsValidQcow2Image(qcow2Image));
    EXPECT_THAT(::goldfish::fsimage::ReadQcow2BackingPath(qcow2Image),
                IsOkAndHolds(std::filesystem::path("userdata.img")));
}

TEST(WritableDirectoryDrive, CreatesBackingAndQcow2ImagesWhenBothMissing) {
    base::TestSystem sys("");
    auto launcher_path = sys.GetTempRoot()->Path();
    auto userData = launcher_path / "userdata.img";
    auto qcow2Image = launcher_path / "userdata.img.qcow2";
    auto srcDir = launcher_path / "data";
    ASSERT_OK(base::file::mkdir_recursive(srcDir, 0755));

    auto cpu_device =
            CreateTestCpuDevice(CpuAccelerator::CPU_ACCELERATOR_HVF, Avd::CpuArchitecture::kX86);
    FakeEmulator emu;
    WritableDirectoryDrive dev("userdata", "04.0", userData, qcow2Image, srcDir, 8 * 1024 * 1024,
                               *cpu_device);
    EXPECT_OK(dev.initialize(emu.config()));
    EXPECT_TRUE(base::file::exists(userData));
    EXPECT_TRUE(::goldfish::fsimage::IsValidQcow2Image(qcow2Image));
    EXPECT_THAT(::goldfish::fsimage::ReadQcow2BackingPath(qcow2Image),
                IsOkAndHolds(std::filesystem::path("userdata.img")));
}

TEST(DiskDriveIothreadTest, AttachesDiskIothreadOnlyWhenAcceleratorIsKvm) {
    const auto initial_accel = GetCurrentCpuAccelerator();
    absl::Cleanup cleanup = [initial_accel] {
        CpuDevice::forceHostArch_TestOnly(Avd::CpuArchitecture::kUnknown);
        ResetCurrentCpuAccelerator(initial_accel);
    };

    base::TestSystem sys("");
    auto launcher_path = sys.GetTempRoot()->Path();
    auto ro_image = launcher_path / "system.img";
    auto user_data = launcher_path / "userdata.img";
    auto qcow2_image = launcher_path / "userdata.img.qcow2";
    ASSERT_OK(base::file::touch(ro_image));
    ASSERT_OK(base::file::touch(user_data));
    ASSERT_OK(::goldfish::fsimage::CreateQcow2Overlay(qcow2_image, user_data));

    HardwareConfig hw{};
    hw.hw_cpu_ncore = 4;
    FakeEmulator emu;
    EXPECT_CALL(emu.mock_avd(), Hw()).WillRepeatedly(testing::ReturnRef(hw));
    EXPECT_CALL(emu.mock_avd(), ApiLevel()).WillRepeatedly(testing::Return(36));
    EXPECT_CALL(emu.mock_avd(), Arch()).WillRepeatedly(testing::Return(Avd::CpuArchitecture::kX86));
    CpuDevice::forceHostArch_TestOnly(Avd::CpuArchitecture::kX86);
    SetCurrentCpuAcceleratorForTesting(CpuAccelerator::CPU_ACCELERATOR_KVM,
                                       AndroidCpuAcceleration::ANDROID_CPU_ACCELERATION_READY, "");

    CpuDevice kvm_cpu;
    ASSERT_OK(kvm_cpu.initialize(emu.config()));
    ASSERT_EQ(kvm_cpu.accelerator(), "kvm");
    EXPECT_TRUE(ShouldUseDiskIothread(kvm_cpu));

    RoDrive ro_kvm("system", "03.0", ro_image, kvm_cpu);
    ASSERT_OK(ro_kvm.initialize(emu.config()));
    EXPECT_THAT(ro_kvm.getQemuParameters(emu.config()),
                testing::ElementsAre("-device",
                                     "virtio-blk-pci,addr=03.0,drive=system,iothread=disk-iothread",
                                     "-blockdev", testing::_));

    WritableImgDrive rw_kvm("userdata", "05.0", user_data, qcow2_image, kvm_cpu);
    ASSERT_OK(rw_kvm.initialize(emu.config()));
    EXPECT_THAT(rw_kvm.getQemuParameters(emu.config()),
                testing::ElementsAre("-device",
                                     "virtio-blk-pci,addr=05.0,drive=userdata,write-cache=on,"
                                     "iothread=disk-iothread",
                                     "-blockdev", testing::_));

    SetCurrentCpuAcceleratorForTesting(CpuAccelerator::CPU_ACCELERATOR_WHPX,
                                       AndroidCpuAcceleration::ANDROID_CPU_ACCELERATION_READY, "");
    CpuDevice whpx_cpu;
    ASSERT_OK(whpx_cpu.initialize(emu.config()));
    ASSERT_EQ(whpx_cpu.accelerator(), "whpx");
    EXPECT_FALSE(ShouldUseDiskIothread(whpx_cpu));

    RoDrive ro_whpx("system", "03.0", ro_image, whpx_cpu);
    ASSERT_OK(ro_whpx.initialize(emu.config()));
    EXPECT_THAT(ro_whpx.getQemuParameters(emu.config()),
                testing::ElementsAre("-device", "virtio-blk-pci,addr=03.0,drive=system",
                                     "-blockdev", testing::_));

    WritableImgDrive rw_whpx("userdata", "05.0", user_data, qcow2_image, whpx_cpu);
    ASSERT_OK(rw_whpx.initialize(emu.config()));
    EXPECT_THAT(rw_whpx.getQemuParameters(emu.config()),
                testing::ElementsAre("-device",
                                     "virtio-blk-pci,addr=05.0,drive=userdata,write-cache=on",
                                     "-blockdev", testing::_));

    // ARM64 virtio-blk-device (virtio-mmio): attaches disk-iothread on KVM, omits on HVF.
    EXPECT_CALL(emu.mock_avd(), Arch()).WillRepeatedly(testing::Return(Avd::CpuArchitecture::kArm));
    CpuDevice::forceHostArch_TestOnly(Avd::CpuArchitecture::kArm);
    SetCurrentCpuAcceleratorForTesting(CpuAccelerator::CPU_ACCELERATOR_KVM,
                                       AndroidCpuAcceleration::ANDROID_CPU_ACCELERATION_READY, "");
    CpuDevice arm_kvm_cpu;
    ASSERT_OK(arm_kvm_cpu.initialize(emu.config()));
    EXPECT_TRUE(ShouldUseDiskIothread(arm_kvm_cpu));
    RoDrive ro_arm_kvm("system", "03.0", ro_image, arm_kvm_cpu);
    ASSERT_OK(ro_arm_kvm.initialize(emu.config()));
    EXPECT_THAT(
            ro_arm_kvm.getQemuParameters(emu.config()),
            testing::ElementsAre("-device", "virtio-blk-device,drive=system,iothread=disk-iothread",
                                 "-blockdev", testing::_));

    SetCurrentCpuAcceleratorForTesting(CpuAccelerator::CPU_ACCELERATOR_HVF,
                                       AndroidCpuAcceleration::ANDROID_CPU_ACCELERATION_READY, "");
    CpuDevice arm_hvf_cpu;
    ASSERT_OK(arm_hvf_cpu.initialize(emu.config()));
    EXPECT_FALSE(ShouldUseDiskIothread(arm_hvf_cpu));
    RoDrive ro_arm_hvf("system", "03.0", ro_image, arm_hvf_cpu);
    ASSERT_OK(ro_arm_hvf.initialize(emu.config()));
    EXPECT_THAT(ro_arm_hvf.getQemuParameters(emu.config()),
                testing::ElementsAre("-device", "virtio-blk-device,drive=system", "-blockdev",
                                     testing::_));
}

}  // namespace android::goldfish::test
