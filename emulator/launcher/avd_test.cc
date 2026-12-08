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
#include "android/goldfish/avd.h"

#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <system_error>

#include "absl/log/globals.h"
#include "absl/status/status_matchers.h"
#include "absl/strings/str_cat.h"
#include "absl/time/clock.h"
#include "absl/time/time.h"

#include "android/base/testing/test_system.h"
#include "android/base/testing/test_temp_dir.h"
#include "android/goldfish/input_paths.h"
#include "android/status/status_matcher_macros.h"
#include "avd_session_lock.h"
#include "goldfish/file/file.h"
#include "goldfish/file/file_lock.h"
#include "goldfish/file/private_dir.h"
#include "goldfish/fsimage/qcow2.h"
#include "goldfish/storage/storage_capacity.h"
#include "host-common/constants.h"

using ::absl_testing::IsOk;
using ::absl_testing::IsOkAndHolds;
using ::absl_testing::StatusIs;
using ::android::base::operator""_GiB;
using ::android::base::operator""_MiB;
using android::base::TestSystem;
using android::base::TestTempDir;

namespace android::goldfish::avd {

namespace fs = std::filesystem;

class AvdTest : public ::testing::Test {
  protected:
    void SetUp() override {
        sys_ = std::make_unique<TestSystem>("/home", "/");
        tmp_ = sys_->GetTempRoot();
        paths_ = SetupPaths(tmp_);
    }

    void WriteToFile(const fs::path& path, std::string_view text) {
        std::ofstream iniFile(path, std::ios::trunc);
        iniFile << text;
    }

    UserPaths SetupPaths(TestTempDir* tmp) {
        fs::path android_home("android_home");
        tmp->MakeSubDir(android_home);
        tmp->MakeSubDir(android_home / "avd");
        tmp->MakeSubDir(android_home / "sysimg");
        fs::path sysimg = tmp->Path() / android_home / "sysimg";
        WriteToFile(sysimg / "build.prop",
                    "ro.system.build.version.sdk=30\nro.product.cpu.abi=x86_64");
        WriteToFile(sysimg / "advancedFeatures.ini", "");
        WriteToFile(sysimg / "VerifiedBootParams.textproto", "");
        tmp->MakeSubDir(android_home / "sysimg" / "data");
        WriteToFile(sysimg / "kernel_cmdline.txt", "");
        WriteToFile(sysimg / "kernel-ranchu", "");
        WriteToFile(sysimg / "ramdisk.img", "");
        WriteToFile(sysimg / "system.img", "");
        WriteToFile(sysimg / "vendor.img", "");
        WriteToFile(sysimg / "encryptionkey.img", "");

        const fs::path tmp_root = tmp->Path() / "tmp";
        EXPECT_OK(base::file::EnsurePrivateDir(tmp_root));

        return {
            .user_directory = tmp->Path(),
            .avd_directory = tmp->Path() / android_home / "avd",
            .sdk_directory = tmp->Path() / android_home,
            .tmp_directory = tmp_root,
        };
    }

    fs::path CreateTestAvd(const std::string& name, const std::string& targetString,
                           int api_level) {
        fs::path avd_dir = paths_.avd_directory / (name + ".avd");
        base::file::mkdir_recursive(avd_dir, 0755).IgnoreError();

        // Create an ini file for the test AVD
        WriteToFile(paths_.avd_directory / (name + ".ini"),
                    absl::StrCat("path=", avd_dir.string()));

        // Set the 'target' property in the config.ini file
        WriteToFile(avd_dir / "config.ini",
                    absl::StrCat("target=", targetString, "\nimage.sysdir.1=sysimg"));
        WriteToFile(paths_.sdk_directory / "sysimg" / "build.prop",
                    absl::StrCat("ro.system.build.version.sdk=", api_level,
                                 "\nro.product.cpu.abi=x86_64"));

        return avd_dir;
    }

    absl::StatusOr<std::unique_ptr<Avd>> LoadAvd(std::string name) {
        return Avd::Load({.opts = opts_, .user_paths = paths_, .name = std::move(name)});
    }

    std::unique_ptr<TestSystem> sys_;
    TestTempDir* tmp_;
    UserPaths paths_;
    AndroidOptions opts_ = {};
};

TEST_F(AvdTest, ApiLevel) {
    CreateTestAvd("test_avd", "android-30", 30);
    ASSERT_OK_AND_ASSIGN(auto avd, LoadAvd("test_avd"));
    EXPECT_EQ(avd->ApiLevel(), 30);
}

TEST_F(AvdTest, Dessert) {
    CreateTestAvd("test_avd", "android-30", 30);
    ASSERT_OK_AND_ASSIGN(auto avd, LoadAvd("test_avd"));
    EXPECT_EQ(avd->Dessert(), "R");
}

TEST_F(AvdTest, ApiDescriptionDecimalVersions) {
    {
        CreateTestAvd("avd_35", "android-35", 35);
        ASSERT_OK_AND_ASSIGN(auto avd, LoadAvd("avd_35"));
        EXPECT_EQ(avd->ApiDescription(), "15.0 (V) - API 35");
    }
    {
        CreateTestAvd("avd_36_1", "android-36.1", 36);
        ASSERT_OK_AND_ASSIGN(auto avd, LoadAvd("avd_36_1"));
        EXPECT_EQ(avd->ApiDescription(), "16 (B) - API 36.1");
    }
    {
        CreateTestAvd("avd_37_0", "android-37.0", 37);
        ASSERT_OK_AND_ASSIGN(auto avd, LoadAvd("avd_37_0"));
        EXPECT_EQ(avd->ApiDescription(), "17 (C) - API 37.0");
    }
    {
        CreateTestAvd("avd_37_1", "android-37.1", 37);
        ASSERT_OK_AND_ASSIGN(auto avd, LoadAvd("avd_37_1"));
        EXPECT_EQ(avd->ApiDescription(), "17 (C) - API 37.1");
    }
    {
        CreateTestAvd("avd_37_2_beta1", "android-37.2-beta1", 37);
        ASSERT_OK_AND_ASSIGN(auto avd, LoadAvd("avd_37_2_beta1"));
        EXPECT_EQ(avd->ApiDescription(), "17 (C) - API 37.2-beta1");
    }
    {
        CreateTestAvd("avd_baklava", "android-Baklava", 36);
        ASSERT_OK_AND_ASSIGN(auto avd, LoadAvd("avd_baklava"));
        EXPECT_EQ(avd->ApiDescription(), "16 (B) - API Baklava");
    }
    {
        CreateTestAvd("avd_cinnamon", "android-CinnamonBun", 37);
        ASSERT_OK_AND_ASSIGN(auto avd, LoadAvd("avd_cinnamon"));
        EXPECT_EQ(avd->ApiDescription(), "17 (C) - API CinnamonBun");
    }
    {
        CreateTestAvd("avd_addon_37_1", "Google Inc.:Google APIs:37.1", 37);
        ASSERT_OK_AND_ASSIGN(auto avd, LoadAvd("avd_addon_37_1"));
        EXPECT_EQ(avd->ApiDescription(), "17 (C) - API 37.1");
    }
}

TEST_F(AvdTest, UnknownApiLevel) {
    CreateTestAvd("test_avd", "android-1000", 1000);
    ASSERT_OK_AND_ASSIGN(auto avd, LoadAvd("test_avd"));
    EXPECT_EQ(avd->ApiLevel(), 1000);
    EXPECT_EQ(avd->Dessert(), "");
}

TEST_F(AvdTest, InvalidTargetFormat) {
    CreateTestAvd("test_avd", "invalid-target-format", 30);
    // overwrite build.prop
    WriteToFile(paths_.sdk_directory / "sysimg" / "build.prop",
                "ro.system.build.version.sdk=foo\nro.product.cpu.abi=x86_64");

    ASSERT_OK_AND_ASSIGN(auto avd, LoadAvd("test_avd"));
    EXPECT_EQ(avd->ApiLevel(), Avd::kUnknownApiLevel);
    EXPECT_EQ(avd->Dessert(), "");
}

TEST_F(AvdTest, AvdNotFound) {
    EXPECT_THAT(LoadAvd("non_existent"), StatusIs(absl::StatusCode::kNotFound));
}

TEST_F(AvdTest, MissingSysImgFileReturnsInvalidArgument) {
    CreateTestAvd("test_avd", "android-30", 30);
    // Remove a required system image file to verify it does not return kNotFound.
    base::file::rm(paths_.sdk_directory / "sysimg" / "system.img").IgnoreError();

    EXPECT_THAT(LoadAvd("test_avd"), StatusIs(absl::StatusCode::kInvalidArgument,
                                              ::testing::HasSubstr("Sysimg file error:")));
}

TEST_F(AvdTest, FromAndroidBuildMissingSysImgFileReturnsInvalidArgument) {
    fs::path build_out = tmp_->Path() / "android_build_missing";
    tmp_->MakeSubDir("android_build_missing");
    tmp_->MakeSubDir("android_build_missing/system");
    tmp_->MakeSubDir("android_build_missing/data");

    EXPECT_THAT(Avd::Load({.opts = opts_,
                           .user_paths = paths_,
                           .name = "android_build_avd",
                           .android_build_out = build_out}),
                StatusIs(absl::StatusCode::kInvalidArgument,
                         ::testing::HasSubstr("Sysimg file error:")));
}

TEST_F(AvdTest, ListMultipleAvds) {
    CreateTestAvd("avd1", "android-30", 30);
    CreateTestAvd("avd2", "android-30", 30);

    // Invalid AVD name (should be ignored by List)
    fs::path invalid_ini = paths_.avd_directory / "invalid name.ini";
    WriteToFile(invalid_ini, "path=/some/path");

    auto avds = Avd::List(paths_.avd_directory);
    EXPECT_EQ(avds.size(), 2);
    EXPECT_THAT(avds, ::testing::UnorderedElementsAre("avd1", "avd2"));
}

TEST_F(AvdTest, GetSysImg) {
    CreateTestAvd("q", "android-30", 30);

    auto expectedPath = paths_.sdk_directory / "sysimg" / "system.img";
    ASSERT_OK_AND_ASSIGN(auto avd, LoadAvd("q"));
    EXPECT_EQ(avd->GetSystemImagePaths().system_image, expectedPath);
}

TEST_F(AvdTest, SysImgOverride) {
    CreateTestAvd("q", "android-30", 30);

    tmp_->MakeSubDir("nothome");
    tmp_->MakeSubDir(fs::path("nothome") / "blah");
    auto overridePath = tmp_->Path() / "nothome" / "blah";

    // Create required files in override path
    WriteToFile(overridePath / "system.img", "some data");
    WriteToFile(overridePath / "build.prop",
                "ro.system.build.version.sdk=30\nro.product.cpu.abi=x86_64");
    WriteToFile(overridePath / "advancedFeatures.ini", "");
    WriteToFile(overridePath / "VerifiedBootParams.textproto", "");
    tmp_->MakeSubDir(fs::path("nothome") / "blah" / "data");
    WriteToFile(overridePath / "kernel_cmdline.txt", "");
    WriteToFile(overridePath / "kernel-ranchu", "");
    WriteToFile(overridePath / "ramdisk.img", "");
    WriteToFile(overridePath / "vendor.img", "");
    WriteToFile(overridePath / "encryptionkey.img", "");

    {
        ASSERT_OK_AND_ASSIGN(auto avd, Avd::Load({.opts = opts_,
                                                  .user_paths = paths_,
                                                  .name = "q",
                                                  .sysdir_override = overridePath}));
        EXPECT_EQ(avd->GetSystemImagePaths().system_image, overridePath / "system.img");
    }

    std::string sysdir_str = overridePath.string();
    opts_.sysdir = sysdir_str.data();
    {
        ASSERT_OK_AND_ASSIGN(auto avd, LoadAvd("q"));
        EXPECT_EQ(avd->GetSystemImagePaths().system_image, overridePath / "system.img");
    }
}

TEST_F(AvdTest, WipeData) {
    auto avd_dir = CreateTestAvd("test_avd", "android-30", 30);

    auto some_file = avd_dir / "some-file";
    auto some_subdir = avd_dir / "some-subdir";
    auto some_subdir_file = avd_dir / "some-subdir" / "some-subdir-file";
    base::file::touch(some_file).IgnoreError();
    base::file::mkdir_recursive(some_subdir, 0755).IgnoreError();
    base::file::touch(some_subdir_file).IgnoreError();

    {
        ASSERT_OK_AND_ASSIGN(auto avd, LoadAvd("test_avd"));
        ASSERT_OK(avd->PrepareWritableState({.wipe_data = false}));
        EXPECT_TRUE(base::file::exists(some_file));
        EXPECT_TRUE(base::file::exists(some_subdir));
        EXPECT_TRUE(base::file::exists(some_subdir_file));
        EXPECT_TRUE(base::file::exists(avd_dir / "config.ini"));
    }

    {
        ASSERT_OK_AND_ASSIGN(auto avd, LoadAvd("test_avd"));
        ASSERT_OK(avd->PrepareWritableState({.wipe_data = true}));
        EXPECT_FALSE(base::file::exists(some_file));
        EXPECT_FALSE(base::file::exists(some_subdir));
        EXPECT_FALSE(base::file::exists(some_subdir_file));
        EXPECT_TRUE(base::file::exists(avd_dir / "config.ini"));
    }
}

TEST_F(AvdTest, FinalizeSavesConfig) {
    auto avd_dir = CreateTestAvd("test_avd", "android-30", 30);
    ASSERT_OK_AND_ASSIGN(auto avd, LoadAvd("test_avd"));
    ASSERT_OK(avd->PrepareWritableState());

    auto hw_path = avd_dir / "hardware-qemu.ini";
    EXPECT_TRUE(base::file::exists(hw_path));

    auto hw_config = std::make_unique<IniFile>(hw_path);
    ASSERT_TRUE(hw_config->Read());
    EXPECT_EQ(hw_config->GetInt("hw.ramSize", 0), 2048);
    EXPECT_GE(hw_config->GetInt("vm.heapSize", 0), 16);
}

TEST_F(AvdTest, SdCardCommandLineOptionEnablesSdCard) {
    auto avd_dir = CreateTestAvd("test_avd", "android-30", 30);
    WriteToFile(avd_dir / "config.ini", "target=android-30\nimage.sysdir.1=sysimg\n");
    const fs::path sdcard = avd_dir / "option_sdcard_测试_🚀_é.img";
    WriteToFile(sdcard, "");

    // Without -sdcard, config.ini leaves the SD card off.
    {
        ASSERT_OK_AND_ASSIGN(auto avd, LoadAvd("test_avd"));
        EXPECT_FALSE(avd->Hw().hw_sdCard);
    }

    // -sdcard turns it on and records the path, including in hardware-qemu.ini.
    std::string sdcard_str = sdcard.string();
    opts_.sdcard = sdcard_str.data();
    {
        ASSERT_OK_AND_ASSIGN(auto avd, LoadAvd("test_avd"));
        ASSERT_OK(avd->PrepareWritableState());
        EXPECT_TRUE(avd->Hw().hw_sdCard);
        EXPECT_EQ(avd->Hw().sdcard_path, sdcard_str);

        IniFile hw_config(avd_dir / "hardware-qemu.ini");
        ASSERT_TRUE(hw_config.Read());
        EXPECT_TRUE(hw_config.GetBool("hw.sdCard", false));
        EXPECT_EQ(hw_config.GetString("sdcard.path", ""), sdcard_str);
    }

    // An empty -sdcard is ignored.
    std::string empty_sdcard;
    opts_.sdcard = empty_sdcard.data();
    {
        ASSERT_OK_AND_ASSIGN(auto avd, LoadAvd("test_avd"));
        EXPECT_FALSE(avd->Hw().hw_sdCard);
        EXPECT_TRUE(avd->Hw().sdcard_path.empty());
    }
}

TEST_F(AvdTest, CameraCommandLineOverride) {
    auto avd_dir = CreateTestAvd("test_avd", "android-30", 30);
    WriteToFile(avd_dir / "config.ini",
                "target=android-30\nimage.sysdir.1=sysimg\n"
                "hw.camera.back=virtualscene\nhw.camera.front=emulated");

    std::string camera_back = "webcam0";
    std::string camera_front = "none";
    opts_.camera_back = camera_back.data();
    opts_.camera_front = camera_front.data();

    {
        ASSERT_OK_AND_ASSIGN(auto avd, LoadAvd("test_avd"));
        ASSERT_OK(avd->PrepareWritableState());
        EXPECT_EQ(avd->Hw().hw_camera_back, "webcam0");
        EXPECT_EQ(avd->Hw().hw_camera_front, "none");

        IniFile hw_config(avd_dir / "hardware-qemu.ini");
        ASSERT_TRUE(hw_config.Read());
        EXPECT_EQ(hw_config.GetString("hw.camera.back", ""), "webcam0");
        EXPECT_EQ(hw_config.GetString("hw.camera.front", ""), "none");
    }

    // Subsequent launch without CLI overrides should revert to config.ini values.
    opts_.camera_back = nullptr;
    opts_.camera_front = nullptr;
    {
        ASSERT_OK_AND_ASSIGN(auto avd, LoadAvd("test_avd"));
        ASSERT_OK(avd->PrepareWritableState());
        EXPECT_EQ(avd->Hw().hw_camera_back, "virtualscene");
        EXPECT_EQ(avd->Hw().hw_camera_front, "emulated");

        IniFile hw_config(avd_dir / "hardware-qemu.ini");
        ASSERT_TRUE(hw_config.Read());
        EXPECT_EQ(hw_config.GetString("hw.camera.back", ""), "virtualscene");
        EXPECT_EQ(hw_config.GetString("hw.camera.front", ""), "emulated");
    }

    // Empty string CLI options should be ignored and preserve config.ini values.
    std::string empty_back;
    std::string empty_front;
    opts_.camera_back = empty_back.data();
    opts_.camera_front = empty_front.data();
    {
        ASSERT_OK_AND_ASSIGN(auto avd, LoadAvd("test_avd"));
        ASSERT_OK(avd->PrepareWritableState());
        EXPECT_EQ(avd->Hw().hw_camera_back, "virtualscene");
        EXPECT_EQ(avd->Hw().hw_camera_front, "emulated");

        IniFile hw_config(avd_dir / "hardware-qemu.ini");
        ASSERT_TRUE(hw_config.Read());
        EXPECT_EQ(hw_config.GetString("hw.camera.back", ""), "virtualscene");
        EXPECT_EQ(hw_config.GetString("hw.camera.front", ""), "emulated");
    }
}

TEST_F(AvdTest, DisplayName) {
    auto avd_dir = CreateTestAvd("Medium_Phone_2", "android-30", 30);
    WriteToFile(avd_dir / "config.ini",
                "avd.ini.displayname=Medium Phone (2) 测试_🚀_é\n"
                "target=android-30\n"
                "image.sysdir.1=sysimg");

    ASSERT_OK_AND_ASSIGN(auto avd, LoadAvd("Medium_Phone_2"));
    ASSERT_OK(avd->PrepareWritableState());
    EXPECT_EQ(avd->Name(), "Medium_Phone_2");
    EXPECT_EQ(avd->DisplayName(), "Medium Phone (2) 测试_🚀_é");
    EXPECT_EQ(avd->Id(), "Medium_Phone_2");
    EXPECT_EQ(avd->Hw().avd_name, "Medium_Phone_2");
    EXPECT_EQ(avd->Hw().avd_id, "Medium_Phone_2");

    IniFile hw_config(avd_dir / "hardware-qemu.ini");
    ASSERT_TRUE(hw_config.Read());
    EXPECT_EQ(hw_config.GetString("avd.name", ""), "Medium_Phone_2");
    EXPECT_EQ(hw_config.GetString("avd.id", ""), "Medium_Phone_2");

    WriteToFile(avd_dir / "config.ini", "target=android-30\nimage.sysdir.1=sysimg");
    ASSERT_OK_AND_ASSIGN(auto avd_missing_display, LoadAvd("Medium_Phone_2"));
    EXPECT_EQ(avd_missing_display->DisplayName(), "Medium_Phone_2");
}

TEST_F(AvdTest, IdOverrideHonorsCliFlagWhileKeepingAvdName) {
    auto avd_dir = CreateTestAvd("Medium_Phone_2", "android-30", 30);
    WriteToFile(avd_dir / "config.ini",
                "avd.ini.displayname=Medium Phone (2)\ntarget=android-30\nimage.sysdir.1=sysimg");

    {
        std::string custom_id = "custom-session-id";
        opts_.id = custom_id.data();
        ASSERT_OK_AND_ASSIGN(auto avd, LoadAvd("Medium_Phone_2"));
        ASSERT_OK(avd->PrepareWritableState());
        EXPECT_EQ(avd->Name(), "Medium_Phone_2");
        EXPECT_EQ(avd->DisplayName(), "Medium Phone (2)");
        EXPECT_EQ(avd->Id(), "custom-session-id");
        EXPECT_EQ(avd->Hw().avd_name, "Medium_Phone_2");
        EXPECT_EQ(avd->Hw().avd_id, "custom-session-id");

        IniFile hw_config(avd_dir / "hardware-qemu.ini");
        ASSERT_TRUE(hw_config.Read());
        EXPECT_EQ(hw_config.GetString("avd.name", ""), "Medium_Phone_2");
        EXPECT_EQ(hw_config.GetString("avd.id", ""), "custom-session-id");
    }

    {
        std::string empty_id;
        opts_.id = empty_id.data();
        ASSERT_OK_AND_ASSIGN(auto avd, LoadAvd("Medium_Phone_2"));
        EXPECT_EQ(avd->Id(), "Medium_Phone_2");
        EXPECT_EQ(avd->Hw().avd_id, "Medium_Phone_2");
    }
    opts_.id = nullptr;
}

TEST_F(AvdTest, SkinName) {
    auto avd_dir = CreateTestAvd("test_avd", "android-30", 30);
    WriteToFile(avd_dir / "config.ini",
                "skin.name=pixel_6\ntarget=android-30\nimage.sysdir.1=sysimg");

    ASSERT_OK_AND_ASSIGN(auto avd, LoadAvd("test_avd"));
    EXPECT_EQ(avd->SkinName(), "pixel_6");
}

TEST_F(AvdTest, CpuArchitecture) {
    auto avd_dir = CreateTestAvd("x86_avd", "android-30", 30);
    WriteToFile(avd_dir / "config.ini",
                "abi.type=x86_64\ntarget=android-30\nimage.sysdir.1=sysimg");
    {
        ASSERT_OK_AND_ASSIGN(auto avd, LoadAvd("x86_avd"));
        EXPECT_EQ(avd->Arch(), Avd::CpuArchitecture::kX86);
        EXPECT_EQ(avd->Abi(), "x86_64");
    }

    auto x86_32_avd_dir = CreateTestAvd("x86_32_avd", "android-27", 27);
    WriteToFile(x86_32_avd_dir / "config.ini",
                "abi.type=x86\ntarget=android-27\nimage.sysdir.1=sysimg");
    WriteToFile(paths_.sdk_directory / "sysimg" / "build.prop",
                "ro.system.build.version.sdk=27\nro.product.cpu.abi=x86");
    {
        ASSERT_OK_AND_ASSIGN(auto avd, LoadAvd("x86_32_avd"));
        EXPECT_EQ(avd->Arch(), Avd::CpuArchitecture::kX86);
        EXPECT_EQ(avd->Abi(), "x86");
    }

    // Also infers kX86 from ro.product.cpu.abi=x86 when abi.type is absent in config.ini.
    WriteToFile(x86_32_avd_dir / "config.ini", "target=android-27\nimage.sysdir.1=sysimg");
    {
        ASSERT_OK_AND_ASSIGN(auto avd, LoadAvd("x86_32_avd"));
        EXPECT_EQ(avd->Arch(), Avd::CpuArchitecture::kX86);
        EXPECT_EQ(avd->Abi(), "x86");
    }

    auto arm_avd_dir = CreateTestAvd("arm_avd", "android-30", 30);
    WriteToFile(arm_avd_dir / "config.ini",
                "abi.type=arm64-v8a\ntarget=android-30\nimage.sysdir.1=sysimg");
    WriteToFile(paths_.sdk_directory / "sysimg" / "build.prop",
                "ro.system.build.version.sdk=30\nro.product.cpu.abi=arm64-v8a");
    {
        ASSERT_OK_AND_ASSIGN(auto avd, LoadAvd("arm_avd"));
        EXPECT_EQ(avd->Arch(), Avd::CpuArchitecture::kArm);
    }

    // Rejects mismatched config.ini abi.type=x86 against arm64-v8a build.prop.
    WriteToFile(x86_32_avd_dir / "config.ini",
                "abi.type=x86\ntarget=android-27\nimage.sysdir.1=sysimg");
    EXPECT_THAT(LoadAvd("x86_32_avd"), StatusIs(absl::StatusCode::kInvalidArgument,
                                                testing::HasSubstr("Architecture mismatch")));

    auto unknown_avd_dir = CreateTestAvd("unknown_avd", "android-30", 30);
    WriteToFile(unknown_avd_dir / "config.ini",
                "abi.type=mips\ntarget=android-30\nimage.sysdir.1=sysimg");
    WriteToFile(paths_.sdk_directory / "sysimg" / "build.prop",
                "ro.system.build.version.sdk=30\nro.product.cpu.abi=mips");
    EXPECT_THAT(LoadAvd("unknown_avd"),
                StatusIs(absl::StatusCode::kInvalidArgument, "Unable to detect avd architecture"));
}

TEST_F(AvdTest, DeviceType) {
    auto avd_dir = CreateTestAvd("phone_avd", "android-30", 30);
    WriteToFile(paths_.sdk_directory / "sysimg" / "build.prop",
                "ro.product.name=sdk_gphone_x86_64\nro.system.build.version.sdk=30\nro.product.cpu."
                "abi=x86_64");
    {
        ASSERT_OK_AND_ASSIGN(auto avd, LoadAvd("phone_avd"));
        EXPECT_EQ(avd->DeviceType(), DeviceType::kPhone);
    }

    auto tv_avd_dir = CreateTestAvd("tv_avd", "android-30", 30);
    WriteToFile(paths_.sdk_directory / "sysimg" / "build.prop",
                "ro.product.name=sdk_atv_x86\nro.system.build.version.sdk=30\nro.product.cpu.abi="
                "x86_64");
    {
        ASSERT_OK_AND_ASSIGN(auto avd, LoadAvd("tv_avd"));
        EXPECT_EQ(avd->DeviceType(), DeviceType::kTv);
    }

    auto wear_avd_dir = CreateTestAvd("wear_avd", "android-30", 30);
    WriteToFile(paths_.sdk_directory / "sysimg" / "build.prop",
                "ro.product.name=sdk_wear_x86\nro.system.build.version.sdk=30\nro.product.cpu.abi="
                "x86_64");
    {
        ASSERT_OK_AND_ASSIGN(auto avd, LoadAvd("wear_avd"));
        EXPECT_EQ(avd->DeviceType(), DeviceType::kWear);
    }

    // Generic system image (GSI / MP37) where ro.product.system.name is generic_system_google
    // and tag.id is google_apis_playstore.
    auto gsi_phone_dir = CreateTestAvd("gsi_phone_avd", "android-37", 37);
    WriteToFile(gsi_phone_dir / "config.ini",
                "target=android-37\nimage.sysdir.1=sysimg\n"
                "tag.id=google_apis_playstore");
    WriteToFile(paths_.sdk_directory / "sysimg" / "build.prop",
                "ro.product.system.name=generic_system_google\n"
                "ro.build.flavor=generic_system_google-user\n"
                "ro.system.build.version.sdk=37\nro.product.cpu.abi=x86_64");
    {
        ASSERT_OK_AND_ASSIGN(auto avd, LoadAvd("gsi_phone_avd"));
        EXPECT_EQ(avd->DeviceType(), DeviceType::kPhone);
        EXPECT_THAT(avd->Details(/*verbose=*/true), ::testing::HasSubstr("📱"));
    }

    auto xr_avd_dir = CreateTestAvd("xr_avd", "android-34", 34);
    WriteToFile(xr_avd_dir / "config.ini",
                "target=android-34\nimage.sysdir.1=sysimg\ntag.id=android-xr");
    WriteToFile(paths_.sdk_directory / "sysimg" / "build.prop",
                "ro.product.system.name=mainline\n"
                "ro.build.flavor=gms_sdk_xr64_arm64-userdebug\n"
                "ro.system.build.version.sdk=34\nro.product.cpu.abi=x86_64");
    {
        ASSERT_OK_AND_ASSIGN(auto avd, LoadAvd("xr_avd"));
        EXPECT_EQ(avd->DeviceType(), DeviceType::kXr);
        EXPECT_THAT(avd->Details(/*verbose=*/true), ::testing::HasSubstr("🥽"));
    }

    auto glasses_avd_dir = CreateTestAvd("glasses_avd", "android-36", 36);
    WriteToFile(glasses_avd_dir / "config.ini",
                "target=android-36\nimage.sysdir.1=sysimg\ntag.id=ai-glasses");
    WriteToFile(paths_.sdk_directory / "sysimg" / "build.prop",
                "ro.product.system.name=mainline\n"
                "ro.build.flavor=sdk_glasses_arm64-userdebug\n"
                "ro.system.build.version.sdk=36\nro.product.cpu.abi=x86_64");
    {
        ASSERT_OK_AND_ASSIGN(auto avd, LoadAvd("glasses_avd"));
        EXPECT_EQ(avd->DeviceType(), DeviceType::kGlasses);
        EXPECT_THAT(avd->Details(/*verbose=*/true), ::testing::HasSubstr("👓"));
    }
}

TEST_F(AvdTest, QemuVersion) {
    CreateTestAvd("test_avd", "android-30", 30);
    ASSERT_OK_AND_ASSIGN(auto avd, LoadAvd("test_avd"));

    // Initially no version
    EXPECT_THAT(avd->GetLastRunQemuVersion(), IsOkAndHolds(std::nullopt));

    // Set version
    ASSERT_OK(avd->SetLastRunQemuVersion(7));
    EXPECT_THAT(avd->GetLastRunQemuVersion(), IsOkAndHolds(7));

    // Overwrite version
    ASSERT_OK(avd->SetLastRunQemuVersion(8));
    EXPECT_THAT(avd->GetLastRunQemuVersion(), IsOkAndHolds(8));
}

TEST_F(AvdTest, BuildFingerprint) {
    CreateTestAvd("test_avd", "android-30", 30);
    WriteToFile(paths_.sdk_directory / "sysimg" / "build.prop",
                "ro.build.fingerprint=google/sdk_gphone_x86_64/emulator:30/RSR1.201013.001/"
                "6903271:userdebug/"
                "dev-keys\nro.system.build.version.sdk=30\nro.product.cpu.abi=x86_64");

    ASSERT_OK_AND_ASSIGN(auto avd, LoadAvd("test_avd"));
    EXPECT_EQ(avd->BuildFingerprint(),
              "google/sdk_gphone_x86_64/emulator:30/RSR1.201013.001/6903271:userdebug/dev-keys");
}

TEST_F(AvdTest, Details) {
    auto avd_dir = CreateTestAvd("phone_avd", "android-30", 30);
    WriteToFile(avd_dir / "config.ini",
                "hw.lcd.width=1080\nhw.lcd.height=1920\ntarget=android-30\nimage.sysdir.1=sysimg");
    WriteToFile(paths_.sdk_directory / "sysimg" / "build.prop",
                "ro.product.name=sdk_gphone_x86_64\nro.system.build.version.sdk=30\nro.product.cpu."
                "abi=x86_64");

    ASSERT_OK_AND_ASSIGN(auto avd, LoadAvd("phone_avd"));

    EXPECT_EQ(avd->Details(false), "phone_avd");

    auto verbose = avd->Details(true);
    EXPECT_THAT(verbose, ::testing::HasSubstr("phone_avd"));
    EXPECT_THAT(verbose, ::testing::HasSubstr("📱"));
    EXPECT_THAT(verbose, ::testing::HasSubstr("api: 30"));
    EXPECT_THAT(verbose, ::testing::HasSubstr("arch: x86_64"));
    EXPECT_THAT(verbose, ::testing::HasSubstr("res: 1080x1920"));
}

TEST_F(AvdTest, ContentOverride) {
    // Create original AVD with config.ini
    auto original_avd_dir = CreateTestAvd("override_test", "android-30", 30);
    WriteToFile(original_avd_dir / "config.ini",
                "hw.ramSize=1024\ntarget=android-30\nimage.sysdir.1=sysimg");
    WriteToFile(original_avd_dir / "userdata.img.qcow2", "original_userdata");

    // Create a content directory override in a different location.
    tmp_->MakeSubDir("unusual");
    fs::path override_path = tmp_->Path() / "unusual" / "my_avd.avd";
    base::file::mkdir_recursive(override_path, 0755).IgnoreError();
    WriteToFile(override_path / "userdata.img.qcow2", "override_userdata");

    ASSERT_OK_AND_ASSIGN(auto avd, Avd::Load({.opts = opts_,
                                              .user_paths = paths_,
                                              .name = "override_test",
                                              .content_override = override_path}));
    ASSERT_OK(avd->PrepareWritableState({.wipe_data = true}));

    // The content path should be the override path, and -wipe-data wipes the
    // override directory while leaving the original AVD directory untouched.
    EXPECT_EQ(avd->GetContentPath(), override_path);
    EXPECT_FALSE(base::file::exists(override_path / "userdata.img.qcow2"));
    EXPECT_TRUE(base::file::exists(original_avd_dir / "userdata.img.qcow2"));

    // Writable files (like hardware-qemu.ini) should be in the override path.
    EXPECT_TRUE(base::file::exists(override_path / "hardware-qemu.ini"));
    EXPECT_FALSE(base::file::exists(original_avd_dir / "hardware-qemu.ini"));

    // Hardware config should still be loaded from the original config.ini and finalized.
    EXPECT_EQ(avd->Hw().hw_ramSize, 2048_MiB);
}

TEST_F(AvdTest, FromAndroidBuild) {
    fs::path build_out = tmp_->Path() / "android_build_out";
    tmp_->MakeSubDir("android_build_out");
    tmp_->MakeSubDir("android_build_out/system");
    tmp_->MakeSubDir("android_build_out/data");

    WriteToFile(build_out / "system" / "build.prop",
                "ro.system.build.version.sdk=30\nro.product.cpu.abi=x86_64");
    WriteToFile(build_out / "advancedFeatures.ini", "");
    WriteToFile(build_out / "VerifiedBootParams.textproto", "");
    WriteToFile(build_out / "kernel_cmdline.txt", "");
    WriteToFile(build_out / "kernel-ranchu", "");
    WriteToFile(build_out / "ramdisk-qemu.img", "");
    WriteToFile(build_out / "system-qemu.img", "");
    WriteToFile(build_out / "vendor-qemu.img", "");
    WriteToFile(build_out / "encryptionkey.img", "");

    WriteToFile(build_out / "config.ini", "abi.type=x86_64\ntarget=android-30");

    ASSERT_OK_AND_ASSIGN(auto avd, Avd::Load({.opts = opts_,
                                              .user_paths = paths_,
                                              .name = "android_build_avd",
                                              .android_build_out = build_out}));
    ASSERT_OK(avd->PrepareWritableState());

    EXPECT_EQ(avd->Name(), "android_build_avd");
    EXPECT_EQ(avd->Arch(), Avd::CpuArchitecture::kX86);
    EXPECT_EQ(avd->GetContentPath(), build_out / "avd.tmp");
    EXPECT_EQ(avd->CreationTime(), std::nullopt);
    EXPECT_TRUE(base::file::is_dir(build_out / "avd.tmp"));
}

TEST_F(AvdTest, FromAndroidBuildWipeData) {
    fs::path build_out = tmp_->Path() / "android_build_out_wipe";
    tmp_->MakeSubDir("android_build_out_wipe");
    tmp_->MakeSubDir("android_build_out_wipe/system");
    tmp_->MakeSubDir("android_build_out_wipe/data");
    tmp_->MakeSubDir("android_build_out_wipe/avd.tmp");

    WriteToFile(build_out / "system" / "build.prop",
                "ro.system.build.version.sdk=30\nro.product.cpu.abi=x86_64");
    WriteToFile(build_out / "advancedFeatures.ini", "");
    WriteToFile(build_out / "VerifiedBootParams.textproto", "");
    WriteToFile(build_out / "kernel_cmdline.txt", "");
    WriteToFile(build_out / "kernel-ranchu", "");
    WriteToFile(build_out / "ramdisk-qemu.img", "");
    WriteToFile(build_out / "system-qemu.img", "");
    WriteToFile(build_out / "vendor-qemu.img", "");
    WriteToFile(build_out / "encryptionkey.img", "");

    WriteToFile(build_out / "config.ini", "abi.type=x86_64\ntarget=android-30");

    fs::path avd_dir = build_out / "avd.tmp";
    auto qcow1 = avd_dir / "system.img.qcow2";
    auto qcow2 = avd_dir / "vendor.img.qcow2";
    auto qcow3 = avd_dir / "encryptionkey.img.qcow2";
    auto userdata = avd_dir / "userdata.img";
    auto userdata_qcow = avd_dir / "userdata.img.qcow2";
    auto cache = avd_dir / "cache.img.qcow2";
    auto qemu_ver = avd_dir / "qemu-version.txt";

    WriteToFile(qcow1, "dummy");
    WriteToFile(qcow2, "dummy");
    WriteToFile(qcow3, "dummy");
    WriteToFile(userdata, "dummy");
    WriteToFile(userdata_qcow, "dummy");
    WriteToFile(cache, "dummy");
    WriteToFile(qemu_ver, "dummy");

    EXPECT_TRUE(base::file::exists(qcow1));
    EXPECT_TRUE(base::file::exists(qcow2));
    EXPECT_TRUE(base::file::exists(qcow3));
    EXPECT_TRUE(base::file::exists(userdata));
    EXPECT_TRUE(base::file::exists(userdata_qcow));
    EXPECT_TRUE(base::file::exists(cache));
    EXPECT_TRUE(base::file::exists(qemu_ver));

    ASSERT_OK_AND_ASSIGN(auto avd, Avd::Load({.opts = opts_,
                                              .user_paths = paths_,
                                              .name = "android_build_avd",
                                              .android_build_out = build_out}));
    ASSERT_OK(avd->PrepareWritableState({.wipe_data = true}));

    EXPECT_EQ(avd->GetContentPath(), avd_dir);
    EXPECT_FALSE(base::file::exists(qcow1));
    EXPECT_FALSE(base::file::exists(qcow2));
    EXPECT_FALSE(base::file::exists(qcow3));
    EXPECT_FALSE(base::file::exists(userdata));
    EXPECT_FALSE(base::file::exists(userdata_qcow));
    EXPECT_FALSE(base::file::exists(cache));
    EXPECT_FALSE(base::file::exists(qemu_ver));
    EXPECT_TRUE(base::file::exists(avd_dir / "hardware-qemu.ini"));
}

TEST_F(AvdTest, ImageKindPlayStore) {
    fs::path avd_dir = CreateTestAvd("playstore_avd", "android-30", 30);
    WriteToFile(avd_dir / "config.ini",
                "PlayStore.enabled=true\ntag.id=google_apis_playstore\nimage.sysdir.1=sysimg\n");

    ASSERT_OK_AND_ASSIGN(auto avd, LoadAvd("playstore_avd"));
    EXPECT_EQ(avd->ImageKind(), android_studio::EmulatorAvdInfo::PLAY_STORE_KIND);
}

TEST_F(AvdTest, VendorProperty) {
    fs::path avd_dir = CreateTestAvd("vendor_prop_avd", "android-30", 30);
    WriteToFile(avd_dir / "config.ini", "image.sysdir.1=sysimg\n");
    fs::path sysimg = paths_.sdk_directory / "sysimg";
    WriteToFile(sysimg / "vendor-build.prop",
                "ro.vendor.uwb.dev=/dev/uwb0\nro.vendor.test.key=test_val\n");

    ASSERT_OK_AND_ASSIGN(auto avd, LoadAvd("vendor_prop_avd"));
    EXPECT_EQ(avd->VendorProperty("ro.vendor.uwb.dev", ""), "/dev/uwb0");
    EXPECT_EQ(avd->VendorProperty("ro.vendor.test.key", ""), "test_val");
    EXPECT_EQ(avd->VendorProperty("non_existent_key", "default_val"), "default_val");
}

TEST_F(AvdTest, BuildSdkFull) {
    CreateTestAvd("sdk_full_avd", "android-37", 37);
    const fs::path build_prop = paths_.sdk_directory / "sysimg" / "build.prop";

    {
        WriteToFile(build_prop, "ro.system.build.version.sdk=37\nro.product.cpu.abi=x86_64\n");
        ASSERT_OK_AND_ASSIGN(auto avd, LoadAvd("sdk_full_avd"));
        EXPECT_EQ(avd->BuildSdkFull(), "");
    }
    {
        WriteToFile(build_prop,
                    "ro.system.build.version.sdk=37\nro.build.version.sdk_full=37.2\n"
                    "ro.product.cpu.abi=x86_64\n");
        ASSERT_OK_AND_ASSIGN(auto avd, LoadAvd("sdk_full_avd"));
        EXPECT_EQ(avd->BuildSdkFull(), "37.2");
    }
}

TEST_F(AvdTest, ListSnapshotsWithoutInspector) {
    fs::path avd_dir = CreateTestAvd("snap_avd", "android-30", 30);
    fs::path snap1 = avd_dir / "snapshots" / "snap1";
    fs::create_directories(snap1);
    WriteToFile(snap1 / "snapshot.pb", "pb data");
    WriteToFile(snap1 / "ram.bin", "ram data");

    // Root qcow2 should not be listed if no inspector is provided
    WriteToFile(avd_dir / "cache.img.qcow2", "dummy qcow");

    ASSERT_OK_AND_ASSIGN(auto avd, LoadAvd("snap_avd"));
    auto snaps = avd->ListSnapshots(nullptr);
    ASSERT_EQ(snaps.size(), 1);
    EXPECT_EQ(snaps[0].name, "snap1");
    EXPECT_TRUE(snaps[0].has_snapshot_pb);
    EXPECT_TRUE(snaps[0].has_ram_file);
    EXPECT_GT(snaps[0].size_bytes, 0);
    EXPECT_TRUE(snaps[0].image_info.empty());
}

TEST_F(AvdTest, ListSnapshotsWithInspector) {
    fs::path avd_dir = CreateTestAvd("snap_avd2", "android-30", 30);
    fs::path snap1 = avd_dir / "snapshots" / "snap1";
    fs::create_directories(snap1);
    WriteToFile(snap1 / "ram.qcow2", "qcow ram");
    WriteToFile(avd_dir / "userdata.img.qcow2", "userdata qcow");

    ASSERT_OK_AND_ASSIGN(auto avd, LoadAvd("snap_avd2"));
    auto mock_inspector = [](const fs::path& p) -> std::string {
        return "mock image info for " + p.filename().string();
    };
    auto snaps = avd->ListSnapshots(mock_inspector);
    ASSERT_EQ(snaps.size(), 2);
    EXPECT_EQ(snaps[0].name, "snap1");
    EXPECT_TRUE(snaps[0].has_ram_file);
    EXPECT_THAT(snaps[0].image_info, ::testing::HasSubstr("Image [ram.qcow2]"));
    EXPECT_EQ(snaps[1].name, "Disk Image: userdata.img.qcow2");
    EXPECT_THAT(snaps[1].image_info,
                ::testing::HasSubstr("mock image info for userdata.img.qcow2"));
}

TEST_F(AvdTest, SkinMatchesLcdSameSize) {
    fs::path avd_dir = CreateTestAvd("skin_same_avd", "android-30", 30);
    WriteToFile(avd_dir / "config.ini",
                "target=android-30\nimage.sysdir.1=sysimg\n"
                "skin.name=1440x3088\nskin.path=_no_skin\n"
                "hw.lcd.width=1440\nhw.lcd.height=3088\n");

    ASSERT_OK_AND_ASSIGN(auto avd, LoadAvd("skin_same_avd"));
    EXPECT_EQ(avd->Hw().hw_lcd_width, 1440);
    EXPECT_EQ(avd->Hw().hw_lcd_height, 3088);
}

TEST_F(AvdTest, SkinMatchesLcdRotatedSize) {
    fs::path avd_dir = CreateTestAvd("skin_rotated_avd", "android-30", 30);
    WriteToFile(avd_dir / "config.ini",
                "target=android-30\nimage.sysdir.1=sysimg\n"
                "skin.name=3088x1440\nskin.path=_no_skin\n"
                "hw.lcd.width=1440\nhw.lcd.height=3088\n");

    ASSERT_OK_AND_ASSIGN(auto avd, LoadAvd("skin_rotated_avd"));
    EXPECT_EQ(avd->Hw().hw_lcd_width, 1440);
    EXPECT_EQ(avd->Hw().hw_lcd_height, 3088);
}

TEST_F(AvdTest, SkinMatchesLcdSkinNameMismatch) {
    fs::path avd_dir = CreateTestAvd("skin_mismatch_avd", "android-30", 30);
    WriteToFile(avd_dir / "config.ini",
                "target=android-30\nimage.sysdir.1=sysimg\n"
                "skin.name=1080x2400\nskin.path=_no_skin\n"
                "hw.lcd.width=1440\nhw.lcd.height=3088\n");

    EXPECT_THAT(
            LoadAvd("skin_mismatch_avd"),
            StatusIs(absl::StatusCode::kInvalidArgument,
                     ::testing::AllOf(
                             ::testing::HasSubstr(
                                     "skin.name=1080x2400 does not match hw.lcd.width=1440, "
                                     "hw.lcd.height=3088"),
                             ::testing::HasSubstr("To use 1440x3088, set skin.name and skin.path "
                                                  "to 1440x3088 or delete both lines."),
                             ::testing::HasSubstr("To use 1080x2400, set hw.lcd.width=1080 and "
                                                  "hw.lcd.height=2400."))));
}

TEST_F(AvdTest, SkinMatchesLcdSkinPathMismatch) {
    fs::path avd_dir = CreateTestAvd("skin_path_mismatch_avd", "android-30", 30);
    WriteToFile(avd_dir / "config.ini",
                "target=android-30\nimage.sysdir.1=sysimg\n"
                "skin.path=1080x2400\n"
                "hw.lcd.width=1440\nhw.lcd.height=3088\n");

    EXPECT_THAT(
            LoadAvd("skin_path_mismatch_avd"),
            StatusIs(absl::StatusCode::kInvalidArgument,
                     ::testing::HasSubstr("skin.path=1080x2400 does not match hw.lcd.width=1440, "
                                          "hw.lcd.height=3088")));
}

TEST_F(AvdTest, SkinMatchesLcdSkinWithDepth) {
    fs::path avd_dir = CreateTestAvd("skin_depth_avd", "android-30", 30);
    WriteToFile(avd_dir / "config.ini",
                "target=android-30\nimage.sysdir.1=sysimg\n"
                "skin.name=1440x3088x32\nskin.path=_no_skin\n"
                "hw.lcd.width=1440\nhw.lcd.height=3088\n");
    ASSERT_OK(LoadAvd("skin_depth_avd"));

    WriteToFile(avd_dir / "config.ini",
                "target=android-30\nimage.sysdir.1=sysimg\n"
                "skin.name=1080x2400x32\nskin.path=_no_skin\n"
                "hw.lcd.width=1440\nhw.lcd.height=3088\n");
    EXPECT_THAT(LoadAvd("skin_depth_avd"),
                StatusIs(absl::StatusCode::kInvalidArgument,
                         ::testing::HasSubstr("skin.name=1080x2400x32 does not match")));
}

TEST_F(AvdTest, SkinMatchesLcdCommandLineSkinIsNotChecked) {
    fs::path avd_dir = CreateTestAvd("cli_skin_avd", "android-30", 30);
    WriteToFile(avd_dir / "config.ini",
                "target=android-30\nimage.sysdir.1=sysimg\n"
                "skin.name=1080x2400\nskin.path=_no_skin\n"
                "hw.lcd.width=1440\nhw.lcd.height=3088\n");

    std::string cli_skin = "1080x2400";
    opts_.skin = cli_skin.data();
    ASSERT_OK(LoadAvd("cli_skin_avd"));
}

TEST_F(AvdTest, SkinMatchesLcdOnDiskSkinIsNotChecked) {
    fs::path avd_dir = CreateTestAvd("ondisk_skin_avd", "android-30", 30);
    fs::path skin_dir = paths_.sdk_directory / "skins" / "1080x2400";
    // A directory named "layout" is not a valid skin layout file.
    base::file::mkdir_recursive(skin_dir / "layout", 0755).IgnoreError();

    WriteToFile(avd_dir / "config.ini",
                absl::StrCat("target=android-30\nimage.sysdir.1=sysimg\n"
                             "skin.name=1080x2400\nskin.path=",
                             skin_dir.string(), "\nhw.lcd.width=1440\nhw.lcd.height=3088\n"));
    EXPECT_THAT(LoadAvd("ondisk_skin_avd"), StatusIs(absl::StatusCode::kInvalidArgument));

    base::file::rm_recursive(skin_dir / "layout").IgnoreError();
    WriteToFile(skin_dir / "layout", "parts {}\n");
    ASSERT_OK(LoadAvd("ondisk_skin_avd"));

    // Also resolves on-disk skin via system_image_paths.skins_dir when only skin.name is set.
    WriteToFile(avd_dir / "config.ini",
                "target=android-30\nimage.sysdir.1=sysimg\n"
                "skin.name=1080x2400\n"
                "hw.lcd.width=1440\nhw.lcd.height=3088\n");
    ASSERT_OK(LoadAvd("ondisk_skin_avd"));
}

TEST_F(AvdTest, SkinMatchesLcdNoLcdSizeResolvesFromSkin) {
    fs::path avd_dir = CreateTestAvd("no_lcd_avd", "android-30", 30);
    WriteToFile(avd_dir / "config.ini",
                "target=android-30\nimage.sysdir.1=sysimg\n"
                "skin.name=1080x2400\nskin.path=_no_skin\n");

    ASSERT_OK_AND_ASSIGN(auto avd, LoadAvd("no_lcd_avd"));
    EXPECT_EQ(avd->Hw().hw_lcd_width, 1080);
    EXPECT_EQ(avd->Hw().hw_lcd_height, 2400);
}

TEST_F(AvdTest, SkinMatchesLcdNegativeSkinWidth) {
    fs::path avd_dir = CreateTestAvd("neg_skin_w_avd", "android-30", 30);
    WriteToFile(avd_dir / "config.ini",
                "target=android-30\nimage.sysdir.1=sysimg\n"
                "skin.name=-500x800\nskin.path=_no_skin\n");

    EXPECT_THAT(
            LoadAvd("neg_skin_w_avd"),
            StatusIs(absl::StatusCode::kInvalidArgument,
                     ::testing::HasSubstr("skin.name=-500x800. Both dimensions must be positive "
                                          "integers.")));
}

TEST_F(AvdTest, SkinMatchesLcdNegativeSkinHeight) {
    fs::path avd_dir = CreateTestAvd("neg_skin_h_avd", "android-30", 30);
    WriteToFile(avd_dir / "config.ini",
                "target=android-30\nimage.sysdir.1=sysimg\n"
                "skin.name=500x-800\nskin.path=_no_skin\n");

    EXPECT_THAT(
            LoadAvd("neg_skin_h_avd"),
            StatusIs(absl::StatusCode::kInvalidArgument,
                     ::testing::HasSubstr("skin.name=500x-800. Both dimensions must be positive "
                                          "integers.")));
}

TEST_F(AvdTest, SkinMatchesLcdZeroSkinSize) {
    fs::path avd_dir = CreateTestAvd("zero_skin_avd", "android-30", 30);
    WriteToFile(avd_dir / "config.ini",
                "target=android-30\nimage.sysdir.1=sysimg\n"
                "skin.name=0x800\nskin.path=_no_skin\n");

    EXPECT_THAT(LoadAvd("zero_skin_avd"),
                StatusIs(absl::StatusCode::kInvalidArgument,
                         ::testing::HasSubstr(
                                 "skin.name=0x800. Both dimensions must be positive integers.")));
}

TEST_F(AvdTest, SkinMatchesLcdNegativeLcdWidth) {
    fs::path avd_dir = CreateTestAvd("neg_lcd_w_avd", "android-30", 30);
    WriteToFile(avd_dir / "config.ini",
                "target=android-30\nimage.sysdir.1=sysimg\n"
                "hw.lcd.width=-1080\nhw.lcd.height=2400\n");

    EXPECT_THAT(LoadAvd("neg_lcd_w_avd"),
                StatusIs(absl::StatusCode::kInvalidArgument,
                         ::testing::HasSubstr(
                                 "hw.lcd.width=-1080, hw.lcd.height=2400. Both dimensions must "
                                 "be positive integers.")));
}

TEST_F(AvdTest, SkinMatchesLcdNegativeLcdHeight) {
    fs::path avd_dir = CreateTestAvd("neg_lcd_h_avd", "android-30", 30);
    WriteToFile(avd_dir / "config.ini",
                "target=android-30\nimage.sysdir.1=sysimg\n"
                "hw.lcd.width=1080\nhw.lcd.height=-2400\n");

    EXPECT_THAT(LoadAvd("neg_lcd_h_avd"),
                StatusIs(absl::StatusCode::kInvalidArgument,
                         ::testing::HasSubstr(
                                 "hw.lcd.width=1080, hw.lcd.height=-2400. Both dimensions must "
                                 "be positive integers.")));
}

TEST_F(AvdTest, SkinMatchesLcdZeroLcdSize) {
    fs::path avd_dir = CreateTestAvd("zero_lcd_avd", "android-30", 30);
    WriteToFile(avd_dir / "config.ini",
                "target=android-30\nimage.sysdir.1=sysimg\n"
                "hw.lcd.width=0\nhw.lcd.height=2400\n");

    EXPECT_THAT(LoadAvd("zero_lcd_avd"),
                StatusIs(absl::StatusCode::kInvalidArgument,
                         ::testing::HasSubstr(
                                 "hw.lcd.width=0, hw.lcd.height=2400. Both dimensions must be "
                                 "positive integers.")));
}

TEST_F(AvdTest, SkinMatchesLcdWidthWithoutHeight) {
    fs::path avd_dir = CreateTestAvd("partial_w_avd", "android-30", 30);
    WriteToFile(avd_dir / "config.ini",
                "target=android-30\nimage.sysdir.1=sysimg\n"
                "hw.lcd.width=1440\n");

    EXPECT_THAT(LoadAvd("partial_w_avd"),
                StatusIs(absl::StatusCode::kInvalidArgument,
                         ::testing::HasSubstr(
                                 "hw.lcd.width=1440 is set but hw.lcd.height is missing. Set "
                                 "both hw.lcd.width and hw.lcd.height.")));
}

TEST_F(AvdTest, SkinMatchesLcdHeightWithoutWidth) {
    fs::path avd_dir = CreateTestAvd("partial_h_avd", "android-30", 30);
    WriteToFile(avd_dir / "config.ini",
                "target=android-30\nimage.sysdir.1=sysimg\n"
                "hw.lcd.height=3088\n");

    EXPECT_THAT(LoadAvd("partial_h_avd"),
                StatusIs(absl::StatusCode::kInvalidArgument,
                         ::testing::HasSubstr(
                                 "hw.lcd.height=3088 is set but hw.lcd.width is missing. Set "
                                 "both hw.lcd.width and hw.lcd.height.")));
}

TEST_F(AvdTest, SkinMatchesLcdPartialLcdSizeWithOnDiskSkin) {
    fs::path avd_dir = CreateTestAvd("partial_ondisk_avd", "android-30", 30);
    fs::path skin_dir = paths_.sdk_directory / "skins" / "pixel_6";
    base::file::mkdir_recursive(skin_dir, 0755).IgnoreError();
    WriteToFile(skin_dir / "layout", "parts {}\n");

    WriteToFile(avd_dir / "config.ini", absl::StrCat("target=android-30\nimage.sysdir.1=sysimg\n"
                                                     "skin.name=pixel_6\nskin.path=",
                                                     skin_dir.string(), "\nhw.lcd.width=1440\n"));

    EXPECT_THAT(LoadAvd("partial_ondisk_avd"),
                StatusIs(absl::StatusCode::kInvalidArgument,
                         ::testing::HasSubstr(
                                 "hw.lcd.width=1440 is set but hw.lcd.height is missing.")));
}

TEST_F(AvdTest, SkinMatchesLcdPartialLcdSizeIsNotCheckedWithSkinOption) {
    fs::path avd_dir = CreateTestAvd("partial_cli_skin_avd", "android-30", 30);
    WriteToFile(avd_dir / "config.ini",
                "target=android-30\nimage.sysdir.1=sysimg\n"
                "hw.lcd.width=1440\n");

    std::string cli_skin = "1080x2400";
    opts_.skin = cli_skin.data();
    ASSERT_OK(LoadAvd("partial_cli_skin_avd"));
}

TEST_F(AvdTest, SkinMatchesLcdDisplaylessIsNotChecked) {
    fs::path avd_dir = CreateTestAvd("displayless_avd", "android-30", 30);
    WriteToFile(avd_dir / "config.ini",
                "target=android-30\nimage.sysdir.1=sysimg\n"
                "hw.displayless=yes\n"
                "skin.name=1080x2400\nskin.path=_no_skin\n"
                "hw.lcd.width=1440\n");

    ASSERT_OK(LoadAvd("displayless_avd"));
}

TEST_F(AvdTest, SkinMatchesLcdFoldRotatedGenericSkin) {
    fs::path avd_dir = CreateTestAvd("fold_rotated_avd", "android-30", 30);
    WriteToFile(avd_dir / "config.ini",
                "target=android-30\nimage.sysdir.1=sysimg\n"
                "hw.device.name=pixel_9_pro_fold\n"
                "skin.name=2152x2076\nskin.path=_no_skin\n"
                "hw.lcd.width=2076\nhw.lcd.height=2152\n"
                "hw.sensor.hinge=yes\nhw.sensor.hinge.count=1\n");

    ASSERT_OK(LoadAvd("fold_rotated_avd"));
}

TEST_F(AvdTest, SkinMatchesLcdFoldMismatchedNumericSkinFails) {
    fs::path avd_dir = CreateTestAvd("fold_mismatch_avd", "android-30", 30);
    WriteToFile(avd_dir / "config.ini",
                "target=android-30\nimage.sysdir.1=sysimg\n"
                "hw.device.name=pixel_fold\n"
                "skin.name=1080x2400\nskin.path=_no_skin\n"
                "hw.lcd.width=2208\nhw.lcd.height=1840\n"
                "hw.sensor.hinge=yes\nhw.sensor.hinge.count=1\n");

    EXPECT_THAT(
            LoadAvd("fold_mismatch_avd"),
            StatusIs(absl::StatusCode::kInvalidArgument,
                     ::testing::HasSubstr("skin.name=1080x2400 does not match hw.lcd.width=2208, "
                                          "hw.lcd.height=1840")));
}

TEST_F(AvdTest, LoadIsReadOnlyUntilPrepareWritableState) {
    fs::path avd_dir = CreateTestAvd("readonly_load_avd", "android-37", 37);
    WriteToFile(avd_dir / "userdata.img.qcow2", "existing_userdata");

    ASSERT_OK_AND_ASSIGN(auto avd, LoadAvd("readonly_load_avd"));
    EXPECT_EQ(avd->GetContentPath(), avd_dir);
    EXPECT_FALSE(base::file::exists(avd_dir / CORE_HARDWARE_INI));
    EXPECT_TRUE(base::file::exists(avd_dir / "userdata.img.qcow2"));

    ASSERT_OK(avd->PrepareWritableState());
    EXPECT_TRUE(base::file::exists(avd_dir / CORE_HARDWARE_INI));
}

TEST_F(AvdTest, LoadFromAndroidBuildDoesNotCreateAvdTmpUntilPrepareWritableState) {
    fs::path build_out = tmp_->Path() / "android_build_ro_load";
    tmp_->MakeSubDir("android_build_ro_load");
    tmp_->MakeSubDir("android_build_ro_load/system");
    tmp_->MakeSubDir("android_build_ro_load/data");

    WriteToFile(build_out / "system" / "build.prop",
                "ro.system.build.version.sdk=37\nro.product.cpu.abi=x86_64");
    WriteToFile(build_out / "advancedFeatures.ini", "");
    WriteToFile(build_out / "VerifiedBootParams.textproto", "");
    WriteToFile(build_out / "kernel_cmdline.txt", "");
    WriteToFile(build_out / "kernel-ranchu", "");
    WriteToFile(build_out / "ramdisk-qemu.img", "");
    WriteToFile(build_out / "system-qemu.img", "");
    WriteToFile(build_out / "vendor-qemu.img", "");
    WriteToFile(build_out / "encryptionkey.img", "");
    WriteToFile(build_out / "config.ini", "abi.type=x86_64\ntarget=android-37");

    ASSERT_OK_AND_ASSIGN(auto avd, Avd::Load({.opts = opts_,
                                              .user_paths = paths_,
                                              .name = "<build>",
                                              .android_build_out = build_out}));
    EXPECT_EQ(avd->GetContentPath(), build_out / "avd.tmp");
    EXPECT_FALSE(base::file::exists(build_out / "avd.tmp"));

    ASSERT_OK(avd->PrepareWritableState());
    EXPECT_TRUE(base::file::is_dir(build_out / "avd.tmp"));
    EXPECT_TRUE(base::file::exists(build_out / "avd.tmp" / CORE_HARDWARE_INI));
}

TEST_F(AvdTest, PrepareWritableStateWipeDataPreservesActiveLocks) {
    fs::path avd_dir = CreateTestAvd("wipe_locks_avd", "android-37", 37);
    const fs::path hw_lock =
            base::file::ScopedFileLock::LockPathForTarget(avd_dir / CORE_HARDWARE_INI);
    const fs::path snap_lock =
            base::file::ScopedFileLock::LockPathForTarget(avd_dir / SNAPSHOT_LOCK);
    const fs::path multi_lock = avd_dir / MULTIINSTANCE_LOCK;
    const fs::path userdata_qcow = avd_dir / "userdata.img.qcow2";

    base::file::mkdir_recursive(hw_lock, 0755).IgnoreError();
    WriteToFile(hw_lock / "pid", "1234");
    base::file::mkdir_recursive(snap_lock, 0755).IgnoreError();
    WriteToFile(snap_lock / "pid", "1234");
    WriteToFile(multi_lock, "");
    WriteToFile(userdata_qcow, "old_userdata");

    ASSERT_OK_AND_ASSIGN(auto avd, LoadAvd("wipe_locks_avd"));
    ASSERT_OK(avd->PrepareWritableState({.wipe_data = true}));

    EXPECT_TRUE(base::file::exists(hw_lock));
    EXPECT_TRUE(base::file::exists(snap_lock));
    EXPECT_TRUE(base::file::exists(multi_lock));
    EXPECT_TRUE(base::file::exists(avd_dir / CORE_CONFIG_INI));
    EXPECT_FALSE(base::file::exists(userdata_qcow));
}

TEST_F(AvdTest, BuildType) {
    CreateTestAvd("type_avd", "android-35", 35);
    const fs::path build_prop = paths_.sdk_directory / "sysimg" / "build.prop";

    WriteToFile(build_prop, "ro.system.build.version.sdk=35\nro.product.cpu.abi=x86_64");
    {
        ASSERT_OK_AND_ASSIGN(auto avd, LoadAvd("type_avd"));
        EXPECT_EQ(avd->BuildType(), "unknown");
    }

    WriteToFile(build_prop,
                "ro.build.type=user\nro.system.build.type=userdebug\n"
                "ro.system.build.version.sdk=35\nro.product.cpu.abi=x86_64");
    {
        ASSERT_OK_AND_ASSIGN(auto avd, LoadAvd("type_avd"));
        EXPECT_EQ(avd->BuildType(), "user");
    }

    WriteToFile(build_prop,
                "ro.system.build.type=eng\n"
                "ro.system.build.version.sdk=35\nro.product.cpu.abi=x86_64");
    {
        ASSERT_OK_AND_ASSIGN(auto avd, LoadAvd("type_avd"));
        EXPECT_EQ(avd->BuildType(), "eng");
    }

    WriteToFile(build_prop,
                "ro.build.flavor=sdk_gphone64_x86_64-user\n"
                "ro.system.build.version.sdk=35\nro.product.cpu.abi=x86_64");
    {
        ASSERT_OK_AND_ASSIGN(auto avd, LoadAvd("type_avd"));
        EXPECT_EQ(avd->BuildType(), "user");
    }

    WriteToFile(build_prop,
                "ro.build.fingerprint=google/sdk_gphone64_x86_64/emu64x:15/AP3A/12345:userdebug/"
                "dev-keys\n"
                "ro.system.build.version.sdk=35\nro.product.cpu.abi=x86_64");
    {
        ASSERT_OK_AND_ASSIGN(auto avd, LoadAvd("type_avd"));
        EXPECT_EQ(avd->BuildType(), "userdebug");
    }
}

TEST_F(AvdTest, WearAvdApi37CapsMinimumRamAt2048) {
    fs::path wear_dir = CreateTestAvd("wear_api37_avd", "android-37", 37);
    WriteToFile(wear_dir / "config.ini",
                "target=android-37\nimage.sysdir.1=sysimg\n"
                "tag.id=android-wear\nhw.ramSize=1536\n"
                "hw.lcd.width=454\nhw.lcd.height=454\nhw.lcd.density=320\n");

    ASSERT_OK_AND_ASSIGN(auto wear_avd, LoadAvd("wear_api37_avd"));
    EXPECT_EQ(wear_avd->DeviceType(), DeviceType::kWear);
    EXPECT_EQ(wear_avd->Hw().hw_ramSize, 2048_MiB);

    fs::path phone_dir = CreateTestAvd("phone_api37_avd", "android-37", 37);
    WriteToFile(phone_dir / "config.ini",
                "target=android-37\nimage.sysdir.1=sysimg\n"
                "tag.id=google_apis\nhw.ramSize=1536\n"
                "hw.lcd.width=1080\nhw.lcd.height=2400\nhw.lcd.density=420\n");

    ASSERT_OK_AND_ASSIGN(auto phone_avd, LoadAvd("phone_api37_avd"));
    EXPECT_EQ(phone_avd->DeviceType(), DeviceType::kPhone);
    EXPECT_EQ(phone_avd->Hw().hw_ramSize, 4096_MiB);
}

TEST_F(AvdTest, RamAndHeapSizeUnitSuffixes) {
    // Use API 26 (min RAM 1536 MiB) with 1792 MiB RAM so vm.heapSize=512M sits strictly
    // between the 448 MiB floor (RAM/4) and the 576 MiB FinalizeRamAndHeapSize cap.
    fs::path m_dir = CreateTestAvd("unit_suffix_m_avd", "android-26", 26);
    WriteToFile(m_dir / "config.ini",
                "target=android-26\nimage.sysdir.1=sysimg\n"
                "hw.ramSize=1792M\nvm.heapSize=512M\n"
                "hw.lcd.width=1080\nhw.lcd.height=1920\nhw.lcd.density=420\n");

    ASSERT_OK_AND_ASSIGN(auto m_avd, LoadAvd("unit_suffix_m_avd"));
    EXPECT_EQ(m_avd->Hw().hw_ramSize, 1792_MiB);
    EXPECT_EQ(m_avd->Hw().vm_heapSize, 512_MiB);

    ASSERT_OK(m_avd->PrepareWritableState());
    IniFile m_hw_qemu(m_dir / "hardware-qemu.ini");
    ASSERT_TRUE(m_hw_qemu.Read());
    EXPECT_EQ(m_hw_qemu.GetString("hw.ramSize"), "1792");
    EXPECT_EQ(m_hw_qemu.GetInt("hw.ramSize", 0), 1792);
    EXPECT_EQ(m_hw_qemu.GetString("vm.heapSize"), "512");
    EXPECT_EQ(m_hw_qemu.GetInt("vm.heapSize", 0), 512);

    fs::path g_dir = CreateTestAvd("unit_suffix_g_avd", "android-30", 30);
    WriteToFile(g_dir / "config.ini",
                "target=android-30\nimage.sysdir.1=sysimg\n"
                "hw.ramSize=4G\nvm.heapSize=576M\n"
                "hw.lcd.width=1080\nhw.lcd.height=1920\nhw.lcd.density=420\n");

    ASSERT_OK_AND_ASSIGN(auto g_avd, LoadAvd("unit_suffix_g_avd"));
    EXPECT_EQ(g_avd->Hw().hw_ramSize, 4_GiB);
    EXPECT_EQ(g_avd->Hw().vm_heapSize, 576_MiB);

    ASSERT_OK(g_avd->PrepareWritableState());
    IniFile g_hw_qemu(g_dir / "hardware-qemu.ini");
    ASSERT_TRUE(g_hw_qemu.Read());
    EXPECT_EQ(g_hw_qemu.GetString("hw.ramSize"), "4096");
    EXPECT_EQ(g_hw_qemu.GetInt("hw.ramSize", 0), 4096);
    EXPECT_EQ(g_hw_qemu.GetString("vm.heapSize"), "576");
    EXPECT_EQ(g_hw_qemu.GetInt("vm.heapSize", 0), 576);

    fs::path k_dir = CreateTestAvd("unit_suffix_k_avd", "android-26", 26);
    WriteToFile(k_dir / "config.ini",
                "target=android-26\nimage.sysdir.1=sysimg\n"
                "hw.ramSize=1835008K\nvm.heapSize=524288K\n"
                "hw.lcd.width=1080\nhw.lcd.height=1920\nhw.lcd.density=420\n");

    ASSERT_OK_AND_ASSIGN(auto k_avd, LoadAvd("unit_suffix_k_avd"));
    EXPECT_EQ(k_avd->Hw().hw_ramSize, 1792_MiB);
    EXPECT_EQ(k_avd->Hw().vm_heapSize, 512_MiB);
}

TEST_F(AvdTest, MultiDisplayCliOptionPopulatesAndOverridesSecondaryDisplays) {
    fs::path avd_dir = CreateTestAvd("md_cli_avd", "android-36", 36);
    WriteToFile(avd_dir / "config.ini",
                "target=android-36\nimage.sysdir.1=sysimg\n"
                "hw.display1.width=640\nhw.display1.height=480\nhw.display1.density=160\n"
                "hw.display2.width=800\nhw.display2.height=600\nhw.display2.density=240\n");

    std::string md_arg = "1,720,1280,320,0,3,1024,768,213,4";
    opts_.multidisplay = md_arg.data();
    ASSERT_OK_AND_ASSIGN(auto avd, LoadAvd("md_cli_avd"));
    const HardwareConfig& hw = avd->Hw();
    EXPECT_EQ(hw.hw_display1_width, 720);
    EXPECT_EQ(hw.hw_display1_height, 1280);
    EXPECT_EQ(hw.hw_display1_density, 320);
    EXPECT_EQ(hw.hw_display1_flag, 0);
    // Display 2 was not in -multidisplay, so it is cleared when -multidisplay is passed.
    EXPECT_EQ(hw.hw_display2_width, 0);
    EXPECT_EQ(hw.hw_display2_height, 0);
    EXPECT_EQ(hw.hw_display2_density, 0);
    EXPECT_EQ(hw.hw_display3_width, 1024);
    EXPECT_EQ(hw.hw_display3_height, 768);
    EXPECT_EQ(hw.hw_display3_density, 213);
    EXPECT_EQ(hw.hw_display3_flag, 4);
}

TEST_F(AvdTest, MultiDisplayCliOptionRejectsMalformedSpecs) {
    CreateTestAvd("md_bad_avd", "android-36", 36);

    std::string too_few = "1,720,1280,320";
    opts_.multidisplay = too_few.data();
    EXPECT_THAT(LoadAvd("md_bad_avd"), StatusIs(absl::StatusCode::kInvalidArgument,
                                                ::testing::HasSubstr("-multidisplay")));

    std::string bad_id = "4,720,1280,320,0";
    opts_.multidisplay = bad_id.data();
    EXPECT_THAT(LoadAvd("md_bad_avd"), StatusIs(absl::StatusCode::kInvalidArgument,
                                                ::testing::HasSubstr("-multidisplay")));

    std::string bad_dim = "1,99720,1280,320,0";
    opts_.multidisplay = bad_dim.data();
    EXPECT_THAT(LoadAvd("md_bad_avd"), StatusIs(absl::StatusCode::kInvalidArgument,
                                                ::testing::HasSubstr("-multidisplay")));

    std::string dup_id = "1,720,1280,320,0,1,800,600,240,0";
    opts_.multidisplay = dup_id.data();
    EXPECT_THAT(LoadAvd("md_bad_avd"),
                StatusIs(absl::StatusCode::kInvalidArgument,
                         ::testing::HasSubstr("Duplicate -multidisplay display id 1")));
}

TEST_F(AvdTest, ReadOnlyPrepareWritableStatePopulatesShallowOverlaysAndPreservesBaseDir) {
    CreateTestAvd("ro_session_avd", "android-37", 37);
    const fs::path base_dir = tmp_->Path() / "ro_测试_🚀_é,1";
    ASSERT_OK(base::file::mkdir_recursive(base_dir / "snapshots" / "default_boot", 0755));
    WriteToFile(base_dir / "snapshots" / "default_boot" / "version.txt", "1");
    WriteToFile(base_dir / AVD_QEMU_VERSION_FILENAME, "10");
    WriteToFile(base_dir / MULTIINSTANCE_LOCK, "");
    WriteToFile(base_dir / "snapshots.qcow2", "vmstate_placeholder");

    // Existing booted userdata (.img + .qcow2) and encryptionkey (.qcow2 only).
    WriteToFile(base_dir / "userdata-qemu.img", std::string(4096, 'u'));
    ASSERT_OK(::goldfish::fsimage::CreateQcow2Overlay(base_dir / "userdata-qemu.img.qcow2",
                                                      base_dir / "userdata-qemu.img"));
    ASSERT_OK(::goldfish::fsimage::CreateQcow2Overlay(
            base_dir / "encryptionkey.img.qcow2",
            paths_.sdk_directory / "sysimg" / "encryptionkey.img"));

    // Unbooted / Studio-wiped raw sdcard.img with no .qcow2 yet, plus an unrelated .img file.
    WriteToFile(base_dir / "sdcard.img", std::string(4096, 's'));
    WriteToFile(base_dir / "stray.img", std::string(4096, 'x'));

    ASSERT_OK_AND_ASSIGN(auto avd, Avd::Load({.opts = opts_,
                                              .user_paths = paths_,
                                              .name = "ro_session_avd",
                                              .content_override = base_dir}));
    EXPECT_EQ(avd->GetContentPath(), base_dir);

    ASSERT_OK(avd->PrepareWritableState({.read_only = true, .tmp_directory = tmp_->Path() / "tmp"}));

    const fs::path ro_temp_dir = avd->GetContentPath();
    EXPECT_NE(ro_temp_dir, base_dir);
    EXPECT_TRUE(base::file::is_dir(ro_temp_dir));
    EXPECT_FALSE(base::file::exists(base_dir / CORE_HARDWARE_INI));
    EXPECT_TRUE(base::file::exists(ro_temp_dir / CORE_HARDWARE_INI));

    // Lock files, subdirectories, and snapshots.qcow2 are skipped.
    EXPECT_FALSE(base::file::exists(ro_temp_dir / MULTIINSTANCE_LOCK));
    EXPECT_FALSE(base::file::exists(ro_temp_dir / "snapshots"));
    EXPECT_FALSE(base::file::exists(ro_temp_dir / "snapshots.qcow2"));

    // Existing .qcow2 files get stacked QCoW2 overlays with no .img placeholders.
    EXPECT_FALSE(base::file::exists(ro_temp_dir / "userdata-qemu.img"));
    EXPECT_THAT(::goldfish::fsimage::ReadQcow2BackingPath(ro_temp_dir / "userdata-qemu.img.qcow2"),
                IsOkAndHolds(base_dir / "userdata-qemu.img.qcow2"));
    EXPECT_THAT(::goldfish::fsimage::ReadQcow2BackingPath(ro_temp_dir / "encryptionkey.img.qcow2"),
                IsOkAndHolds(base_dir / "encryptionkey.img.qcow2"));

    // Known unwrapped disk .img (sdcard.img) gets a QCoW2 overlay onto base sdcard.img with no
    // .img placeholder, while unrelated .img files are ignored and base_dir stays untouched.
    EXPECT_FALSE(base::file::exists(ro_temp_dir / "sdcard.img"));
    EXPECT_THAT(::goldfish::fsimage::ReadQcow2BackingPath(ro_temp_dir / "sdcard.img.qcow2"),
                IsOkAndHolds(base_dir / "sdcard.img"));
    EXPECT_FALSE(base::file::exists(base_dir / "sdcard.img.qcow2"));
    EXPECT_FALSE(base::file::exists(ro_temp_dir / "stray.img"));
    EXPECT_FALSE(base::file::exists(ro_temp_dir / "stray.img.qcow2"));

    // Copied qemu-version.txt preserves GetLastRunQemuVersion() while keeping base_dir untouched.
    EXPECT_THAT(avd->GetLastRunQemuVersion(), IsOkAndHolds(10));
    ASSERT_OK(avd->SetLastRunQemuVersion(99));
    EXPECT_THAT(base::file::read_whole_file(base_dir / AVD_QEMU_VERSION_FILENAME, /*binary=*/false),
                IsOkAndHolds("10"));

    // Destroying the Avd instance deletes its ephemeral session directory.
    avd.reset();
    EXPECT_FALSE(base::file::exists(ro_temp_dir));
}

TEST_F(AvdTest, ReadOnlyPrepareWritableStateSupportsMissingBaseDirAndConcurrentSessions) {
    // 1. State 1: Platform build where <ANDROID_PRODUCT_OUT>/avd.tmp does not exist yet.
    const fs::path build_out = tmp_->Path() / "product_out";
    tmp_->MakeSubDir("product_out");
    tmp_->MakeSubDir("product_out/system");
    tmp_->MakeSubDir("product_out/data");
    WriteToFile(build_out / "system" / "build.prop",
                "ro.system.build.version.sdk=36\nro.product.cpu.abi=x86_64");
    WriteToFile(build_out / "advancedFeatures.ini", "");
    WriteToFile(build_out / "VerifiedBootParams.textproto", "");
    WriteToFile(build_out / "kernel_cmdline.txt", "");
    WriteToFile(build_out / "kernel-ranchu", "");
    WriteToFile(build_out / "ramdisk-qemu.img", "");
    WriteToFile(build_out / "system-qemu.img", "");
    WriteToFile(build_out / "vendor-qemu.img", "");
    WriteToFile(build_out / "encryptionkey.img", "");
    WriteToFile(build_out / "config.ini", "abi.type=x86_64\ntarget=android-36");
    {
        ASSERT_OK_AND_ASSIGN(auto build_avd, Avd::Load({.opts = opts_,
                                                        .user_paths = paths_,
                                                        .name = "aosp_cf_x86_64",
                                                        .android_build_out = build_out}));
        EXPECT_FALSE(base::file::exists(build_out / "avd.tmp"));

        ASSERT_OK(build_avd->PrepareWritableState(
                {.read_only = true, .tmp_directory = tmp_->Path() / "tmp"}));
        const fs::path ro_dir = build_avd->GetContentPath();
        EXPECT_NE(ro_dir, build_out / "avd.tmp");
        EXPECT_FALSE(base::file::exists(build_out / "avd.tmp"));
        EXPECT_TRUE(base::file::exists(ro_dir / CORE_HARDWARE_INI));

        build_avd.reset();
        EXPECT_FALSE(base::file::exists(ro_dir));
    }

    // 2. Concurrent -read-only sessions on the same AVD acquire shared locks, get distinct
    // ephemeral directories, and tear down independently without mutating base_dir.
    const fs::path base_dir = CreateTestAvd("concurrent_ro_avd", "android-37", 37);
    WriteToFile(base_dir / "userdata.img", std::string(4096, 'u'));
    ASSERT_OK(::goldfish::fsimage::CreateQcow2Overlay(base_dir / "userdata.img.qcow2",
                                                      base_dir / "userdata.img"));

    ASSERT_OK_AND_ASSIGN(auto lock1, AvdSessionLock::Acquire(base_dir, "concurrent_ro_avd",
                                                             {.read_only = true}));
    ASSERT_OK_AND_ASSIGN(auto lock2, AvdSessionLock::Acquire(base_dir, "concurrent_ro_avd",
                                                             {.read_only = true}));
    ASSERT_OK_AND_ASSIGN(auto avd1, LoadAvd("concurrent_ro_avd"));
    ASSERT_OK_AND_ASSIGN(auto avd2, LoadAvd("concurrent_ro_avd"));
    ASSERT_OK(avd1->PrepareWritableState({.read_only = true, .tmp_directory = tmp_->Path() / "tmp"}));
    ASSERT_OK(avd2->PrepareWritableState({.read_only = true, .tmp_directory = tmp_->Path() / "tmp"}));

    const fs::path ro_dir1 = avd1->GetContentPath();
    const fs::path ro_dir2 = avd2->GetContentPath();
    EXPECT_NE(ro_dir1, ro_dir2);
    EXPECT_THAT(::goldfish::fsimage::ReadQcow2BackingPath(ro_dir1 / "userdata.img.qcow2"),
                IsOkAndHolds(base_dir / "userdata.img.qcow2"));
    EXPECT_THAT(::goldfish::fsimage::ReadQcow2BackingPath(ro_dir2 / "userdata.img.qcow2"),
                IsOkAndHolds(base_dir / "userdata.img.qcow2"));

    avd1.reset();
    EXPECT_FALSE(base::file::exists(ro_dir1));
    EXPECT_TRUE(base::file::is_dir(ro_dir2));
    avd2.reset();
    EXPECT_FALSE(base::file::exists(ro_dir2));
}

TEST_F(AvdTest, ReadOnlyPrepareWritableStateWrapsAllUnwrappedLocalDisksAndRollsBackOnCorruptQcow2) {
    // 1. States 2 & 6: All unwrapped local disk .img files (userdata.img, sdcard.emu.img,
    // cache.img) receive initial .qcow2 overlays without .img placeholders.
    const fs::path wiped_dir = CreateTestAvd("wiped_ro_avd", "android-37", 37);
    WriteToFile(wiped_dir / "userdata.img", std::string(4096, 'u'));
    WriteToFile(wiped_dir / "sdcard.emu.img", std::string(4096, 'e'));
    WriteToFile(wiped_dir / "cache.img", std::string(4096, 'c'));

    ASSERT_OK_AND_ASSIGN(auto wiped_avd, LoadAvd("wiped_ro_avd"));
    ASSERT_OK(wiped_avd->PrepareWritableState(
            {.read_only = true, .tmp_directory = tmp_->Path() / "tmp"}));
    const fs::path wiped_ro_dir = wiped_avd->GetContentPath();
    for (const char* name : {"userdata.img", "sdcard.emu.img", "cache.img"}) {
        SCOPED_TRACE(name);
        EXPECT_FALSE(base::file::exists(wiped_ro_dir / name));
        EXPECT_FALSE(base::file::exists(wiped_dir / absl::StrCat(name, ".qcow2")));
        EXPECT_THAT(::goldfish::fsimage::ReadQcow2BackingPath(wiped_ro_dir /
                                                              absl::StrCat(name, ".qcow2")),
                    IsOkAndHolds(wiped_dir / name));
    }

    // 2. State 7: Base AVD is itself a .qcow2-only shallow clone (no .img files in clone_dir).
    const fs::path clone_dir = CreateTestAvd("clone_ro_avd", "android-37", 37);
    ASSERT_OK(::goldfish::fsimage::CreateQcow2Overlay(clone_dir / "userdata.img.qcow2",
                                                      wiped_dir / "userdata.img"));
    ASSERT_OK_AND_ASSIGN(auto clone_avd, LoadAvd("clone_ro_avd"));
    ASSERT_OK(clone_avd->PrepareWritableState(
            {.read_only = true, .tmp_directory = tmp_->Path() / "tmp"}));
    EXPECT_TRUE(::goldfish::fsimage::IsValidQcow2Image(clone_avd->GetContentPath() /
                                                       "userdata.img.qcow2"));
    EXPECT_THAT(::goldfish::fsimage::ReadQcow2BackingPath(clone_avd->GetContentPath() /
                                                          "userdata.img.qcow2"),
                IsOkAndHolds(clone_dir / "userdata.img.qcow2"));
    EXPECT_THAT(clone_avd->PrepareWritableState(
                        {.read_only = true, .tmp_directory = tmp_->Path() / "tmp"}),
                StatusIs(absl::StatusCode::kFailedPrecondition,
                         ::testing::HasSubstr("already initialized for AVD 'clone_ro_avd'")));

    // 3. Corrupt .qcow2 in base_dir aborts PrepareWritableState and leaves GetContentPath() intact.
    WriteToFile(clone_dir / "corrupt.qcow2", "not a qcow2 header");
    ASSERT_OK_AND_ASSIGN(auto bad_avd, LoadAvd("clone_ro_avd"));
    EXPECT_THAT(bad_avd->PrepareWritableState(
                        {.read_only = true, .tmp_directory = tmp_->Path() / "tmp"}),
                StatusIs(absl::StatusCode::kInvalidArgument,
                         ::testing::HasSubstr("Failed to populate -read-only session directory")));
    EXPECT_EQ(bad_avd->GetContentPath(), clone_dir);
}

TEST_F(AvdTest, CreationTimeForNamedAvdAndPreservationAcrossModes) {
    const absl::Time before_create = absl::Now();
    const fs::path unicode_dir = tmp_->Path() / "测试_🚀_é" / "unicode_avd.avd";
    const fs::path ini_path = paths_.avd_directory / "unicode_avd.ini";
    ASSERT_OK(base::file::mkdir_recursive(unicode_dir / "data", 0755));
    WriteToFile(ini_path, absl::StrCat("path=", unicode_dir.string()));
    WriteToFile(unicode_dir / "config.ini", "target=android-30\nimage.sysdir.1=sysimg");
    const absl::Time after_create = absl::Now();

    // Backdate `<name>.ini` (-120s) and advance `<avd>/data` (+600s) so birth-time
    // platforms verify `<avd>` birth time takes precedence, while platforms without
    // birth time (e.g. Linux glibc 2.17) verify `<name>.ini` mtime is used rather
    // than `<avd>/data` or runtime session directories.
    std::error_code ec;
    const auto fs_now = fs::file_time_type::clock::now();
    fs::last_write_time(ini_path, fs_now - std::chrono::seconds(120), ec);
    ASSERT_FALSE(ec) << ec.message();
    fs::last_write_time(unicode_dir / "data", fs_now + std::chrono::seconds(600), ec);
    ASSERT_FALSE(ec) << ec.message();

    ASSERT_OK_AND_ASSIGN(auto avd, LoadAvd("unicode_avd"));
    const std::optional<absl::Time> initial_time = avd->CreationTime();
    ASSERT_TRUE(initial_time.has_value());
    if (const auto dir_ctime = base::file::creation_time(unicode_dir); dir_ctime.ok()) {
        EXPECT_EQ(*initial_time, *dir_ctime);
        EXPECT_GE(*initial_time, before_create - absl::Seconds(5));
        EXPECT_LE(*initial_time, after_create + absl::Seconds(5));
    } else {
        ASSERT_OK_AND_ASSIGN(const absl::Time ini_mtime, base::file::last_write_time(ini_path));
        EXPECT_EQ(*initial_time, ini_mtime);
    }

    // Switching to an ephemeral -read-only directory keeps the base AVD's creation time.
    ASSERT_OK(avd->PrepareWritableState({.read_only = true, .tmp_directory = paths_.tmp_directory}));
    EXPECT_NE(avd->GetContentPath(), unicode_dir);
    EXPECT_EQ(avd->CreationTime(), initial_time);

    // Wiping data keeps the base AVD's creation time.
    ASSERT_OK_AND_ASSIGN(auto wiped_avd, LoadAvd("unicode_avd"));
    ASSERT_OK(wiped_avd->PrepareWritableState({.wipe_data = true}));
    EXPECT_EQ(wiped_avd->CreationTime(), initial_time);

    // Existing and uncreated -datadir overrides both keep the base AVD's creation time.
    const fs::path existing_datadir = tmp_->Path() / "测试_🚀_é" / "existing_datadir";
    ASSERT_OK(base::file::mkdir_recursive(existing_datadir, 0755));
    fs::last_write_time(existing_datadir, fs_now + std::chrono::seconds(300), ec);
    ASSERT_FALSE(ec) << ec.message();
    for (const fs::path& override_dir :
         {existing_datadir, tmp_->Path() / "测试_🚀_é" / "new_datadir"}) {
        ASSERT_OK_AND_ASSIGN(auto datadir_avd, Avd::Load({.opts = opts_,
                                                          .user_paths = paths_,
                                                          .name = "unicode_avd",
                                                          .content_override = override_dir}));
        EXPECT_EQ(datadir_avd->CreationTime(), initial_time);
    }
}

TEST_F(AvdTest, ReadOnlyPrepareWritableStateUsesExplicitTmpDirectoryWithoutReadingAndroidTmp) {
    if (!android::base::System::IsUtf8CodePage()) {
        GTEST_SKIP() << "Requires active UTF-8 code page for non-ASCII paths";
    }
    CreateTestAvd("custom_tmp_ro_avd", "android-37", 37);

    const fs::path resolved_tmp = tmp_->Path() / "测试_🚀_é_resolved_tmp";
    ASSERT_OK(base::file::EnsurePrivateDir(resolved_tmp));
    sys_->EnvSet("ANDROID_TMP", (tmp_->Path() / "ignored_env_tmp").string());

    ASSERT_OK_AND_ASSIGN(auto avd, LoadAvd("custom_tmp_ro_avd"));
    ASSERT_OK(avd->PrepareWritableState({.read_only = true, .tmp_directory = resolved_tmp}));
    const fs::path ro_dir = avd->GetContentPath();
    EXPECT_EQ(ro_dir.parent_path(), resolved_tmp);
    EXPECT_FALSE(base::file::exists(tmp_->Path() / "ignored_env_tmp"));

    avd.reset();
    EXPECT_FALSE(base::file::exists(ro_dir));
}

}  // namespace android::goldfish::avd
