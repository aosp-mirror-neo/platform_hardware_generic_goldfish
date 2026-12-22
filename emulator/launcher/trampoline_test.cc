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

#include "trampoline.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <cstdio>
#include <memory>

#include "absl/status/status.h"

#include "android/base/bazel_info.h"
#include "android/base/testing/test_system.h"
#include "android/goldfish/mock_avd.h"

using android::base::TestSystem;
using android::goldfish::MockAvd;
using android::goldfish::ShouldTrampolineToQemu2;
using android::goldfish::TranslateQemu2Args;
using ::testing::ElementsAre;
using ::testing::Return;

TEST(TrampolineTest, shouldTrampolineIfApiLevelIsLessThan24) {
    TestSystem sys("bin", "myhome");
    sys.EnvSet("AEMU_NO_TRAMPOLINE", "");

    auto avd = std::make_unique<MockAvd>();
    EXPECT_CALL(*avd, DeviceType()).WillRepeatedly(Return(android::goldfish::DeviceType::kPhone));
    EXPECT_CALL(*avd, ApiLevel()).WillRepeatedly(Return(23));

    EXPECT_TRUE(ShouldTrampolineToQemu2(std::move(avd)));
}

TEST(TrampolineTest, shouldNotTrampolinePhoneDevicesForSupportedApiLevels) {
    TestSystem sys("bin", "myhome");
    sys.EnvSet("AEMU_NO_TRAMPOLINE", "");

    for (int api : {24, 28, 29, 30, 34, 36, 37, 38}) {
        auto avd = std::make_unique<MockAvd>();
        EXPECT_CALL(*avd, DeviceType())
                .WillRepeatedly(Return(android::goldfish::DeviceType::kPhone));
        EXPECT_CALL(*avd, ApiLevel()).WillRepeatedly(Return(api));

        EXPECT_FALSE(ShouldTrampolineToQemu2(std::move(avd))) << "api=" << api;
    }
}

TEST(TrampolineTest, shouldNotTrampolineIfEnvVarIsSet) {
    TestSystem sys("bin", "myhome");
    sys.EnvSet("AEMU_NO_TRAMPOLINE", "1");

    auto avd = std::make_unique<MockAvd>();
    EXPECT_CALL(*avd, ApiLevel()).Times(0);

    EXPECT_FALSE(ShouldTrampolineToQemu2(std::move(avd)));
}

TEST(TrampolineTest, shouldTrampolineIfForcedVersionIs2) {
    TestSystem sys("bin", "myhome");
    sys.EnvSet("AEMU_NO_TRAMPOLINE", "");

    auto avd = std::make_unique<MockAvd>();
    EXPECT_CALL(*avd, ForcedTrampolineVersion()).WillRepeatedly(Return(2));

    EXPECT_TRUE(ShouldTrampolineToQemu2(std::move(avd)));
}

TEST(TrampolineTest, shouldNotTrampolineIfForcedVersionIs10OrGreater) {
    TestSystem sys("bin", "myhome");
    sys.EnvSet("AEMU_NO_TRAMPOLINE", "");

    auto avd = std::make_unique<MockAvd>();
    EXPECT_CALL(*avd, ForcedTrampolineVersion()).WillRepeatedly(Return(10));

    EXPECT_FALSE(ShouldTrampolineToQemu2(std::move(avd)));
}

TEST(TrampolineTest, shouldNotTrampolineIfLastRunVersionIs2) {
    TestSystem sys("bin", "myhome");
    sys.EnvSet("AEMU_NO_TRAMPOLINE", "");

    auto avd = std::make_unique<MockAvd>();
    EXPECT_CALL(*avd, ForcedTrampolineVersion()).WillRepeatedly(Return(0));
    EXPECT_CALL(*avd, DeviceType()).WillRepeatedly(Return(android::goldfish::DeviceType::kPhone));
    EXPECT_CALL(*avd, ApiLevel()).WillRepeatedly(Return(37));
    EXPECT_CALL(*avd, GetLastRunQemuVersion()).Times(0);

    EXPECT_FALSE(ShouldTrampolineToQemu2(std::move(avd)));
}

TEST(TrampolineTest, shouldTrampolineIfDeviceIsNotPhone) {
    TestSystem sys("bin", "myhome");
    sys.EnvSet("AEMU_NO_TRAMPOLINE", "");

    for (auto device_type :
         {android::goldfish::DeviceType::kTv, android::goldfish::DeviceType::kWear,
          android::goldfish::DeviceType::kAndroidAuto, android::goldfish::DeviceType::kDesktop,
          android::goldfish::DeviceType::kXr, android::goldfish::DeviceType::kGlasses}) {
        auto avd = std::make_unique<MockAvd>();
        EXPECT_CALL(*avd, ForcedTrampolineVersion()).WillRepeatedly(Return(0));
        EXPECT_CALL(*avd, DeviceType()).WillRepeatedly(Return(device_type));

        EXPECT_TRUE(ShouldTrampolineToQemu2(std::move(avd)));
    }
}

TEST(TrampolineTest, shouldNotTrampolineIfDeviceIsUnknownAndSupportedApi) {
    TestSystem sys("bin", "myhome");
    sys.EnvSet("AEMU_NO_TRAMPOLINE", "");

    for (int api : {24, 37}) {
        auto avd = std::make_unique<MockAvd>();
        EXPECT_CALL(*avd, ForcedTrampolineVersion()).WillRepeatedly(Return(0));
        EXPECT_CALL(*avd, DeviceType())
                .WillRepeatedly(Return(android::goldfish::DeviceType::kUnknown));
        EXPECT_CALL(*avd, ApiLevel()).WillRepeatedly(Return(api));

        EXPECT_FALSE(ShouldTrampolineToQemu2(std::move(avd))) << "api=" << api;
    }
}

TEST(TrampolineTest, shouldTrampolineIfAvdFailedToLoad) {
    TestSystem sys("bin", "myhome");
    sys.EnvSet("AEMU_NO_TRAMPOLINE", "");

    EXPECT_TRUE(ShouldTrampolineToQemu2(absl::InvalidArgumentError("Sysimg file error")));
}

TEST(TrampolineTest, shouldNotTrampolineIfAvdFailedToLoadAndEnvVarIsSet) {
    TestSystem sys("bin", "myhome");
    sys.EnvSet("AEMU_NO_TRAMPOLINE", "1");

    EXPECT_FALSE(ShouldTrampolineToQemu2(absl::InvalidArgumentError("Sysimg file error")));
}

#ifdef _WIN32
#define EXE ".exe"
#define EMULATOR "emulator.exe"
#else
#define EXE ""
#define EMULATOR "emulator"
#endif

fs::path FindFakeLauncherMain() {
    return android::base::Bazel::RunfilesPath(
            absl::StrCat("goldfish+/emulator/launcher/fake_launcher_main", EXE));
}

TEST(TrampolineDeathTest, trampolineToQemu2Success) {
    fs::path mock_src = FindFakeLauncherMain();
    ASSERT_FALSE(mock_src.empty()) << "Could not find fake_launcher_main in runfiles!";

    TestSystem sys("bin", "myhome");
    fs::path temp_dir = sys.GetTempRoot()->Path();
    fs::path launcher_dir = temp_dir / "nested" / "bin";
    fs::path dest = temp_dir / "emulator" / EMULATOR;

    fs::create_directories(dest.parent_path());
    fs::copy_file(mock_src, dest, fs::copy_options::overwrite_existing);
    fs::permissions(dest, fs::perms::owner_all | fs::perms::group_exec | fs::perms::others_exec);

    EXPECT_EXIT(android::goldfish::TrampolineToQemu2(launcher_dir, {},
                                                     [] {
                                                         std::fprintf(stderr,
                                                                      "BEFORE_EXEC_CALLED\n");
                                                         std::fflush(stderr);
                                                     })
                        .IgnoreError(),
                ::testing::ExitedWithCode(42), "BEFORE_EXEC_CALLED");
}

TEST(TrampolineDeathTest, trampolineToQemu2ArgsForwarded) {
    fs::path mock_src = FindFakeLauncherMain();
    ASSERT_FALSE(mock_src.empty()) << "Could not find fake_launcher_main in runfiles!";

    TestSystem sys("bin", "myhome");
    fs::path temp_dir = sys.GetTempRoot()->Path();
    fs::path launcher_dir = temp_dir / "nested" / "bin";
    fs::path dest = temp_dir / "emulator" / EMULATOR;

    fs::create_directories(dest.parent_path());
    fs::copy_file(mock_src, dest, fs::copy_options::overwrite_existing);
    fs::permissions(dest, fs::perms::owner_all | fs::perms::group_exec | fs::perms::others_exec);

    EXPECT_EXIT(
            android::goldfish::TrampolineToQemu2(launcher_dir, {"foo", "bar"}, [] {}).IgnoreError(),
            ::testing::ExitedWithCode(43), "");
}

TEST(TrampolineTest, translateQemu2ArgsLeavesArgsUnchangedWithoutTag) {
    EXPECT_THAT(TranslateQemu2Args({}), ::testing::IsEmpty());
    EXPECT_THAT(TranslateQemu2Args({"@wear_avd", "-no-window", "-gpu", "host"}),
                ElementsAre("@wear_avd", "-no-window", "-gpu", "host"));
    EXPECT_THAT(TranslateQemu2Args({"@wear_avd", "-qt-hide-window"}),
                ElementsAre("@wear_avd", "-qt-hide-window"));
    // Only "-tag <value>" pairs are tag options. Other spellings and dangling "-tag" stay intact.
    EXPECT_THAT(TranslateQemu2Args({"@wear_avd", "-no-window", "-tag=Studio"}),
                ElementsAre("@wear_avd", "-no-window", "-tag=Studio"));
    EXPECT_THAT(TranslateQemu2Args({"@wear_avd", "-no-window", "--tag=Studio"}),
                ElementsAre("@wear_avd", "-no-window", "--tag=Studio"));
    EXPECT_THAT(TranslateQemu2Args({"@wear_avd", "-no-window", "--tag", "Studio"}),
                ElementsAre("@wear_avd", "-no-window", "--tag", "Studio"));
    EXPECT_THAT(TranslateQemu2Args({"@wear_avd", "-no-window", "-tag"}),
                ElementsAre("@wear_avd", "-no-window", "-tag"));
    EXPECT_THAT(TranslateQemu2Args({"@wear_avd", "-no-window", "-tag", "-qemu", "-cpu", "host"}),
                ElementsAre("@wear_avd", "-no-window", "-tag", "-qemu", "-cpu", "host"));
    EXPECT_THAT(TranslateQemu2Args({"@wear_avd", "-no-window", "-tags", "Studio", "-tagStudio"}),
                ElementsAre("@wear_avd", "-no-window", "-tags", "Studio", "-tagStudio"));
}

TEST(TrampolineTest, translateQemu2ArgsReplacesNoWindowWithQtHideWindowForStudioTag) {
    EXPECT_THAT(TranslateQemu2Args({"@wear_avd", "-no-window", "-tag", "Studio"}),
                ElementsAre("@wear_avd", "-qt-hide-window"));
    EXPECT_THAT(TranslateQemu2Args({"@wear_avd", "-tag", "Studio"}),
                ElementsAre("@wear_avd", "-qt-hide-window"));
    EXPECT_THAT(TranslateQemu2Args({"-tag", "Studio", "-no-window", "@wear_avd", "-no-window"}),
                ElementsAre("@wear_avd", "-qt-hide-window"));
    // Avoid duplicating -qt-hide-window when already present before or after -tag.
    EXPECT_THAT(
            TranslateQemu2Args({"@wear_avd", "-qt-hide-window", "-no-window", "-tag", "Studio"}),
            ElementsAre("@wear_avd", "-qt-hide-window"));
    EXPECT_THAT(
            TranslateQemu2Args({"@wear_avd", "-no-window", "-tag", "Studio", "-qt-hide-window"}),
            ElementsAre("@wear_avd", "-qt-hide-window"));
    // A trailing dangling -tag after a valid pair is left untouched without reading out of bounds.
    EXPECT_THAT(TranslateQemu2Args({"@wear_avd", "-no-window", "-tag", "Studio", "-tag"}),
                ElementsAre("@wear_avd", "-tag", "-qt-hide-window"));
    EXPECT_THAT(TranslateQemu2Args(
                        {"@wear_avd", "-no-window", "-tag", "Studio", "-tag", "-qemu", "-cpu"}),
                ElementsAre("@wear_avd", "-tag", "-qt-hide-window", "-qemu", "-cpu"));
}

TEST(TrampolineTest, translateQemu2ArgsStripsNonStudioTagAndKeepsNoWindow) {
    EXPECT_THAT(TranslateQemu2Args({"@wear_avd", "-no-window", "-tag", "CI"}),
                ElementsAre("@wear_avd", "-no-window"));
    EXPECT_THAT(
            TranslateQemu2Args({"@wear_avd", "-no-window", "-tag", "CI", "-tag", "experimental"}),
            ElementsAre("@wear_avd", "-no-window"));
    EXPECT_THAT(TranslateQemu2Args({"@wear_avd", "-no-window", "-tag", ""}),
                ElementsAre("@wear_avd", "-no-window"));
    // Exact match only: neither lowercase "studio" nor a longer value is "Studio".
    EXPECT_THAT(TranslateQemu2Args({"@wear_avd", "-no-window", "-tag", "studio"}),
                ElementsAre("@wear_avd", "-no-window"));
    EXPECT_THAT(TranslateQemu2Args({"@wear_avd", "-no-window", "-tag", "Studio=1"}),
                ElementsAre("@wear_avd", "-no-window"));
}

TEST(TrampolineTest, translateQemu2ArgsMatchesAnyStudioTagAmongRepeatedTags) {
    EXPECT_THAT(TranslateQemu2Args(
                        {"@wear_avd", "-no-window", "-tag", "experimental", "-tag", "Studio"}),
                ElementsAre("@wear_avd", "-qt-hide-window"));
    EXPECT_THAT(TranslateQemu2Args(
                        {"@wear_avd", "-no-window", "-tag", "Studio", "-tag", "experimental"}),
                ElementsAre("@wear_avd", "-qt-hide-window"));
    EXPECT_THAT(TranslateQemu2Args({"@wear_avd", "-no-window", "-tag", "Studio", "-tag", ""}),
                ElementsAre("@wear_avd", "-qt-hide-window"));
    EXPECT_THAT(TranslateQemu2Args(
                        {"@wear_avd", "-no-window", "-tag", "a", "-tag", "Studio", "-tag", "b"}),
                ElementsAre("@wear_avd", "-qt-hide-window"));
    // Tag values that look like flags are consumed as values, not parsed as options.
    EXPECT_THAT(TranslateQemu2Args({"@wear_avd", "-no-window", "-tag", "-no-window"}),
                ElementsAre("@wear_avd", "-no-window"));
    EXPECT_THAT(TranslateQemu2Args(
                        {"@wear_avd", "-no-window", "-tag", "-no-window", "-tag", "Studio"}),
                ElementsAre("@wear_avd", "-qt-hide-window"));
    EXPECT_THAT(TranslateQemu2Args(
                        {"@wear_avd", "-no-window", "-tag", "-qt-hide-window", "-tag", "Studio"}),
                ElementsAre("@wear_avd", "-qt-hide-window"));
    EXPECT_THAT(TranslateQemu2Args({"@wear_avd", "-no-window", "-tag", "-tag", "-tag", "Studio"}),
                ElementsAre("@wear_avd", "-qt-hide-window"));
}

TEST(TrampolineTest, translateQemu2ArgsStopsAtQemuPassthrough) {
    // Arguments after -qemu (including -tag and -no-window) are passed verbatim; inserted
    // -qt-hide-window precedes -qemu.
    EXPECT_THAT(TranslateQemu2Args({"@wear_avd", "-no-window", "-tag", "Studio", "-qemu", "-tag",
                                    "Keep", "-no-window", "-append", "foo=bar"}),
                ElementsAre("@wear_avd", "-qt-hide-window", "-qemu", "-tag", "Keep", "-no-window",
                            "-append", "foo=bar"));
    // A -tag Studio appearing only after -qemu does not trigger translation.
    EXPECT_THAT(TranslateQemu2Args({"@wear_avd", "-no-window", "-qemu", "-tag", "Studio"}),
                ElementsAre("@wear_avd", "-no-window", "-qemu", "-tag", "Studio"));
    // A -qt-hide-window appearing only after -qemu does not suppress pre--qemu insertion.
    EXPECT_THAT(
            TranslateQemu2Args(
                    {"@wear_avd", "-no-window", "-tag", "Studio", "-qemu", "-qt-hide-window"}),
            ElementsAre("@wear_avd", "-qt-hide-window", "-qemu", "-qt-hide-window"));
}

TEST(TrampolineDeathTest, trampolineToQemu2TranslatesStudioTagBeforeExec) {
    fs::path mock_src = FindFakeLauncherMain();
    ASSERT_FALSE(mock_src.empty()) << "Could not find fake_launcher_main in runfiles!";

    TestSystem sys("bin", "myhome");
    fs::path temp_dir = sys.GetTempRoot()->Path();
    fs::path launcher_dir = temp_dir / "nested" / "bin";
    fs::path dest = temp_dir / "emulator" / EMULATOR;

    fs::create_directories(dest.parent_path());
    fs::copy_file(mock_src, dest, fs::copy_options::overwrite_existing);
    fs::permissions(dest, fs::perms::owner_all | fs::perms::group_exec | fs::perms::others_exec);

    EXPECT_EXIT(
            android::goldfish::TrampolineToQemu2(
                    launcher_dir, {"-no-window", "-tag", "Studio", "-tag", "experimental"}, [] {})
                    .IgnoreError(),
            ::testing::ExitedWithCode(44), "");
}

TEST(TrampolineTest, trampolineToQemu2BinaryNotExists) {
    TestSystem sys("bin", "myhome");
    fs::path temp_dir = sys.GetTempRoot()->Path();
    fs::path launcher_dir = temp_dir / "nested" / "bin";

    bool before_exec_called = false;
    auto status = android::goldfish::TrampolineToQemu2(launcher_dir, {},
                                                       [&] { before_exec_called = true; });
    EXPECT_FALSE(before_exec_called);
    EXPECT_TRUE(absl::IsNotFound(status)) << status;
    EXPECT_THAT(status.message(), ::testing::HasSubstr("Legacy emulator binary not found at"));
    EXPECT_THAT(status.message(), ::testing::HasSubstr("sdkmanager --install emulator"));
}

#ifndef _WIN32
TEST(TrampolineTest, trampolineToQemu2BinaryNotExecutable) {
    fs::path mock_src = FindFakeLauncherMain();
    ASSERT_FALSE(mock_src.empty()) << "Could not find fake_launcher_main in runfiles!";

    TestSystem sys("bin", "myhome");
    fs::path temp_dir = sys.GetTempRoot()->Path();
    fs::path launcher_dir = temp_dir / "nested" / "bin";
    fs::path dest = temp_dir / "emulator" / EMULATOR;

    fs::create_directories(dest.parent_path());
    fs::copy_file(mock_src, dest, fs::copy_options::overwrite_existing);
    fs::permissions(dest, fs::perms::owner_read | fs::perms::owner_write);

    bool before_exec_called = false;
    auto status = android::goldfish::TrampolineToQemu2(launcher_dir, {},
                                                       [&] { before_exec_called = true; });
    EXPECT_FALSE(before_exec_called);
    EXPECT_TRUE(absl::IsPermissionDenied(status)) << status;
    EXPECT_THAT(status.message(), ::testing::HasSubstr("Cannot execute legacy emulator binary at"));
    EXPECT_THAT(status.message(), ::testing::HasSubstr("sdkmanager --install emulator"));
}
#endif
