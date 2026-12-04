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

#include "user_data_drive.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <optional>
#include <string>

#include "absl/status/status.h"
#include "absl/status/status_matchers.h"
#include "absl/strings/str_cat.h"

#include "android/base/testing/test_system.h"
#include "android/base/testing/test_temp_dir.h"
#include "android/goldfish/hardware_config.h"
#include "android/status/status_matcher_macros.h"
#include "goldfish/adb/adbkey.h"
#include "goldfish/adb/testing/adbkey_test_support.h"
#include "goldfish/file/file.h"
#include "mock_avd.h"

namespace android::goldfish {
namespace {

using ::absl_testing::IsOkAndHolds;
using ::absl_testing::StatusIs;
using ::android::base::TestTempDir;
using ::goldfish::adb::testing::CreateStubAdbExecutable;
using ::goldfish::adb::testing::GenerateTestAdbPrivateKey;
using ::goldfish::adb::testing::ScopedFakeAdbKeygen;
using ::testing::HasSubstr;
using ::testing::Return;
using ::testing::ReturnRef;

class UserDataDriveTest : public ::testing::Test {
  protected:
    void SetUp() override {
        ASSERT_TRUE(tmp_dir_.MakeSubDir("user"));
        ASSERT_TRUE(tmp_dir_.MakeSubDir("init_data"));
        user_dir_ = tmp_dir_.MakeSubPath("user");
        init_data_dir_ = tmp_dir_.MakeSubPath("init_data");

        EXPECT_CALL(mock_avd_, Hw()).WillRepeatedly(ReturnRef(hw_));
        EXPECT_CALL(mock_avd_, GetContentPath()).WillRepeatedly(Return(user_dir_));
        EXPECT_CALL(mock_avd_, ApiLevel()).WillRepeatedly(Return(35));
    }

    TestTempDir tmp_dir_{"user_data_drive_test"};
    fs::path user_dir_;
    fs::path init_data_dir_;
    HardwareConfig hw_;
    MockAvd mock_avd_;
};

TEST_F(UserDataDriveTest, InitDataNotADirectoryReturnsInvalidArgument) {
    const fs::path non_existent = tmp_dir_.MakeSubPath("does_not_exist");
    EXPECT_THAT(prepareUserdataSrcDir(mock_avd_, non_existent, {}),
                StatusIs(absl::StatusCode::kInvalidArgument, HasSubstr(non_existent.string())));

    ASSERT_TRUE(tmp_dir_.MakeSubFile("some_file"));
    const fs::path regular_file = tmp_dir_.MakeSubPath("some_file");
    EXPECT_THAT(prepareUserdataSrcDir(mock_avd_, regular_file, {}),
                StatusIs(absl::StatusCode::kInvalidArgument, HasSubstr(regular_file.string())));
}

TEST_F(UserDataDriveTest, EmptyDataDiskMarkerReturnsNullopt) {
    ASSERT_TRUE(tmp_dir_.MakeSubFile("init_data/empty_data_disk"));
    EXPECT_THAT(prepareUserdataSrcDir(mock_avd_, init_data_dir_, {}), IsOkAndHolds(std::nullopt));
}

TEST_F(UserDataDriveTest, Api30WithEmptyDataDiskMarkerStillWritesAdbKey) {
    ASSERT_TRUE(tmp_dir_.MakeSubFile("init_data/empty_data_disk"));
    const fs::path android_user_dir = tmp_dir_.MakeSubPath(".android");
    ASSERT_OK(base::file::mkdir_recursive(android_user_dir, 0750));
    const fs::path privkey_path = android_user_dir / "adbkey";
    ASSERT_TRUE(GenerateTestAdbPrivateKey(privkey_path));

    std::string expected_pubkey;
    ASSERT_TRUE(::goldfish::adb::PubkeyFromPrivkey(privkey_path, &expected_pubkey));

    EXPECT_CALL(mock_avd_, ApiLevel()).WillRepeatedly(Return(30));

    UserPaths user_paths;
    user_paths.user_directory = android_user_dir;

    const fs::path scratch_dir = user_dir_ / "data";
    EXPECT_THAT(prepareUserdataSrcDir(mock_avd_, init_data_dir_, user_paths),
                IsOkAndHolds(std::optional<fs::path>(scratch_dir)));
    EXPECT_FALSE(base::file::exists(scratch_dir / "empty_data_disk"));
    EXPECT_THAT(base::file::read_whole_file(scratch_dir / "misc" / "adb" / "adb_keys",
                                            /*binary=*/false),
                IsOkAndHolds(absl::StrCat(expected_pubkey, "\n")));
}

TEST_F(UserDataDriveTest, NoMarkerCopiesInitDataAndWritesAdbKey) {
    base::TestSystem sys("");
    const fs::path unicode_root = tmp_dir_.MakeSubPath("测试_🚀_é");
    const fs::path avd_content_dir = unicode_root / "avd_content";
    const fs::path init_data = unicode_root / "system_data";
    const fs::path android_user_dir = unicode_root / ".android";

    ASSERT_OK(base::file::mkdir_recursive(avd_content_dir / "data", 0755));
    ASSERT_OK(base::file::touch(avd_content_dir / "data" / "stale.txt"));
    ASSERT_OK(base::file::mkdir_recursive(init_data / "app" / "ApiDemos", 0755));
    {
        std::ofstream ofs(init_data / "app" / "ApiDemos" / "ApiDemos.apk");
        ofs << "fake-apk-payload";
    }
    ASSERT_OK(base::file::mkdir_recursive(android_user_dir, 0750));
    const fs::path privkey_path = android_user_dir / "adbkey";
    ASSERT_TRUE(GenerateTestAdbPrivateKey(privkey_path));

    std::string expected_pubkey;
    ASSERT_TRUE(::goldfish::adb::PubkeyFromPrivkey(privkey_path, &expected_pubkey));

    EXPECT_CALL(mock_avd_, GetContentPath()).WillRepeatedly(Return(avd_content_dir));
    EXPECT_CALL(mock_avd_, ApiLevel()).WillRepeatedly(Return(30));

    UserPaths user_paths;
    user_paths.user_directory = android_user_dir;

    const fs::path scratch_dir = avd_content_dir / "data";
    EXPECT_THAT(prepareUserdataSrcDir(mock_avd_, init_data, user_paths),
                IsOkAndHolds(std::optional<fs::path>(scratch_dir)));

    EXPECT_FALSE(base::file::exists(scratch_dir / "stale.txt"));
    EXPECT_THAT(base::file::read_whole_file(scratch_dir / "app" / "ApiDemos" / "ApiDemos.apk",
                                            /*binary=*/false),
                IsOkAndHolds("fake-apk-payload"));

    const fs::path guest_adb_dir = scratch_dir / "misc" / "adb";
    const fs::path guest_adb_keys = guest_adb_dir / "adb_keys";
    EXPECT_TRUE(base::file::is_dir(guest_adb_dir));
    EXPECT_THAT(base::file::read_whole_file(guest_adb_keys, /*binary=*/false),
                IsOkAndHolds(absl::StrCat(expected_pubkey, "\n")));
#ifndef _WIN32
    EXPECT_THAT(base::file::mode(guest_adb_dir), IsOkAndHolds(0750U));
    EXPECT_THAT(base::file::mode(guest_adb_keys), IsOkAndHolds(0640U));
#endif
}

TEST_F(UserDataDriveTest, NoMarkerGeneratesMissingAdbKeyAndWritesAdbKeys) {
    base::TestSystem sys("");
    const fs::path home_dir = tmp_dir_.MakeSubPath("home");
    const fs::path android_user_dir = home_dir / ".android";
    const fs::path sdk_dir = tmp_dir_.MakeSubPath("sdk");
    sys.SetHomeDirectory(home_dir);
    CreateStubAdbExecutable(sdk_dir / "platform-tools");

    ScopedFakeAdbKeygen fake_keygen;

    UserPaths user_paths;
    user_paths.user_directory = android_user_dir;
    user_paths.sdk_directory = sdk_dir;

    EXPECT_CALL(mock_avd_, ApiLevel()).WillRepeatedly(Return(29));
    const fs::path scratch_dir = user_dir_ / "data";
    EXPECT_THAT(prepareUserdataSrcDir(mock_avd_, init_data_dir_, user_paths),
                IsOkAndHolds(std::optional<fs::path>(scratch_dir)));

    EXPECT_EQ(fake_keygen.invocations(), 1);
    std::string expected_pubkey;
    ASSERT_TRUE(::goldfish::adb::PubkeyFromPrivkey(android_user_dir / "adbkey", &expected_pubkey));
    EXPECT_THAT(base::file::read_whole_file(scratch_dir / "misc" / "adb" / "adb_keys",
                                            /*binary=*/false),
                IsOkAndHolds(absl::StrCat(expected_pubkey, "\n")));
}

TEST_F(UserDataDriveTest, NoMarkerWithoutUserDirStillCopiesInitData) {
    ASSERT_TRUE(tmp_dir_.MakeSubDir("init_data/local/tmp"));
    ASSERT_TRUE(tmp_dir_.MakeSubFile("init_data/local/tmp/marker.txt"));

    EXPECT_CALL(mock_avd_, ApiLevel()).WillRepeatedly(Return(28));
    const fs::path scratch_dir = user_dir_ / "data";
    EXPECT_THAT(prepareUserdataSrcDir(mock_avd_, init_data_dir_, {}),
                IsOkAndHolds(std::optional<fs::path>(scratch_dir)));
    EXPECT_TRUE(base::file::exists(scratch_dir / "local" / "tmp" / "marker.txt"));
    EXPECT_FALSE(base::file::exists(scratch_dir / "misc" / "adb" / "adb_keys"));
}

TEST_F(UserDataDriveTest, GenericFoldableSkipsPixelFoldConfigEvenWhenPresent) {
    hw_.hw_sensor_hinge = true;
    EXPECT_CALL(mock_avd_, ApiLevel()).WillRepeatedly(Return(35));
    ASSERT_TRUE(tmp_dir_.MakeSubFile("init_data/empty_data_disk"));
    ASSERT_TRUE(tmp_dir_.MakeSubDir("init_data/misc/pixel_9_pro_fold"));
    ASSERT_TRUE(tmp_dir_.MakeSubFile("init_data/misc/pixel_9_pro_fold/display_settings.xml"));

    for (const char* device_name : {"", "Generic Foldable"}) {
        hw_.hw_device_name = device_name;
        EXPECT_THAT(prepareUserdataSrcDir(mock_avd_, init_data_dir_, {}),
                    IsOkAndHolds(std::nullopt));
        EXPECT_FALSE(base::file::exists(user_dir_ / "data"));
    }
}

TEST_F(UserDataDriveTest, PixelFoldMissingFoldDirWithEmptyDataDiskReturnsNullopt) {
    hw_.hw_sensor_hinge = true;
    hw_.hw_device_name = "pixel_9_pro_fold";
    EXPECT_CALL(mock_avd_, ApiLevel()).WillRepeatedly(Return(37));
    ASSERT_TRUE(tmp_dir_.MakeSubFile("init_data/empty_data_disk"));

    EXPECT_THAT(prepareUserdataSrcDir(mock_avd_, init_data_dir_, {}), IsOkAndHolds(std::nullopt));
    EXPECT_FALSE(base::file::exists(user_dir_ / "data"));
}

TEST_F(UserDataDriveTest, PixelFoldMissingFoldDirSkipsFoldConfigAndCopiesInitData) {
    hw_.hw_sensor_hinge = true;
    hw_.hw_device_name = "pixel_9_pro_fold";
    EXPECT_CALL(mock_avd_, ApiLevel()).WillRepeatedly(Return(37));
    ASSERT_TRUE(tmp_dir_.MakeSubDir("init_data/misc/GoldfishSkinConfig"));
    ASSERT_TRUE(tmp_dir_.MakeSubFile("init_data/misc/GoldfishSkinConfig/config.xml"));

    const fs::path data_dir = user_dir_ / "data";
    EXPECT_THAT(prepareUserdataSrcDir(mock_avd_, init_data_dir_, {}),
                IsOkAndHolds(std::optional<fs::path>(data_dir)));
    EXPECT_TRUE(base::file::exists(data_dir / "misc" / "GoldfishSkinConfig" / "config.xml"));
    EXPECT_FALSE(base::file::exists(data_dir / "system"));

    // A non-directory entry at misc/pixel_9_pro_fold is also ignored rather than failing startup.
    ASSERT_TRUE(tmp_dir_.MakeSubFile("init_data/misc/pixel_9_pro_fold"));
    EXPECT_THAT(prepareUserdataSrcDir(mock_avd_, init_data_dir_, {}),
                IsOkAndHolds(std::optional<fs::path>(data_dir)));
    EXPECT_FALSE(base::file::exists(data_dir / "system"));
}

TEST_F(UserDataDriveTest, Pixel10ProFoldPrefersMatchingConfigDir) {
    hw_.hw_sensor_hinge = true;
    hw_.hw_device_name = "pixel_10_pro_fold";
    EXPECT_CALL(mock_avd_, ApiLevel()).WillRepeatedly(Return(37));

    ASSERT_TRUE(tmp_dir_.MakeSubDir("init_data/misc/pixel_9_pro_fold"));
    {
        std::ofstream ofs(tmp_dir_.MakeSubPath("init_data/misc/pixel_9_pro_fold") /
                          "display_settings.xml");
        ofs << "<pixel-9-pro-fold/>";
    }
    ASSERT_TRUE(tmp_dir_.MakeSubDir("init_data/misc/pixel_10_pro_fold"));
    {
        std::ofstream ofs(tmp_dir_.MakeSubPath("init_data/misc/pixel_10_pro_fold") /
                          "display_settings.xml");
        ofs << "<pixel-10-pro-fold/>";
    }

    const fs::path scratch_dir = tmp_dir_.MakeSubPath("user/data");
    EXPECT_THAT(prepareUserdataSrcDir(mock_avd_, init_data_dir_, {}),
                IsOkAndHolds(std::optional<fs::path>(scratch_dir)));
    EXPECT_THAT(base::file::read_whole_file(scratch_dir / "system" / "display_settings.xml",
                                            /*binary=*/false),
                IsOkAndHolds("<pixel-10-pro-fold/>"));
}

TEST_F(UserDataDriveTest, PixelFold2AndGenericPixelFoldProfilesAreSupported) {
    hw_.hw_sensor_hinge = true;
    EXPECT_CALL(mock_avd_, ApiLevel()).WillRepeatedly(Return(35));

    ASSERT_TRUE(tmp_dir_.MakeSubDir("init_data/misc/pixel_fold2"));
    {
        std::ofstream ofs(tmp_dir_.MakeSubPath("init_data/misc/pixel_fold2") /
                          "display_settings.xml");
        ofs << "<pixel-fold2/>";
    }
    ASSERT_TRUE(tmp_dir_.MakeSubDir("init_data/misc/pixel_9_pro_fold"));
    {
        std::ofstream ofs(tmp_dir_.MakeSubPath("init_data/misc/pixel_9_pro_fold") /
                          "display_settings.xml");
        ofs << "<pixel-9-pro-fold/>";
    }
    {
        std::ofstream ofs(tmp_dir_.MakeSubPath("init_data/misc/pixel_9_pro_fold") /
                          "extra_feature.xml");
        ofs << "<extra-feature/>";
    }

    const fs::path scratch_dir = tmp_dir_.MakeSubPath("user/data");
    hw_.hw_device_name = "pixel_fold2";
    EXPECT_THAT(prepareUserdataSrcDir(mock_avd_, init_data_dir_, {}),
                IsOkAndHolds(std::optional<fs::path>(scratch_dir)));
    EXPECT_THAT(base::file::read_whole_file(scratch_dir / "system" / "display_settings.xml",
                                            /*binary=*/false),
                IsOkAndHolds("<pixel-fold2/>"));
    EXPECT_THAT(base::file::read_whole_file(scratch_dir / "system" / "extra_feature.xml",
                                            /*binary=*/false),
                IsOkAndHolds("<extra-feature/>"));

    for (const char* device_name :
         {"generic pixel_fold", "foldable_4_3", "foldable_1_1", "resizable"}) {
        hw_.hw_device_name = device_name;
        EXPECT_THAT(prepareUserdataSrcDir(mock_avd_, init_data_dir_, {}),
                    IsOkAndHolds(std::optional<fs::path>(scratch_dir)));
        EXPECT_THAT(base::file::read_whole_file(scratch_dir / "system" / "display_settings.xml",
                                                /*binary=*/false),
                    IsOkAndHolds("<pixel-9-pro-fold/>"));
    }
}

TEST_F(UserDataDriveTest, HingeSensorCopiesFoldDataAndWipesStaleScratchDir) {
    hw_.hw_sensor_hinge = true;
    hw_.hw_device_name = "pixel_9_pro_fold";

    ASSERT_TRUE(tmp_dir_.MakeSubDir("user/data"));
    ASSERT_TRUE(tmp_dir_.MakeSubFile("user/data/stale.txt"));
    const fs::path scratch_dir = tmp_dir_.MakeSubPath("user/data");
    const fs::path stale_file = tmp_dir_.MakeSubPath("user/data/stale.txt");

    ASSERT_TRUE(tmp_dir_.MakeSubDir("init_data/misc/pixel_9_pro_fold"));
    const fs::path fold_src_dir = tmp_dir_.MakeSubPath("init_data/misc/pixel_9_pro_fold");
    {
        std::ofstream ofs(fold_src_dir / "display_settings.xml");
        ofs << "<display-settings/>";
    }

    EXPECT_THAT(prepareUserdataSrcDir(mock_avd_, init_data_dir_, {}),
                IsOkAndHolds(std::optional<fs::path>(scratch_dir)));

    EXPECT_FALSE(base::file::exists(stale_file));
    const fs::path copied_file = scratch_dir / "system" / "display_settings.xml";
    EXPECT_TRUE(base::file::exists(copied_file));

    std::string content;
    std::ifstream ifs(copied_file);
    ifs >> content;
    EXPECT_EQ(content, "<display-settings/>");
}

TEST_F(UserDataDriveTest, Api34HingeSensorFallsBackToPixelFoldDirAndApi33SkipsFoldData) {
    hw_.hw_sensor_hinge = true;
    hw_.hw_device_name = "pixel_9_pro_fold";
    ASSERT_TRUE(tmp_dir_.MakeSubDir("init_data/misc/pixel_fold"));
    {
        std::ofstream ofs(tmp_dir_.MakeSubPath("init_data/misc/pixel_fold") /
                          "display_settings.xml");
        ofs << "<api34-fold/>";
    }

    EXPECT_CALL(mock_avd_, ApiLevel()).WillRepeatedly(Return(34));
    const fs::path scratch_dir = tmp_dir_.MakeSubPath("user/data");
    EXPECT_THAT(prepareUserdataSrcDir(mock_avd_, init_data_dir_, {}),
                IsOkAndHolds(std::optional<fs::path>(scratch_dir)));
    EXPECT_TRUE(base::file::exists(scratch_dir / "system" / "display_settings.xml"));

    // API <= 33 does not use pixel_fold dual-display userdata initialization.
    EXPECT_CALL(mock_avd_, ApiLevel()).WillRepeatedly(Return(33));
    ASSERT_TRUE(tmp_dir_.MakeSubFile("init_data/empty_data_disk"));
    EXPECT_THAT(prepareUserdataSrcDir(mock_avd_, init_data_dir_, {}), IsOkAndHolds(std::nullopt));
}

}  // namespace
}  // namespace android::goldfish
