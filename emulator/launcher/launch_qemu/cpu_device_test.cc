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

#include "cpu_device.h"

#include <gtest/gtest.h>

#include <array>
#include <string>
#include <string_view>
#include <utility>

#include "absl/status/status.h"
#include "absl/status/status_matchers.h"
#include "gmock/gmock.h"

#include "android/base/system.h"
#include "android/cmdline_definitions.h"
#include "android/cpu/cpu_accelerator.h"
#include "android/status/status_matcher_macros.h"
#include "fake_emulator.h"

namespace android::goldfish::test {

using ::absl_testing::StatusIs;

TEST(Cpu, Basic_x86) {
    FakeEmulator emu;

    auto hw = HardwareConfig();
    hw.hw_cpu_ncore = 3;

    EXPECT_CALL(emu.mock_avd(), Hw()).Times(1).WillRepeatedly(testing::ReturnRef(hw));

    EXPECT_CALL(emu.mock_avd(), Arch())
            .Times(1)
            .WillRepeatedly(testing::Return(Avd::CpuArchitecture::kX86));

    SetCurrentCpuAcceleratorForTesting(CpuAccelerator::CPU_ACCELERATOR_KVM,
                                       AndroidCpuAcceleration::ANDROID_CPU_ACCELERATION_READY, "");
    CpuDevice::forceHostArch_TestOnly(Avd::CpuArchitecture::kX86);

    CpuDevice dev;
    EXPECT_OK(dev.initialize(emu.config()));
    EXPECT_THAT(dev.getQemuParameters(emu.config()),
                testing::ElementsAre(testing::Eq("-smp"), testing::Eq("3"), testing::Eq("-cpu"),
                                     testing::Eq("host"), testing::Eq("-accel"),
                                     testing::Eq("kvm")));
}

TEST(Cpu, Kvm_x86_BelowApi26_UsesSandyBridgeWithoutTscDeadline) {
    for (int api_level : {24, 25}) {
        FakeEmulator emu;

        auto hw = HardwareConfig();
        hw.hw_cpu_ncore = 3;
        EXPECT_CALL(emu.mock_avd(), Hw()).Times(1).WillRepeatedly(testing::ReturnRef(hw));
        EXPECT_CALL(emu.mock_avd(), Arch())
                .Times(1)
                .WillRepeatedly(testing::Return(Avd::CpuArchitecture::kX86));
        EXPECT_CALL(emu.mock_avd(), ApiLevel()).WillRepeatedly(testing::Return(api_level));

        SetCurrentCpuAcceleratorForTesting(CpuAccelerator::CPU_ACCELERATOR_KVM,
                                           AndroidCpuAcceleration::ANDROID_CPU_ACCELERATION_READY,
                                           "");
        CpuDevice::forceHostArch_TestOnly(Avd::CpuArchitecture::kX86);

        CpuDevice dev;
        EXPECT_OK(dev.initialize(emu.config()));
        EXPECT_THAT(dev.getQemuParameters(emu.config()),
                    testing::ElementsAre(testing::Eq("-smp"), testing::Eq("3"), testing::Eq("-cpu"),
                                         testing::Eq("SandyBridge,-tsc-deadline"),
                                         testing::Eq("-accel"), testing::Eq("kvm")))
                << "api_level=" << api_level;
    }
}

TEST(Cpu, Kvm_x86_Api26AndUnknown_UseHost) {
    for (int api_level : {26, 28, 36, Avd::kUnknownApiLevel, 0}) {
        FakeEmulator emu;

        auto hw = HardwareConfig();
        hw.hw_cpu_ncore = 3;
        EXPECT_CALL(emu.mock_avd(), Hw()).Times(1).WillRepeatedly(testing::ReturnRef(hw));
        EXPECT_CALL(emu.mock_avd(), Arch())
                .Times(1)
                .WillRepeatedly(testing::Return(Avd::CpuArchitecture::kX86));
        EXPECT_CALL(emu.mock_avd(), ApiLevel()).WillRepeatedly(testing::Return(api_level));

        SetCurrentCpuAcceleratorForTesting(CpuAccelerator::CPU_ACCELERATOR_KVM,
                                           AndroidCpuAcceleration::ANDROID_CPU_ACCELERATION_READY,
                                           "");
        CpuDevice::forceHostArch_TestOnly(Avd::CpuArchitecture::kX86);

        CpuDevice dev;
        EXPECT_OK(dev.initialize(emu.config()));
        EXPECT_THAT(dev.getQemuParameters(emu.config()),
                    testing::ElementsAre(testing::Eq("-smp"), testing::Eq("3"), testing::Eq("-cpu"),
                                         testing::Eq("host"), testing::Eq("-accel"),
                                         testing::Eq("kvm")))
                << "api_level=" << api_level;
    }
}

struct SnapshotMigrationCase {
    bool allow_snapshot_migration;
    const char* qemu;
    int api_level;
    const char* expected_cpu;
};

TEST(Cpu, Kvm_x86_SnapshotMigrationUsesQemuCpuModel) {
    constexpr std::array<SnapshotMigrationCase, 10> kCases = {{
        // AllowSnapshotMigration pins the -qemu model instead of `host`.
        {true, "-cpu Haswell-noTSX,-pcid", 26, "Haswell-noTSX,-pcid"},
        {true, "-L /bios -cpu Haswell-noTSX,-pcid -smp cores=2", 36, "Haswell-noTSX,-pcid"},
        {true, "-cpu Haswell -cpu Skylake-Client", Avd::kUnknownApiLevel, "Skylake-Client"},
        // A later legacy classic-emulator model doesn't hide an earlier pinned model.
        {true, "-cpu Haswell -smp 2 -cpu android64-xts", 26, "Haswell"},
        // The caller drops tsc-deadline for API < 26 (b/584312225); the model is used as is.
        {true, "-cpu Haswell-noTSX,-tsc-deadline", 24, "Haswell-noTSX,-tsc-deadline"},
        // Legacy classic-emulator models and missing models keep the default.
        {true, "-cpu android64-xts", 26, "host"},
        {true, "-smp cores=2", 26, "host"},
        {true, "-cpu", 26, "host"},
        {true, "-cpu android64-xts", 25, "SandyBridge,-tsc-deadline"},
        // Without AllowSnapshotMigration the model isn't pinned.
        {false, "-cpu Haswell-noTSX", 26, "host"},
    }};
    for (const auto& c : kCases) {
        AndroidOptions opts{.qemu = const_cast<char*>(c.qemu)};
        FakeEmulator emu(std::move(opts));
        emu.feature_flags().SetEnabledOverride(
                android_studio::EmulatorFeatureFlagState::ALLOW_SNAPSHOT_MIGRATION,
                c.allow_snapshot_migration);

        auto hw = HardwareConfig();
        hw.hw_cpu_ncore = 3;
        EXPECT_CALL(emu.mock_avd(), Hw()).Times(1).WillRepeatedly(testing::ReturnRef(hw));
        EXPECT_CALL(emu.mock_avd(), Arch())
                .Times(1)
                .WillRepeatedly(testing::Return(Avd::CpuArchitecture::kX86));
        EXPECT_CALL(emu.mock_avd(), ApiLevel()).WillRepeatedly(testing::Return(c.api_level));

        SetCurrentCpuAcceleratorForTesting(CpuAccelerator::CPU_ACCELERATOR_KVM,
                                           AndroidCpuAcceleration::ANDROID_CPU_ACCELERATION_READY,
                                           "");
        CpuDevice::forceHostArch_TestOnly(Avd::CpuArchitecture::kX86);

        CpuDevice dev;
        EXPECT_OK(dev.initialize(emu.config()));
        EXPECT_THAT(dev.getQemuParameters(emu.config()),
                    testing::ElementsAre(testing::Eq("-smp"), testing::Eq("3"), testing::Eq("-cpu"),
                                         testing::Eq(c.expected_cpu), testing::Eq("-accel"),
                                         testing::Eq("kvm")))
                << "qemu='" << c.qemu << "' api_level=" << c.api_level
                << " allow_snapshot_migration=" << c.allow_snapshot_migration;
    }
}

TEST(Cpu, Arm_SnapshotMigrationUsesQemuCpuModel) {
    AndroidOptions opts{.qemu = const_cast<char*>("-cpu neoverse-n1")};
    FakeEmulator emu(std::move(opts));
    emu.feature_flags().SetEnabledOverride(
            android_studio::EmulatorFeatureFlagState::ALLOW_SNAPSHOT_MIGRATION, true);

    auto hw = HardwareConfig();
    hw.hw_cpu_ncore = 3;
    EXPECT_CALL(emu.mock_avd(), Hw()).Times(1).WillRepeatedly(testing::ReturnRef(hw));
    EXPECT_CALL(emu.mock_avd(), Arch())
            .Times(1)
            .WillRepeatedly(testing::Return(Avd::CpuArchitecture::kArm));

    SetCurrentCpuAcceleratorForTesting(CpuAccelerator::CPU_ACCELERATOR_KVM,
                                       AndroidCpuAcceleration::ANDROID_CPU_ACCELERATION_READY, "");
    CpuDevice::forceHostArch_TestOnly(Avd::CpuArchitecture::kArm);

    CpuDevice dev;
    EXPECT_OK(dev.initialize(emu.config()));
    EXPECT_THAT(dev.getQemuParameters(emu.config()),
                testing::ElementsAre(testing::Eq("-smp"), testing::Eq("3"), testing::Eq("-cpu"),
                                     testing::Eq("neoverse-n1"), testing::Eq("-accel"),
                                     testing::Eq("kvm")));
}

TEST(Cpu, FindQemuPassthroughCpuModel) {
    EXPECT_EQ(FindQemuPassthroughCpuModel(""), "");
    EXPECT_EQ(FindQemuPassthroughCpuModel("-cpu"), "");
    EXPECT_EQ(FindQemuPassthroughCpuModel("-smp cores=2"), "");
    EXPECT_EQ(FindQemuPassthroughCpuModel("-cpu  host"), "host");
    EXPECT_EQ(FindQemuPassthroughCpuModel("-L /b -cpu a -smp 2 -cpu b,-x"), "b,-x");
    EXPECT_EQ(FindQemuPassthroughCpuModel("-cpu android64-xts"), "");
    EXPECT_EQ(FindQemuPassthroughCpuModel("-cpu Haswell -smp 2 -cpu android64-xts"), "Haswell");
}

TEST(Cpu, FilterQemuPassthroughArgs) {
    using testing::ElementsAre;
    EXPECT_THAT(CpuDevice::FilterQemuPassthroughArgs("-L /b  -cpu android64-xts -smp 2", false),
                ElementsAre("-L", "/b", "-smp", "2"));
    EXPECT_THAT(CpuDevice::FilterQemuPassthroughArgs("-cpu android64 -cpu Haswell -smp 2", false),
                ElementsAre("-cpu", "Haswell", "-smp", "2"));
    EXPECT_THAT(
            CpuDevice::FilterQemuPassthroughArgs("-cpu Haswell -smp 2 -cpu android64-xts", true),
            ElementsAre("-smp", "2"));
    EXPECT_THAT(CpuDevice::FilterQemuPassthroughArgs("-smp 2 -cpu", true),
                ElementsAre("-smp", "2", "-cpu"));
}

TEST(Cpu, IsLegacyAndroidCpuModel) {
    EXPECT_TRUE(IsLegacyAndroidCpuModel("android64"));
    EXPECT_TRUE(IsLegacyAndroidCpuModel("android64-xts"));
    EXPECT_FALSE(IsLegacyAndroidCpuModel("host"));
    EXPECT_FALSE(IsLegacyAndroidCpuModel("android64-xts,-f16c"));
}

TEST(Cpu, NonKvm_x86_FallsBackToSandyBridge) {
    android::base::System::SetEnvironmentVariable("ANDROID_I_WANT_MY_TCG", "yes");
    AndroidOptions opts{.accel = "off"};
    FakeEmulator emu(std::move(opts));

    auto hw = HardwareConfig();
    hw.hw_cpu_ncore = 3;
    EXPECT_CALL(emu.mock_avd(), Hw()).Times(1).WillRepeatedly(testing::ReturnRef(hw));

    EXPECT_CALL(emu.mock_avd(), Arch())
            .Times(1)
            .WillRepeatedly(testing::Return(Avd::CpuArchitecture::kX86));

    SetCurrentCpuAcceleratorForTesting(
            CpuAccelerator::CPU_ACCELERATOR_NONE,
            AndroidCpuAcceleration::ANDROID_CPU_ACCELERATION_ACCEL_NOT_INSTALLED, "");
    CpuDevice::forceHostArch_TestOnly(Avd::CpuArchitecture::kX86);

    CpuDevice dev;
    EXPECT_OK(dev.initialize(emu.config()));
    EXPECT_THAT(dev.getQemuParameters(emu.config()),
                testing::ElementsAre(testing::Eq("-smp"), testing::Eq("3"), testing::Eq("-cpu"),
                                     testing::Eq("SandyBridge"), testing::Eq("-accel"),
                                     testing::Eq("tcg")));
    android::base::System::SetEnvironmentVariable("ANDROID_I_WANT_MY_TCG", "");
}

TEST(Cpu, NonKvm_x86_CpuFlagsByApiLevel) {
    constexpr std::array<std::pair<int, const char*>, 5> kCases = {{
        {24, "SandyBridge,-tsc-deadline"},
        {25, "SandyBridge,-tsc-deadline"},
        {26, "SandyBridge"},
        {Avd::kUnknownApiLevel, "SandyBridge"},
        {0, "SandyBridge"},
    }};
    for (const auto& [api_level, expected_cpu] : kCases) {
        FakeEmulator emu;

        auto hw = HardwareConfig();
        hw.hw_cpu_ncore = 3;
        EXPECT_CALL(emu.mock_avd(), Hw()).Times(1).WillRepeatedly(testing::ReturnRef(hw));
        EXPECT_CALL(emu.mock_avd(), Arch())
                .Times(1)
                .WillRepeatedly(testing::Return(Avd::CpuArchitecture::kX86));
        EXPECT_CALL(emu.mock_avd(), ApiLevel()).WillRepeatedly(testing::Return(api_level));

        SetCurrentCpuAcceleratorForTesting(CpuAccelerator::CPU_ACCELERATOR_WHPX,
                                           AndroidCpuAcceleration::ANDROID_CPU_ACCELERATION_READY,
                                           "");
        CpuDevice::forceHostArch_TestOnly(Avd::CpuArchitecture::kX86);

        CpuDevice dev;
        EXPECT_OK(dev.initialize(emu.config()));
        EXPECT_THAT(dev.getQemuParameters(emu.config()),
                    testing::ElementsAre(testing::Eq("-smp"), testing::Eq("3"), testing::Eq("-cpu"),
                                         testing::Eq(expected_cpu), testing::Eq("-accel"),
                                         testing::Eq("whpx")))
                << "api_level=" << api_level;
    }
}

TEST(Cpu, Aehd_x86_CpuFlagsByApiLevel) {
    android::base::System::SetEnvironmentVariable("ENABLE_AEHD_IN_QEMU", "1");

    constexpr std::array<std::pair<int, const char*>, 5> kCases = {{
        {24, "SandyBridge,-rdtscp,-tsc-deadline"},
        {25, "SandyBridge,-rdtscp,-tsc-deadline"},
        {26, "SandyBridge,-rdtscp"},
        {Avd::kUnknownApiLevel, "SandyBridge,-rdtscp"},
        {0, "SandyBridge,-rdtscp"},
    }};
    for (const auto& [api_level, expected_cpu] : kCases) {
        FakeEmulator emu;

        auto hw = HardwareConfig();
        hw.hw_cpu_ncore = 3;
        EXPECT_CALL(emu.mock_avd(), Hw()).Times(1).WillRepeatedly(testing::ReturnRef(hw));
        EXPECT_CALL(emu.mock_avd(), Arch())
                .Times(1)
                .WillRepeatedly(testing::Return(Avd::CpuArchitecture::kX86));
        EXPECT_CALL(emu.mock_avd(), ApiLevel()).WillRepeatedly(testing::Return(api_level));

        SetCurrentCpuAcceleratorForTesting(CpuAccelerator::CPU_ACCELERATOR_KVM,
                                           AndroidCpuAcceleration::ANDROID_CPU_ACCELERATION_READY,
                                           "");
        CpuDevice::forceHostArch_TestOnly(Avd::CpuArchitecture::kX86);

        CpuDevice dev;
        EXPECT_OK(dev.initialize(emu.config()));
        EXPECT_THAT(dev.getQemuParameters(emu.config()),
                    testing::ElementsAre(testing::Eq("-smp"), testing::Eq("3"), testing::Eq("-cpu"),
                                         testing::Eq(expected_cpu), testing::Eq("-accel"),
                                         testing::Eq("aehd")))
                << "api_level=" << api_level;
    }

    android::base::System::SetEnvironmentVariable("ENABLE_AEHD_IN_QEMU", "");
}

TEST(Cpu, Basic_arm64) {
    FakeEmulator emu;

    auto hw = HardwareConfig();
    hw.hw_cpu_ncore = 3;
    EXPECT_CALL(emu.mock_avd(), Hw()).Times(1).WillRepeatedly(testing::ReturnRef(hw));

    EXPECT_CALL(emu.mock_avd(), Arch())
            .Times(1)
            .WillRepeatedly(testing::Return(Avd::CpuArchitecture::kArm));

    SetCurrentCpuAcceleratorForTesting(CpuAccelerator::CPU_ACCELERATOR_HVF,
                                       AndroidCpuAcceleration::ANDROID_CPU_ACCELERATION_READY, "");
    CpuDevice::forceHostArch_TestOnly(Avd::CpuArchitecture::kArm);

    CpuDevice dev;
    EXPECT_OK(dev.initialize(emu.config()));
    EXPECT_THAT(
            dev.getQemuParameters(emu.config()),
            testing::ElementsAre(testing::Eq("-smp"), testing::Eq("3"), testing::Eq("-cpu"),
                                 testing::Eq("max"), testing::Eq("-accel"), testing::Eq("hvf")));
}

TEST(Cpu, AccelOff) {
    android::base::System::SetEnvironmentVariable("ANDROID_I_WANT_MY_TCG", "");
    AndroidOptions opts{.accel = "off"};
    FakeEmulator emu(std::move(opts));

    auto hw = HardwareConfig();
    hw.hw_cpu_ncore = 3;
    EXPECT_CALL(emu.mock_avd(), Hw()).Times(0).WillRepeatedly(testing::ReturnRef(hw));

    EXPECT_CALL(emu.mock_avd(), Arch())
            .Times(1)
            .WillRepeatedly(testing::Return(Avd::CpuArchitecture::kArm));

    SetCurrentCpuAcceleratorForTesting(CpuAccelerator::CPU_ACCELERATOR_HVF,
                                       AndroidCpuAcceleration::ANDROID_CPU_ACCELERATION_READY, "");
    CpuDevice::forceHostArch_TestOnly(Avd::CpuArchitecture::kArm);

    CpuDevice dev;
    EXPECT_THAT(dev.initialize(emu.config()),
                absl_testing::StatusIs(absl::StatusCode::kInvalidArgument));
}

TEST(Cpu, AccelOffWithTcgEnvVar) {
    android::base::System::SetEnvironmentVariable("ANDROID_I_WANT_MY_TCG", "yes");
    AndroidOptions opts{.accel = "off"};
    FakeEmulator emu(std::move(opts));

    auto hw = HardwareConfig();
    hw.hw_cpu_ncore = 3;
    EXPECT_CALL(emu.mock_avd(), Hw()).Times(1).WillRepeatedly(testing::ReturnRef(hw));

    EXPECT_CALL(emu.mock_avd(), Arch())
            .Times(1)
            .WillRepeatedly(testing::Return(Avd::CpuArchitecture::kArm));

    SetCurrentCpuAcceleratorForTesting(CpuAccelerator::CPU_ACCELERATOR_HVF,
                                       AndroidCpuAcceleration::ANDROID_CPU_ACCELERATION_READY, "");
    CpuDevice::forceHostArch_TestOnly(Avd::CpuArchitecture::kArm);

    CpuDevice dev;
    EXPECT_OK(dev.initialize(emu.config()));
    EXPECT_THAT(dev.getQemuParameters(emu.config()),
                testing::ElementsAre(testing::Eq("-smp"), testing::Eq("3"), testing::Eq("-cpu"),
                                     testing::Eq("cortex-a53"), testing::Eq("-accel"),
                                     testing::Eq("tcg")));
    android::base::System::SetEnvironmentVariable("ANDROID_I_WANT_MY_TCG", "");
}

TEST(Cpu, HostAndTargetMismatch) {
    FakeEmulator emu;

    auto hw = HardwareConfig();
    hw.hw_cpu_ncore = 3;
    EXPECT_CALL(emu.mock_avd(), Hw()).Times(0).WillRepeatedly(testing::ReturnRef(hw));

    EXPECT_CALL(emu.mock_avd(), Arch())
            .Times(1)
            .WillRepeatedly(testing::Return(Avd::CpuArchitecture::kX86));

    SetCurrentCpuAcceleratorForTesting(CpuAccelerator::CPU_ACCELERATOR_HVF,
                                       AndroidCpuAcceleration::ANDROID_CPU_ACCELERATION_READY, "");
    CpuDevice::forceHostArch_TestOnly(Avd::CpuArchitecture::kArm);

    CpuDevice dev;
    EXPECT_THAT(dev.initialize(emu.config()),
                absl_testing::StatusIs(absl::StatusCode::kInvalidArgument));
}

TEST(Cpu, NoHardwareAcceleratorAvailable) {
    FakeEmulator emu;

    auto hw = HardwareConfig();
    hw.hw_cpu_ncore = 3;
    EXPECT_CALL(emu.mock_avd(), Hw()).Times(0).WillRepeatedly(testing::ReturnRef(hw));

    EXPECT_CALL(emu.mock_avd(), Arch())
            .Times(1)
            .WillRepeatedly(testing::Return(Avd::CpuArchitecture::kX86));

    SetCurrentCpuAcceleratorForTesting(
            CpuAccelerator::CPU_ACCELERATOR_NONE,
            AndroidCpuAcceleration::ANDROID_CPU_ACCELERATION_ACCEL_NOT_INSTALLED, "");
    CpuDevice::forceHostArch_TestOnly(Avd::CpuArchitecture::kX86);

    CpuDevice dev;
    EXPECT_THAT(dev.initialize(emu.config()),
                absl_testing::StatusIs(absl::StatusCode::kInvalidArgument));
}

TEST(Cpu, CoresFlagOverride) {
    AndroidOptions opts{.cores = "5"};
    FakeEmulator emu(std::move(opts));

    auto hw = HardwareConfig();
    hw.hw_cpu_ncore = 3;
    EXPECT_CALL(emu.mock_avd(), Hw()).Times(1).WillRepeatedly(testing::ReturnRef(hw));

    EXPECT_CALL(emu.mock_avd(), Arch())
            .Times(1)
            .WillRepeatedly(testing::Return(Avd::CpuArchitecture::kX86));

    SetCurrentCpuAcceleratorForTesting(CpuAccelerator::CPU_ACCELERATOR_KVM,
                                       AndroidCpuAcceleration::ANDROID_CPU_ACCELERATION_READY, "");
    CpuDevice::forceHostArch_TestOnly(Avd::CpuArchitecture::kX86);

    CpuDevice dev;
    EXPECT_OK(dev.initialize(emu.config()));
    EXPECT_THAT(dev.getQemuParameters(emu.config()),
                testing::ElementsAre(testing::Eq("-smp"), testing::Eq("5"), testing::Eq("-cpu"),
                                     testing::Eq("host"), testing::Eq("-accel"),
                                     testing::Eq("kvm")));
}

TEST(Cpu, CoresFlagInvalid) {
    AndroidOptions opts{.cores = "nan"};
    FakeEmulator emu(std::move(opts));

    auto hw = HardwareConfig();
    hw.hw_cpu_ncore = 3;
    EXPECT_CALL(emu.mock_avd(), Hw()).Times(1).WillRepeatedly(testing::ReturnRef(hw));

    EXPECT_CALL(emu.mock_avd(), Arch())
            .Times(1)
            .WillRepeatedly(testing::Return(Avd::CpuArchitecture::kX86));

    SetCurrentCpuAcceleratorForTesting(CpuAccelerator::CPU_ACCELERATOR_KVM,
                                       AndroidCpuAcceleration::ANDROID_CPU_ACCELERATION_READY, "");
    CpuDevice::forceHostArch_TestOnly(Avd::CpuArchitecture::kX86);

    CpuDevice dev;
    EXPECT_THAT(dev.initialize(emu.config()), StatusIs(absl::StatusCode::kInvalidArgument));
}

}  // namespace android::goldfish::test
