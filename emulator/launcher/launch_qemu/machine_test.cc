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

#include "machine.h"

#include <gtest/gtest.h>
#include <unistd.h>

#include <filesystem>

#include "absl/status/status_matchers.h"
#include "gmock/gmock.h"

#include "android/base/testing/test_system.h"
#include "android/status/status_matcher_macros.h"
#include "fake_emulator.h"

using ::absl_testing::IsOk;
using ::absl_testing::IsOkAndHolds;

namespace android::goldfish::test {

#ifdef __APPLE__
constexpr std::string_view bazelPostfix = ".signed";
#else
constexpr std::string_view bazelPostfix = "";
#endif

TEST(Machine, Basic_x86) {
    // TODO(b/400639867): Fix this:
    // Note that the following currently results in flaky tests due to the same tmp dir being used
    // by every test:
    //     base::TestSystem sys("");
    //     base::TestTempDir* tmp = sys.getTempRoot();
    //     ASSERT_TRUE(tmp->MakeSubFile("qemu-system-x86_64_signed"));

    auto launcher_path = std::filesystem::temp_directory_path();

    base::TestSystem sys(launcher_path);

    FakeEmulator emu;
    EXPECT_CALL(emu.mock_avd(), Arch())
            .Times(1)
            .WillRepeatedly(testing::Return(Avd::CpuArchitecture::kX86));

    Machine dev;
    EXPECT_OK(dev.initialize(emu.config()));
    EXPECT_THAT(dev.getQemuParameters(emu.config()),
                testing::ElementsAre(testing::Eq("-machine"), testing::Eq("goldfish")));
}

TEST(Machine, Basic_arm64) {
    auto launcher_path = std::filesystem::temp_directory_path();

    base::TestSystem sys(launcher_path);

    FakeEmulator emu;
    EXPECT_CALL(emu.mock_avd(), Arch())
            .Times(1)
            .WillRepeatedly(testing::Return(Avd::CpuArchitecture::kArm));

    Machine dev;
    EXPECT_OK(dev.initialize(emu.config()));
    EXPECT_THAT(dev.getQemuParameters(emu.config()),
                testing::ElementsAre(testing::Eq("-machine"), testing::Eq("goldfish-arm")));
}

TEST(Machine, LegacyGoldfishDevicesBelowApi37WithoutMinigbm) {
    using S = android_studio::EmulatorFeatureFlagState;
    auto launcher_path = std::filesystem::temp_directory_path();
    base::TestSystem sys(launcher_path);

    FakeEmulator emu;
    emu.feature_flags().SetEnabledOverride(S::MINIGBM, false);
    EXPECT_CALL(emu.mock_avd(), Arch())
            .Times(1)
            .WillRepeatedly(testing::Return(Avd::CpuArchitecture::kX86));
    EXPECT_CALL(emu.mock_avd(), ApiLevel()).WillRepeatedly(testing::Return(36));

    Machine dev;
    EXPECT_OK(dev.initialize(emu.config()));
    EXPECT_THAT(dev.getQemuParameters(emu.config()),
                testing::ElementsAre(testing::Eq("-machine"),
                                     testing::Eq("goldfish,goldfish-pipe=on,goldfish-sync=on")));
}

TEST(Machine, VirtioGpuWithMinigbmBelowApi37OmitsLegacyGoldfishDevices) {
    using S = android_studio::EmulatorFeatureFlagState;
    auto launcher_path = std::filesystem::temp_directory_path();
    base::TestSystem sys(launcher_path);

    // API 34 (e.g. XR) with Minigbm uses virtio-gpu and virtio-vsock, so
    // neither goldfish-pipe nor goldfish-sync should be attached.
    {
        FakeEmulator emu;
        emu.feature_flags().SetEnabledOverride(S::MINIGBM, true);
        EXPECT_CALL(emu.mock_avd(), Arch())
                .WillRepeatedly(testing::Return(Avd::CpuArchitecture::kArm));
        EXPECT_CALL(emu.mock_avd(), ApiLevel()).WillRepeatedly(testing::Return(34));

        Machine dev;
        EXPECT_OK(dev.initialize(emu.config()));
        EXPECT_THAT(dev.getQemuParameters(emu.config()),
                    testing::ElementsAre(testing::Eq("-machine"), testing::Eq("goldfish-arm")));
    }

    // Below API 31, virtio-vsock is unavailable so goldfish-pipe stays on for
    // non-GPU HALs/ADB/logcat while legacy goldfish-sync stays off.
    {
        FakeEmulator emu;
        emu.feature_flags().SetEnabledOverride(S::MINIGBM, true);
        EXPECT_CALL(emu.mock_avd(), Arch())
                .WillRepeatedly(testing::Return(Avd::CpuArchitecture::kX86));
        EXPECT_CALL(emu.mock_avd(), ApiLevel()).WillRepeatedly(testing::Return(30));

        Machine dev;
        EXPECT_OK(dev.initialize(emu.config()));
        EXPECT_THAT(dev.getQemuParameters(emu.config()),
                    testing::ElementsAre(testing::Eq("-machine"),
                                         testing::Eq("goldfish,goldfish-pipe=on")));
    }
}

TEST(Machine, LegacyGoldfishEventsBelowApi29) {
    using S = android_studio::EmulatorFeatureFlagState;
    auto launcher_path = std::filesystem::temp_directory_path();
    base::TestSystem sys(launcher_path);

    FakeEmulator emu28;
    emu28.feature_flags().SetEnabledOverride(S::MINIGBM, false);
    EXPECT_CALL(emu28.mock_avd(), Arch())
            .Times(1)
            .WillRepeatedly(testing::Return(Avd::CpuArchitecture::kX86));
    EXPECT_CALL(emu28.mock_avd(), ApiLevel()).WillRepeatedly(testing::Return(28));

    Machine dev28;
    EXPECT_OK(dev28.initialize(emu28.config()));
    EXPECT_THAT(
            dev28.getQemuParameters(emu28.config()),
            testing::ElementsAre(
                    testing::Eq("-machine"),
                    testing::Eq("goldfish,goldfish-pipe=on,goldfish-sync=on,goldfish-events=on")));

    FakeEmulator emu29;
    emu29.feature_flags().SetEnabledOverride(S::MINIGBM, false);
    EXPECT_CALL(emu29.mock_avd(), Arch())
            .Times(1)
            .WillRepeatedly(testing::Return(Avd::CpuArchitecture::kX86));
    EXPECT_CALL(emu29.mock_avd(), ApiLevel()).WillRepeatedly(testing::Return(29));

    Machine dev29;
    EXPECT_OK(dev29.initialize(emu29.config()));
    EXPECT_THAT(dev29.getQemuParameters(emu29.config()),
                testing::ElementsAre(testing::Eq("-machine"),
                                     testing::Eq("goldfish,goldfish-pipe=on,goldfish-sync=on")));
}

TEST(Machine, LegacyArmFstabDevicesBelowApi29) {
    base::TestSystem sys("");
    using S = android_studio::EmulatorFeatureFlagState;

    // Use multi-byte UTF-8 paths to verify non-ASCII path handling on Windows.
    // API 28 ARM with SystemAsRoot=on: only vendor= is passed (at slot 1 -> a003c00.virtio_mmio).
    {
        FakeEmulator emu;
        HardwareConfig hw{};
        hw.hw_sdCard = true;
        emu.feature_flags() = FeatureFlags::CreateForTesting({S::SYSTEM_AS_ROOT});
        emu.system_image_paths().vendor_image = "测试_🚀_é/vendor.img";
        emu.system_image_paths().encryption_key_image = "测试_🚀_é/encryptionkey.img";
        EXPECT_CALL(emu.mock_avd(), Arch()).WillRepeatedly(testing::Return(Avd::CpuArchitecture::kArm));
        EXPECT_CALL(emu.mock_avd(), ApiLevel()).WillRepeatedly(testing::Return(28));
        EXPECT_CALL(emu.mock_avd(), Hw()).WillRepeatedly(testing::ReturnRef(hw));

        Machine dev;
        EXPECT_OK(dev.initialize(emu.config()));
        EXPECT_THAT(dev.getQemuParameters(emu.config()),
                    testing::ElementsAre(
                            testing::Eq("-machine"),
                            testing::Eq("goldfish-arm,goldfish-pipe=on,goldfish-sync=on,"
                                        "goldfish-events=on,"
                                        "vendor=/dev/block/platform/a003c00.virtio_mmio/by-name/"
                                        "vendor")));
    }

    // API 27 ARM without SystemAsRoot: both vendor= (slot 1 -> a003c00) and system= (slot 5 ->
    // a003400) are passed.
    {
        FakeEmulator emu;
        HardwareConfig hw{};
        hw.hw_sdCard = true;
        emu.feature_flags() = FeatureFlags::CreateForTesting({});
        emu.system_image_paths().vendor_image = "测试_🚀_é/vendor.img";
        emu.system_image_paths().encryption_key_image = "测试_🚀_é/encryptionkey.img";
        EXPECT_CALL(emu.mock_avd(), Arch()).WillRepeatedly(testing::Return(Avd::CpuArchitecture::kArm));
        EXPECT_CALL(emu.mock_avd(), ApiLevel()).WillRepeatedly(testing::Return(27));
        EXPECT_CALL(emu.mock_avd(), Hw()).WillRepeatedly(testing::ReturnRef(hw));

        Machine dev;
        EXPECT_OK(dev.initialize(emu.config()));
        EXPECT_THAT(dev.getQemuParameters(emu.config()),
                    testing::ElementsAre(
                            testing::Eq("-machine"),
                            testing::Eq("goldfish-arm,goldfish-pipe=on,goldfish-sync=on,"
                                        "goldfish-events=on,"
                                        "vendor=/dev/block/platform/a003c00.virtio_mmio/by-name/"
                                        "vendor,"
                                        "system=/dev/block/platform/a003400.virtio_mmio/by-name/"
                                        "system")));
    }
}

}  // namespace android::goldfish::test
