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

#include "android/goldfish/memory_config.h"

#include <gtest/gtest.h>

#include "absl/status/status.h"
#include "absl/status/status_matchers.h"
#include "gmock/gmock.h"

#include "android/goldfish/hardware_config.h"
#include "android/status/status_matcher_macros.h"
#include "goldfish/storage/storage_capacity.h"

namespace android::goldfish {

using ::absl_testing::IsOkAndHolds;
using ::absl_testing::StatusIs;
using ::android::base::operator""_B;
using ::android::base::operator""_GiB;
using ::android::base::operator""_KiB;
using ::android::base::operator""_MiB;
using ::android::base::operator""_TiB;
using ::testing::HasSubstr;

class MemoryConfigTest : public ::testing::Test {
  protected:
    HardwareConfig hw;

    void SetUp() override {
        hw = HardwareConfig();
        // Set some defaults to avoid division by zero or other issues
        hw.hw_lcd_width = 1080;
        hw.hw_lcd_height = 1920;
        hw.hw_lcd_density = 420;
        hw.hw_ramSize = 2048_MiB;
        hw.vm_heapSize = 128_MiB;
    }
};

TEST_F(MemoryConfigTest, Basic) {
    hw.hw_ramSize = 512_MiB;
    auto status = MemoryConfig::FinalizeRamAndHeapSize(hw, 21, DeviceType::kPhone);
    EXPECT_TRUE(status.ok());
    EXPECT_EQ(hw.hw_ramSize, 1024_MiB);
}

TEST_F(MemoryConfigTest, Default) {
    hw.hw_ramSize = 0_B;
    auto status = MemoryConfig::FinalizeRamAndHeapSize(hw, 30, DeviceType::kPhone);
    EXPECT_TRUE(status.ok());
    EXPECT_EQ(hw.hw_ramSize, 2048_MiB);
}

TEST_F(MemoryConfigTest, SubMiBRamEnforcesMinimum) {
    hw.hw_ramSize = 512_KiB;
    ASSERT_OK(MemoryConfig::FinalizeRamAndHeapSize(hw, 21, DeviceType::kPhone));
    EXPECT_EQ(hw.hw_ramSize, 1024_MiB);
}

TEST_F(MemoryConfigTest, Api34Minimum) {
    hw.hw_ramSize = 512_MiB;
    auto status = MemoryConfig::FinalizeRamAndHeapSize(hw, 34, DeviceType::kPhone);
    EXPECT_TRUE(status.ok());
    // Minimum for API 34 is 2560 MiB
    EXPECT_EQ(hw.hw_ramSize, 2560_MiB);
}

TEST_F(MemoryConfigTest, Api34FoldableMinimum) {
    hw.hw_ramSize = 512_MiB;
    hw.hw_sensor_hinge = true;
    auto status = MemoryConfig::FinalizeRamAndHeapSize(hw, 34, DeviceType::kPhone);
    EXPECT_TRUE(status.ok());
    // Minimum for API 34 Foldable is 4096 MiB
    EXPECT_EQ(hw.hw_ramSize, 4096_MiB);
}

TEST_F(MemoryConfigTest, Api34LargeScreenMinimum) {
    hw.hw_ramSize = 512_MiB;
    hw.hw_lcd_width = 2000;
    hw.hw_lcd_height = 2000;  // 4M pixels > 3M
    auto status = MemoryConfig::FinalizeRamAndHeapSize(hw, 34, DeviceType::kPhone);
    EXPECT_TRUE(status.ok());
    // Minimum for API 34 Large Screen is 4096 MiB
    EXPECT_EQ(hw.hw_ramSize, 4096_MiB);
}

TEST_F(MemoryConfigTest, Api37Minimum) {
    hw.hw_ramSize = 512_MiB;
    auto status = MemoryConfig::FinalizeRamAndHeapSize(hw, 37, DeviceType::kPhone);
    EXPECT_TRUE(status.ok());
    // Minimum for API 37 is 4096 MiB
    EXPECT_EQ(hw.hw_ramSize, 4096_MiB);
}

TEST_F(MemoryConfigTest, Api37WearMinimumCappedAt2048) {
    hw.hw_ramSize = 1536_MiB;
    hw.hw_lcd_width = 454;
    hw.hw_lcd_height = 454;
    hw.hw_lcd_density = 320;
    ASSERT_OK(MemoryConfig::FinalizeRamAndHeapSize(hw, 37, DeviceType::kWear));
    EXPECT_EQ(hw.hw_ramSize, 2048_MiB);
    EXPECT_EQ(hw.vm_heapSize, 512_MiB);
}

TEST_F(MemoryConfigTest, Api30XrMinimumEnforces4096) {
    hw.hw_ramSize = 2048_MiB;
    ASSERT_OK(MemoryConfig::FinalizeRamAndHeapSize(hw, 30, DeviceType::kXr));
    EXPECT_EQ(hw.hw_ramSize, 4096_MiB);
}

TEST_F(MemoryConfigTest, BasicHeapSize) {
    hw.hw_ramSize = 2048_MiB;
    auto status = MemoryConfig::FinalizeRamAndHeapSize(hw, 30, DeviceType::kPhone);
    EXPECT_TRUE(status.ok());

    // Exact values might depend on internal tables, but we expect it to increase.
    EXPECT_GE(hw.vm_heapSize, 128_MiB);
    EXPECT_LE(hw.vm_heapSize, 576_MiB);
}

TEST_F(MemoryConfigTest, SmallRamForcesSmallHeap) {
    hw.hw_ramSize = 512_MiB;
    hw.vm_heapSize = 256_MiB;
    auto status = MemoryConfig::FinalizeRamAndHeapSize(hw, 21, DeviceType::kPhone);
    EXPECT_TRUE(status.ok());
    EXPECT_GE(hw.vm_heapSize, 32_MiB);
}

TEST_F(MemoryConfigTest, HeapSizeIncreasesRam) {
    // If we have a large heap requirement, it should push up RAM.
    hw.hw_ramSize = 64_MiB;
    hw.hw_lcd_density = 640;  // XXXHDPI
    hw.hw_lcd_width = 2000;
    hw.hw_lcd_height = 3000;  // Large screen

    auto status = MemoryConfig::FinalizeRamAndHeapSize(hw, 30, DeviceType::kPhone);
    EXPECT_TRUE(status.ok());
    EXPECT_GE(hw.hw_ramSize, hw.vm_heapSize * 2ULL);
}

TEST_F(MemoryConfigTest, CappedHeapSize) {
    hw.hw_ramSize = 8_GiB;
    hw.vm_heapSize = 1024_MiB;
    auto status = MemoryConfig::FinalizeRamAndHeapSize(hw, 30, DeviceType::kPhone);
    EXPECT_TRUE(status.ok());
    // Should be capped at 576 MiB
    EXPECT_EQ(hw.vm_heapSize, 576_MiB);
}

TEST_F(MemoryConfigTest, VeryLargeRamCapsHeapWithoutOverflow) {
    hw.hw_ramSize = 2_TiB;
    hw.vm_heapSize = 256_MiB;
    ASSERT_OK(MemoryConfig::FinalizeRamAndHeapSize(hw, 34, DeviceType::kPhone));
    EXPECT_EQ(hw.hw_ramSize, 2_TiB);
    EXPECT_EQ(hw.vm_heapSize, 576_MiB);
}

TEST_F(MemoryConfigTest, LowDensitySmallHeap) {
    hw.hw_ramSize = 1024_MiB;
    hw.hw_lcd_density = 120;  // LDPI
    hw.hw_lcd_width = 320;
    hw.hw_lcd_height = 480;
    hw.vm_heapSize = 256_MiB;
    auto status = MemoryConfig::FinalizeRamAndHeapSize(hw, 23, DeviceType::kPhone);
    EXPECT_TRUE(status.ok());
    EXPECT_EQ(hw.vm_heapSize, 256_MiB);
}

TEST_F(MemoryConfigTest, HighDensityLargeHeap) {
    hw.hw_ramSize = 4_GiB;
    hw.hw_lcd_density = 640;  // XXXHDPI
    hw.hw_lcd_width = 1440;
    hw.hw_lcd_height = 2560;
    hw.vm_heapSize = 32_MiB;  // Too small
    auto status = MemoryConfig::FinalizeRamAndHeapSize(hw, 30, DeviceType::kPhone);
    EXPECT_TRUE(status.ok());
    EXPECT_GE(hw.vm_heapSize, 256_MiB);
}

TEST_F(MemoryConfigTest, XlargeScreenMinHeapByApiLevel) {
    hw.hw_lcd_width = 2000;
    hw.hw_lcd_height = 3000;
    hw.hw_lcd_density = 420;  // ~8.58" diagonal -> LCD_SIZE_XLARGE

    hw.hw_ramSize = 1024_MiB;
    hw.vm_heapSize = 64_MiB;
    EXPECT_TRUE(MemoryConfig::FinalizeRamAndHeapSize(hw, 23, DeviceType::kPhone).ok());
    EXPECT_EQ(hw.vm_heapSize, 336_MiB);

    hw.hw_ramSize = 1024_MiB;
    hw.vm_heapSize = 64_MiB;
    EXPECT_TRUE(MemoryConfig::FinalizeRamAndHeapSize(hw, 22, DeviceType::kPhone).ok());
    EXPECT_EQ(hw.vm_heapSize, 288_MiB);

    hw.hw_ramSize = 1024_MiB;
    hw.vm_heapSize = 64_MiB;
    EXPECT_TRUE(MemoryConfig::FinalizeRamAndHeapSize(hw, 21, DeviceType::kPhone).ok());
    EXPECT_EQ(hw.vm_heapSize, 288_MiB);
}

TEST_F(MemoryConfigTest, CalculateMinimumRam_ApiLevels) {
    EXPECT_THAT(MemoryConfig::CalculateMinimumRam(hw, 21, DeviceType::kPhone),
                IsOkAndHolds(1024_MiB));
    EXPECT_THAT(MemoryConfig::CalculateMinimumRam(hw, 26, DeviceType::kPhone),
                IsOkAndHolds(1536_MiB));
    EXPECT_THAT(MemoryConfig::CalculateMinimumRam(hw, 29, DeviceType::kPhone),
                IsOkAndHolds(2048_MiB));
    EXPECT_THAT(MemoryConfig::CalculateMinimumRam(hw, 34, DeviceType::kPhone),
                IsOkAndHolds(2560_MiB));
    EXPECT_THAT(MemoryConfig::CalculateMinimumRam(hw, 37, DeviceType::kPhone),
                IsOkAndHolds(4096_MiB));
}

TEST_F(MemoryConfigTest, CalculateMinimumRam_DeviceType) {
    EXPECT_THAT(MemoryConfig::CalculateMinimumRam(hw, 30, DeviceType::kTv),
                IsOkAndHolds(2048_MiB));  // API 30 requires 2048 MiB, which is > 1024 MiB
    EXPECT_THAT(MemoryConfig::CalculateMinimumRam(hw, 21, DeviceType::kTv),
                IsOkAndHolds(1024_MiB));  // API 21 requires 1024 MiB
    EXPECT_THAT(MemoryConfig::CalculateMinimumRam(hw, 21, DeviceType::kXr),
                IsOkAndHolds(4096_MiB));  // XR requires 4096 MiB
    EXPECT_THAT(MemoryConfig::CalculateMinimumRam(hw, 37, DeviceType::kWear),
                IsOkAndHolds(2048_MiB));  // Wear capped at 2048 MiB even for API 37
    EXPECT_THAT(MemoryConfig::CalculateMinimumRam(hw, 26, DeviceType::kWear),
                IsOkAndHolds(1536_MiB));  // Wear retains lower min_ram for older APIs
    EXPECT_THAT(MemoryConfig::CalculateMinimumRam(hw, 37, DeviceType::kUnknown),
                IsOkAndHolds(4096_MiB));  // Unknown falls back to API-level minimum
}

TEST_F(MemoryConfigTest, CalculateMinimumRam_ErrorOnLowApi) {
    EXPECT_THAT(MemoryConfig::CalculateMinimumRam(hw, 20, DeviceType::kPhone),
                StatusIs(absl::StatusCode::kInvalidArgument,
                         HasSubstr("We do not support api level < 21")));
}

}  // namespace android::goldfish
