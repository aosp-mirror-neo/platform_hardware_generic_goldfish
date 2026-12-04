#include "configure_drives.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <ios>
#include <span>
#include <string>
#include <system_error>
#include <typeinfo>
#include <utility>
#include <vector>

#include "absl/cleanup/cleanup.h"
#include "absl/status/status.h"
#include "absl/status/status_matchers.h"
#include "absl/strings/str_cat.h"

#include "android/base/system.h"
#include "android/base/testing/test_system.h"
#include "android/cpu/cpu_accelerator.h"
#include "android/goldfish/hardware_config.h"
#include "cpu_device.h"
#include "device.h"
#include "disk_drive.h"
#include "fake_emulator.h"
#include "goldfish/adb/adbkey.h"
#include "goldfish/adb/testing/adbkey_test_support.h"
#include "goldfish/file/file.h"
#include "goldfish/fsimage/exfat.h"
#include "goldfish/fsimage/ext4.h"
#include "goldfish/fsimage/qcow2.h"
#include "goldfish/storage/storage_capacity.h"
#include "mock_avd.h"

namespace android::goldfish {

namespace {

using ::absl_testing::IsOk;
using ::absl_testing::StatusIs;
using base::operator""_B;
using base::operator""_GiB;
using base::operator""_MiB;
using ::testing::_;
using ::testing::IsFalse;
using ::testing::IsTrue;
using ::testing::Return;
using ::testing::ReturnRef;

class MockDeviceContainer {
  public:
    MOCK_METHOD(const Avd&, avd, (), (const));
    MOCK_METHOD(const AndroidOptions&, opts, (), (const));

    MOCK_METHOD(void, addDiskIothread, ());
    MOCK_METHOD(void, addNullDrive, (std::string_view id, std::string_view pci_address));
    MOCK_METHOD(void, addRoDrive,
                (std::string_view id, std::string_view pci_address, const fs::path& image_path));
    MOCK_METHOD(void, addWritableImgDrive,
                (std::string_view id, std::string_view pci_address, const fs::path& backing_image,
                 const fs::path& qcow2_image));
    MOCK_METHOD(void, addBlankWritableDrive,
                (std::string_view id, std::string_view pci_address, const fs::path& backing_image,
                 const fs::path& qcow2_image));
    MOCK_METHOD(void, addWritableDirectoryDrive,
                (std::string_view id, std::string_view pci_address, const fs::path& backing_image,
                 const fs::path& qcow2_image, const fs::path& src_directory));

    void addDevice(std::unique_ptr<Device> device) {
        const Device& d = *device;
        if (typeid(d) == typeid(DiskIothreadDevice)) {
            addDiskIothread();
        } else {
            ADD_FAILURE() << "Unknown device type for " << d.id();
        }
    }

    void addDevice(std::unique_ptr<PciDevice> disk) {
        const PciDevice& d = *disk;
        if (typeid(d) == typeid(NullDrive)) {
            const auto& null_drive = static_cast<const NullDrive&>(d);
            addNullDrive(null_drive.id(), null_drive.addr());
        } else if (typeid(d) == typeid(RoDrive)) {
            const auto& ro = static_cast<const RoDrive&>(d);
            addRoDrive(ro.id(), ro.addr(), ro.image_path());
        } else if (typeid(d) == typeid(WritableImgDrive)) {
            const auto& rw = static_cast<const WritableImgDrive&>(d);
            addWritableImgDrive(rw.id(), rw.addr(), rw.backing_image(), rw.qcow2_image());
        } else if (typeid(d) == typeid(BlankWritableDrive)) {
            const auto& blank = static_cast<const BlankWritableDrive&>(d);
            addBlankWritableDrive(blank.id(), blank.addr(), blank.backing_image(),
                                  blank.qcow2_image());
        } else if (typeid(d) == typeid(WritableDirectoryDrive)) {
            const auto& dir = static_cast<const WritableDirectoryDrive&>(d);
            addWritableDirectoryDrive(dir.id(), dir.addr(), dir.backing_image(), dir.qcow2_image(),
                                      dir.src_directory());
        } else {
            ADD_FAILURE() << "Unknown disk drive type for " << d.id();
        }
    }
};

class ConfigureDrivesTest : public ::testing::Test {
  protected:
    void SetUp() override {
        launcher_path_ = sys_.GetTempRoot()->Path();
        user_dir_ = launcher_path_ / "user";
        system_dir_ = launcher_path_ / "system";
        base::file::mkdir(user_dir_, 0755).IgnoreError();
        base::file::mkdir(system_dir_, 0755).IgnoreError();
        base::file::mkdir(system_dir_ / "data", 0755).IgnoreError();
        base::file::touch(system_dir_ / "data" / "empty_data_disk").IgnoreError();

        sys_.EnvSet("ANDROID_EMULATOR_HOME", launcher_path_.string());

        system_image_paths_.system_image = system_dir_ / "system.img";
        system_image_paths_.vendor_image = system_dir_ / "vendor.img";
        system_image_paths_.encryption_key_image = system_dir_ / "encryption_key.img";
        system_image_paths_.data_dir = system_dir_ / "data";

        InitTestCpuDevice();
    }

    void InitTestCpuDevice(CpuAccelerator accel = CpuAccelerator::CPU_ACCELERATOR_KVM,
                           Avd::CpuArchitecture arch = Avd::CpuArchitecture::kX86) {
        const auto initial_accel = GetCurrentCpuAccelerator();
        absl::Cleanup cleanup = [initial_accel] {
            CpuDevice::forceHostArch_TestOnly(Avd::CpuArchitecture::kUnknown);
            ResetCurrentCpuAccelerator(initial_accel);
        };

        HardwareConfig hw{};
        hw.hw_cpu_ncore = 4;
        FakeEmulator cpu_emu;
        EXPECT_CALL(cpu_emu.mock_avd(), Hw()).WillRepeatedly(ReturnRef(hw));
        EXPECT_CALL(cpu_emu.mock_avd(), ApiLevel()).WillRepeatedly(Return(36));
        EXPECT_CALL(cpu_emu.mock_avd(), Arch()).WillRepeatedly(Return(arch));
        CpuDevice::forceHostArch_TestOnly(arch);
        SetCurrentCpuAcceleratorForTesting(
                accel, AndroidCpuAcceleration::ANDROID_CPU_ACCELERATION_READY, "");

        cpu_device_ = std::make_unique<CpuDevice>();
        ASSERT_THAT(cpu_device_->initialize(cpu_emu.config()), IsOk());
    }

    void ConfigureMockAvd(MockAvd& mock_avd) {
        EXPECT_CALL(mock_avd, Hw()).WillRepeatedly(ReturnRef(hw_));
        EXPECT_CALL(mock_avd, GetSystemImagePaths()).WillRepeatedly(ReturnRef(system_image_paths_));
        EXPECT_CALL(mock_avd, GetContentPath()).WillRepeatedly(Return(user_dir_));
    }

    void CreateValidUserdataImg(const fs::path& path, base::StorageCapacity size) {
        ASSERT_THAT(::goldfish::fsimage::CreateEmptyExt4Image(path, 8_MiB, "data"), IsOk());
        if (size != 8_MiB) {
            std::error_code ec;
            fs::resize_file(path, size.Bytes(), ec);
            ASSERT_FALSE(ec) << ec.message();
        }
    }

    void WriteInvalidImagePrefix(const fs::path& path, std::span<const uint8_t> prefix,
                                 base::StorageCapacity total_size) {
        ASSERT_THAT(base::file::touch(path), IsOk());
        std::error_code ec;
        fs::resize_file(path, total_size.Bytes(), ec);
        ASSERT_FALSE(ec) << ec.message();
        if (!prefix.empty()) {
            std::fstream stream(path,
                                std::ios_base::in | std::ios_base::out | std::ios_base::binary);
            ASSERT_TRUE(stream.good());
            stream.write(reinterpret_cast<const char*>(prefix.data()),
                         static_cast<std::streamsize>(prefix.size()));
            ASSERT_TRUE(stream.good());
        }
    }

    base::TestSystem sys_{""};
    fs::path launcher_path_;
    fs::path user_dir_;
    fs::path system_dir_;
    HardwareConfig hw_;
    SystemImagePaths system_image_paths_;
    std::unique_ptr<CpuDevice> cpu_device_;
};

}  // namespace

TEST_F(ConfigureDrivesTest, AddDrives) {
    FakeEmulator emu;
    ConfigureMockAvd(emu.mock_avd());

    MockDeviceContainer mock_container;
    EXPECT_CALL(mock_container, addDiskIothread()).Times(1);
    // x86 with the SD card disabled must not get a placeholder sdcard drive: the guest would see
    // it as a broken SD card (b/593248618).
    EXPECT_CALL(mock_container, addNullDrive("sdcard", _)).Times(0);
    EXPECT_CALL(mock_container,
                addWritableImgDrive("encrypt", "06.0", system_dir_ / "encryption_key.img",
                                    user_dir_ / "encryptionkey.img.qcow2"))
            .Times(1);
    EXPECT_CALL(mock_container, addRoDrive("system", "03.0", system_dir_ / "system.img")).Times(1);
    EXPECT_CALL(mock_container,
                addBlankWritableDrive("userdata", "05.0", user_dir_ / "userdata.img",
                                      user_dir_ / "userdata.img.qcow2"))
            .Times(1);
    EXPECT_CALL(mock_container, addRoDrive("vendor", "07.0", system_dir_ / "vendor.img")).Times(1);
    EXPECT_CALL(mock_container, addNullDrive("cache", "04.0")).Times(1);
    EXPECT_FALSE(hw_.hw_sdCard);
    ASSERT_THAT(addDrives(emu.config(), *cpu_device_, mock_container), IsOk());
}

TEST_F(ConfigureDrivesTest, AddDrivesArmOmitsNullSdcardAndPinsVirtioMmioBusesWhenDisabled) {
    FakeEmulator emu;
    ConfigureMockAvd(emu.mock_avd());
    EXPECT_CALL(emu.mock_avd(), Arch()).WillRepeatedly(Return(Avd::CpuArchitecture::kArm));
    EXPECT_CALL(emu.mock_avd(), ApiLevel()).WillRepeatedly(Return(36));

    MockDeviceContainer mock_container;
    EXPECT_CALL(mock_container, addDiskIothread()).Times(1);
    EXPECT_CALL(mock_container, addNullDrive("sdcard", _)).Times(0);
    EXPECT_CALL(mock_container,
                addWritableImgDrive("encrypt", "virtio-mmio-bus.30",
                                    system_dir_ / "encryption_key.img",
                                    user_dir_ / "encryptionkey.img.qcow2"))
            .Times(1);
    EXPECT_CALL(mock_container,
                addRoDrive("system", "virtio-mmio-bus.29", system_dir_ / "system.img"))
            .Times(1);
    EXPECT_CALL(mock_container,
                addBlankWritableDrive("userdata", "virtio-mmio-bus.28", user_dir_ / "userdata.img",
                                      user_dir_ / "userdata.img.qcow2"))
            .Times(1);
    EXPECT_CALL(mock_container,
                addRoDrive("vendor", "virtio-mmio-bus.27", system_dir_ / "vendor.img"))
            .Times(1);
    EXPECT_CALL(mock_container, addNullDrive("cache", "virtio-mmio-bus.26")).Times(1);
    EXPECT_FALSE(hw_.hw_sdCard);
    ASSERT_THAT(addDrives(emu.config(), *cpu_device_, mock_container), IsOk());
}

TEST_F(ConfigureDrivesTest, AddDrivesArmWithSdcardPinsVirtioMmioBuses) {
    FakeEmulator emu;
    ConfigureMockAvd(emu.mock_avd());
    EXPECT_CALL(emu.mock_avd(), Arch()).WillRepeatedly(Return(Avd::CpuArchitecture::kArm));
    EXPECT_CALL(emu.mock_avd(), ApiLevel()).WillRepeatedly(Return(36));
    hw_.hw_sdCard = true;
    hw_.sdcard_size = 64_MiB;

    const fs::path sdcard_emu_path = user_dir_ / "sdcard.emu.img";
    MockDeviceContainer mock_container;
    EXPECT_CALL(mock_container, addDiskIothread()).Times(1);
    EXPECT_CALL(mock_container,
                addWritableImgDrive("sdcard", "virtio-mmio-bus.31", sdcard_emu_path,
                                    user_dir_ / "sdcard.emu.img.qcow2"))
            .Times(1);
    EXPECT_CALL(mock_container,
                addWritableImgDrive("encrypt", "virtio-mmio-bus.30",
                                    system_dir_ / "encryption_key.img",
                                    user_dir_ / "encryptionkey.img.qcow2"))
            .Times(1);
    EXPECT_CALL(mock_container,
                addRoDrive("system", "virtio-mmio-bus.29", system_dir_ / "system.img"))
            .Times(1);
    EXPECT_CALL(mock_container,
                addBlankWritableDrive("userdata", "virtio-mmio-bus.28", user_dir_ / "userdata.img",
                                      user_dir_ / "userdata.img.qcow2"))
            .Times(1);
    EXPECT_CALL(mock_container,
                addRoDrive("vendor", "virtio-mmio-bus.27", system_dir_ / "vendor.img"))
            .Times(1);
    EXPECT_CALL(mock_container, addNullDrive("cache", "virtio-mmio-bus.26")).Times(1);
    ASSERT_THAT(addDrives(emu.config(), *cpu_device_, mock_container), IsOk());
}

TEST_F(ConfigureDrivesTest, AddDrivesWritableSystem) {
    AndroidOptions opts{.writable_system = true};
    FakeEmulator emu(std::move(opts));
    ConfigureMockAvd(emu.mock_avd());

    MockDeviceContainer mock_container;
    EXPECT_CALL(mock_container, addDiskIothread()).Times(1);
    EXPECT_CALL(mock_container,
                addWritableImgDrive("encrypt", "06.0", system_dir_ / "encryption_key.img",
                                    user_dir_ / "encryptionkey.img.qcow2"))
            .Times(1);
    EXPECT_CALL(mock_container, addWritableImgDrive("system", "03.0", system_dir_ / "system.img",
                                                    user_dir_ / "system.img.qcow2"))
            .Times(1);
    EXPECT_CALL(mock_container,
                addBlankWritableDrive("userdata", "05.0", user_dir_ / "userdata.img",
                                      user_dir_ / "userdata.img.qcow2"))
            .Times(1);
    EXPECT_CALL(mock_container, addWritableImgDrive("vendor", "07.0", system_dir_ / "vendor.img",
                                                    user_dir_ / "vendor.img.qcow2"))
            .Times(1);
    EXPECT_CALL(mock_container, addNullDrive("cache", "04.0")).Times(1);
    EXPECT_FALSE(hw_.hw_sdCard);
    ASSERT_THAT(addDrives(emu.config(), *cpu_device_, mock_container), IsOk());
}

TEST_F(ConfigureDrivesTest, AddDrivesExistingUserdataWithMatchingSize) {
    FakeEmulator emu;
    ConfigureMockAvd(emu.mock_avd());

    const fs::path userdata_path = user_dir_ / "userdata.img";
    CreateValidUserdataImg(userdata_path, 6_GiB);

    MockDeviceContainer mock_container;
    EXPECT_CALL(mock_container, addDiskIothread()).Times(1);
    EXPECT_CALL(mock_container,
                addWritableImgDrive("encrypt", "06.0", system_dir_ / "encryption_key.img",
                                    user_dir_ / "encryptionkey.img.qcow2"))
            .Times(1);
    EXPECT_CALL(mock_container, addRoDrive("system", "03.0", system_dir_ / "system.img")).Times(1);
    EXPECT_CALL(mock_container, addWritableImgDrive("userdata", "05.0", userdata_path,
                                                    user_dir_ / "userdata.img.qcow2"))
            .Times(1);
    EXPECT_CALL(mock_container, addRoDrive("vendor", "07.0", system_dir_ / "vendor.img")).Times(1);
    EXPECT_CALL(mock_container, addNullDrive("cache", "04.0")).Times(1);
    EXPECT_FALSE(hw_.hw_sdCard);
    ASSERT_THAT(addDrives(emu.config(), *cpu_device_, mock_container), IsOk());
    EXPECT_TRUE(base::file::exists(userdata_path));
}

TEST_F(ConfigureDrivesTest, AddDrivesExistingOldUserdataWithMatchingSize) {
    FakeEmulator emu;
    ConfigureMockAvd(emu.mock_avd());

    const fs::path userdata_path = user_dir_ / "userdata-qemu.img";
    CreateValidUserdataImg(userdata_path, 6_GiB);

    MockDeviceContainer mock_container;
    EXPECT_CALL(mock_container, addDiskIothread()).Times(1);
    EXPECT_CALL(mock_container,
                addWritableImgDrive("encrypt", "06.0", system_dir_ / "encryption_key.img",
                                    user_dir_ / "encryptionkey.img.qcow2"))
            .Times(1);
    EXPECT_CALL(mock_container, addRoDrive("system", "03.0", system_dir_ / "system.img")).Times(1);
    EXPECT_CALL(mock_container, addWritableImgDrive("userdata", "05.0", userdata_path,
                                                    user_dir_ / "userdata-qemu.img.qcow2"))
            .Times(1);
    EXPECT_CALL(mock_container, addRoDrive("vendor", "07.0", system_dir_ / "vendor.img")).Times(1);
    EXPECT_CALL(mock_container, addNullDrive("cache", "04.0")).Times(1);
    EXPECT_FALSE(hw_.hw_sdCard);
    ASSERT_THAT(addDrives(emu.config(), *cpu_device_, mock_container), IsOk());
    EXPECT_TRUE(base::file::exists(userdata_path));
}

TEST_F(ConfigureDrivesTest, AddDrivesUserdataFromDirectory) {
    FakeEmulator emu;
    hw_.hw_sensor_hinge = true;
    hw_.hw_device_name = "pixel_9_pro_fold";
    ConfigureMockAvd(emu.mock_avd());

    base::file::mkdir_recursive(system_dir_ / "data" / "misc" / "pixel_9_pro_fold", 0755)
            .IgnoreError();

    MockDeviceContainer mock_container;
    EXPECT_CALL(mock_container, addDiskIothread()).Times(1);
    EXPECT_CALL(mock_container,
                addWritableImgDrive("encrypt", "06.0", system_dir_ / "encryption_key.img",
                                    user_dir_ / "encryptionkey.img.qcow2"))
            .Times(1);
    EXPECT_CALL(mock_container, addRoDrive("system", "03.0", system_dir_ / "system.img")).Times(1);
    EXPECT_CALL(mock_container,
                addWritableDirectoryDrive("userdata", "05.0", user_dir_ / "userdata.img",
                                          user_dir_ / "userdata.img.qcow2", user_dir_ / "data"))
            .Times(1);
    EXPECT_CALL(mock_container, addRoDrive("vendor", "07.0", system_dir_ / "vendor.img")).Times(1);
    EXPECT_CALL(mock_container, addNullDrive("cache", "04.0")).Times(1);
    EXPECT_FALSE(hw_.hw_sdCard);
    ASSERT_THAT(addDrives(emu.config(), *cpu_device_, mock_container), IsOk());
}

TEST_F(ConfigureDrivesTest, AddDrivesUserdataFromLegacyDataDirInjectsAdbKey) {
    base::file::rm(system_dir_ / "data" / "empty_data_disk").IgnoreError();
    ASSERT_THAT(base::file::mkdir_recursive(system_dir_ / "data" / "app", 0755), IsOk());
    ASSERT_THAT(base::file::touch(system_dir_ / "data" / "app" / "preinstalled.apk"), IsOk());

    const fs::path android_user_dir = launcher_path_ / ".android";
    ASSERT_THAT(base::file::mkdir_recursive(android_user_dir, 0750), IsOk());
    const fs::path privkey_path = android_user_dir / "adbkey";
    ASSERT_TRUE(::goldfish::adb::testing::GenerateTestAdbPrivateKey(privkey_path));

    std::string expected_pubkey;
    ASSERT_TRUE(::goldfish::adb::PubkeyFromPrivkey(privkey_path, &expected_pubkey));

    FakeEmulator emu;
    emu.user_paths().user_directory = android_user_dir;
    ConfigureMockAvd(emu.mock_avd());
    EXPECT_CALL(emu.mock_avd(), ApiLevel()).WillRepeatedly(Return(30));

    MockDeviceContainer mock_container;
    EXPECT_CALL(mock_container, addDiskIothread()).Times(1);
    EXPECT_CALL(mock_container,
                addWritableImgDrive("encrypt", "06.0", system_dir_ / "encryption_key.img",
                                    user_dir_ / "encryptionkey.img.qcow2"))
            .Times(1);
    EXPECT_CALL(mock_container, addRoDrive("system", "03.0", system_dir_ / "system.img")).Times(1);
    EXPECT_CALL(mock_container,
                addWritableDirectoryDrive("userdata", "05.0", user_dir_ / "userdata.img",
                                          user_dir_ / "userdata.img.qcow2", user_dir_ / "data"))
            .Times(1);
    EXPECT_CALL(mock_container, addRoDrive("vendor", "07.0", system_dir_ / "vendor.img")).Times(1);
    EXPECT_CALL(mock_container, addNullDrive("cache", "04.0")).Times(1);

    ASSERT_THAT(addDrives(emu.config(), *cpu_device_, mock_container), IsOk());
    EXPECT_TRUE(base::file::exists(user_dir_ / "data" / "app" / "preinstalled.apk"));
    EXPECT_THAT(base::file::read_whole_file(user_dir_ / "data" / "misc" / "adb" / "adb_keys",
                                            /*binary=*/false),
                ::absl_testing::IsOkAndHolds(absl::StrCat(expected_pubkey, "\n")));
}

TEST_F(ConfigureDrivesTest, AddDrivesSdCardCreatesEmuImageWhenMissing) {
    FakeEmulator emu;
    hw_.hw_sdCard = true;
    hw_.sdcard_size = 64_MiB;
    ConfigureMockAvd(emu.mock_avd());

    const fs::path sdcard_emu_path = user_dir_ / "sdcard.emu.img";

    MockDeviceContainer mock_container;
    EXPECT_CALL(mock_container, addDiskIothread()).Times(1);
    EXPECT_CALL(mock_container, addWritableImgDrive("sdcard", "08.0", sdcard_emu_path,
                                                    user_dir_ / "sdcard.emu.img.qcow2"))
            .Times(1);
    EXPECT_CALL(mock_container,
                addWritableImgDrive("encrypt", "06.0", system_dir_ / "encryption_key.img",
                                    user_dir_ / "encryptionkey.img.qcow2"))
            .Times(1);
    EXPECT_CALL(mock_container, addRoDrive("system", "03.0", system_dir_ / "system.img")).Times(1);
    EXPECT_CALL(mock_container,
                addBlankWritableDrive("userdata", "05.0", user_dir_ / "userdata.img",
                                      user_dir_ / "userdata.img.qcow2"))
            .Times(1);
    EXPECT_CALL(mock_container, addRoDrive("vendor", "07.0", system_dir_ / "vendor.img")).Times(1);
    EXPECT_CALL(mock_container, addNullDrive("cache", "04.0")).Times(1);

    ASSERT_THAT(addDrives(emu.config(), *cpu_device_, mock_container), IsOk());
    EXPECT_TRUE(base::file::is_file(sdcard_emu_path));
    EXPECT_EQ(std::filesystem::file_size(sdcard_emu_path), (64_MiB).Bytes());
    EXPECT_TRUE(::goldfish::fsimage::IsExFatFileImage(sdcard_emu_path));
}

TEST_F(ConfigureDrivesTest, AddDrivesSdCardUsesExistingEmuImage) {
    FakeEmulator emu;
    hw_.hw_sdCard = true;
    ConfigureMockAvd(emu.mock_avd());

    const fs::path sdcard_emu_path = user_dir_ / "sdcard.emu.img";
    base::file::touch(sdcard_emu_path).IgnoreError();
    std::filesystem::resize_file(sdcard_emu_path, 1024);

    MockDeviceContainer mock_container;
    EXPECT_CALL(mock_container, addDiskIothread()).Times(1);
    EXPECT_CALL(mock_container, addWritableImgDrive("sdcard", "08.0", sdcard_emu_path,
                                                    user_dir_ / "sdcard.emu.img.qcow2"))
            .Times(1);
    EXPECT_CALL(mock_container,
                addWritableImgDrive("encrypt", "06.0", system_dir_ / "encryption_key.img",
                                    user_dir_ / "encryptionkey.img.qcow2"))
            .Times(1);
    EXPECT_CALL(mock_container, addRoDrive("system", "03.0", system_dir_ / "system.img")).Times(1);
    EXPECT_CALL(mock_container,
                addBlankWritableDrive("userdata", "05.0", user_dir_ / "userdata.img",
                                      user_dir_ / "userdata.img.qcow2"))
            .Times(1);
    EXPECT_CALL(mock_container, addRoDrive("vendor", "07.0", system_dir_ / "vendor.img")).Times(1);
    EXPECT_CALL(mock_container, addNullDrive("cache", "04.0")).Times(1);

    ASSERT_THAT(addDrives(emu.config(), *cpu_device_, mock_container), IsOk());
    EXPECT_EQ(std::filesystem::file_size(sdcard_emu_path), 1024U);
}

TEST_F(ConfigureDrivesTest, AddDrivesSdCardPrefersExistingSdcardImgOverEmuImage) {
    FakeEmulator emu;
    hw_.hw_sdCard = true;
    ConfigureMockAvd(emu.mock_avd());

    const fs::path sdcard_path = user_dir_ / "sdcard.img";
    base::file::touch(sdcard_path).IgnoreError();

    MockDeviceContainer mock_container;
    EXPECT_CALL(mock_container, addDiskIothread()).Times(1);
    EXPECT_CALL(mock_container,
                addWritableImgDrive("sdcard", "08.0", sdcard_path, user_dir_ / "sdcard.img.qcow2"))
            .Times(1);
    EXPECT_CALL(mock_container,
                addWritableImgDrive("encrypt", "06.0", system_dir_ / "encryption_key.img",
                                    user_dir_ / "encryptionkey.img.qcow2"))
            .Times(1);
    EXPECT_CALL(mock_container, addRoDrive("system", "03.0", system_dir_ / "system.img")).Times(1);
    EXPECT_CALL(mock_container,
                addBlankWritableDrive("userdata", "05.0", user_dir_ / "userdata.img",
                                      user_dir_ / "userdata.img.qcow2"))
            .Times(1);
    EXPECT_CALL(mock_container, addRoDrive("vendor", "07.0", system_dir_ / "vendor.img")).Times(1);
    EXPECT_CALL(mock_container, addNullDrive("cache", "04.0")).Times(1);

    ASSERT_THAT(addDrives(emu.config(), *cpu_device_, mock_container), IsOk());
    EXPECT_FALSE(base::file::exists(user_dir_ / "sdcard.emu.img"));
}

TEST_F(ConfigureDrivesTest, AddDrivesSdCardExternalPath) {
    const fs::path external_sdcard_path = launcher_path_ / "external_sdcard.img";
    base::file::touch(external_sdcard_path).IgnoreError();

    FakeEmulator emu;
    hw_.hw_sdCard = true;
    hw_.sdcard_path = external_sdcard_path.string();
    ConfigureMockAvd(emu.mock_avd());

    MockDeviceContainer mock_container;
    EXPECT_CALL(mock_container, addDiskIothread()).Times(1);
    EXPECT_CALL(mock_container, addWritableImgDrive("sdcard", "08.0", external_sdcard_path,
                                                    user_dir_ / "sdcard.external.qcow2"))
            .Times(1);
    EXPECT_CALL(mock_container,
                addWritableImgDrive("encrypt", "06.0", system_dir_ / "encryption_key.img",
                                    user_dir_ / "encryptionkey.img.qcow2"))
            .Times(1);
    EXPECT_CALL(mock_container, addRoDrive("system", "03.0", system_dir_ / "system.img")).Times(1);
    EXPECT_CALL(mock_container,
                addBlankWritableDrive("userdata", "05.0", user_dir_ / "userdata.img",
                                      user_dir_ / "userdata.img.qcow2"))
            .Times(1);
    EXPECT_CALL(mock_container, addRoDrive("vendor", "07.0", system_dir_ / "vendor.img")).Times(1);
    EXPECT_CALL(mock_container, addNullDrive("cache", "04.0")).Times(1);

    ASSERT_THAT(addDrives(emu.config(), *cpu_device_, mock_container), IsOk());
}

TEST_F(ConfigureDrivesTest, AddDrivesEmptySdCardOptionKeepsConfiguredPath) {
    const fs::path external_sdcard_path = launcher_path_ / "configured_sdcard_测试_🚀_é.img";
    base::file::touch(external_sdcard_path).IgnoreError();

    // An empty `-sdcard ""` must not shadow the sdcard.path from config.ini.
    std::string empty_sdcard;
    AndroidOptions opts{.sdcard = empty_sdcard.data()};
    FakeEmulator emu(std::move(opts));
    hw_.hw_sdCard = true;
    hw_.sdcard_path = external_sdcard_path.string();
    ConfigureMockAvd(emu.mock_avd());

    MockDeviceContainer mock_container;
    EXPECT_CALL(mock_container, addDiskIothread()).Times(1);
    EXPECT_CALL(mock_container, addWritableImgDrive("sdcard", "08.0", external_sdcard_path,
                                                    user_dir_ / "sdcard.external.qcow2"))
            .Times(1);
    EXPECT_CALL(mock_container,
                addWritableImgDrive("encrypt", "06.0", system_dir_ / "encryption_key.img",
                                    user_dir_ / "encryptionkey.img.qcow2"))
            .Times(1);
    EXPECT_CALL(mock_container, addRoDrive("system", "03.0", system_dir_ / "system.img")).Times(1);
    EXPECT_CALL(mock_container,
                addBlankWritableDrive("userdata", "05.0", user_dir_ / "userdata.img",
                                      user_dir_ / "userdata.img.qcow2"))
            .Times(1);
    EXPECT_CALL(mock_container, addRoDrive("vendor", "07.0", system_dir_ / "vendor.img")).Times(1);
    EXPECT_CALL(mock_container, addNullDrive("cache", "04.0")).Times(1);

    ASSERT_THAT(addDrives(emu.config(), *cpu_device_, mock_container), IsOk());
}

TEST_F(ConfigureDrivesTest, AddDrivesSdCardExternalPathMissingReturnsNotFound) {
    FakeEmulator emu;
    hw_.hw_sdCard = true;
    hw_.sdcard_path = (launcher_path_ / "nonexistent_sdcard.img").string();
    ConfigureMockAvd(emu.mock_avd());

    MockDeviceContainer mock_container;
    EXPECT_THAT(addDrives(emu.config(), *cpu_device_, mock_container),
                StatusIs(absl::StatusCode::kNotFound));
}

TEST_F(ConfigureDrivesTest, UserdataIsNewOnFirstBoot) {
    FakeEmulator emu;
    ConfigureMockAvd(emu.mock_avd());

    EXPECT_THAT(IsUserdataNew(emu.config().avd()), IsTrue());
}

TEST_F(ConfigureDrivesTest, UserdataIsNotNewWithValidQcow2Overlay) {
    FakeEmulator emu;
    ConfigureMockAvd(emu.mock_avd());
    CreateValidUserdataImg(user_dir_ / "userdata.img", 8_MiB);
    ASSERT_THAT(::goldfish::fsimage::CreateQcow2Overlay(user_dir_ / "userdata.img.qcow2",
                                                        user_dir_ / "userdata.img"),
                IsOk());

    EXPECT_THAT(IsUserdataNew(emu.config().avd()), IsFalse());
}

// Android Studio's Wipe Data deletes the qcow2 overlay but keeps userdata.img.
TEST_F(ConfigureDrivesTest, UserdataIsNewWithoutQcow2Overlay) {
    FakeEmulator emu;
    ConfigureMockAvd(emu.mock_avd());
    CreateValidUserdataImg(user_dir_ / "userdata.img", 8_MiB);

    EXPECT_THAT(IsUserdataNew(emu.config().avd()), IsTrue());
}

// The userdata drive replaces an invalid qcow2 overlay with a new one.
TEST_F(ConfigureDrivesTest, UserdataIsNewWithInvalidQcow2Overlay) {
    FakeEmulator emu;
    ConfigureMockAvd(emu.mock_avd());
    CreateValidUserdataImg(user_dir_ / "userdata.img", 8_MiB);
    ASSERT_THAT(base::file::touch(user_dir_ / "userdata.img.qcow2"), IsOk());

    EXPECT_THAT(IsUserdataNew(emu.config().avd()), IsTrue());
}

// The qcow2 overlay of a shallow copy has the image of another AVD as its backing image.
TEST_F(ConfigureDrivesTest, UserdataIsNotNewWithValidQcow2OverlayOfAnotherImage) {
    FakeEmulator emu;
    ConfigureMockAvd(emu.mock_avd());
    ASSERT_THAT(base::file::touch(launcher_path_ / "other.img"), IsOk());
    ASSERT_THAT(::goldfish::fsimage::CreateQcow2Overlay(user_dir_ / "userdata.img.qcow2",
                                                        launcher_path_ / "other.img"),
                IsOk());

    EXPECT_THAT(IsUserdataNew(emu.config().avd()), IsFalse());
}

TEST_F(ConfigureDrivesTest, OldUserdataImageIsNotNewWithValidQcow2Overlay) {
    FakeEmulator emu;
    ConfigureMockAvd(emu.mock_avd());
    CreateValidUserdataImg(user_dir_ / "userdata-qemu.img", 8_MiB);
    ASSERT_THAT(::goldfish::fsimage::CreateQcow2Overlay(user_dir_ / "userdata-qemu.img.qcow2",
                                                        user_dir_ / "userdata-qemu.img"),
                IsOk());

    EXPECT_THAT(IsUserdataNew(emu.config().avd()), IsFalse());
}

TEST_F(ConfigureDrivesTest, AddDrivesUsesQcow2OverlaysWithoutImgPlaceholders) {
    const fs::path base_dir = launcher_path_ / "base_测试_🚀_é";
    ASSERT_THAT(base::file::mkdir_recursive(base_dir, 0755), IsOk());
    ASSERT_THAT(base::file::touch(base_dir / "userdata-qemu.img"), IsOk());
    ASSERT_THAT(base::file::touch(base_dir / "sdcard.img"), IsOk());

    ASSERT_THAT(::goldfish::fsimage::CreateQcow2Overlay(user_dir_ / "userdata-qemu.img.qcow2",
                                                        base_dir / "userdata-qemu.img"),
                IsOk());
    ASSERT_THAT(::goldfish::fsimage::CreateQcow2Overlay(user_dir_ / "sdcard.img.qcow2",
                                                        base_dir / "sdcard.img"),
                IsOk());

    FakeEmulator emu;
    hw_.hw_sdCard = true;
    // Foldable userdata initialization (API >= 34) must not run when a valid qcow2 overlay exists.
    hw_.hw_sensor_hinge = true;
    hw_.hw_device_name = "pixel_9_pro_fold";
    ASSERT_THAT(
            base::file::mkdir_recursive(system_dir_ / "data" / "misc" / "pixel_9_pro_fold", 0755),
            IsOk());
    ConfigureMockAvd(emu.mock_avd());
    EXPECT_CALL(emu.mock_avd(), ApiLevel()).WillRepeatedly(Return(35));

    EXPECT_THAT(IsUserdataNew(emu.config().avd()), IsFalse());

    MockDeviceContainer mock_container;
    EXPECT_CALL(mock_container, addDiskIothread()).Times(1);
    EXPECT_CALL(mock_container, addWritableImgDrive("sdcard", "08.0", user_dir_ / "sdcard.img",
                                                    user_dir_ / "sdcard.img.qcow2"))
            .Times(1);
    EXPECT_CALL(mock_container,
                addWritableImgDrive("encrypt", "06.0", system_dir_ / "encryption_key.img",
                                    user_dir_ / "encryptionkey.img.qcow2"))
            .Times(1);
    EXPECT_CALL(mock_container, addRoDrive("system", "03.0", system_dir_ / "system.img")).Times(1);
    EXPECT_CALL(mock_container,
                addWritableImgDrive("userdata", "05.0", user_dir_ / "userdata-qemu.img",
                                    user_dir_ / "userdata-qemu.img.qcow2"))
            .Times(1);
    EXPECT_CALL(mock_container, addRoDrive("vendor", "07.0", system_dir_ / "vendor.img")).Times(1);
    EXPECT_CALL(mock_container, addNullDrive("cache", "04.0")).Times(1);

    ASSERT_THAT(addDrives(emu.config(), *cpu_device_, mock_container), IsOk());
    EXPECT_FALSE(base::file::exists(user_dir_ / "sdcard.emu.img"));
    EXPECT_FALSE(base::file::exists(user_dir_ / "data"));
}

TEST_F(ConfigureDrivesTest, AddDrivesSdCardAndCacheUseQcow2OverlaysWithoutImgPlaceholders) {
    const fs::path base_sdcard = launcher_path_ / "base_sdcard.emu.img";
    const fs::path base_cache = launcher_path_ / "base_cache.img";
    ASSERT_THAT(base::file::touch(base_sdcard), IsOk());
    ASSERT_THAT(base::file::touch(base_cache), IsOk());
    ASSERT_THAT(::goldfish::fsimage::CreateQcow2Overlay(user_dir_ / "sdcard.emu.img.qcow2",
                                                        base_sdcard),
                IsOk());
    ASSERT_THAT(::goldfish::fsimage::CreateQcow2Overlay(user_dir_ / "cache.img.qcow2", base_cache),
                IsOk());

    FakeEmulator emu;
    hw_.hw_sdCard = true;
    ConfigureMockAvd(emu.mock_avd());
    EXPECT_CALL(emu.mock_avd(), ApiLevel()).WillRepeatedly(Return(27));

    MockDeviceContainer mock_container;
    EXPECT_CALL(mock_container, addDiskIothread()).Times(1);
    EXPECT_CALL(mock_container, addWritableImgDrive("sdcard", "08.0", user_dir_ / "sdcard.emu.img",
                                                    user_dir_ / "sdcard.emu.img.qcow2"))
            .Times(1);
    EXPECT_CALL(mock_container,
                addWritableImgDrive("encrypt", "06.0", system_dir_ / "encryption_key.img",
                                    user_dir_ / "encryptionkey.img.qcow2"))
            .Times(1);
    EXPECT_CALL(mock_container, addRoDrive("system", "03.0", system_dir_ / "system.img")).Times(1);
    EXPECT_CALL(mock_container,
                addWritableDirectoryDrive("userdata", "05.0", user_dir_ / "userdata.img",
                                          user_dir_ / "userdata.img.qcow2", user_dir_ / "data"))
            .Times(1);
    EXPECT_CALL(mock_container, addRoDrive("vendor", "07.0", system_dir_ / "vendor.img")).Times(1);
    EXPECT_CALL(mock_container, addWritableImgDrive("cache", "04.0", user_dir_ / "cache.img",
                                                    user_dir_ / "cache.img.qcow2"))
            .Times(1);

    ASSERT_THAT(addDrives(emu.config(), *cpu_device_, mock_container), IsOk());
    EXPECT_FALSE(base::file::exists(user_dir_ / "sdcard.emu.img"));
    EXPECT_TRUE(::goldfish::fsimage::IsValidQcow2Image(user_dir_ / "sdcard.emu.img.qcow2"));
}

TEST_F(ConfigureDrivesTest, AddDrivesLegacyArmOrdersSystemLastAndOmitsMissingNullDrives) {
    FakeEmulator emu;
    system_image_paths_.vendor_image.clear();
    system_image_paths_.encryption_key_image.clear();
    ConfigureMockAvd(emu.mock_avd());
    EXPECT_CALL(emu.mock_avd(), Arch()).WillRepeatedly(Return(Avd::CpuArchitecture::kArm));
    EXPECT_CALL(emu.mock_avd(), ApiLevel()).WillRepeatedly(Return(24));

    MockDeviceContainer mock_container;
    ::testing::InSequence seq;
    EXPECT_CALL(mock_container, addDiskIothread()).Times(1);
    EXPECT_CALL(mock_container,
                addWritableDirectoryDrive("userdata", "05.0", user_dir_ / "userdata.img",
                                          user_dir_ / "userdata.img.qcow2", user_dir_ / "data"))
            .Times(1);
    EXPECT_CALL(mock_container, addBlankWritableDrive("cache", "04.0", user_dir_ / "cache.img",
                                                      user_dir_ / "cache.img.qcow2"))
            .Times(1);
    EXPECT_CALL(mock_container, addRoDrive("system", "03.0", system_dir_ / "system.img")).Times(1);

    ASSERT_THAT(addDrives(emu.config(), *cpu_device_, mock_container), IsOk());
}

TEST_F(ConfigureDrivesTest, AddDrivesLegacyArmApi28OrdersVendorBeforeEncryptAndKeepsNullCache) {
    FakeEmulator emu;
    // Use multi-byte UTF-8 directory names to verify non-ASCII path handling on Windows.
    user_dir_ = launcher_path_ / "user_测试_🚀_é";
    system_dir_ = launcher_path_ / "system_测试_🚀_é";
    ASSERT_THAT(base::file::mkdir(user_dir_, 0755), IsOk());
    ASSERT_THAT(base::file::mkdir(system_dir_, 0755), IsOk());
    ASSERT_THAT(base::file::mkdir(system_dir_ / "data", 0755), IsOk());
    ASSERT_THAT(base::file::touch(system_dir_ / "data" / "empty_data_disk"), IsOk());
    system_image_paths_.system_image = system_dir_ / "system.img";
    system_image_paths_.vendor_image = system_dir_ / "vendor.img";
    system_image_paths_.encryption_key_image = system_dir_ / "encryption_key.img";
    system_image_paths_.data_dir = system_dir_ / "data";

    hw_.hw_sdCard = true;
    ConfigureMockAvd(emu.mock_avd());
    EXPECT_CALL(emu.mock_avd(), Arch()).WillRepeatedly(Return(Avd::CpuArchitecture::kArm));
    EXPECT_CALL(emu.mock_avd(), ApiLevel()).WillRepeatedly(Return(28));

    MockDeviceContainer mock_container;
    ::testing::InSequence seq;
    EXPECT_CALL(mock_container, addDiskIothread()).Times(1);
    EXPECT_CALL(mock_container, addWritableImgDrive("sdcard", "08.0", user_dir_ / "sdcard.emu.img",
                                                    user_dir_ / "sdcard.emu.img.qcow2"))
            .Times(1);
    EXPECT_CALL(mock_container, addRoDrive("vendor", "07.0", system_dir_ / "vendor.img")).Times(1);
    EXPECT_CALL(mock_container,
                addWritableImgDrive("encrypt", "06.0", system_dir_ / "encryption_key.img",
                                    user_dir_ / "encryptionkey.img.qcow2"))
            .Times(1);
    EXPECT_CALL(mock_container,
                addWritableDirectoryDrive("userdata", "05.0", user_dir_ / "userdata.img",
                                          user_dir_ / "userdata.img.qcow2", _))
            .Times(1);
    EXPECT_CALL(mock_container, addNullDrive("cache", "04.0")).Times(1);
    EXPECT_CALL(mock_container, addRoDrive("system", "03.0", system_dir_ / "system.img")).Times(1);

    ASSERT_THAT(addDrives(emu.config(), *cpu_device_, mock_container), IsOk());
}

TEST_F(ConfigureDrivesTest, AddDrivesSdCardExternalPathMissingIgnoresStaleExternalQcow2) {
    const fs::path old_external_sdcard = launcher_path_ / "old_external_sdcard.img";
    ASSERT_THAT(base::file::touch(old_external_sdcard), IsOk());
    ASSERT_THAT(::goldfish::fsimage::CreateQcow2Overlay(user_dir_ / "sdcard.external.qcow2",
                                                        old_external_sdcard),
                IsOk());

    FakeEmulator emu;
    hw_.hw_sdCard = true;
    hw_.sdcard_path = (launcher_path_ / "missing_new_sdcard.img").string();
    ConfigureMockAvd(emu.mock_avd());

    MockDeviceContainer mock_container;
    EXPECT_THAT(addDrives(emu.config(), *cpu_device_, mock_container),
                StatusIs(absl::StatusCode::kNotFound));
}

TEST_F(ConfigureDrivesTest, AddDrivesLegacyArmInitializesQcow2OnlyDrivesWithoutImgPlaceholders) {
    const fs::path base_dir = launcher_path_ / "legacy_arm_base_测试_🚀_é";
    ASSERT_THAT(base::file::mkdir_recursive(base_dir, 0755), IsOk());
    ASSERT_THAT(base::file::touch(base_dir / "userdata-qemu.img"), IsOk());
    ASSERT_THAT(base::file::touch(base_dir / "sdcard.img"), IsOk());
    ASSERT_THAT(base::file::touch(base_dir / "cache.img"), IsOk());
    ASSERT_THAT(base::file::touch(system_dir_ / "system.img"), IsOk());
    ASSERT_THAT(base::file::touch(system_dir_ / "vendor.img"), IsOk());
    ASSERT_THAT(base::file::touch(system_dir_ / "encryption_key.img"), IsOk());

    ASSERT_THAT(::goldfish::fsimage::CreateQcow2Overlay(user_dir_ / "userdata-qemu.img.qcow2",
                                                        base_dir / "userdata-qemu.img"),
                IsOk());
    ASSERT_THAT(::goldfish::fsimage::CreateQcow2Overlay(user_dir_ / "sdcard.img.qcow2",
                                                        base_dir / "sdcard.img"),
                IsOk());
    ASSERT_THAT(::goldfish::fsimage::CreateQcow2Overlay(user_dir_ / "cache.img.qcow2",
                                                        base_dir / "cache.img"),
                IsOk());

    FakeEmulator emu;
    hw_.hw_sdCard = true;
    ConfigureMockAvd(emu.mock_avd());
    EXPECT_CALL(emu.mock_avd(), Arch()).WillRepeatedly(Return(Avd::CpuArchitecture::kArm));
    EXPECT_CALL(emu.mock_avd(), ApiLevel()).WillRepeatedly(Return(27));

    const auto disks = internal::getDiskConfigs(emu.config().avd(), emu.config().opts(),
                                                emu.config().user_paths(), *cpu_device_);
    ASSERT_THAT(disks, IsOk());
    ASSERT_EQ(disks->size(), 6U);

    std::vector<std::string> all_params;
    for (const auto& disk : *disks) {
        ASSERT_THAT(disk->initialize(emu.config()), IsOk()) << "Failed initializing " << disk->id();
        const auto params = disk->getQemuParameters(emu.config());
        all_params.insert(all_params.end(), params.begin(), params.end());
    }

    EXPECT_FALSE(base::file::exists(user_dir_ / "userdata-qemu.img"));
    EXPECT_FALSE(base::file::exists(user_dir_ / "sdcard.img"));
    EXPECT_FALSE(base::file::exists(user_dir_ / "sdcard.emu.img"));
    EXPECT_FALSE(base::file::exists(user_dir_ / "cache.img"));
    EXPECT_THAT(::goldfish::fsimage::ReadQcow2BackingPath(user_dir_ / "userdata-qemu.img.qcow2"),
                ::absl_testing::IsOkAndHolds(base_dir / "userdata-qemu.img"));
    EXPECT_THAT(::goldfish::fsimage::ReadQcow2BackingPath(user_dir_ / "sdcard.img.qcow2"),
                ::absl_testing::IsOkAndHolds(base_dir / "sdcard.img"));
    EXPECT_THAT(::goldfish::fsimage::ReadQcow2BackingPath(user_dir_ / "cache.img.qcow2"),
                ::absl_testing::IsOkAndHolds(base_dir / "cache.img"));
    EXPECT_THAT(all_params, ::testing::Contains(::testing::HasSubstr(Device::EscapeQemuOptionValue(
                                    (user_dir_ / "userdata-qemu.img.qcow2").string()))));
}

TEST_F(ConfigureDrivesTest, AddDrivesReplacesInvalidQcow2OverlaysWhenImgMissing) {
    // Dangling overlay (backing file deleted) + corrupt overlay with no local .img files.
    const fs::path deleted_backing = launcher_path_ / "deleted_userdata.img";
    ASSERT_THAT(base::file::touch(deleted_backing), IsOk());
    ASSERT_THAT(::goldfish::fsimage::CreateQcow2Overlay(user_dir_ / "userdata-qemu.img.qcow2",
                                                        deleted_backing),
                IsOk());
    ASSERT_THAT(base::file::rm(deleted_backing), IsOk());
    ASSERT_THAT(base::file::touch(user_dir_ / "sdcard.img.qcow2"), IsOk());

    FakeEmulator emu;
    hw_.hw_sdCard = true;
    hw_.sdcard_size = 64_MiB;
    ConfigureMockAvd(emu.mock_avd());

    EXPECT_THAT(IsUserdataNew(emu.config().avd()), IsTrue());

    MockDeviceContainer mock_container;
    EXPECT_CALL(mock_container, addDiskIothread()).Times(1);
    EXPECT_CALL(mock_container, addWritableImgDrive("sdcard", "08.0", user_dir_ / "sdcard.emu.img",
                                                    user_dir_ / "sdcard.emu.img.qcow2"))
            .Times(1);
    EXPECT_CALL(mock_container,
                addWritableImgDrive("encrypt", "06.0", system_dir_ / "encryption_key.img",
                                    user_dir_ / "encryptionkey.img.qcow2"))
            .Times(1);
    EXPECT_CALL(mock_container, addRoDrive("system", "03.0", system_dir_ / "system.img")).Times(1);
    EXPECT_CALL(mock_container,
                addBlankWritableDrive("userdata", "05.0", user_dir_ / "userdata.img",
                                      user_dir_ / "userdata.img.qcow2"))
            .Times(1);
    EXPECT_CALL(mock_container, addRoDrive("vendor", "07.0", system_dir_ / "vendor.img")).Times(1);
    EXPECT_CALL(mock_container, addNullDrive("cache", "04.0")).Times(1);

    ASSERT_THAT(addDrives(emu.config(), *cpu_device_, mock_container), IsOk());
    EXPECT_TRUE(base::file::is_file(user_dir_ / "sdcard.emu.img"));
}

TEST_F(ConfigureDrivesTest, AddDrivesDeletesZeroFilledUserdataPlaceholderAndPopulatesFromDataDir) {
    WriteInvalidImagePrefix(user_dir_ / "userdata.img", {}, 1_MiB);
    base::file::rm(system_dir_ / "data" / "empty_data_disk").IgnoreError();
    ASSERT_THAT(base::file::mkdir_recursive(system_dir_ / "data" / "app", 0755), IsOk());
    ASSERT_THAT(base::file::touch(system_dir_ / "data" / "app" / "preinstalled.apk"), IsOk());

    const fs::path android_user_dir = launcher_path_ / ".android";
    ASSERT_THAT(base::file::mkdir_recursive(android_user_dir, 0750), IsOk());
    const fs::path privkey_path = android_user_dir / "adbkey";
    ASSERT_TRUE(::goldfish::adb::testing::GenerateTestAdbPrivateKey(privkey_path));

    std::string expected_pubkey;
    ASSERT_TRUE(::goldfish::adb::PubkeyFromPrivkey(privkey_path, &expected_pubkey));

    FakeEmulator emu;
    emu.user_paths().user_directory = android_user_dir;
    ConfigureMockAvd(emu.mock_avd());
    EXPECT_CALL(emu.mock_avd(), ApiLevel()).WillRepeatedly(Return(30));

    EXPECT_THAT(IsUserdataNew(emu.config().avd()), IsTrue());

    MockDeviceContainer mock_container;
    EXPECT_CALL(mock_container, addDiskIothread()).Times(1);
    EXPECT_CALL(mock_container,
                addWritableImgDrive("encrypt", "06.0", system_dir_ / "encryption_key.img",
                                    user_dir_ / "encryptionkey.img.qcow2"))
            .Times(1);
    EXPECT_CALL(mock_container, addRoDrive("system", "03.0", system_dir_ / "system.img")).Times(1);
    EXPECT_CALL(mock_container,
                addWritableDirectoryDrive("userdata", "05.0", user_dir_ / "userdata.img",
                                          user_dir_ / "userdata.img.qcow2", user_dir_ / "data"))
            .Times(1);
    EXPECT_CALL(mock_container, addRoDrive("vendor", "07.0", system_dir_ / "vendor.img")).Times(1);
    EXPECT_CALL(mock_container, addNullDrive("cache", "04.0")).Times(1);

    ASSERT_THAT(addDrives(emu.config(), *cpu_device_, mock_container), IsOk());
    EXPECT_FALSE(base::file::exists(user_dir_ / "userdata.img"));
    EXPECT_TRUE(base::file::exists(user_dir_ / "data" / "app" / "preinstalled.apk"));
    EXPECT_THAT(base::file::read_whole_file(user_dir_ / "data" / "misc" / "adb" / "adb_keys",
                                            /*binary=*/false),
                ::absl_testing::IsOkAndHolds(absl::StrCat(expected_pubkey, "\n")));
}

TEST_F(ConfigureDrivesTest, AddDrivesDeletesSparseUserdataWithStaleQcow2InUnicodeDir) {
    user_dir_ = launcher_path_ / "user_sparse_测试_🚀_é";
    ASSERT_THAT(base::file::mkdir_recursive(user_dir_, 0755), IsOk());

    constexpr std::array<uint8_t, 4> kAndroidSparseMagicLe = {0x3AU, 0xFFU, 0x26U, 0xEDU};
    const fs::path userdata_path = user_dir_ / "userdata.img";
    const fs::path userdata_qcow2 = user_dir_ / "userdata.img.qcow2";
    WriteInvalidImagePrefix(userdata_path, kAndroidSparseMagicLe, 1_MiB);
    ASSERT_THAT(::goldfish::fsimage::CreateQcow2Overlay(userdata_qcow2, userdata_path), IsOk());

    FakeEmulator emu;
    ConfigureMockAvd(emu.mock_avd());

    EXPECT_THAT(IsUserdataNew(emu.config().avd()), IsTrue());

    MockDeviceContainer mock_container;
    EXPECT_CALL(mock_container, addDiskIothread()).Times(1);
    EXPECT_CALL(mock_container,
                addWritableImgDrive("encrypt", "06.0", system_dir_ / "encryption_key.img",
                                    user_dir_ / "encryptionkey.img.qcow2"))
            .Times(1);
    EXPECT_CALL(mock_container, addRoDrive("system", "03.0", system_dir_ / "system.img")).Times(1);
    EXPECT_CALL(mock_container,
                addBlankWritableDrive("userdata", "05.0", userdata_path, userdata_qcow2))
            .Times(1);
    EXPECT_CALL(mock_container, addRoDrive("vendor", "07.0", system_dir_ / "vendor.img")).Times(1);
    EXPECT_CALL(mock_container, addNullDrive("cache", "04.0")).Times(1);

    ASSERT_THAT(addDrives(emu.config(), *cpu_device_, mock_container), IsOk());
    EXPECT_FALSE(base::file::exists(userdata_path));
    EXPECT_FALSE(base::file::exists(userdata_qcow2));
}

TEST_F(ConfigureDrivesTest, AddDrivesDeletesTruncatedUserdataImg) {
    const fs::path userdata_path = user_dir_ / "userdata.img";
    WriteInvalidImagePrefix(userdata_path, {}, 512_B);

    FakeEmulator emu;
    ConfigureMockAvd(emu.mock_avd());

    EXPECT_THAT(IsUserdataNew(emu.config().avd()), IsTrue());

    MockDeviceContainer mock_container;
    EXPECT_CALL(mock_container, addDiskIothread()).Times(1);
    EXPECT_CALL(mock_container,
                addWritableImgDrive("encrypt", "06.0", system_dir_ / "encryption_key.img",
                                    user_dir_ / "encryptionkey.img.qcow2"))
            .Times(1);
    EXPECT_CALL(mock_container, addRoDrive("system", "03.0", system_dir_ / "system.img")).Times(1);
    EXPECT_CALL(mock_container, addBlankWritableDrive("userdata", "05.0", userdata_path,
                                                      user_dir_ / "userdata.img.qcow2"))
            .Times(1);
    EXPECT_CALL(mock_container, addRoDrive("vendor", "07.0", system_dir_ / "vendor.img")).Times(1);
    EXPECT_CALL(mock_container, addNullDrive("cache", "04.0")).Times(1);

    ASSERT_THAT(addDrives(emu.config(), *cpu_device_, mock_container), IsOk());
    EXPECT_FALSE(base::file::exists(userdata_path));
}

TEST_F(ConfigureDrivesTest, AddDrivesDeletesInvalidOldUserdataImgWithStaleQcow2) {
    constexpr std::array<uint8_t, 4> kAndroidSparseMagicLe = {0x3AU, 0xFFU, 0x26U, 0xEDU};
    const fs::path old_userdata_path = user_dir_ / "userdata-qemu.img";
    const fs::path old_userdata_qcow2 = user_dir_ / "userdata-qemu.img.qcow2";
    WriteInvalidImagePrefix(old_userdata_path, kAndroidSparseMagicLe, 1_MiB);
    ASSERT_THAT(::goldfish::fsimage::CreateQcow2Overlay(old_userdata_qcow2, old_userdata_path),
                IsOk());

    FakeEmulator emu;
    ConfigureMockAvd(emu.mock_avd());

    EXPECT_THAT(IsUserdataNew(emu.config().avd()), IsTrue());

    MockDeviceContainer mock_container;
    EXPECT_CALL(mock_container, addDiskIothread()).Times(1);
    EXPECT_CALL(mock_container,
                addWritableImgDrive("encrypt", "06.0", system_dir_ / "encryption_key.img",
                                    user_dir_ / "encryptionkey.img.qcow2"))
            .Times(1);
    EXPECT_CALL(mock_container, addRoDrive("system", "03.0", system_dir_ / "system.img")).Times(1);
    EXPECT_CALL(mock_container,
                addBlankWritableDrive("userdata", "05.0", user_dir_ / "userdata.img",
                                      user_dir_ / "userdata.img.qcow2"))
            .Times(1);
    EXPECT_CALL(mock_container, addRoDrive("vendor", "07.0", system_dir_ / "vendor.img")).Times(1);
    EXPECT_CALL(mock_container, addNullDrive("cache", "04.0")).Times(1);

    ASSERT_THAT(addDrives(emu.config(), *cpu_device_, mock_container), IsOk());
    EXPECT_FALSE(base::file::exists(old_userdata_path));
    EXPECT_FALSE(base::file::exists(old_userdata_qcow2));
}

TEST_F(ConfigureDrivesTest, AddDrivesKeepsValidOldUserdataAndDeletesInvalidUserdataPlaceholder) {
    const fs::path old_userdata_path = user_dir_ / "userdata-qemu.img";
    const fs::path old_userdata_qcow2 = user_dir_ / "userdata-qemu.img.qcow2";
    CreateValidUserdataImg(old_userdata_path, 8_MiB);
    ASSERT_THAT(::goldfish::fsimage::CreateQcow2Overlay(old_userdata_qcow2, old_userdata_path),
                IsOk());
    WriteInvalidImagePrefix(user_dir_ / "userdata.img", {}, 1_MiB);

    FakeEmulator emu;
    ConfigureMockAvd(emu.mock_avd());

    EXPECT_THAT(IsUserdataNew(emu.config().avd()), IsFalse());

    MockDeviceContainer mock_container;
    EXPECT_CALL(mock_container, addDiskIothread()).Times(1);
    EXPECT_CALL(mock_container,
                addWritableImgDrive("encrypt", "06.0", system_dir_ / "encryption_key.img",
                                    user_dir_ / "encryptionkey.img.qcow2"))
            .Times(1);
    EXPECT_CALL(mock_container, addRoDrive("system", "03.0", system_dir_ / "system.img")).Times(1);
    EXPECT_CALL(mock_container,
                addWritableImgDrive("userdata", "05.0", old_userdata_path, old_userdata_qcow2))
            .Times(1);
    EXPECT_CALL(mock_container, addRoDrive("vendor", "07.0", system_dir_ / "vendor.img")).Times(1);
    EXPECT_CALL(mock_container, addNullDrive("cache", "04.0")).Times(1);

    ASSERT_THAT(addDrives(emu.config(), *cpu_device_, mock_container), IsOk());
    EXPECT_TRUE(base::file::exists(old_userdata_path));
    EXPECT_TRUE(base::file::exists(old_userdata_qcow2));
    EXPECT_FALSE(base::file::exists(user_dir_ / "userdata.img"));
}

TEST_F(ConfigureDrivesTest, DiskIothreadDeviceAddsObjectOnlyOnKvm) {
    FakeEmulator emu;
    ConfigureMockAvd(emu.mock_avd());

    InitTestCpuDevice(CpuAccelerator::CPU_ACCELERATOR_KVM, Avd::CpuArchitecture::kX86);
    EXPECT_THAT(DiskIothreadDevice(*cpu_device_).getQemuParameters(emu.config()),
                ::testing::ElementsAre("-object", "iothread,id=disk-iothread"));

    InitTestCpuDevice(CpuAccelerator::CPU_ACCELERATOR_WHPX, Avd::CpuArchitecture::kX86);
    EXPECT_THAT(DiskIothreadDevice(*cpu_device_).getQemuParameters(emu.config()),
                ::testing::IsEmpty());

    InitTestCpuDevice(CpuAccelerator::CPU_ACCELERATOR_HVF, Avd::CpuArchitecture::kArm);
    EXPECT_THAT(DiskIothreadDevice(*cpu_device_).getQemuParameters(emu.config()),
                ::testing::IsEmpty());
}

// Classic QEMU-now converts userdata-qemu.img in-place to a standalone QCOW2 image (no backing
// file) on API 33+ AVDs, with userdata-qemu.img.qcow2 layered on top of it.
TEST_F(ConfigureDrivesTest, AddDrivesKeepsQcow2OldUserdataAndOverlayInUnicodeDir) {
    user_dir_ = launcher_path_ / "user_qcow2_测试_🚀_é";
    ASSERT_THAT(base::file::mkdir_recursive(user_dir_, 0755), IsOk());

    const fs::path old_userdata_path = user_dir_ / "userdata-qemu.img";
    const fs::path old_userdata_qcow2 = user_dir_ / "userdata-qemu.img.qcow2";
    ASSERT_THAT(::goldfish::fsimage::CreateQcow2Overlay(old_userdata_path, 6_GiB), IsOk());
    ASSERT_THAT(::goldfish::fsimage::CreateQcow2Overlay(old_userdata_qcow2, old_userdata_path),
                IsOk());
    WriteInvalidImagePrefix(user_dir_ / "userdata.img", {}, 1_MiB);

    FakeEmulator emu;
    ConfigureMockAvd(emu.mock_avd());

    EXPECT_THAT(IsUserdataNew(emu.config().avd()), IsFalse());

    MockDeviceContainer mock_container;
    EXPECT_CALL(mock_container, addDiskIothread()).Times(1);
    EXPECT_CALL(mock_container,
                addWritableImgDrive("encrypt", "06.0", system_dir_ / "encryption_key.img",
                                    user_dir_ / "encryptionkey.img.qcow2"))
            .Times(1);
    EXPECT_CALL(mock_container, addRoDrive("system", "03.0", system_dir_ / "system.img")).Times(1);
    EXPECT_CALL(mock_container,
                addWritableImgDrive("userdata", "05.0", old_userdata_path, old_userdata_qcow2))
            .Times(1);
    EXPECT_CALL(mock_container, addRoDrive("vendor", "07.0", system_dir_ / "vendor.img")).Times(1);
    EXPECT_CALL(mock_container, addNullDrive("cache", "04.0")).Times(1);

    ASSERT_THAT(addDrives(emu.config(), *cpu_device_, mock_container), IsOk());
    EXPECT_TRUE(base::file::exists(old_userdata_path));
    EXPECT_TRUE(base::file::exists(old_userdata_qcow2));
    EXPECT_FALSE(base::file::exists(user_dir_ / "userdata.img"));
    EXPECT_THAT(::goldfish::fsimage::ReadQcow2BackingPath(old_userdata_qcow2),
                ::absl_testing::IsOkAndHolds(fs::path("userdata-qemu.img")));
}

TEST_F(ConfigureDrivesTest, AddDrivesQcow2OldUserdataWithoutOverlayRecreatesOverlay) {
    const fs::path old_userdata_path = user_dir_ / "userdata-qemu.img";
    const fs::path old_userdata_qcow2 = user_dir_ / "userdata-qemu.img.qcow2";
    ASSERT_THAT(::goldfish::fsimage::CreateQcow2Overlay(old_userdata_path, 6_GiB), IsOk());
    ASSERT_THAT(base::file::touch(system_dir_ / "system.img"), IsOk());
    ASSERT_THAT(base::file::touch(system_dir_ / "vendor.img"), IsOk());
    ASSERT_THAT(base::file::touch(system_dir_ / "encryption_key.img"), IsOk());

    FakeEmulator emu;
    ConfigureMockAvd(emu.mock_avd());

    EXPECT_THAT(IsUserdataNew(emu.config().avd()), IsTrue());

    const auto disks = internal::getDiskConfigs(emu.config().avd(), emu.config().opts(),
                                                emu.config().user_paths(), *cpu_device_);
    ASSERT_THAT(disks, IsOk());
    for (const auto& disk : *disks) {
        ASSERT_THAT(disk->initialize(emu.config()), IsOk()) << "Failed initializing " << disk->id();
    }

    EXPECT_TRUE(base::file::exists(old_userdata_path));
    EXPECT_TRUE(::goldfish::fsimage::IsValidQcow2Image(old_userdata_qcow2));
    EXPECT_THAT(::goldfish::fsimage::ReadQcow2BackingPath(old_userdata_qcow2),
                ::absl_testing::IsOkAndHolds(fs::path("userdata-qemu.img")));
    EXPECT_FALSE(base::file::exists(user_dir_ / "userdata.img"));
}

TEST_F(ConfigureDrivesTest, AddDrivesDeletesDanglingQcow2OldUserdataImg) {
    const fs::path deleted_backing = launcher_path_ / "deleted_base.img";
    ASSERT_THAT(base::file::touch(deleted_backing), IsOk());

    const fs::path old_userdata_path = user_dir_ / "userdata-qemu.img";
    const fs::path old_userdata_qcow2 = user_dir_ / "userdata-qemu.img.qcow2";
    ASSERT_THAT(::goldfish::fsimage::CreateQcow2Overlay(old_userdata_path, deleted_backing),
                IsOk());
    ASSERT_THAT(::goldfish::fsimage::CreateQcow2Overlay(old_userdata_qcow2, old_userdata_path),
                IsOk());
    ASSERT_THAT(base::file::rm(deleted_backing), IsOk());

    FakeEmulator emu;
    ConfigureMockAvd(emu.mock_avd());

    EXPECT_THAT(IsUserdataNew(emu.config().avd()), IsTrue());

    MockDeviceContainer mock_container;
    EXPECT_CALL(mock_container, addDiskIothread()).Times(1);
    EXPECT_CALL(mock_container,
                addWritableImgDrive("encrypt", "06.0", system_dir_ / "encryption_key.img",
                                    user_dir_ / "encryptionkey.img.qcow2"))
            .Times(1);
    EXPECT_CALL(mock_container, addRoDrive("system", "03.0", system_dir_ / "system.img")).Times(1);
    EXPECT_CALL(mock_container,
                addBlankWritableDrive("userdata", "05.0", user_dir_ / "userdata.img",
                                      user_dir_ / "userdata.img.qcow2"))
            .Times(1);
    EXPECT_CALL(mock_container, addRoDrive("vendor", "07.0", system_dir_ / "vendor.img")).Times(1);
    EXPECT_CALL(mock_container, addNullDrive("cache", "04.0")).Times(1);

    ASSERT_THAT(addDrives(emu.config(), *cpu_device_, mock_container), IsOk());
    EXPECT_FALSE(base::file::exists(old_userdata_path));
    EXPECT_FALSE(base::file::exists(old_userdata_qcow2));
}

TEST_F(ConfigureDrivesTest, AddDrivesDeletesSmallExt4UserdataImgWhenQcow2MissingAndInjectsAdbKey) {
    const fs::path userdata_path = user_dir_ / "userdata.img";
    CreateValidUserdataImg(userdata_path, 550_MiB);
    base::file::rm(system_dir_ / "data" / "empty_data_disk").IgnoreError();
    ASSERT_THAT(base::file::mkdir_recursive(system_dir_ / "data" / "app", 0755), IsOk());
    ASSERT_THAT(base::file::touch(system_dir_ / "data" / "app" / "preinstalled.apk"), IsOk());

    const fs::path android_user_dir = launcher_path_ / ".android";
    ASSERT_THAT(base::file::mkdir_recursive(android_user_dir, 0750), IsOk());
    const fs::path privkey_path = android_user_dir / "adbkey";
    ASSERT_TRUE(::goldfish::adb::testing::GenerateTestAdbPrivateKey(privkey_path));

    std::string expected_pubkey;
    ASSERT_TRUE(::goldfish::adb::PubkeyFromPrivkey(privkey_path, &expected_pubkey));

    FakeEmulator emu;
    emu.user_paths().user_directory = android_user_dir;
    ConfigureMockAvd(emu.mock_avd());
    EXPECT_CALL(emu.mock_avd(), ApiLevel()).WillRepeatedly(Return(24));

    EXPECT_THAT(IsUserdataNew(emu.config().avd()), IsTrue());

    MockDeviceContainer mock_container;
    EXPECT_CALL(mock_container, addDiskIothread()).Times(1);
    EXPECT_CALL(mock_container,
                addWritableImgDrive("encrypt", "06.0", system_dir_ / "encryption_key.img",
                                    user_dir_ / "encryptionkey.img.qcow2"))
            .Times(1);
    EXPECT_CALL(mock_container, addRoDrive("system", "03.0", system_dir_ / "system.img")).Times(1);
    EXPECT_CALL(mock_container,
                addWritableDirectoryDrive("userdata", "05.0", userdata_path,
                                          user_dir_ / "userdata.img.qcow2", user_dir_ / "data"))
            .Times(1);
    EXPECT_CALL(mock_container, addRoDrive("vendor", "07.0", system_dir_ / "vendor.img")).Times(1);
    EXPECT_CALL(mock_container, addBlankWritableDrive("cache", "04.0", user_dir_ / "cache.img",
                                                      user_dir_ / "cache.img.qcow2"))
            .Times(1);

    ASSERT_THAT(addDrives(emu.config(), *cpu_device_, mock_container), IsOk());
    EXPECT_FALSE(base::file::exists(userdata_path));
    EXPECT_TRUE(base::file::exists(user_dir_ / "data" / "app" / "preinstalled.apk"));
    EXPECT_THAT(base::file::read_whole_file(user_dir_ / "data" / "misc" / "adb" / "adb_keys",
                                            /*binary=*/false),
                ::absl_testing::IsOkAndHolds(absl::StrCat(expected_pubkey, "\n")));
}

TEST_F(ConfigureDrivesTest, AddDrivesKeepsSmallExt4UserdataImgWhenQcow2Exists) {
    const fs::path userdata_path = user_dir_ / "userdata.img";
    const fs::path userdata_qcow2 = user_dir_ / "userdata.img.qcow2";
    CreateValidUserdataImg(userdata_path, 550_MiB);
    ASSERT_THAT(::goldfish::fsimage::CreateQcow2Overlay(userdata_qcow2, userdata_path), IsOk());

    FakeEmulator emu;
    ConfigureMockAvd(emu.mock_avd());
    EXPECT_CALL(emu.mock_avd(), ApiLevel()).WillRepeatedly(Return(24));

    EXPECT_THAT(IsUserdataNew(emu.config().avd()), IsFalse());

    MockDeviceContainer mock_container;
    EXPECT_CALL(mock_container, addDiskIothread()).Times(1);
    EXPECT_CALL(mock_container,
                addWritableImgDrive("encrypt", "06.0", system_dir_ / "encryption_key.img",
                                    user_dir_ / "encryptionkey.img.qcow2"))
            .Times(1);
    EXPECT_CALL(mock_container, addRoDrive("system", "03.0", system_dir_ / "system.img")).Times(1);
    EXPECT_CALL(mock_container,
                addWritableImgDrive("userdata", "05.0", userdata_path, userdata_qcow2))
            .Times(1);
    EXPECT_CALL(mock_container, addRoDrive("vendor", "07.0", system_dir_ / "vendor.img")).Times(1);
    EXPECT_CALL(mock_container, addBlankWritableDrive("cache", "04.0", user_dir_ / "cache.img",
                                                      user_dir_ / "cache.img.qcow2"))
            .Times(1);

    ASSERT_THAT(addDrives(emu.config(), *cpu_device_, mock_container), IsOk());
    EXPECT_TRUE(base::file::exists(userdata_path));
    EXPECT_TRUE(base::file::exists(userdata_qcow2));
    EXPECT_FALSE(base::file::exists(user_dir_ / "data"));
}

TEST_F(ConfigureDrivesTest, AddDrivesKeepsExt4UserdataImgAtOneGiBWhenQcow2Missing) {
    const fs::path userdata_path = user_dir_ / "userdata.img";
    CreateValidUserdataImg(userdata_path, 1_GiB);

    FakeEmulator emu;
    ConfigureMockAvd(emu.mock_avd());
    EXPECT_CALL(emu.mock_avd(), ApiLevel()).WillRepeatedly(Return(24));

    MockDeviceContainer mock_container;
    EXPECT_CALL(mock_container, addDiskIothread()).Times(1);
    EXPECT_CALL(mock_container,
                addWritableImgDrive("encrypt", "06.0", system_dir_ / "encryption_key.img",
                                    user_dir_ / "encryptionkey.img.qcow2"))
            .Times(1);
    EXPECT_CALL(mock_container, addRoDrive("system", "03.0", system_dir_ / "system.img")).Times(1);
    EXPECT_CALL(mock_container, addWritableImgDrive("userdata", "05.0", userdata_path,
                                                    user_dir_ / "userdata.img.qcow2"))
            .Times(1);
    EXPECT_CALL(mock_container, addRoDrive("vendor", "07.0", system_dir_ / "vendor.img")).Times(1);
    EXPECT_CALL(mock_container, addBlankWritableDrive("cache", "04.0", user_dir_ / "cache.img",
                                                      user_dir_ / "cache.img.qcow2"))
            .Times(1);

    ASSERT_THAT(addDrives(emu.config(), *cpu_device_, mock_container), IsOk());
    EXPECT_TRUE(base::file::exists(userdata_path));
    EXPECT_FALSE(base::file::exists(user_dir_ / "data"));
}

TEST_F(ConfigureDrivesTest, AddDrivesKeepsSmallOldUserdataImgWhenQcow2Missing) {
    const fs::path old_userdata_path = user_dir_ / "userdata-qemu.img";
    CreateValidUserdataImg(old_userdata_path, 550_MiB);

    FakeEmulator emu;
    ConfigureMockAvd(emu.mock_avd());
    EXPECT_CALL(emu.mock_avd(), ApiLevel()).WillRepeatedly(Return(24));

    MockDeviceContainer mock_container;
    EXPECT_CALL(mock_container, addDiskIothread()).Times(1);
    EXPECT_CALL(mock_container,
                addWritableImgDrive("encrypt", "06.0", system_dir_ / "encryption_key.img",
                                    user_dir_ / "encryptionkey.img.qcow2"))
            .Times(1);
    EXPECT_CALL(mock_container, addRoDrive("system", "03.0", system_dir_ / "system.img")).Times(1);
    EXPECT_CALL(mock_container, addWritableImgDrive("userdata", "05.0", old_userdata_path,
                                                    user_dir_ / "userdata-qemu.img.qcow2"))
            .Times(1);
    EXPECT_CALL(mock_container, addRoDrive("vendor", "07.0", system_dir_ / "vendor.img")).Times(1);
    EXPECT_CALL(mock_container, addBlankWritableDrive("cache", "04.0", user_dir_ / "cache.img",
                                                      user_dir_ / "cache.img.qcow2"))
            .Times(1);

    ASSERT_THAT(addDrives(emu.config(), *cpu_device_, mock_container), IsOk());
    EXPECT_TRUE(base::file::exists(old_userdata_path));
}

TEST_F(ConfigureDrivesTest, AddDrivesKeepsSmallQcow2UserdataImgWhenOverlayMissing) {
    const fs::path userdata_path = user_dir_ / "userdata.img";
    ASSERT_THAT(::goldfish::fsimage::CreateQcow2Overlay(userdata_path, 6_GiB), IsOk());

    FakeEmulator emu;
    ConfigureMockAvd(emu.mock_avd());
    EXPECT_CALL(emu.mock_avd(), ApiLevel()).WillRepeatedly(Return(24));

    MockDeviceContainer mock_container;
    EXPECT_CALL(mock_container, addDiskIothread()).Times(1);
    EXPECT_CALL(mock_container,
                addWritableImgDrive("encrypt", "06.0", system_dir_ / "encryption_key.img",
                                    user_dir_ / "encryptionkey.img.qcow2"))
            .Times(1);
    EXPECT_CALL(mock_container, addRoDrive("system", "03.0", system_dir_ / "system.img")).Times(1);
    EXPECT_CALL(mock_container, addWritableImgDrive("userdata", "05.0", userdata_path,
                                                    user_dir_ / "userdata.img.qcow2"))
            .Times(1);
    EXPECT_CALL(mock_container, addRoDrive("vendor", "07.0", system_dir_ / "vendor.img")).Times(1);
    EXPECT_CALL(mock_container, addBlankWritableDrive("cache", "04.0", user_dir_ / "cache.img",
                                                      user_dir_ / "cache.img.qcow2"))
            .Times(1);

    ASSERT_THAT(addDrives(emu.config(), *cpu_device_, mock_container), IsOk());
    EXPECT_TRUE(base::file::exists(userdata_path));
}

}  // namespace android::goldfish
