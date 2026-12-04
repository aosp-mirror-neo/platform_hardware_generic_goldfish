// Copyright 2024 The Android Open Source Project
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//      http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include "initrd_device.h"

#include <gtest/gtest.h>

#include <cstring>
#include <fstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/base/log_severity.h"
#include "absl/log/scoped_mock_log.h"
#include "absl/strings/str_cat.h"
#include "gmock/gmock.h"

#include "android/base/testing/needs_winsock.h"
#include "android/base/testing/test_system.h"
#include "android/cmdline_definitions.h"
#include "android/sockets/scoped_socket.h"
#include "android/sockets/socket_utils.h"
#include "android/status/status_matcher_macros.h"
#include "fake_emulator.h"
#include "goldfish/adb/adbkey.h"
#include "goldfish/adb/testing/adbkey_test_support.h"
#include "goldfish/file/file.h"
#include "goldfish/file/file_atomic.h"
#include "snapshot_device.h"

namespace android::goldfish::test {
namespace {

using ::goldfish::adb::testing::CreateStubAdbExecutable;
using ::goldfish::adb::testing::GenerateTestAdbPrivateKey;
using ::goldfish::adb::testing::MockAdbKillServer;
using ::goldfish::adb::testing::ScopedDefaultAdbClientPort;
using ::goldfish::adb::testing::ScopedFakeAdbKeygen;

}  // namespace

TEST(BootProperties, Basic) {
    base::TestSystem sys("");
    auto launcher_path = sys.GetTempRoot()->Path();

    FakeEmulator emu;

    auto hw = HardwareConfig();
    EXPECT_CALL(emu.mock_avd(), Hw()).WillRepeatedly(testing::ReturnRef(hw));
    EXPECT_CALL(emu.mock_avd(), Name()).Times(1).WillRepeatedly(testing::Return("mock_avd"));
    EXPECT_CALL(emu.mock_avd(), Arch())
            .Times(1)
            .WillRepeatedly(testing::Return(Avd::CpuArchitecture::kX86));

    const auto props = getBootProperties(emu.config(), "lavapipe");
    EXPECT_THAT(props, testing::IsSupersetOf(std::vector{
                           std::pair{"androidboot.hardware", "ranchu"},
                           std::pair{"androidboot.logcat", "*:S"},
                           std::pair{"androidboot.debug.hwui.renderer", "skiavk"},
                           std::pair{"androidboot.debug.renderengine.backend", "skiavkthreaded"},
                       }));
    EXPECT_THAT(props,
                testing::Not(testing::Contains(testing::Pair(
                        "androidboot.surface_flinger.renderengine_graphite_vulkan", testing::_))));
}

TEST(BootProperties, NoBootAnim) {
    base::TestSystem sys("");

    AndroidOptions opts{.no_boot_anim = true};
    FakeEmulator emu(std::move(opts));

    auto hw = HardwareConfig();
    EXPECT_CALL(emu.mock_avd(), Hw()).WillRepeatedly(testing::ReturnRef(hw));
    EXPECT_CALL(emu.mock_avd(), Name()).Times(1).WillRepeatedly(testing::Return("mock_avd"));
    EXPECT_CALL(emu.mock_avd(), Arch())
            .Times(1)
            .WillRepeatedly(testing::Return(Avd::CpuArchitecture::kX86));

    EXPECT_THAT(getBootProperties(emu.config(), "lavapipe"),
                testing::IsSupersetOf(std::vector{std::pair{"android.bootanim", "0"}}));
}

TEST(BootProperties, Logcat) {
    base::TestSystem sys("");
    auto hw = HardwareConfig();

    const auto make_props = [&](AndroidOptions opts, std::string_view build_type = "userdebug") {
        FakeEmulator emu(std::move(opts));
        EXPECT_CALL(emu.mock_avd(), Hw()).WillRepeatedly(testing::ReturnRef(hw));
        EXPECT_CALL(emu.mock_avd(), Name()).Times(1).WillRepeatedly(testing::Return("mock_avd"));
        EXPECT_CALL(emu.mock_avd(), Arch())
                .Times(1)
                .WillRepeatedly(testing::Return(Avd::CpuArchitecture::kX86));
        EXPECT_CALL(emu.mock_avd(), BuildType())
                .WillRepeatedly(testing::Return(std::string(build_type)));
        return getBootProperties(emu.config(), "lavapipe");
    };

    std::string filter = "*:S Zygote:E\tActivityManager:I";
    std::string logcat_path = "/tmp/logcat.txt";

    // Custom -logcat with active -logcat-output replaces spaces and tabs with commas.
    EXPECT_THAT(make_props(AndroidOptions{.logcat_output = logcat_path.data(),
                                          .logcat = filter.data()}),
                testing::IsSupersetOf(std::vector{
                    std::pair{"androidboot.logcat", "*:S,Zygote:E,ActivityManager:I"}}));

    // -logcat without -logcat-output stays silent because forhvc1 is attached to null.
    EXPECT_THAT(make_props(AndroidOptions{.logcat = filter.data()}),
                testing::IsSupersetOf(std::vector{std::pair{"androidboot.logcat", "*:S"}}));

    // -logcat-output without -logcat defaults to *:V on userdebug and eng builds.
    for (const std::string_view build_type : {"userdebug", "eng"}) {
        EXPECT_THAT(make_props(AndroidOptions{.logcat_output = logcat_path.data()}, build_type),
                    testing::IsSupersetOf(std::vector{std::pair{"androidboot.logcat", "*:V"}}));
    }

    // -logcat-output (even with -logcat) is disabled on user builds, keeping logcat silent.
    EXPECT_THAT(
            make_props(AndroidOptions{.logcat_output = logcat_path.data(), .logcat = filter.data()},
                       "user"),
            testing::IsSupersetOf(std::vector{std::pair{"androidboot.logcat", "*:S"}}));

    // Empty -logcat and -logcat-output stay silent.
    std::string empty;
    EXPECT_THAT(make_props(AndroidOptions{.logcat_output = empty.data(), .logcat = empty.data()}),
                testing::IsSupersetOf(std::vector{std::pair{"androidboot.logcat", "*:S"}}));
}

TEST(BootProperties, VerifiedBootParams) {
    base::TestSystem sys("");
    auto temp_path = sys.GetTempRoot()->Path();
    auto params_path = temp_path / "VerifiedBootParams.textproto";
    {
        std::ofstream out(params_path);
        out << "# Verified boot params\n"
            << "major_version: 2\n"
            << "param: \"androidboot.vbmeta.size=6720\"\n"
            << "param: \"androidboot.vbmeta.hash_alg=sha256\"\n"
            << "param: \"androidboot.vbmeta.digest=abc123\"\n";
    }

    FakeEmulator emu;
    emu.system_image_paths().verified_boot_params = params_path;

    auto hw = HardwareConfig();
    EXPECT_CALL(emu.mock_avd(), Hw()).WillRepeatedly(testing::ReturnRef(hw));
    EXPECT_CALL(emu.mock_avd(), Name()).Times(1).WillRepeatedly(testing::Return("mock_avd"));
    EXPECT_CALL(emu.mock_avd(), Arch())
            .Times(1)
            .WillRepeatedly(testing::Return(Avd::CpuArchitecture::kX86));

    auto props = getBootProperties(emu.config(), "lavapipe");
    EXPECT_THAT(props, testing::IsSupersetOf(std::vector{
                           std::pair{"androidboot.vbmeta.size", "6720"},
                           std::pair{"androidboot.vbmeta.hash_alg", "sha256"},
                           std::pair{"androidboot.vbmeta.digest", "abc123"},
                       }));
    EXPECT_THAT(
            props,
            testing::Not(testing::Contains(std::pair{"androidboot.verifiedbootstate", "orange"})));
}

TEST(BootProperties, WritableSystemSetsOrangeState) {
    base::TestSystem sys("");

    AndroidOptions opts{.writable_system = true};
    FakeEmulator emu(std::move(opts));

    auto hw = HardwareConfig();
    EXPECT_CALL(emu.mock_avd(), Hw()).WillRepeatedly(testing::ReturnRef(hw));
    EXPECT_CALL(emu.mock_avd(), Name()).Times(1).WillRepeatedly(testing::Return("mock_avd"));
    EXPECT_CALL(emu.mock_avd(), Arch())
            .Times(1)
            .WillRepeatedly(testing::Return(Avd::CpuArchitecture::kX86));

    EXPECT_THAT(getBootProperties(emu.config(), "lavapipe"),
                testing::IsSupersetOf(
                        std::vector{std::pair{"androidboot.verifiedbootstate", "orange"}}));
}

TEST(BootProperties, EmptyVerifiedBootParams) {
    base::TestSystem sys("");
    auto temp_path = sys.GetTempRoot()->Path();
    auto params_path = temp_path / "VerifiedBootParams.textproto";
    std::ofstream{params_path};

    FakeEmulator emu;
    emu.system_image_paths().verified_boot_params = params_path;

    auto hw = HardwareConfig();
    EXPECT_CALL(emu.mock_avd(), Hw()).WillRepeatedly(testing::ReturnRef(hw));
    EXPECT_CALL(emu.mock_avd(), Name()).Times(1).WillRepeatedly(testing::Return("mock_avd"));
    EXPECT_CALL(emu.mock_avd(), Arch())
            .Times(1)
            .WillRepeatedly(testing::Return(Avd::CpuArchitecture::kX86));

    auto props = getBootProperties(emu.config(), "lavapipe");
    EXPECT_THAT(props, testing::Not(testing::Contains(
                               testing::Key(testing::StartsWith("androidboot.vbmeta")))));
}

TEST(BootProperties, VerifiedBootParamsAllowsUnknownFields) {
    base::TestSystem sys("");
    auto temp_path = sys.GetTempRoot()->Path();
    auto params_path = temp_path / "VerifiedBootParams.textproto";
    {
        std::ofstream out(params_path);
        out << "major_version: 2\n"
            << "future_metadata_field: \"some_value\"\n"
            << "param: \"androidboot.vbmeta.size=6720\"\n";
    }

    FakeEmulator emu;
    emu.system_image_paths().verified_boot_params = params_path;

    auto hw = HardwareConfig();
    EXPECT_CALL(emu.mock_avd(), Hw()).WillRepeatedly(testing::ReturnRef(hw));
    EXPECT_CALL(emu.mock_avd(), Name()).Times(1).WillRepeatedly(testing::Return("mock_avd"));
    EXPECT_CALL(emu.mock_avd(), Arch())
            .Times(1)
            .WillRepeatedly(testing::Return(Avd::CpuArchitecture::kX86));

    auto props = getBootProperties(emu.config(), "lavapipe");
    EXPECT_THAT(props,
                testing::IsSupersetOf(std::vector{std::pair{"androidboot.vbmeta.size", "6720"}}));
}

TEST(BootProperties, UnsupportedVerifiedBootMajorVersion) {
    base::TestSystem sys("");
    auto temp_path = sys.GetTempRoot()->Path();
    auto params_path = temp_path / "VerifiedBootParams.textproto";
    {
        std::ofstream out(params_path);
        out << "major_version: 3\n"
            << "param: \"androidboot.vbmeta.size=6720\"\n";
    }

    FakeEmulator emu;
    emu.system_image_paths().verified_boot_params = params_path;

    auto hw = HardwareConfig();
    EXPECT_CALL(emu.mock_avd(), Hw()).WillRepeatedly(testing::ReturnRef(hw));
    EXPECT_CALL(emu.mock_avd(), Name()).Times(1).WillRepeatedly(testing::Return("mock_avd"));
    EXPECT_CALL(emu.mock_avd(), Arch())
            .Times(1)
            .WillRepeatedly(testing::Return(Avd::CpuArchitecture::kX86));

    auto props = getBootProperties(emu.config(), "lavapipe");
    EXPECT_THAT(props,
                testing::Not(testing::Contains(std::pair{"androidboot.vbmeta.size", "6720"})));
}

TEST(Initrd, Basic) {
    base::TestSystem sys("");
    auto launcher_path = sys.GetTempRoot()->Path();

    android::base::file::mkdir_recursive(launcher_path / "content", 0755).IgnoreError();
    android::base::file::mkdir_recursive(launcher_path / "system", 0755).IgnoreError();

    auto system_initrd = launcher_path / "system/ramdisk.img";
    std::ofstream{system_initrd};

    FakeEmulator emu;

    auto hw = HardwareConfig();
    EXPECT_CALL(emu.mock_avd(), Hw()).WillRepeatedly(testing::ReturnRef(hw));
    EXPECT_CALL(emu.mock_avd(), Name()).Times(1).WillRepeatedly(testing::Return("mock_avd"));

    SystemImagePaths paths;
    paths.ramdisk_image = system_initrd;
    EXPECT_CALL(emu.mock_avd(), GetSystemImagePaths()).WillRepeatedly(testing::ReturnRef(paths));

    EXPECT_CALL(emu.mock_avd(), GetContentPath())
            .WillRepeatedly(testing::Return((launcher_path / "content").string()));
    EXPECT_CALL(emu.mock_avd(), Arch())
            .Times(1)
            .WillRepeatedly(testing::Return(Avd::CpuArchitecture::kX86));

    SnapshotDevice snapshot_dev;
    EXPECT_OK(snapshot_dev.initialize(emu.config()));
    GpuDevice gpu_dev("gpu0", snapshot_dev);
    EXPECT_OK(gpu_dev.initialize(emu.config()));
    InitrdDevice dev(gpu_dev, snapshot_dev);
    EXPECT_OK(dev.initialize(emu.config()));
    EXPECT_THAT(dev.getQemuParameters(emu.config()),
                testing::ElementsAre(
                        testing::Eq("-initrd"),
                        testing::EndsWith(fs::path("content/initrd").make_preferred().string())));
}

TEST(Initrd, RamdiskFlag) {
    base::TestSystem sys("");
    auto launcher_path = sys.GetTempRoot()->Path();

    android::base::file::mkdir_recursive(launcher_path / "content", 0755).IgnoreError();
    android::base::file::mkdir_recursive(launcher_path / "system", 0755).IgnoreError();

    auto system_initrd = launcher_path / "system/ramdisk.img";
    std::ofstream{system_initrd};

    auto override_initrd = launcher_path / "system/other-initrd";
    std::ofstream{override_initrd} << "abc";

    char override_str[1024];
    strncpy(override_str, override_initrd.string().c_str(), 1024);
    AndroidOptions opts{.ramdisk = override_str};
    FakeEmulator emu(std::move(opts));

    auto hw = HardwareConfig();
    EXPECT_CALL(emu.mock_avd(), Hw()).WillRepeatedly(testing::ReturnRef(hw));
    EXPECT_CALL(emu.mock_avd(), Name()).Times(1).WillRepeatedly(testing::Return("mock_avd"));

    SystemImagePaths paths;
    paths.ramdisk_image = override_initrd;
    EXPECT_CALL(emu.mock_avd(), GetSystemImagePaths()).WillRepeatedly(testing::ReturnRef(paths));

    EXPECT_CALL(emu.mock_avd(), GetContentPath())
            .WillRepeatedly(testing::Return((launcher_path / "content").string()));
    EXPECT_CALL(emu.mock_avd(), Arch())
            .Times(1)
            .WillRepeatedly(testing::Return(Avd::CpuArchitecture::kX86));

    SnapshotDevice snapshot_dev;
    EXPECT_OK(snapshot_dev.initialize(emu.config()));
    GpuDevice gpu_dev("gpu0", snapshot_dev);
    EXPECT_OK(gpu_dev.initialize(emu.config()));
    InitrdDevice dev(gpu_dev, snapshot_dev);
    EXPECT_OK(dev.initialize(emu.config()));
    auto params = dev.getQemuParameters(emu.config());

    EXPECT_THAT(params,
                testing::ElementsAre(
                        testing::Eq("-initrd"),
                        testing::EndsWith(fs::path("content/initrd").make_preferred().string())));
    std::string contents;
    std::ifstream{params[1]} >> contents;
    EXPECT_THAT(contents, testing::StartsWith("abc"));
}

TEST(Initrd, WarnsWhenChangedOnSnapshotLoad) {
    base::TestSystem sys("");
    auto launcher_path = sys.GetTempRoot()->Path();
    auto content_path = launcher_path / "content";
    auto snapshot_dir = content_path / "snapshots" / "default_boot";

    ASSERT_OK(android::base::file::mkdir_recursive(snapshot_dir, 0755));
    ASSERT_OK(android::base::file::mkdir_recursive(launcher_path / "system", 0755));
    {
        std::ofstream out(snapshot_dir / "version.txt");
        out << kSnapshotVersion;
    }

    auto system_initrd = launcher_path / "system" / "ramdisk.img";
    std::ofstream{system_initrd} << "ramdisk-bytes";

    auto hw = HardwareConfig();
    SystemImagePaths paths;
    paths.ramdisk_image = system_initrd;

    // First run creates content/initrd.
    {
        FakeEmulator emu;
        EXPECT_CALL(emu.mock_avd(), Hw()).WillRepeatedly(testing::ReturnRef(hw));
        EXPECT_CALL(emu.mock_avd(), Name()).WillRepeatedly(testing::Return("mock_avd"));
        EXPECT_CALL(emu.mock_avd(), GetSystemImagePaths())
                .WillRepeatedly(testing::ReturnRef(paths));
        EXPECT_CALL(emu.mock_avd(), GetContentPath()).WillRepeatedly(testing::Return(content_path));
        EXPECT_CALL(emu.mock_avd(), Arch())
                .WillRepeatedly(testing::Return(Avd::CpuArchitecture::kX86));

        SnapshotDevice snapshot_dev;
        ASSERT_OK(snapshot_dev.initialize(emu.config()));
        GpuDevice gpu_dev("gpu0", snapshot_dev);
        ASSERT_OK(gpu_dev.initialize(emu.config()));
        InitrdDevice dev(gpu_dev, snapshot_dev);
        ASSERT_OK(dev.initialize(emu.config()));
    }

    // Second run loads default_boot with changed boot properties.
    FakeEmulator emu(AndroidOptions{.no_boot_anim = true});
    EXPECT_CALL(emu.mock_avd(), Hw()).WillRepeatedly(testing::ReturnRef(hw));
    EXPECT_CALL(emu.mock_avd(), Name()).WillRepeatedly(testing::Return("mock_avd"));
    EXPECT_CALL(emu.mock_avd(), GetSystemImagePaths()).WillRepeatedly(testing::ReturnRef(paths));
    EXPECT_CALL(emu.mock_avd(), GetContentPath()).WillRepeatedly(testing::Return(content_path));
    EXPECT_CALL(emu.mock_avd(), Arch()).WillRepeatedly(testing::Return(Avd::CpuArchitecture::kX86));

    SnapshotDevice snapshot_dev;
    ASSERT_OK(snapshot_dev.initialize(emu.config()));
    ASSERT_EQ(snapshot_dev.load_status(), SnapshotDevice::LoadStatus::kLoading);
    GpuDevice gpu_dev("gpu0", snapshot_dev);
    ASSERT_OK(gpu_dev.initialize(emu.config()));
    InitrdDevice dev(gpu_dev, snapshot_dev);

    absl::ScopedMockLog log(absl::MockLogDefault::kIgnoreUnexpected);
    EXPECT_CALL(log, Log(absl::LogSeverity::kWarning, testing::_,
                         testing::HasSubstr("Initrd configuration has changed while loading "
                                            "snapshot 'default_boot'")));
    log.StartCapturingLogs();
    EXPECT_OK(dev.initialize(emu.config()));
    log.StopCapturingLogs();

    auto updated_initrd =
            android::base::file::read_whole_file(content_path / "initrd", /*binary=*/true);
    ASSERT_OK(updated_initrd);
    EXPECT_THAT(*updated_initrd, testing::HasSubstr("android.bootanim=\"0\""));
}

TEST(Initrd, DoesNotWarnWhenUnchangedOnSnapshotLoad) {
    base::TestSystem sys("");
    auto launcher_path = sys.GetTempRoot()->Path();
    auto content_path = launcher_path / "content";
    auto snapshot_dir = content_path / "snapshots" / "default_boot";

    ASSERT_OK(android::base::file::mkdir_recursive(snapshot_dir, 0755));
    ASSERT_OK(android::base::file::mkdir_recursive(launcher_path / "system", 0755));
    {
        std::ofstream out(snapshot_dir / "version.txt");
        out << kSnapshotVersion;
    }

    auto system_initrd = launcher_path / "system" / "ramdisk.img";
    std::ofstream{system_initrd} << "ramdisk-bytes";

    auto hw = HardwareConfig();
    SystemImagePaths paths;
    paths.ramdisk_image = system_initrd;

    FakeEmulator emu;
    EXPECT_CALL(emu.mock_avd(), Hw()).WillRepeatedly(testing::ReturnRef(hw));
    EXPECT_CALL(emu.mock_avd(), Name()).WillRepeatedly(testing::Return("mock_avd"));
    EXPECT_CALL(emu.mock_avd(), GetSystemImagePaths()).WillRepeatedly(testing::ReturnRef(paths));
    EXPECT_CALL(emu.mock_avd(), GetContentPath()).WillRepeatedly(testing::Return(content_path));
    EXPECT_CALL(emu.mock_avd(), Arch()).WillRepeatedly(testing::Return(Avd::CpuArchitecture::kX86));

    SnapshotDevice snapshot_dev;
    ASSERT_OK(snapshot_dev.initialize(emu.config()));
    ASSERT_EQ(snapshot_dev.load_status(), SnapshotDevice::LoadStatus::kLoading);
    GpuDevice gpu_dev("gpu0", snapshot_dev);
    ASSERT_OK(gpu_dev.initialize(emu.config()));

    InitrdDevice first_dev(gpu_dev, snapshot_dev);
    ASSERT_OK(first_dev.initialize(emu.config()));

    absl::ScopedMockLog log(absl::MockLogDefault::kIgnoreUnexpected);
    EXPECT_CALL(log,
                Log(absl::LogSeverity::kWarning, testing::_,
                    testing::HasSubstr("Initrd configuration has changed while loading snapshot")))
            .Times(0);
    log.StartCapturingLogs();
    InitrdDevice second_dev(gpu_dev, snapshot_dev);
    EXPECT_OK(second_dev.initialize(emu.config()));
    log.StopCapturingLogs();
}

TEST(Initrd, DoesNotWarnWhenChangedOnColdBoot) {
    base::TestSystem sys("");
    auto launcher_path = sys.GetTempRoot()->Path();
    auto content_path = launcher_path / "content";

    ASSERT_OK(android::base::file::mkdir_recursive(content_path, 0755));
    ASSERT_OK(android::base::file::mkdir_recursive(launcher_path / "system", 0755));

    auto system_initrd = launcher_path / "system" / "ramdisk.img";
    std::ofstream{system_initrd} << "ramdisk-bytes";

    auto hw = HardwareConfig();
    SystemImagePaths paths;
    paths.ramdisk_image = system_initrd;

    {
        FakeEmulator emu(AndroidOptions{.no_snapshot_load = true});
        EXPECT_CALL(emu.mock_avd(), Hw()).WillRepeatedly(testing::ReturnRef(hw));
        EXPECT_CALL(emu.mock_avd(), Name()).WillRepeatedly(testing::Return("mock_avd"));
        EXPECT_CALL(emu.mock_avd(), GetSystemImagePaths())
                .WillRepeatedly(testing::ReturnRef(paths));
        EXPECT_CALL(emu.mock_avd(), GetContentPath()).WillRepeatedly(testing::Return(content_path));
        EXPECT_CALL(emu.mock_avd(), Arch())
                .WillRepeatedly(testing::Return(Avd::CpuArchitecture::kX86));

        SnapshotDevice snapshot_dev;
        ASSERT_OK(snapshot_dev.initialize(emu.config()));
        GpuDevice gpu_dev("gpu0", snapshot_dev);
        ASSERT_OK(gpu_dev.initialize(emu.config()));
        InitrdDevice dev(gpu_dev, snapshot_dev);
        ASSERT_OK(dev.initialize(emu.config()));
    }

    FakeEmulator emu(AndroidOptions{.no_boot_anim = true, .no_snapshot_load = true});
    EXPECT_CALL(emu.mock_avd(), Hw()).WillRepeatedly(testing::ReturnRef(hw));
    EXPECT_CALL(emu.mock_avd(), Name()).WillRepeatedly(testing::Return("mock_avd"));
    EXPECT_CALL(emu.mock_avd(), GetSystemImagePaths()).WillRepeatedly(testing::ReturnRef(paths));
    EXPECT_CALL(emu.mock_avd(), GetContentPath()).WillRepeatedly(testing::Return(content_path));
    EXPECT_CALL(emu.mock_avd(), Arch()).WillRepeatedly(testing::Return(Avd::CpuArchitecture::kX86));

    SnapshotDevice snapshot_dev;
    ASSERT_OK(snapshot_dev.initialize(emu.config()));
    ASSERT_NE(snapshot_dev.load_status(), SnapshotDevice::LoadStatus::kLoading);
    GpuDevice gpu_dev("gpu0", snapshot_dev);
    ASSERT_OK(gpu_dev.initialize(emu.config()));
    InitrdDevice dev(gpu_dev, snapshot_dev);

    absl::ScopedMockLog log(absl::MockLogDefault::kIgnoreUnexpected);
    EXPECT_CALL(log,
                Log(absl::LogSeverity::kWarning, testing::_,
                    testing::HasSubstr("Initrd configuration has changed while loading snapshot")))
            .Times(0);
    log.StartCapturingLogs();
    EXPECT_OK(dev.initialize(emu.config()));
    log.StopCapturingLogs();
}

TEST(BootProperties, GuestAngleFeatureFlag) {
    using S = android_studio::EmulatorFeatureFlagState;
    base::TestSystem sys("");

    // Default FakeEmulator has GuestAngle enabled.
    {
        FakeEmulator emu;
        auto hw = HardwareConfig();
        EXPECT_CALL(emu.mock_avd(), Hw()).WillRepeatedly(testing::ReturnRef(hw));
        EXPECT_CALL(emu.mock_avd(), Name()).WillRepeatedly(testing::Return("mock_avd"));
        EXPECT_CALL(emu.mock_avd(), Arch())
                .WillRepeatedly(testing::Return(Avd::CpuArchitecture::kX86));

        const auto props = getBootProperties(emu.config(), "lavapipe");
        EXPECT_THAT(props, testing::Contains(std::pair{"androidboot.hardwareegl", "angle"}));
    }

    // Disabling GuestAngle on legacy goldfish_pipe omits androidboot.hardwareegl.
    {
        FakeEmulator emu;
        emu.feature_flags().SetEnabledOverride(S::MINIGBM, false);
        emu.feature_flags().SetEnabledOverride(S::GUEST_ANGLE, false);
        auto hw = HardwareConfig();
        EXPECT_CALL(emu.mock_avd(), Hw()).WillRepeatedly(testing::ReturnRef(hw));
        EXPECT_CALL(emu.mock_avd(), Name()).WillRepeatedly(testing::Return("mock_avd"));
        EXPECT_CALL(emu.mock_avd(), ApiLevel()).WillRepeatedly(testing::Return(36));
        EXPECT_CALL(emu.mock_avd(), Arch())
                .WillRepeatedly(testing::Return(Avd::CpuArchitecture::kX86));

        const auto props = getBootProperties(emu.config(), "lavapipe");
        EXPECT_THAT(props, testing::Not(testing::Contains(
                                   testing::Pair("androidboot.hardwareegl", testing::_))));
    }
}

TEST(Initrd, FailsWhenMinigbmDisabled) {
    using S = android_studio::EmulatorFeatureFlagState;
    base::TestSystem sys("");
    FakeEmulator emu;
    emu.feature_flags().SetEnabledOverride(S::MINIGBM, false);

    auto hw = HardwareConfig();
    EXPECT_CALL(emu.mock_avd(), Hw()).WillRepeatedly(testing::ReturnRef(hw));

    SnapshotDevice snapshot_dev;
    GpuDevice gpu_dev("gpu0", snapshot_dev);
    EXPECT_OK(gpu_dev.initialize(emu.config()));

    InitrdDevice dev(gpu_dev, snapshot_dev);
    auto status = dev.initialize(emu.config());
    EXPECT_FALSE(status.ok());
    EXPECT_EQ(status.code(), absl::StatusCode::kInvalidArgument);
}

TEST(Initrd, SucceedsBelowApi37WhenMinigbmDisabled) {
    using S = android_studio::EmulatorFeatureFlagState;
    base::TestSystem sys("");
    auto launcher_path = sys.GetTempRoot()->Path();
    ASSERT_OK(android::base::file::mkdir_recursive(launcher_path / "content", 0755));
    ASSERT_OK(android::base::file::mkdir_recursive(launcher_path / "system", 0755));
    auto system_initrd = launcher_path / "system/ramdisk.img";
    std::ofstream{system_initrd};

    FakeEmulator emu;
    emu.feature_flags().SetEnabledOverride(S::MINIGBM, false);

    auto hw = HardwareConfig();
    SystemImagePaths paths;
    paths.ramdisk_image = system_initrd;
    EXPECT_CALL(emu.mock_avd(), Hw()).WillRepeatedly(testing::ReturnRef(hw));
    EXPECT_CALL(emu.mock_avd(), Name()).WillRepeatedly(testing::Return("mock_avd"));
    EXPECT_CALL(emu.mock_avd(), ApiLevel()).WillRepeatedly(testing::Return(36));
    EXPECT_CALL(emu.mock_avd(), GetSystemImagePaths()).WillRepeatedly(testing::ReturnRef(paths));
    EXPECT_CALL(emu.mock_avd(), GetContentPath())
            .WillRepeatedly(testing::Return((launcher_path / "content").string()));
    EXPECT_CALL(emu.mock_avd(), Arch()).WillRepeatedly(testing::Return(Avd::CpuArchitecture::kX86));

    SnapshotDevice snapshot_dev;
    EXPECT_OK(snapshot_dev.initialize(emu.config()));
    GpuDevice gpu_dev("gpu0", snapshot_dev);
    EXPECT_OK(gpu_dev.initialize(emu.config()));

    InitrdDevice dev(gpu_dev, snapshot_dev);
    EXPECT_OK(dev.initialize(emu.config()));
}

TEST(BootProperties, LegacyGraphicsPropertiesBelowApi37) {
    using S = android_studio::EmulatorFeatureFlagState;
    base::TestSystem sys("");
    FakeEmulator emu;
    emu.feature_flags().SetEnabledOverride(S::MINIGBM, false);
    emu.feature_flags().SetEnabledOverride(S::GUEST_ANGLE, false);

    auto hw = HardwareConfig();
    hw.hw_gltransport = "virtio-gpu-pipe";
    EXPECT_CALL(emu.mock_avd(), Hw()).WillRepeatedly(testing::ReturnRef(hw));
    EXPECT_CALL(emu.mock_avd(), Name()).WillRepeatedly(testing::Return("mock_avd"));
    EXPECT_CALL(emu.mock_avd(), ApiLevel()).WillRepeatedly(testing::Return(36));
    EXPECT_CALL(emu.mock_avd(), Arch()).WillRepeatedly(testing::Return(Avd::CpuArchitecture::kX86));

    const auto props = getBootProperties(emu.config(), "lavapipe");
    EXPECT_THAT(props, testing::IsSupersetOf(std::vector{
                           std::pair{"androidboot.qemu.gltransport.name", "asg"},
                           std::pair{"androidboot.hardware.gltransport", "asg"},
                           std::pair{"androidboot.qemu.gltransport.drawFlushInterval", "800"},
                           std::pair{"androidboot.opengles.version", "196609"},
                           std::pair{"androidboot.hardware.vulkan", "ranchu"},
                           std::pair{"androidboot.debug.hwui.renderer", "skiagl"},
                           std::pair{"androidboot.debug.renderengine.backend", "skiaglthreaded"},
                       }));
    EXPECT_THAT(props, testing::Not(testing::Contains(
                               testing::Pair("androidboot.hardware.gralloc", testing::_))));
    EXPECT_THAT(
            props,
            testing::Not(testing::Contains(testing::Pair("androidboot.hardwareegl", testing::_))));

    // With GuestAngle enabled (e.g. XR API 34 legacy image), API 31..36 selects angle and skiavk.
    FakeEmulator angle_emu;
    angle_emu.feature_flags().SetEnabledOverride(S::MINIGBM, false);
    EXPECT_CALL(angle_emu.mock_avd(), Hw()).WillRepeatedly(testing::ReturnRef(hw));
    EXPECT_CALL(angle_emu.mock_avd(), Name()).WillRepeatedly(testing::Return("mock_avd"));
    EXPECT_CALL(angle_emu.mock_avd(), ApiLevel()).WillRepeatedly(testing::Return(34));
    EXPECT_CALL(angle_emu.mock_avd(), Arch())
            .WillRepeatedly(testing::Return(Avd::CpuArchitecture::kX86));
    const auto angle_props = getBootProperties(angle_emu.config(), "lavapipe");
    EXPECT_THAT(angle_props,
                testing::IsSupersetOf(std::vector{
                    std::pair{"androidboot.hardwareegl", "angle"},
                    std::pair{"androidboot.hardware.vulkan", "ranchu"},
                    std::pair{"androidboot.debug.hwui.renderer", "skiavk"},
                    std::pair{"androidboot.debug.renderengine.backend", "skiavkthreaded"},
                }));
    EXPECT_THAT(angle_props, testing::Not(testing::Contains(
                                     testing::Pair("androidboot.hardware.gralloc", testing::_))));

    // Disabling GuestAngle disables angle and falls back to skiagl/skiaglthreaded on goldfish_pipe.
    FakeEmulator no_angle_emu;
    no_angle_emu.feature_flags().SetEnabledOverride(S::MINIGBM, false);
    no_angle_emu.feature_flags().SetEnabledOverride(S::GUEST_ANGLE, false);
    EXPECT_CALL(no_angle_emu.mock_avd(), Hw()).WillRepeatedly(testing::ReturnRef(hw));
    EXPECT_CALL(no_angle_emu.mock_avd(), Name()).WillRepeatedly(testing::Return("mock_avd"));
    EXPECT_CALL(no_angle_emu.mock_avd(), ApiLevel()).WillRepeatedly(testing::Return(34));
    EXPECT_CALL(no_angle_emu.mock_avd(), Arch())
            .WillRepeatedly(testing::Return(Avd::CpuArchitecture::kX86));
    const auto no_angle_props = getBootProperties(no_angle_emu.config(), "lavapipe");
    EXPECT_THAT(
            no_angle_props,
            testing::Not(testing::Contains(testing::Pair("androidboot.hardwareegl", testing::_))));
    EXPECT_THAT(no_angle_props,
                testing::IsSupersetOf(std::vector{
                    std::pair{"androidboot.debug.hwui.renderer", "skiagl"},
                    std::pair{"androidboot.debug.renderengine.backend", "skiaglthreaded"},
                }));

    // API 31 (minimum legacy Vulkan API level) still advertises ranchu Vulkan.
    EXPECT_CALL(emu.mock_avd(), ApiLevel()).WillRepeatedly(testing::Return(31));
    EXPECT_THAT(getBootProperties(emu.config(), "lavapipe"),
                testing::Contains(std::pair{"androidboot.hardware.vulkan", "ranchu"}));

    // API 30 and below do not enable Vulkan or GuestAngle on goldfish_pipe.
    EXPECT_CALL(angle_emu.mock_avd(), ApiLevel()).WillRepeatedly(testing::Return(30));
    const auto api30_props = getBootProperties(angle_emu.config(), "lavapipe");
    EXPECT_THAT(api30_props, testing::Not(testing::Contains(
                                     testing::Pair("androidboot.hardware.vulkan", testing::_))));
    EXPECT_THAT(
            api30_props,
            testing::Not(testing::Contains(testing::Pair("androidboot.hardwareegl", testing::_))));

    // Explicit -renderer-features Vulkan:disabled suppresses ranchu Vulkan and GuestAngle on
    // API 31..36.
    char vk_disabled[] = "Vulkan:disabled";
    AndroidOptions disabled_opts{.renderer_features = vk_disabled};
    FakeEmulator disabled_emu(std::move(disabled_opts));
    disabled_emu.feature_flags().SetEnabledOverride(S::MINIGBM, false);
    EXPECT_CALL(disabled_emu.mock_avd(), Hw()).WillRepeatedly(testing::ReturnRef(hw));
    EXPECT_CALL(disabled_emu.mock_avd(), Name()).WillRepeatedly(testing::Return("mock_avd"));
    EXPECT_CALL(disabled_emu.mock_avd(), ApiLevel()).WillRepeatedly(testing::Return(36));
    EXPECT_CALL(disabled_emu.mock_avd(), Arch())
            .WillRepeatedly(testing::Return(Avd::CpuArchitecture::kX86));
    const auto disabled_props = getBootProperties(disabled_emu.config(), "lavapipe");
    EXPECT_THAT(disabled_props, testing::Not(testing::Contains(
                                        testing::Pair("androidboot.hardware.vulkan", testing::_))));
    EXPECT_THAT(
            disabled_props,
            testing::Not(testing::Contains(testing::Pair("androidboot.hardwareegl", testing::_))));
    EXPECT_THAT(disabled_props,
                testing::IsSupersetOf(std::vector{
                    std::pair{"androidboot.debug.hwui.renderer", "skiagl"},
                    std::pair{"androidboot.debug.renderengine.backend", "skiaglthreaded"},
                }));
}

TEST(BootProperties, ModernGraphicsPropertiesBelowApi37WithMinigbmFeature) {
    using S = android_studio::EmulatorFeatureFlagState;
    base::TestSystem sys("");
    FakeEmulator emu;
    emu.feature_flags().SetEnabledOverride(S::MINIGBM, true);

    auto hw = HardwareConfig();
    hw.hw_gltransport = "virtio-gpu-pipe";
    EXPECT_CALL(emu.mock_avd(), Hw()).WillRepeatedly(testing::ReturnRef(hw));
    EXPECT_CALL(emu.mock_avd(), Name()).WillRepeatedly(testing::Return("mock_avd"));
    EXPECT_CALL(emu.mock_avd(), ApiLevel()).WillRepeatedly(testing::Return(36));
    EXPECT_CALL(emu.mock_avd(), Arch()).WillRepeatedly(testing::Return(Avd::CpuArchitecture::kX86));

    const auto props = getBootProperties(emu.config(), "lavapipe");
    EXPECT_THAT(props, testing::IsSupersetOf(std::vector{
                           std::pair{"androidboot.hardware.gralloc", "minigbm"},
                           std::pair{"androidboot.hardwareegl", "angle"},
                           std::pair{"androidboot.qemu.gltransport.name", "virtio-gpu-pipe"},
                           std::pair{"androidboot.hardware.gltransport", "virtio-gpu-pipe"},
                           std::pair{"androidboot.qemu.gltransport.drawFlushInterval", "800"},
                           std::pair{"androidboot.opengles.version", "196610"},
                           std::pair{"androidboot.hardware.vulkan", "ranchu"},
                           std::pair{"androidboot.debug.hwui.renderer", "skiavk"},
                           std::pair{"androidboot.debug.renderengine.backend", "skiavkthreaded"},
                       }));
}

TEST(BootProperties, SystemUiRendererGraphiteOnApi37Plus) {
    base::TestSystem sys("");
    char renderer[] = "graphite";
    AndroidOptions opts{.systemui_renderer = renderer};
    FakeEmulator emu(std::move(opts));

    auto hw = HardwareConfig();
    EXPECT_CALL(emu.mock_avd(), Hw()).WillRepeatedly(testing::ReturnRef(hw));
    EXPECT_CALL(emu.mock_avd(), Name()).WillRepeatedly(testing::Return("mock_avd"));
    EXPECT_CALL(emu.mock_avd(), Arch()).WillRepeatedly(testing::Return(Avd::CpuArchitecture::kX86));

    const auto props = getBootProperties(emu.config(), "lavapipe");
    EXPECT_THAT(props,
                testing::IsSupersetOf(std::vector{
                    std::pair{"androidboot.debug.hwui.renderer", "skiavk"},
                    std::pair{"androidboot.debug.renderengine.backend", "skiavkthreaded"},
                    std::pair{"androidboot.surface_flinger.renderengine_graphite_vulkan", "true"},
                }));
}

TEST(BootProperties, SystemUiRendererGraphiteBelowApi37UsesPreviousDefaults) {
    using S = android_studio::EmulatorFeatureFlagState;
    base::TestSystem sys("");
    char renderer[] = "graphite";
    AndroidOptions opts{.systemui_renderer = renderer};
    FakeEmulator emu(std::move(opts));
    emu.feature_flags().SetEnabledOverride(S::MINIGBM, false);
    emu.feature_flags().SetEnabledOverride(S::GUEST_ANGLE, false);

    auto hw = HardwareConfig();
    EXPECT_CALL(emu.mock_avd(), Hw()).WillRepeatedly(testing::ReturnRef(hw));
    EXPECT_CALL(emu.mock_avd(), Name()).WillRepeatedly(testing::Return("mock_avd"));
    EXPECT_CALL(emu.mock_avd(), ApiLevel()).WillRepeatedly(testing::Return(36));
    EXPECT_CALL(emu.mock_avd(), Arch()).WillRepeatedly(testing::Return(Avd::CpuArchitecture::kX86));

    const auto props = getBootProperties(emu.config(), "lavapipe");
    EXPECT_THAT(props, testing::IsSupersetOf(std::vector{
                           std::pair{"androidboot.debug.hwui.renderer", "skiagl"},
                           std::pair{"androidboot.debug.renderengine.backend", "skiaglthreaded"},
                       }));
    EXPECT_THAT(props,
                testing::Not(testing::Contains(testing::Pair(
                        "androidboot.surface_flinger.renderengine_graphite_vulkan", testing::_))));
}

TEST(BootProperties, HostVideoDecoderTransportFollowsApiLevel) {
    using S = android_studio::EmulatorFeatureFlagState;
    base::TestSystem sys("");
    // "2": /dev/goldfish_address_space (API <= 36); "3": the "media" pipe.
    const std::vector hwcodec_address_space{
        std::pair{"androidboot.qemu.hwcodec.avcdec", "2"},
        std::pair{"androidboot.qemu.hwcodec.hevcdec", "2"},
        std::pair{"androidboot.qemu.hwcodec.vpxdec", "2"},
        std::pair{"androidboot.qemu.hwcodec.av1dec", "2"},
        std::pair{"androidboot.qemu.hwcodec.avcenc", "2"},
        std::pair{"androidboot.qemu.hwcodec.hevcenc", "2"},
        std::pair{"androidboot.qemu.hwcodec.vp8enc", "2"},
        std::pair{"androidboot.qemu.hwcodec.vp9enc", "2"},
        std::pair{"androidboot.qemu.hwcodec.av1enc", "2"},
    };
    const std::vector hwcodec_pipe{
        std::pair{"androidboot.qemu.hwcodec.avcdec", "3"},
        std::pair{"androidboot.qemu.hwcodec.hevcdec", "3"},
        std::pair{"androidboot.qemu.hwcodec.vpxdec", "3"},
        std::pair{"androidboot.qemu.hwcodec.av1dec", "3"},
        std::pair{"androidboot.qemu.hwcodec.avcenc", "3"},
        std::pair{"androidboot.qemu.hwcodec.hevcenc", "3"},
        std::pair{"androidboot.qemu.hwcodec.vp8enc", "3"},
        std::pair{"androidboot.qemu.hwcodec.vp9enc", "3"},
        std::pair{"androidboot.qemu.hwcodec.av1enc", "3"},
    };
    const std::vector hwcodec_off{
        std::pair{"androidboot.qemu.hwcodec.avcdec", "0"},
        std::pair{"androidboot.qemu.hwcodec.hevcdec", "0"},
        std::pair{"androidboot.qemu.hwcodec.vpxdec", "0"},
        std::pair{"androidboot.qemu.hwcodec.av1dec", "0"},
        std::pair{"androidboot.qemu.hwcodec.avcenc", "0"},
        std::pair{"androidboot.qemu.hwcodec.hevcenc", "0"},
        std::pair{"androidboot.qemu.hwcodec.vp8enc", "0"},
        std::pair{"androidboot.qemu.hwcodec.vp9enc", "0"},
        std::pair{"androidboot.qemu.hwcodec.av1enc", "0"},
    };

    // API 36 reaches the host decoders through goldfish_address_space.
    {
        FakeEmulator emu;
        emu.feature_flags().SetEnabledOverride(S::MINIGBM, false);
        emu.feature_flags().SetEnabledOverride(S::HARDWARE_DECODER, true);
        auto hw = HardwareConfig();
        EXPECT_CALL(emu.mock_avd(), Hw()).WillRepeatedly(testing::ReturnRef(hw));
        EXPECT_CALL(emu.mock_avd(), Name()).WillRepeatedly(testing::Return("mock_avd"));
        EXPECT_CALL(emu.mock_avd(), ApiLevel()).WillRepeatedly(testing::Return(36));
        EXPECT_CALL(emu.mock_avd(), Arch())
                .WillRepeatedly(testing::Return(Avd::CpuArchitecture::kX86));

        EXPECT_THAT(getBootProperties(emu.config(), "lavapipe"),
                    testing::IsSupersetOf(hwcodec_address_space));
    }

    // The HardwareDecoder feature turns it off.
    {
        FakeEmulator emu;
        emu.feature_flags().SetEnabledOverride(S::MINIGBM, false);
        emu.feature_flags().SetEnabledOverride(S::HARDWARE_DECODER, false);
        auto hw = HardwareConfig();
        EXPECT_CALL(emu.mock_avd(), Hw()).WillRepeatedly(testing::ReturnRef(hw));
        EXPECT_CALL(emu.mock_avd(), Name()).WillRepeatedly(testing::Return("mock_avd"));
        EXPECT_CALL(emu.mock_avd(), ApiLevel()).WillRepeatedly(testing::Return(36));
        EXPECT_CALL(emu.mock_avd(), Arch())
                .WillRepeatedly(testing::Return(Avd::CpuArchitecture::kX86));

        EXPECT_THAT(getBootProperties(emu.config(), "lavapipe"),
                    testing::IsSupersetOf(hwcodec_off));
    }

    // An API 36 AVD with MINIGBM runs virtio-gpu: the address-space sink has
    // no legacy renderer to upload into, and the guest codecs below API 37
    // do not know the pipe, so host decoding stays off.
    {
        FakeEmulator emu;
        emu.feature_flags().SetEnabledOverride(S::MINIGBM, true);
        emu.feature_flags().SetEnabledOverride(S::HARDWARE_DECODER, true);
        auto hw = HardwareConfig();
        EXPECT_CALL(emu.mock_avd(), Hw()).WillRepeatedly(testing::ReturnRef(hw));
        EXPECT_CALL(emu.mock_avd(), Name()).WillRepeatedly(testing::Return("mock_avd"));
        EXPECT_CALL(emu.mock_avd(), ApiLevel()).WillRepeatedly(testing::Return(36));
        EXPECT_CALL(emu.mock_avd(), Arch())
                .WillRepeatedly(testing::Return(Avd::CpuArchitecture::kX86));

        EXPECT_THAT(getBootProperties(emu.config(), "lavapipe"),
                    testing::IsSupersetOf(hwcodec_off));
    }

    // API >= 37 has no goldfish_address_space; the guest uses the "media"
    // pipe (value "3", ignored by older guest codecs that only know "2").
    {
        FakeEmulator emu;
        emu.feature_flags().SetEnabledOverride(S::HARDWARE_DECODER, true);
        auto hw = HardwareConfig();
        EXPECT_CALL(emu.mock_avd(), Hw()).WillRepeatedly(testing::ReturnRef(hw));
        EXPECT_CALL(emu.mock_avd(), Name()).WillRepeatedly(testing::Return("mock_avd"));
        EXPECT_CALL(emu.mock_avd(), ApiLevel()).WillRepeatedly(testing::Return(37));
        EXPECT_CALL(emu.mock_avd(), Arch())
                .WillRepeatedly(testing::Return(Avd::CpuArchitecture::kX86));

        EXPECT_THAT(getBootProperties(emu.config(), "lavapipe"),
                    testing::IsSupersetOf(hwcodec_pipe));
    }

    // ... unless the feature is off.
    {
        FakeEmulator emu;
        emu.feature_flags().SetEnabledOverride(S::HARDWARE_DECODER, false);
        auto hw = HardwareConfig();
        EXPECT_CALL(emu.mock_avd(), Hw()).WillRepeatedly(testing::ReturnRef(hw));
        EXPECT_CALL(emu.mock_avd(), Name()).WillRepeatedly(testing::Return("mock_avd"));
        EXPECT_CALL(emu.mock_avd(), ApiLevel()).WillRepeatedly(testing::Return(37));
        EXPECT_CALL(emu.mock_avd(), Arch())
                .WillRepeatedly(testing::Return(Avd::CpuArchitecture::kX86));

        EXPECT_THAT(getBootProperties(emu.config(), "lavapipe"),
                    testing::IsSupersetOf(hwcodec_off));
    }
}

TEST(BootPropertiesDeathTest, FailsBelowMinSupportedApiLevel) {
    base::TestSystem sys("");
    FakeEmulator emu;

    auto hw = HardwareConfig();
    EXPECT_CALL(emu.mock_avd(), Hw()).WillRepeatedly(testing::ReturnRef(hw));
    EXPECT_CALL(emu.mock_avd(), Name()).WillRepeatedly(testing::Return("mock_avd"));
    EXPECT_CALL(emu.mock_avd(), ApiLevel()).WillRepeatedly(testing::Return(23));
    EXPECT_CALL(emu.mock_avd(), Arch()).WillRepeatedly(testing::Return(Avd::CpuArchitecture::kX86));

    EXPECT_DEATH(getBootProperties(emu.config(), "lavapipe"),
                 "API levels below 24 are not supported yet\\.");
}

TEST(Initrd, FailsWhenDynamicPartitionDisabled) {
    using S = android_studio::EmulatorFeatureFlagState;
    base::TestSystem sys("");
    FakeEmulator emu;
    emu.feature_flags().SetEnabledOverride(S::DYNAMIC_PARTITION, false);

    auto hw = HardwareConfig();
    EXPECT_CALL(emu.mock_avd(), Hw()).WillRepeatedly(testing::ReturnRef(hw));

    SnapshotDevice snapshot_dev;
    GpuDevice gpu_dev("gpu0", snapshot_dev);
    EXPECT_OK(gpu_dev.initialize(emu.config()));

    InitrdDevice dev(gpu_dev, snapshot_dev);
    auto status = dev.initialize(emu.config());
    EXPECT_FALSE(status.ok());
    EXPECT_EQ(status.code(), absl::StatusCode::kInvalidArgument);
}

TEST(BootProperties, FoldableAndResizableProperties) {
    base::TestSystem sys("");
    FakeEmulator emu;

    auto hw = HardwareConfig();
    hw.hw_sensor_hinge = true;
    hw.hw_sensor_hinge_count = 1;
    hw.hw_displayRegion_0_1_width = 1080;
    hw.hw_displayRegion_0_1_height = 2092;
    hw.hw_lcd_density = 420;
    hw.hw_resizable_configs =
            "phone-0-1080-2400-420, unfolded-1-2208-1840-420, tablet-2-1920-1200-240, "
            "desktop-3-1920-1080-160";
    EXPECT_CALL(emu.mock_avd(), Hw()).WillRepeatedly(testing::ReturnRef(hw));
    EXPECT_CALL(emu.mock_avd(), Name()).WillRepeatedly(testing::Return("mock_avd"));
    EXPECT_CALL(emu.mock_avd(), ApiLevel()).WillRepeatedly(testing::Return(37));
    EXPECT_CALL(emu.mock_avd(), Arch()).WillRepeatedly(testing::Return(Avd::CpuArchitecture::kX86));

    const auto props = getBootProperties(emu.config(), "lavapipe");
    EXPECT_THAT(props,
                testing::IsSupersetOf(std::vector{
                    std::pair{"androidboot.qemu.external.displays", "1,1080,2092,420,0"},
                    std::pair{"androidboot.qemu.autorotate", "1"},
                    std::pair{"androidboot.qemu.display.settings.xml", "resizable"},
                    std::pair{"androidboot.qemu.display.0.configs",
                              "0:1080:2400:420:420;1:2208:1840:420:420;2:1920:1200:240:240;"
                              "3:1920:1080:160:160"},
                }));
}

TEST(BootProperties, ResizableConfigsIgnoredBelowApi34) {
    base::TestSystem sys("");
    FakeEmulator emu;

    auto hw = HardwareConfig();
    hw.hw_lcd_width = 1080;
    hw.hw_lcd_height = 2400;
    hw.hw_lcd_density = 420;
    hw.hw_resizable_configs =
            "phone-0-1080-2400-420, unfolded-1-2208-1840-420, tablet-2-1920-1200-240, "
            "desktop-3-1920-1080-160";
    EXPECT_CALL(emu.mock_avd(), Hw()).WillRepeatedly(testing::ReturnRef(hw));
    EXPECT_CALL(emu.mock_avd(), Name()).WillRepeatedly(testing::Return("mock_avd"));
    EXPECT_CALL(emu.mock_avd(), ApiLevel()).WillRepeatedly(testing::Return(33));
    EXPECT_CALL(emu.mock_avd(), Arch()).WillRepeatedly(testing::Return(Avd::CpuArchitecture::kX86));

    const auto props = getBootProperties(emu.config(), "lavapipe");
    for (const auto& [key, value] : props) {
        EXPECT_NE(key, "androidboot.qemu.display.settings.xml") << value;
        EXPECT_NE(key, "androidboot.qemu.display.0.configs") << value;
    }
}

TEST(BootProperties, ResizableDesktopConfigDroppedBelowApi37) {
    base::TestSystem sys("");
    FakeEmulator emu;

    auto hw = HardwareConfig();
    hw.hw_lcd_width = 1080;
    hw.hw_lcd_height = 2400;
    hw.hw_lcd_density = 420;
    hw.hw_resizable_configs =
            "phone-0-1080-2400-420, unfolded-1-2208-1840-420, tablet-2-1920-1200-240, "
            "desktop-3-1920-1080-160";
    EXPECT_CALL(emu.mock_avd(), Hw()).WillRepeatedly(testing::ReturnRef(hw));
    EXPECT_CALL(emu.mock_avd(), Name()).WillRepeatedly(testing::Return("mock_avd"));
    EXPECT_CALL(emu.mock_avd(), ApiLevel()).WillRepeatedly(testing::Return(36));
    EXPECT_CALL(emu.mock_avd(), Arch()).WillRepeatedly(testing::Return(Avd::CpuArchitecture::kX86));

    const auto props = getBootProperties(emu.config(), "lavapipe");
    EXPECT_THAT(props, testing::Contains(std::pair{"androidboot.qemu.display.settings.xml",
                                                   "resizable"}));
    EXPECT_THAT(props, testing::Contains(std::pair{
                               "androidboot.qemu.display.0.configs",
                               "0:1080:2400:420:420;1:2208:1840:420:420;2:1920:1200:240:240"}));
}

TEST(BootProperties, FoldableWithoutSecondaryDisplayRegionOmitsExternalDisplays) {
    base::TestSystem sys("");
    FakeEmulator emu;

    auto hw = HardwareConfig();
    hw.hw_sensor_hinge = true;
    hw.hw_sensor_hinge_count = 1;
    hw.hw_displayRegion_0_1_width = 0;
    hw.hw_displayRegion_0_1_height = 0;
    EXPECT_CALL(emu.mock_avd(), Hw()).WillRepeatedly(testing::ReturnRef(hw));
    EXPECT_CALL(emu.mock_avd(), Name()).WillRepeatedly(testing::Return("mock_avd"));
    EXPECT_CALL(emu.mock_avd(), ApiLevel()).WillRepeatedly(testing::Return(36));
    EXPECT_CALL(emu.mock_avd(), Arch()).WillRepeatedly(testing::Return(Avd::CpuArchitecture::kX86));

    const auto props = getBootProperties(emu.config(), "lavapipe");
    EXPECT_THAT(props, testing::Contains(std::pair{"androidboot.qemu.autorotate", "1"}));
    EXPECT_THAT(props, testing::Not(testing::Contains(
                               testing::Pair("androidboot.qemu.external.displays", testing::_))));

    // API <= 33 also omits external foldable displays even when a region is present.
    hw.hw_displayRegion_0_1_width = 1080;
    hw.hw_displayRegion_0_1_height = 2092;
    EXPECT_CALL(emu.mock_avd(), ApiLevel()).WillRepeatedly(testing::Return(33));
    const auto api33_props = getBootProperties(emu.config(), "lavapipe");
    EXPECT_THAT(api33_props, testing::Not(testing::Contains(testing::Pair(
                                     "androidboot.qemu.external.displays", testing::_))));
}

TEST(BootProperties, ExistingAdbKeyInjectsPubkeyWithoutKeygenOrServerKill) {
    base::TestSystem sys("");
    const fs::path temp_path = sys.GetTempRoot()->Path();
    const fs::path home_dir = temp_path / "home";
    const fs::path user_dir = home_dir / ".android";
    ASSERT_OK(android::base::file::mkdir_recursive(user_dir, 0750));
    sys.SetHomeDirectory(home_dir);

    const fs::path privkey_path = user_dir / "adbkey";
    ASSERT_TRUE(GenerateTestAdbPrivateKey(privkey_path));
    std::string expected_pubkey;
    ASSERT_TRUE(::goldfish::adb::PubkeyFromPrivkey(privkey_path, &expected_pubkey));

    MockAdbKillServer adb_server(MockAdbKillServer::kOkayReply);
    ASSERT_TRUE(adb_server.Valid());
    const ScopedDefaultAdbClientPort default_adb_port(adb_server.Port());

    ScopedFakeAdbKeygen fake_keygen;

    FakeEmulator emu;
    emu.user_paths().user_directory = user_dir;
    emu.user_paths().is_shared_user_directory = true;
    auto hw = HardwareConfig();
    EXPECT_CALL(emu.mock_avd(), Hw()).WillRepeatedly(testing::ReturnRef(hw));
    EXPECT_CALL(emu.mock_avd(), Name()).WillRepeatedly(testing::Return("mock_avd"));
    EXPECT_CALL(emu.mock_avd(), Arch()).WillRepeatedly(testing::Return(Avd::CpuArchitecture::kX86));

    const auto props = getBootProperties(emu.config(), "lavapipe");

    EXPECT_THAT(props, testing::Contains(std::pair{std::string("androidboot.qemu.adb.pubkey"),
                                                   expected_pubkey}));
    EXPECT_EQ(fake_keygen.invocations(), 0);
    EXPECT_EQ(adb_server.ConnectionCount(), 0);
}

TEST(Initrd, GeneratesMissingDefaultKeyKillsStaleAdbServerAndInjectsPubkey) {
    base::TestSystem sys("");
    const fs::path temp_path = sys.GetTempRoot()->Path();
    const fs::path home_dir = temp_path / "home";
    const fs::path user_dir = home_dir / ".android";
    const fs::path sdk_dir = temp_path / "sdk";
    const fs::path content_path = temp_path / "content";
    const fs::path system_initrd = temp_path / "system" / "ramdisk.img";

    sys.SetHomeDirectory(home_dir);
    CreateStubAdbExecutable(sdk_dir / "platform-tools");
    ASSERT_OK(android::base::file::mkdir_recursive(content_path, 0755));
    ASSERT_OK(android::base::file::mkdir_recursive(system_initrd.parent_path(), 0755));
    std::ofstream{system_initrd} << "ramdisk-bytes";

    MockAdbKillServer adb_server(MockAdbKillServer::kOkayReply);
    ASSERT_TRUE(adb_server.Valid());
    const ScopedDefaultAdbClientPort default_adb_port(adb_server.Port());

    ScopedFakeAdbKeygen fake_keygen;

    FakeEmulator emu(AndroidOptions{.no_snapshot_load = true});
    emu.user_paths().user_directory = user_dir;
    emu.user_paths().sdk_directory = sdk_dir;
    emu.user_paths().is_shared_user_directory = true;

    auto hw = HardwareConfig();
    SystemImagePaths sys_paths;
    sys_paths.ramdisk_image = system_initrd;
    EXPECT_CALL(emu.mock_avd(), Hw()).WillRepeatedly(testing::ReturnRef(hw));
    EXPECT_CALL(emu.mock_avd(), Name()).WillRepeatedly(testing::Return("mock_avd"));
    EXPECT_CALL(emu.mock_avd(), GetSystemImagePaths())
            .WillRepeatedly(testing::ReturnRef(sys_paths));
    EXPECT_CALL(emu.mock_avd(), GetContentPath()).WillRepeatedly(testing::Return(content_path));
    EXPECT_CALL(emu.mock_avd(), Arch()).WillRepeatedly(testing::Return(Avd::CpuArchitecture::kX86));

    SnapshotDevice snapshot_dev;
    ASSERT_OK(snapshot_dev.initialize(emu.config()));
    GpuDevice gpu_dev("gpu0", snapshot_dev);
    ASSERT_OK(gpu_dev.initialize(emu.config()));
    InitrdDevice dev(gpu_dev, snapshot_dev);
    ASSERT_OK(dev.initialize(emu.config()));

    EXPECT_EQ(fake_keygen.invocations(), 1);
    EXPECT_EQ(adb_server.ReceivedRequest(), MockAdbKillServer::kKillRequest);
    EXPECT_EQ(adb_server.ConnectionCount(), 1);
    EXPECT_TRUE(android::base::file::is_file(user_dir / "adbkey"));
    EXPECT_TRUE(android::base::file::is_file(user_dir / "adbkey.pub"));

    std::string expected_pubkey;
    ASSERT_TRUE(::goldfish::adb::PubkeyFromPrivkey(user_dir / "adbkey", &expected_pubkey));

    ASSERT_OK_AND_ASSIGN(
            const std::string initrd_bytes,
            android::base::file::read_whole_file(content_path / "initrd", /*binary=*/true));
    EXPECT_THAT(initrd_bytes, testing::HasSubstr(absl::StrCat("androidboot.qemu.adb.pubkey=\"",
                                                              expected_pubkey, "\"")));
}

TEST(BootProperties, GeneratesMissingDefaultKeyWhenNoAdbServerRunning) {
    base::TestSystem sys("");
    const fs::path temp_path = sys.GetTempRoot()->Path();
    const fs::path home_dir = temp_path / "home";
    const fs::path user_dir = home_dir / ".android";
    const fs::path sdk_dir = temp_path / "sdk";
    sys.SetHomeDirectory(home_dir);
    CreateStubAdbExecutable(sdk_dir / "platform-tools");

    int closed_port = 0;
    {
        android::base::ScopedSocket sock(android::base::socketTcp4LoopbackServer(/*port=*/0));
        ASSERT_TRUE(sock.valid());
        closed_port = android::base::socketGetPort(sock.get());
    }
    const ScopedDefaultAdbClientPort default_adb_port(closed_port);

    ScopedFakeAdbKeygen fake_keygen;

    FakeEmulator emu;
    emu.user_paths().user_directory = user_dir;
    emu.user_paths().sdk_directory = sdk_dir;
    emu.user_paths().is_shared_user_directory = true;
    auto hw = HardwareConfig();
    EXPECT_CALL(emu.mock_avd(), Hw()).WillRepeatedly(testing::ReturnRef(hw));
    EXPECT_CALL(emu.mock_avd(), Name()).WillRepeatedly(testing::Return("mock_avd"));
    EXPECT_CALL(emu.mock_avd(), Arch()).WillRepeatedly(testing::Return(Avd::CpuArchitecture::kX86));

    absl::ScopedMockLog log(absl::MockLogDefault::kIgnoreUnexpected);
    EXPECT_CALL(log, Log(absl::LogSeverity::kWarning, testing::_,
                         testing::HasSubstr("No ADB public key available")))
            .Times(0);
    EXPECT_CALL(log,
                Log(absl::LogSeverity::kWarning, testing::_, testing::HasSubstr("host ADB server")))
            .Times(0);
    log.StartCapturingLogs();
    const auto props = getBootProperties(emu.config(), "lavapipe");
    log.StopCapturingLogs();

    std::string expected_pubkey;
    ASSERT_TRUE(::goldfish::adb::PubkeyFromPrivkey(user_dir / "adbkey", &expected_pubkey));
    EXPECT_THAT(props, testing::Contains(std::pair{std::string("androidboot.qemu.adb.pubkey"),
                                                   expected_pubkey}));
    EXPECT_EQ(fake_keygen.invocations(), 1);
}

TEST(BootProperties, LogsActionableWarningWhenNoAdbPublicKeyAvailable) {
    base::TestSystem sys("");
    const fs::path temp_path = sys.GetTempRoot()->Path();
    const fs::path home_dir = temp_path / "home";
    const fs::path user_dir = home_dir / ".android";
    sys.SetHomeDirectory(home_dir);
    sys.EnvSet("PATH", "");

    FakeEmulator emu;
    emu.user_paths().user_directory = user_dir;
    emu.user_paths().is_shared_user_directory = true;
    auto hw = HardwareConfig();
    EXPECT_CALL(emu.mock_avd(), Hw()).WillRepeatedly(testing::ReturnRef(hw));
    EXPECT_CALL(emu.mock_avd(), Name()).WillRepeatedly(testing::Return("mock_avd"));
    EXPECT_CALL(emu.mock_avd(), Arch()).WillRepeatedly(testing::Return(Avd::CpuArchitecture::kX86));

    absl::ScopedMockLog log(absl::MockLogDefault::kIgnoreUnexpected);
    EXPECT_CALL(log, Log(absl::LogSeverity::kWarning, testing::_,
                         testing::AllOf(testing::HasSubstr("No ADB public key available"),
                                        testing::HasSubstr("install Android SDK Platform-Tools"),
                                        testing::HasSubstr("restart the emulator"))));
    log.StartCapturingLogs();
    const auto props = getBootProperties(emu.config(), "lavapipe");
    log.StopCapturingLogs();

    EXPECT_THAT(props,
                testing::Not(testing::Contains(testing::Key("androidboot.qemu.adb.pubkey"))));
}

TEST(BootProperties, GeneratesMissingDefaultKeyWarnsWhenAdbServerKillFails) {
    base::TestSystem sys("");
    const fs::path temp_path = sys.GetTempRoot()->Path();
    const fs::path home_dir = temp_path / "home";
    const fs::path user_dir = home_dir / ".android";
    const fs::path sdk_dir = temp_path / "sdk";
    sys.SetHomeDirectory(home_dir);
    CreateStubAdbExecutable(sdk_dir / "platform-tools");

    MockAdbKillServer adb_server(MockAdbKillServer::kBusyFailReply);
    ASSERT_TRUE(adb_server.Valid());
    const ScopedDefaultAdbClientPort default_adb_port(adb_server.Port());

    ScopedFakeAdbKeygen fake_keygen;

    FakeEmulator emu;
    emu.user_paths().user_directory = user_dir;
    emu.user_paths().sdk_directory = sdk_dir;
    emu.user_paths().is_shared_user_directory = true;
    auto hw = HardwareConfig();
    EXPECT_CALL(emu.mock_avd(), Hw()).WillRepeatedly(testing::ReturnRef(hw));
    EXPECT_CALL(emu.mock_avd(), Name()).WillRepeatedly(testing::Return("mock_avd"));
    EXPECT_CALL(emu.mock_avd(), Arch()).WillRepeatedly(testing::Return(Avd::CpuArchitecture::kX86));

    absl::ScopedMockLog log(absl::MockLogDefault::kIgnoreUnexpected);
    EXPECT_CALL(log,
                Log(absl::LogSeverity::kWarning, testing::_,
                    testing::AllOf(testing::HasSubstr("failed to stop running host ADB server"),
                                   testing::HasSubstr("busy"),
                                   testing::HasSubstr(
                                           "run 'adb kill-server' so it reloads the new key"))));
    log.StartCapturingLogs();
    const auto props = getBootProperties(emu.config(), "lavapipe");
    log.StopCapturingLogs();

    std::string expected_pubkey;
    ASSERT_TRUE(::goldfish::adb::PubkeyFromPrivkey(user_dir / "adbkey", &expected_pubkey));
    EXPECT_THAT(props, testing::Contains(std::pair{std::string("androidboot.qemu.adb.pubkey"),
                                                   expected_pubkey}));
    EXPECT_EQ(fake_keygen.invocations(), 1);
    EXPECT_EQ(adb_server.ReceivedRequest(), MockAdbKillServer::kKillRequest);
}

TEST(BootProperties, NonDefaultAdbServerPortSkipsKeygenAndHostServerKill) {
    base::TestSystem sys("");
    const fs::path temp_path = sys.GetTempRoot()->Path();
    const fs::path home_dir = temp_path / "home";
    const fs::path user_dir = home_dir / ".android";
    const fs::path sdk_dir = temp_path / "sdk";
    sys.SetHomeDirectory(home_dir);
    CreateStubAdbExecutable(sdk_dir / "platform-tools");

    // Stands in for the default port: a kill sent there by mistake reaches this server, not a
    // real one.
    MockAdbKillServer default_adb_server(MockAdbKillServer::kOkayReply);
    ASSERT_TRUE(default_adb_server.Valid());
    const ScopedDefaultAdbClientPort default_adb_port(default_adb_server.Port());

    MockAdbKillServer adb_server(MockAdbKillServer::kOkayReply);
    ASSERT_TRUE(adb_server.Valid());
    sys.EnvSet("ANDROID_ADB_SERVER_PORT", absl::StrCat(adb_server.Port()));

    ScopedFakeAdbKeygen fake_keygen;

    FakeEmulator emu;
    emu.user_paths().user_directory = user_dir;
    emu.user_paths().sdk_directory = sdk_dir;
    emu.user_paths().is_shared_user_directory = true;
    auto hw = HardwareConfig();
    EXPECT_CALL(emu.mock_avd(), Hw()).WillRepeatedly(testing::ReturnRef(hw));
    EXPECT_CALL(emu.mock_avd(), Name()).WillRepeatedly(testing::Return("mock_avd"));
    EXPECT_CALL(emu.mock_avd(), Arch()).WillRepeatedly(testing::Return(Avd::CpuArchitecture::kX86));

    absl::ScopedMockLog log(absl::MockLogDefault::kIgnoreUnexpected);
    EXPECT_CALL(log, Log(absl::LogSeverity::kWarning, testing::_,
                         testing::AllOf(testing::HasSubstr("No ADB public key available"),
                                        testing::HasSubstr("skipped generating a new ADB key"),
                                        testing::HasSubstr(
                                                absl::StrCat("ANDROID_ADB_SERVER_PORT is set to '",
                                                             adb_server.Port(), "'")),
                                        testing::HasSubstr("revert to default ports"))));
    log.StartCapturingLogs();
    const auto props = getBootProperties(emu.config(), "lavapipe");
    log.StopCapturingLogs();

    EXPECT_THAT(props,
                testing::Not(testing::Contains(testing::Key("androidboot.qemu.adb.pubkey"))));
    EXPECT_EQ(fake_keygen.invocations(), 0);
    EXPECT_FALSE(android::base::file::exists(user_dir / "adbkey"));
    EXPECT_EQ(adb_server.ConnectionCount(), 0);
    EXPECT_EQ(default_adb_server.ConnectionCount(), 0);
}

TEST(BootProperties, CustomUserDirGeneratesKeyWithoutKillingHostServer) {
    base::TestSystem sys("");
    const fs::path temp_path = sys.GetTempRoot()->Path();
    const fs::path home_dir = temp_path / "home";
    const fs::path custom_user_dir = temp_path / "custom_emulator_home";
    const fs::path sdk_dir = temp_path / "sdk";
    sys.SetHomeDirectory(home_dir);
    CreateStubAdbExecutable(sdk_dir / "platform-tools");

    MockAdbKillServer adb_server(MockAdbKillServer::kOkayReply);
    ASSERT_TRUE(adb_server.Valid());
    const ScopedDefaultAdbClientPort default_adb_port(adb_server.Port());

    ScopedFakeAdbKeygen fake_keygen;

    FakeEmulator emu;
    emu.user_paths().user_directory = custom_user_dir;
    emu.user_paths().sdk_directory = sdk_dir;
    auto hw = HardwareConfig();
    EXPECT_CALL(emu.mock_avd(), Hw()).WillRepeatedly(testing::ReturnRef(hw));
    EXPECT_CALL(emu.mock_avd(), Name()).WillRepeatedly(testing::Return("mock_avd"));
    EXPECT_CALL(emu.mock_avd(), Arch()).WillRepeatedly(testing::Return(Avd::CpuArchitecture::kX86));

    const auto props = getBootProperties(emu.config(), "lavapipe");

    std::string expected_pubkey;
    ASSERT_TRUE(::goldfish::adb::PubkeyFromPrivkey(custom_user_dir / "adbkey", &expected_pubkey));
    EXPECT_THAT(props, testing::Contains(std::pair{std::string("androidboot.qemu.adb.pubkey"),
                                                   expected_pubkey}));
    EXPECT_EQ(fake_keygen.invocations(), 1);
    EXPECT_EQ(adb_server.ConnectionCount(), 0);
}

TEST(BootProperties, WifiPropsFollowFeatureFlagsAndNoWifiOption) {
    using S = android_studio::EmulatorFeatureFlagState;
    base::TestSystem sys("");
    auto hw = HardwareConfig();

    const auto make_props = [&](int api_level, bool virtio_wifi, bool wifi, bool no_wifi = false) {
        AndroidOptions opts{};
        opts.no_wifi = no_wifi;
        FakeEmulator emu(opts);
        emu.feature_flags().SetEnabledOverride(S::VIRTIO_WIFI, virtio_wifi);
        emu.feature_flags().SetEnabledOverride(S::WIFI, wifi);
        EXPECT_CALL(emu.mock_avd(), Hw()).WillRepeatedly(testing::ReturnRef(hw));
        EXPECT_CALL(emu.mock_avd(), Name()).WillRepeatedly(testing::Return("mock_avd"));
        EXPECT_CALL(emu.mock_avd(), Arch())
                .WillRepeatedly(testing::Return(Avd::CpuArchitecture::kX86));
        EXPECT_CALL(emu.mock_avd(), ApiLevel()).WillRepeatedly(testing::Return(api_level));
        return getBootProperties(emu.config(), "lavapipe");
    };

    // API 31+ with VirtioWifi emits androidboot.qemu.virtiowifi=1 (mutually exclusive with wifi).
    const auto api31_virtio = make_props(/*api_level=*/31, /*virtio_wifi=*/true, /*wifi=*/true);
    EXPECT_THAT(api31_virtio,
                testing::Contains(std::pair{std::string("androidboot.qemu.virtiowifi"), "1"}));
    EXPECT_THAT(api31_virtio,
                testing::Not(testing::Contains(testing::Key("androidboot.qemu.wifi"))));

    // API 30 with VirtioWifi=on (google_apis r16) emits qemu.virtiowifi=1.
    const auto api30_virtio = make_props(/*api_level=*/30, /*virtio_wifi=*/true, /*wifi=*/true);
    EXPECT_THAT(api30_virtio, testing::Contains(std::pair{std::string("qemu.virtiowifi"), "1"}));
    EXPECT_THAT(api30_virtio, testing::Not(testing::Contains(testing::Key("qemu.wifi"))));

    // API 30 without VirtioWifi (Play Store / default) emits qemu.wifi=1.
    const auto api30_legacy = make_props(/*api_level=*/30, /*virtio_wifi=*/false, /*wifi=*/true);
    EXPECT_THAT(api30_legacy, testing::Contains(std::pair{std::string("qemu.wifi"), "1"}));
    EXPECT_THAT(api30_legacy, testing::Not(testing::Contains(testing::Key("qemu.virtiowifi"))));

    // API 24 with Wifi=on emits qemu.wifi=1.
    const auto api24_wifi = make_props(/*api_level=*/24, /*virtio_wifi=*/false, /*wifi=*/true);
    EXPECT_THAT(api24_wifi, testing::Contains(std::pair{std::string("qemu.wifi"), "1"}));

    // API 25-28 with Wifi=off (e.g. google3 images) omits both Wi-Fi boot properties.
    const auto api28_no_wifi_flag =
            make_props(/*api_level=*/28, /*virtio_wifi=*/false, /*wifi=*/false);
    EXPECT_THAT(api28_no_wifi_flag, testing::Not(testing::Contains(testing::Key("qemu.wifi"))));
    EXPECT_THAT(api28_no_wifi_flag,
                testing::Not(testing::Contains(testing::Key("qemu.virtiowifi"))));

    // -no-wifi suppresses both properties even when feature flags are enabled.
    const auto suppressed =
            make_props(/*api_level=*/31, /*virtio_wifi=*/true, /*wifi=*/true, /*no_wifi=*/true);
    EXPECT_THAT(suppressed,
                testing::Not(testing::Contains(testing::Key("androidboot.qemu.virtiowifi"))));
    EXPECT_THAT(suppressed, testing::Not(testing::Contains(testing::Key("androidboot.qemu.wifi"))));
}

TEST(BootProperties, LegacyApiGatesAndroidbootLogcatAndConsolepipe) {
    base::TestSystem sys("");
    auto hw = HardwareConfig();

    const auto make_props = [&](int api_level, AndroidOptions opts,
                                std::string_view build_type = "userdebug") {
        FakeEmulator emu(std::move(opts));
        EXPECT_CALL(emu.mock_avd(), Hw()).WillRepeatedly(testing::ReturnRef(hw));
        EXPECT_CALL(emu.mock_avd(), Name()).WillRepeatedly(testing::Return("mock_avd"));
        EXPECT_CALL(emu.mock_avd(), Arch())
                .WillRepeatedly(testing::Return(Avd::CpuArchitecture::kX86));
        EXPECT_CALL(emu.mock_avd(), ApiLevel()).WillRepeatedly(testing::Return(api_level));
        EXPECT_CALL(emu.mock_avd(), BuildType())
                .WillRepeatedly(testing::Return(std::string(build_type)));
        return getBootProperties(emu.config(), "lavapipe");
    };

    // Unrequested legacy boots omit both properties so `logcat -Q` exits immediately.
    for (int api_level : {24, 26, 30}) {
        SCOPED_TRACE(absl::StrCat("api_level=", api_level));
        const auto props = make_props(api_level, AndroidOptions{});
        EXPECT_THAT(props, testing::Not(testing::Contains(testing::Key("androidboot.logcat"))));
        EXPECT_THAT(props,
                    testing::Not(testing::Contains(testing::Key("androidboot.consolepipe"))));
        EXPECT_THAT(props, testing::Not(testing::Contains(testing::Key("qemu.logcat"))));
    }

    std::string logcat_path = "/tmp/logcat.txt";
    std::string filter = "*:W\tFoo:D Bar:I";
    std::string empty;

    // Empty options, -logcat alone, and user-build -logcat-output (even with -logcat) omit both
    // properties on legacy APIs because no host sink is active.
    {
        const auto empty_props = make_props(
                /*api_level=*/26,
                AndroidOptions{.logcat_output = empty.data(), .logcat = empty.data()});
        EXPECT_THAT(empty_props,
                    testing::Not(testing::Contains(testing::Key("androidboot.logcat"))));
        EXPECT_THAT(empty_props,
                    testing::Not(testing::Contains(testing::Key("androidboot.consolepipe"))));

        const auto filter_only_props =
                make_props(/*api_level=*/26, AndroidOptions{.logcat = filter.data()});
        EXPECT_THAT(filter_only_props,
                    testing::Not(testing::Contains(testing::Key("androidboot.logcat"))));
        EXPECT_THAT(filter_only_props,
                    testing::Not(testing::Contains(testing::Key("androidboot.consolepipe"))));

        const auto user_props = make_props(
                /*api_level=*/26,
                AndroidOptions{.logcat_output = logcat_path.data(), .logcat = filter.data()},
                /*build_type=*/"user");
        EXPECT_THAT(user_props,
                    testing::Not(testing::Contains(testing::Key("androidboot.logcat"))));
        EXPECT_THAT(user_props,
                    testing::Not(testing::Contains(testing::Key("androidboot.consolepipe"))));
    }

    // -logcat-output on userdebug/eng legacy APIs emits *:V and consolepipe.
    for (int api_level : {24, 26, 30}) {
        for (const std::string_view build_type : {"userdebug", "eng"}) {
            SCOPED_TRACE(absl::StrCat("api_level=", api_level, " build_type=", build_type));
            const auto props = make_props(
                    api_level, AndroidOptions{.logcat_output = logcat_path.data()}, build_type);
            EXPECT_THAT(props, testing::IsSupersetOf(std::vector{
                                   std::pair{std::string("androidboot.logcat"), std::string("*:V")},
                                   std::pair{std::string("androidboot.consolepipe"),
                                             std::string("qemu_pipe,pipe:logcat")},
                               }));
            EXPECT_THAT(props, testing::Not(testing::Contains(testing::Key("qemu.logcat"))));
        }
    }

    // Explicit -logcat filter with active -logcat-output on legacy APIs emits normalized tags and
    // consolepipe.
    {
        const auto props = make_props(
                /*api_level=*/26,
                AndroidOptions{.logcat_output = logcat_path.data(), .logcat = filter.data()});
        EXPECT_THAT(
                props,
                testing::IsSupersetOf(std::vector{
                    std::pair{std::string("androidboot.logcat"), std::string("*:W,Foo:D,Bar:I")},
                    std::pair{std::string("androidboot.consolepipe"),
                              std::string("qemu_pipe,pipe:logcat")},
                }));
    }

    // API 31+ uses virtconsole (/dev/hvc1), defaults to *:S, switches to *:V with -logcat-output,
    // and never emits androidboot.consolepipe.
    {
        const auto silent = make_props(/*api_level=*/31, AndroidOptions{});
        EXPECT_THAT(silent, testing::Contains(std::pair{std::string("androidboot.logcat"),
                                                        std::string("*:S")}));
        EXPECT_THAT(silent,
                    testing::Not(testing::Contains(testing::Key("androidboot.consolepipe"))));

        const auto active =
                make_props(/*api_level=*/31, AndroidOptions{.logcat_output = logcat_path.data()});
        EXPECT_THAT(active, testing::Contains(std::pair{std::string("androidboot.logcat"),
                                                        std::string("*:V")}));
        EXPECT_THAT(active,
                    testing::Not(testing::Contains(testing::Key("androidboot.consolepipe"))));
    }
}

TEST(IsValidAndroidSerialNo, AcceptsValidCddSerialNumbers) {
    EXPECT_TRUE(IsValidAndroidSerialNo("omnilabarm0"));
    EXPECT_TRUE(IsValidAndroidSerialNo("MUSE-US-5554"));
    EXPECT_TRUE(IsValidAndroidSerialNo("EMULATOR37X3X10"));
    EXPECT_TRUE(IsValidAndroidSerialNo("0123456789abcdefABCDEF"));
    EXPECT_TRUE(IsValidAndroidSerialNo("device_01.test,2-a"));
    EXPECT_TRUE(IsValidAndroidSerialNo("._,-"));
    EXPECT_TRUE(IsValidAndroidSerialNo("a"));
}

TEST(IsValidAndroidSerialNo, RejectsEmptyAndDisallowedCharacters) {
    EXPECT_FALSE(IsValidAndroidSerialNo(""));
    EXPECT_FALSE(IsValidAndroidSerialNo("MUSE US 5554"));
    EXPECT_FALSE(IsValidAndroidSerialNo("serial\n"));
    EXPECT_FALSE(IsValidAndroidSerialNo("serial\t1"));

    // Characters between ',' (0x2C) and '_' (0x5F) that are not in [a-zA-Z0-9._,-] must be
    // rejected.
    EXPECT_FALSE(IsValidAndroidSerialNo("serial/1"));
    EXPECT_FALSE(IsValidAndroidSerialNo("serial:5554"));
    EXPECT_FALSE(IsValidAndroidSerialNo("serial;1"));
    EXPECT_FALSE(IsValidAndroidSerialNo("serial=1"));
    EXPECT_FALSE(IsValidAndroidSerialNo("serial?1"));
    EXPECT_FALSE(IsValidAndroidSerialNo("serial@1"));
    EXPECT_FALSE(IsValidAndroidSerialNo("serial[1]"));
    EXPECT_FALSE(IsValidAndroidSerialNo("serial\\1"));
    EXPECT_FALSE(IsValidAndroidSerialNo("serial^1"));

    EXPECT_FALSE(IsValidAndroidSerialNo("serial+1"));
    EXPECT_FALSE(IsValidAndroidSerialNo("serial$1"));
    EXPECT_FALSE(IsValidAndroidSerialNo("serial\"1"));
    EXPECT_FALSE(IsValidAndroidSerialNo("serial\x80"));
    EXPECT_FALSE(IsValidAndroidSerialNo(std::string_view("abc\0def", 7)));
}

TEST(BootProperties, AndroidSerialNoOverridesAvdNameAndPreservesValidChars) {
    base::TestSystem sys("");
    auto hw = HardwareConfig();

    const auto make_props = [&](AndroidOptions opts, std::string_view avd_name) {
        FakeEmulator emu(std::move(opts));
        EXPECT_CALL(emu.mock_avd(), Hw()).WillRepeatedly(testing::ReturnRef(hw));
        EXPECT_CALL(emu.mock_avd(), Name()).WillRepeatedly(testing::Return(std::string(avd_name)));
        EXPECT_CALL(emu.mock_avd(), Arch())
                .WillRepeatedly(testing::Return(Avd::CpuArchitecture::kX86));
        return getBootProperties(emu.config(), "lavapipe");
    };

    absl::ScopedMockLog log(absl::MockLogDefault::kIgnoreUnexpected);
    EXPECT_CALL(log, Log(absl::LogSeverity::kWarning, testing::_,
                         testing::HasSubstr("-android-serialno")))
            .Times(0);
    log.StartCapturingLogs();

    // Without -android-serialno, fall back to the AVD name with non-alphanumerics replaced by 'X'.
    EXPECT_THAT(make_props(AndroidOptions{}, "MediumPhone_ps16k.arm_API_37"),
                testing::Contains(std::pair{std::string("androidboot.serialno"),
                                            std::string("MediumPhoneXps16kXarmXAPIX37")}));
    EXPECT_THAT(make_props(AndroidOptions{}, ""),
                testing::Not(testing::Contains(testing::Key("androidboot.serialno"))));

    // Valid -android-serialno values override the AVD name and preserve allowed CDD punctuation.
    for (std::string serialno : {std::string("omnilabarm0"), std::string("MUSE-US-5554"),
                                 std::string("device_01.test,2-a")}) {
        SCOPED_TRACE(serialno);
        const auto props = make_props(AndroidOptions{.android_serialno = serialno.data()},
                                      "MediumPhone_ps16k.arm_API_37");
        EXPECT_THAT(props,
                    testing::Contains(std::pair{std::string("androidboot.serialno"), serialno}));
    }
    log.StopCapturingLogs();
}

TEST(BootProperties, InvalidAndroidSerialNoLogsWarningAndFallsBackToSanitizedAvdName) {
    base::TestSystem sys("");
    auto hw = HardwareConfig();

    for (std::string invalid : {std::string(""), std::string("bad serial"), std::string("serial/1"),
                                std::string("serial:5554"), std::string("alice's_phone"),
                                std::string("serial\nnext"), std::string("serial\x80")}) {
        SCOPED_TRACE(invalid);
        FakeEmulator emu(AndroidOptions{.android_serialno = invalid.data()});
        EXPECT_CALL(emu.mock_avd(), Hw()).WillRepeatedly(testing::ReturnRef(hw));
        EXPECT_CALL(emu.mock_avd(), Name())
                .Times(1)
                .WillRepeatedly(testing::Return("MediumPhone_ps16k.arm_API_37"));
        EXPECT_CALL(emu.mock_avd(), Arch())
                .Times(1)
                .WillRepeatedly(testing::Return(Avd::CpuArchitecture::kX86));

        absl::ScopedMockLog log(absl::MockLogDefault::kIgnoreUnexpected);
        EXPECT_CALL(log, Log(absl::LogSeverity::kWarning, testing::_,
                             testing::AllOf(testing::HasSubstr("-android-serialno"),
                                            testing::HasSubstr("^[a-zA-Z0-9._,-]+$"),
                                            testing::Not(testing::HasSubstr("\n")),
                                            testing::Not(testing::HasSubstr("alice's")))))
                .Times(1);
        log.StartCapturingLogs();

        const auto props = getBootProperties(emu.config(), "lavapipe");
        log.StopCapturingLogs();
        EXPECT_THAT(props,
                    testing::Contains(std::pair{std::string("androidboot.serialno"),
                                                std::string("MediumPhoneXps16kXarmXAPIX37")}));
    }
}

TEST(Initrd, WritesAndroidSerialNoToBootconfig) {
    base::TestSystem sys("");
    const fs::path temp_root = sys.GetTempRoot()->Path();
    EXPECT_OK(android::base::file::mkdir_recursive(temp_root / "content", 0755));
    EXPECT_OK(android::base::file::mkdir_recursive(temp_root / "system", 0755));

    const fs::path system_initrd = temp_root / "system/ramdisk.img";
    EXPECT_OK(android::base::file::CreatePrivateFileExclusive(system_initrd, "ramdisk"));

    std::string serialno = "device_01.test,2-a";
    FakeEmulator emu(AndroidOptions{.android_serialno = serialno.data()});

    auto hw = HardwareConfig();
    SystemImagePaths paths;
    paths.ramdisk_image = system_initrd;
    EXPECT_CALL(emu.mock_avd(), Hw()).WillRepeatedly(testing::ReturnRef(hw));
    EXPECT_CALL(emu.mock_avd(), Name()).WillRepeatedly(testing::Return("MediumPhone_ps16k"));
    EXPECT_CALL(emu.mock_avd(), GetSystemImagePaths()).WillRepeatedly(testing::ReturnRef(paths));
    EXPECT_CALL(emu.mock_avd(), GetContentPath())
            .WillRepeatedly(testing::Return((temp_root / "content").string()));
    EXPECT_CALL(emu.mock_avd(), Arch()).WillRepeatedly(testing::Return(Avd::CpuArchitecture::kX86));

    SnapshotDevice snapshot_dev;
    EXPECT_OK(snapshot_dev.initialize(emu.config()));
    GpuDevice gpu_dev("gpu0", snapshot_dev);
    EXPECT_OK(gpu_dev.initialize(emu.config()));
    InitrdDevice dev(gpu_dev, snapshot_dev);
    EXPECT_OK(dev.initialize(emu.config()));

    const absl::StatusOr<std::string> contents =
            android::base::file::read_whole_file(temp_root / "content/initrd", /*binary=*/true);
    ASSERT_OK(contents);
    EXPECT_THAT(*contents, testing::HasSubstr("androidboot.serialno=\"device_01.test,2-a\""));
    EXPECT_THAT(*contents, testing::Not(testing::HasSubstr("MediumPhoneXps16k")));
}

}  // namespace android::goldfish::test
