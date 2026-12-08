// Copyright 2024 The Android Open Source Project
//
// This software is licensed under the terms of the GNU General Public
// License version 2, as published by the Free Software Foundation, and
// may be copied, distributed, and modified under those terms.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License for more details.

#include "memory_device.h"

#include <gtest/gtest.h>

#include <string>

#include "absl/status/status.h"
#include "absl/status/status_matchers.h"
#include "gmock/gmock.h"

#include "android/cmdline_definitions.h"
#include "android/status/status_matcher_macros.h"
#include "fake_emulator.h"
#include "goldfish/storage/storage_capacity.h"

namespace android::goldfish::test {

using ::android::base::operator""_B;
using ::android::base::operator""_GiB;
using ::android::base::operator""_MiB;
using testing::Eq;
using testing::Return;
using testing::ReturnRef;

TEST(MemoryDevice, Basic) {
    FakeEmulator emu;

    auto hw = HardwareConfig();
    hw.hw_ramSize = 512_MiB;
    EXPECT_CALL(emu.mock_avd(), Hw()).WillRepeatedly(ReturnRef(hw));
    EXPECT_CALL(emu.mock_avd(), ApiLevel()).WillRepeatedly(Return(21));

    MemoryDevice dev;
    EXPECT_OK(dev.initialize(emu.config()));
    EXPECT_THAT(dev.getQemuParameters(emu.config()), testing::ElementsAre(Eq("-m"), Eq("1024")));
}

TEST(MemoryDevice, Default) {
    FakeEmulator emu;

    auto hw = HardwareConfig();
    hw.hw_ramSize = 0_B;
    EXPECT_CALL(emu.mock_avd(), Hw()).WillRepeatedly(ReturnRef(hw));
    EXPECT_CALL(emu.mock_avd(), ApiLevel()).WillRepeatedly(Return(30));

    MemoryDevice dev;
    EXPECT_OK(dev.initialize(emu.config()));
    EXPECT_THAT(dev.getQemuParameters(emu.config()), testing::ElementsAre(Eq("-m"), Eq("2048")));
}

TEST(MemoryDevice, GiBRamSizeFromHwConfig) {
    FakeEmulator emu;

    auto hw = HardwareConfig();
    hw.hw_ramSize = 4_GiB;
    EXPECT_CALL(emu.mock_avd(), Hw()).WillRepeatedly(ReturnRef(hw));
    EXPECT_CALL(emu.mock_avd(), ApiLevel()).WillRepeatedly(Return(34));

    MemoryDevice dev;
    EXPECT_OK(dev.initialize(emu.config()));
    EXPECT_THAT(dev.getQemuParameters(emu.config()), testing::ElementsAre(Eq("-m"), Eq("4096")));
}

TEST(MemoryDevice, Override) {
    AndroidOptions opts{.memory = "1024"};
    FakeEmulator emu(std::move(opts));

    auto hw = HardwareConfig();
    hw.hw_ramSize = 512_MiB;
    EXPECT_CALL(emu.mock_avd(), Hw()).WillRepeatedly(ReturnRef(hw));
    EXPECT_CALL(emu.mock_avd(), ApiLevel()).WillRepeatedly(Return(21));

    MemoryDevice dev;
    EXPECT_OK(dev.initialize(emu.config()));
    EXPECT_THAT(dev.getQemuParameters(emu.config()), testing::ElementsAre(Eq("-m"), Eq("1024")));
}

TEST(MemoryDevice, OverrideWithUnitSuffix) {
    struct Case {
        const char* flag;
        const char* expected_mib;
    };
    constexpr Case kCases[] = {
        {"4G", "4096"},
        {"2048M", "2048"},
        {"1048576K", "1024"},
    };
    for (const Case& test_case : kCases) {
        SCOPED_TRACE(test_case.flag);
        std::string flag(test_case.flag);
        AndroidOptions opts{.memory = flag.data()};
        FakeEmulator emu(std::move(opts));

        auto hw = HardwareConfig();
        hw.hw_ramSize = 512_MiB;
        EXPECT_CALL(emu.mock_avd(), Hw()).WillRepeatedly(ReturnRef(hw));
        EXPECT_CALL(emu.mock_avd(), ApiLevel()).WillRepeatedly(Return(21));

        MemoryDevice dev;
        EXPECT_OK(dev.initialize(emu.config()));
        EXPECT_THAT(dev.getQemuParameters(emu.config()),
                    testing::ElementsAre(Eq("-m"), Eq(test_case.expected_mib)));
    }
}

TEST(MemoryDevice, Api37Minimum) {
    FakeEmulator emu;

    auto hw = HardwareConfig();
    hw.hw_ramSize = 512_MiB;
    EXPECT_CALL(emu.mock_avd(), Hw()).WillRepeatedly(ReturnRef(hw));
    EXPECT_CALL(emu.mock_avd(), ApiLevel()).WillRepeatedly(Return(37));

    MemoryDevice dev;
    EXPECT_OK(dev.initialize(emu.config()));
    EXPECT_THAT(dev.getQemuParameters(emu.config()), testing::ElementsAre(Eq("-m"), Eq("4096")));
}

TEST(MemoryDevice, LowRam) {
    AndroidOptions opts{.lowram = 1};
    FakeEmulator emu(std::move(opts));

    auto hw = HardwareConfig();
    hw.hw_ramSize = 512_MiB;
    EXPECT_CALL(emu.mock_avd(), Hw()).WillRepeatedly(ReturnRef(hw));
    EXPECT_CALL(emu.mock_avd(), ApiLevel()).WillRepeatedly(Return(37));

    MemoryDevice dev;
    EXPECT_OK(dev.initialize(emu.config()));
    EXPECT_THAT(dev.getQemuParameters(emu.config()), testing::ElementsAre(Eq("-m"), Eq("512")));
}

TEST(MemoryDevice, InvalidOverride) {
    for (const char* bad_value : {"foo", "-512"}) {
        SCOPED_TRACE(bad_value);
        std::string bad_flag(bad_value);
        AndroidOptions opts{.memory = bad_flag.data()};
        FakeEmulator emu(std::move(opts));

        auto hw = HardwareConfig();
        hw.hw_ramSize = 512_MiB;
        EXPECT_CALL(emu.mock_avd(), Hw()).WillRepeatedly(ReturnRef(hw));
        EXPECT_CALL(emu.mock_avd(), ApiLevel()).WillRepeatedly(Return(21));

        MemoryDevice dev;
        EXPECT_THAT(dev.initialize(emu.config()),
                    absl_testing::StatusIs(absl::StatusCode::kInvalidArgument));
    }
}

TEST(MemoryDevice, UnsupportedLowApiLevel) {
    FakeEmulator emu;

    auto hw = HardwareConfig();
    hw.hw_ramSize = 512_MiB;
    EXPECT_CALL(emu.mock_avd(), Hw()).WillRepeatedly(ReturnRef(hw));
    EXPECT_CALL(emu.mock_avd(), ApiLevel()).WillRepeatedly(Return(20));

    MemoryDevice dev;
    EXPECT_THAT(dev.initialize(emu.config()),
                absl_testing::StatusIs(absl::StatusCode::kInvalidArgument));
}

}  // namespace android::goldfish::test
