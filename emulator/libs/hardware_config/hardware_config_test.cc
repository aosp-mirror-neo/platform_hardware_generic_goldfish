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

#include "android/goldfish/hardware_config.h"

#include <gtest/gtest.h>

#include <filesystem>

#include "android/goldfish/ini_file.h"
#include "goldfish/storage/storage_capacity.h"

namespace android::goldfish {
namespace {

using base::operator""_B;
using base::operator""_KiB;
using base::operator""_MiB;
using base::operator""_GiB;
using base::operator""_TiB;

TEST(HardwareConfigTest, DefaultConstructorPopulatesHardwarePropertiesDefaults) {
    HardwareConfig hw;

    // String properties
    EXPECT_EQ(hw.hw_cpu_arch, "arm");
    EXPECT_EQ(hw.hw_cpu_model, "");
    EXPECT_EQ(hw.hw_screen, "multi-touch");
    EXPECT_EQ(hw.hw_gpu_mode, "auto");
    EXPECT_EQ(hw.hw_initialOrientation, "portrait");
    EXPECT_EQ(hw.disk_dataPartition_path, "<temp>");

    // Integer properties
    EXPECT_EQ(hw.hw_cpu_ncore, 2);
    EXPECT_EQ(hw.hw_lcd_width, 320);
    EXPECT_EQ(hw.hw_lcd_height, 640);
    EXPECT_EQ(hw.hw_lcd_depth, 16);
    EXPECT_EQ(hw.hw_lcd_density, 160);
    EXPECT_EQ(hw.hw_lcd_vsync, 60);
    EXPECT_EQ(hw.test_quitAfterBootTimeOut, -1);

    // Boolean properties ('yes', 'no', 'false' in hardware-properties.ini)
    EXPECT_TRUE(hw.hw_mainKeys);
    EXPECT_TRUE(hw.hw_gsmModem);
    EXPECT_TRUE(hw.hw_gps);
    EXPECT_TRUE(hw.hw_battery);
    EXPECT_FALSE(hw.hw_keyboard);
    EXPECT_FALSE(hw.hw_sdCard);
    EXPECT_FALSE(hw.hw_gpu_enabled);
    EXPECT_FALSE(hw.fastboot_forceColdBoot);

    // DiskSize properties
    EXPECT_EQ(hw.hw_ramSize, 0_B);
    EXPECT_EQ(hw.vm_heapSize, 0_B);
    EXPECT_EQ(hw.disk_systemPartition_size, 0_B);
    EXPECT_EQ(hw.disk_vendorPartition_size, 0_B);
    EXPECT_EQ(hw.disk_dataPartition_size, 0_B);
    EXPECT_EQ(hw.sdcard_size, 512_MiB);
}

TEST(HardwareConfigTest, LoadEmptyIniRetainsDefaults) {
    IniFile empty_ini(std::filesystem::path{});
    HardwareConfig hw;
    hw.Load(empty_ini);

    EXPECT_EQ(hw.hw_cpu_arch, "arm");
    EXPECT_EQ(hw.hw_cpu_ncore, 2);
    EXPECT_TRUE(hw.hw_mainKeys);
    EXPECT_FALSE(hw.hw_keyboard);
    EXPECT_EQ(hw.hw_ramSize, 0_B);
    EXPECT_EQ(hw.vm_heapSize, 0_B);
    EXPECT_EQ(hw.disk_dataPartition_size, 0_B);
}

TEST(HardwareConfigTest, LoadRamAndHeapSizeSupportsBareMiBAndUnitSuffixes) {
    // Legacy bare integers default to MiB.
    IniFile bare_ini(std::filesystem::path{});
    bare_ini.SetString("hw.ramSize", "2048");
    bare_ini.SetString("vm.heapSize", "256");
    HardwareConfig bare_hw;
    bare_hw.Load(bare_ini);
    EXPECT_EQ(bare_hw.hw_ramSize, 2048_MiB);
    EXPECT_EQ(bare_hw.vm_heapSize, 256_MiB);

    // Unit suffixes override the MiB default.
    IniFile suffix_ini(std::filesystem::path{});
    suffix_ini.SetString("hw.ramSize", "4G");
    suffix_ini.SetString("vm.heapSize", "512M");
    HardwareConfig suffix_hw;
    suffix_hw.Load(suffix_ini);
    EXPECT_EQ(suffix_hw.hw_ramSize, 4_GiB);
    EXPECT_EQ(suffix_hw.vm_heapSize, 512_MiB);

    // Kilobyte, terabyte, and multi-letter suffixes work too.
    IniFile mixed_ini(std::filesystem::path{});
    mixed_ini.SetString("hw.ramSize", "1T");
    mixed_ini.SetString("vm.heapSize", "262144K");
    HardwareConfig mixed_hw;
    mixed_hw.Load(mixed_ini);
    EXPECT_EQ(mixed_hw.hw_ramSize, 1_TiB);
    EXPECT_EQ(mixed_hw.vm_heapSize, 256_MiB);

    // Non-MiB diskSize properties still default bare numbers to bytes.
    IniFile disk_ini(std::filesystem::path{});
    disk_ini.SetString("disk.dataPartition.size", "6442450944");
    HardwareConfig disk_hw;
    disk_hw.Load(disk_ini);
    EXPECT_EQ(disk_hw.disk_dataPartition_size, 6_GiB);
}

TEST(HardwareConfigTest, WriteRamAndHeapSizeRoundTripsAndPreservesBareMiB) {
    HardwareConfig hw;
    hw.hw_ramSize = 4_GiB;
    hw.vm_heapSize = 512_MiB;
    hw.disk_dataPartition_size = 6_GiB;

    IniFile out(std::filesystem::path{});
    hw.Write(&out);
    EXPECT_EQ(out.GetString("hw.ramSize"), "4096");
    EXPECT_EQ(out.GetInt("hw.ramSize", 0), 4096);
    EXPECT_EQ(out.GetString("vm.heapSize"), "512");
    EXPECT_EQ(out.GetInt("vm.heapSize", 0), 512);
    EXPECT_EQ(out.GetString("disk.dataPartition.size"), "6G");

    HardwareConfig reloaded;
    reloaded.Load(out);
    EXPECT_EQ(reloaded.hw_ramSize, 4_GiB);
    EXPECT_EQ(reloaded.vm_heapSize, 512_MiB);
    EXPECT_EQ(reloaded.disk_dataPartition_size, 6_GiB);

    // Non-MiB-aligned values serialize with a suffix so round-trip is lossless.
    HardwareConfig sub_mib_hw;
    sub_mib_hw.hw_ramSize = 1536_KiB;
    IniFile sub_mib_out(std::filesystem::path{});
    sub_mib_hw.Write(&sub_mib_out);
    EXPECT_EQ(sub_mib_out.GetString("hw.ramSize"), "1536K");
    HardwareConfig sub_mib_reloaded;
    sub_mib_reloaded.Load(sub_mib_out);
    EXPECT_EQ(sub_mib_reloaded.hw_ramSize, 1536_KiB);
}

}  // namespace
}  // namespace android::goldfish
