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

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <span>

#include "absl/log/log.h"
#include "absl/strings/str_cat.h"

#include "android/status/status_macros.h"
#include "goldfish/storage/storage_capacity.h"
#include "host-common/hw-lcd.h"

namespace android::goldfish {

using base::operator""_B;
using base::operator""_GiB;
using base::operator""_MiB;

namespace {
hwLcd_screenSize_t HwLcdGetScreenSize(int height_px, int width_px, int density) {
    if (density <= 0) {
        return LCD_SIZE_NORMAL;
    }
    const double screen_inches = std::sqrt(std::pow(static_cast<double>(height_px) / density, 2) +
                                           std::pow(static_cast<double>(width_px) / density, 2));

    if (screen_inches >= 7.5) {
        return LCD_SIZE_XLARGE;
    }
    if (screen_inches >= 5) {
        return LCD_SIZE_LARGE;
    }
    if (screen_inches >= 3.6) {
        return LCD_SIZE_NORMAL;
    }
    return LCD_SIZE_SMALL;
}

hwLcd_screenSize_t AndroidHwConfigGetScreenSize(const HardwareConfig& config) {
    return HwLcdGetScreenSize(config.hw_lcd_height, config.hw_lcd_width, config.hw_lcd_density);
}

/**
 * @brief Minimum VM heap requirement for a display density tier.
 *
 * Each lookup table must be sorted in strictly descending `min_density` order
 * and end with a `{0, fallback}` entry, as `LookupMinHeapByDensity` returns
 * the first entry satisfying `density >= min_density`.
 */
struct DensityHeapThreshold {
    int min_density;
    StorageCapacity min_heap;
};

/**
 * @brief Per-screen-size CDD minimum VM heap tables for an Android API tier.
 *
 * `kApiHeapConfigs` must be sorted in strictly descending `min_api_level` order
 * so the first matching tier (`api_level >= min_api_level`) applies.
 */
struct ApiHeapConfig {
    int min_api_level;
    std::span<const DensityHeapThreshold> xlarge;
    std::span<const DensityHeapThreshold> large;
    std::span<const DensityHeapThreshold> normal;
};

constexpr bool IsSortedDescending(std::span<const DensityHeapThreshold> thresholds) {
    if (thresholds.empty()) {
        return false;
    }
    for (size_t i = 1; i < thresholds.size(); ++i) {
        if (thresholds[i - 1].min_density <= thresholds[i].min_density) {
            return false;
        }
    }
    return true;
}

constexpr bool AreApiHeapConfigsValid(std::span<const ApiHeapConfig> configs) {
    if (configs.empty()) {
        return false;
    }
    for (size_t i = 0; i < configs.size(); ++i) {
        if (i > 0 && configs[i - 1].min_api_level <= configs[i].min_api_level) {
            return false;
        }
        if (!IsSortedDescending(configs[i].xlarge) || !IsSortedDescending(configs[i].large) ||
            !IsSortedDescending(configs[i].normal)) {
            return false;
        }
    }
    return true;
}

StorageCapacity LookupMinHeapByDensity(std::span<const DensityHeapThreshold> thresholds,
                                       int density) {
    for (const DensityHeapThreshold& entry : thresholds) {
        if (density >= entry.min_density) {
            return entry.min_heap;
        }
    }
    return thresholds.back().min_heap;
}

/**
 * @brief CDD Section 3.7 minimum VM heap tables by API level and screen size
 * (sorted in strictly descending `min_density` order).
 */
constexpr DensityHeapThreshold kApi23XlargeHeap[] = {
    {LCD_DENSITY_XXXHDPI, 768_MiB},
    {LCD_DENSITY_560DPI, 576_MiB},
    {LCD_DENSITY_XXHDPI, 384_MiB},
    {LCD_DENSITY_420DPI, 336_MiB},
    {LCD_DENSITY_400DPI, 288_MiB},
    {LCD_DENSITY_360DPI, 240_MiB},
    {LCD_DENSITY_XHDPI, 192_MiB},
    {LCD_DENSITY_280DPI, 144_MiB},
    {LCD_DENSITY_TVDPI, 96_MiB},
    {LCD_DENSITY_MDPI, 80_MiB},
    {0, 48_MiB},
};
constexpr DensityHeapThreshold kApi23LargeHeap[] = {
    {LCD_DENSITY_XXXHDPI, 512_MiB},
    {LCD_DENSITY_560DPI, 384_MiB},
    {LCD_DENSITY_XXHDPI, 256_MiB},
    {LCD_DENSITY_420DPI, 228_MiB},
    {LCD_DENSITY_400DPI, 192_MiB},
    {LCD_DENSITY_360DPI, 160_MiB},
    {LCD_DENSITY_XHDPI, 128_MiB},
    {LCD_DENSITY_280DPI, 96_MiB},
    {LCD_DENSITY_TVDPI, 80_MiB},
    {LCD_DENSITY_MDPI, 48_MiB},
    {0, 32_MiB},
};
constexpr DensityHeapThreshold kApi23DefaultHeap[] = {
    {LCD_DENSITY_XXXHDPI, 256_MiB}, {LCD_DENSITY_560DPI, 192_MiB},
    {LCD_DENSITY_XXHDPI, 128_MiB},  {LCD_DENSITY_420DPI, 112_MiB},
    {LCD_DENSITY_400DPI, 96_MiB},   {LCD_DENSITY_XHDPI, 80_MiB},
    {LCD_DENSITY_TVDPI, 48_MiB},    {0, 32_MiB},
};

constexpr DensityHeapThreshold kApi22XlargeHeap[] = {
    {LCD_DENSITY_XXXHDPI, 768_MiB}, {LCD_DENSITY_560DPI, 576_MiB}, {LCD_DENSITY_XXHDPI, 384_MiB},
    {LCD_DENSITY_400DPI, 288_MiB},  {LCD_DENSITY_XHDPI, 192_MiB},  {LCD_DENSITY_280DPI, 144_MiB},
    {LCD_DENSITY_TVDPI, 96_MiB},    {LCD_DENSITY_MDPI, 80_MiB},    {0, 48_MiB},
};
constexpr DensityHeapThreshold kApi22LargeHeap[] = {
    {LCD_DENSITY_XXXHDPI, 512_MiB}, {LCD_DENSITY_560DPI, 384_MiB}, {LCD_DENSITY_XXHDPI, 256_MiB},
    {LCD_DENSITY_400DPI, 192_MiB},  {LCD_DENSITY_XHDPI, 128_MiB},  {LCD_DENSITY_280DPI, 96_MiB},
    {LCD_DENSITY_TVDPI, 80_MiB},    {LCD_DENSITY_MDPI, 48_MiB},    {0, 32_MiB},
};
constexpr DensityHeapThreshold kApi22DefaultHeap[] = {
    {LCD_DENSITY_XXXHDPI, 256_MiB},
    {LCD_DENSITY_560DPI, 192_MiB},
    {LCD_DENSITY_XXHDPI, 128_MiB},
    {LCD_DENSITY_400DPI, 96_MiB},
    {LCD_DENSITY_XHDPI, 80_MiB},
    {LCD_DENSITY_TVDPI, 48_MiB},
    {0, 32_MiB},
};

constexpr DensityHeapThreshold kApi21XlargeHeap[] = {
    {LCD_DENSITY_XXXHDPI, 768_MiB},
    {LCD_DENSITY_560DPI, 576_MiB},
    {LCD_DENSITY_XXHDPI, 384_MiB},
    {LCD_DENSITY_400DPI, 288_MiB},
    {LCD_DENSITY_XHDPI, 192_MiB},
    {LCD_DENSITY_TVDPI, 96_MiB},
    {0, 64_MiB},
};
constexpr DensityHeapThreshold kApi21LargeHeap[] = {
    {LCD_DENSITY_XXXHDPI, 512_MiB}, {LCD_DENSITY_560DPI, 384_MiB},
    {LCD_DENSITY_XXHDPI, 256_MiB},  {LCD_DENSITY_400DPI, 192_MiB},
    {LCD_DENSITY_XHDPI, 128_MiB},   {LCD_DENSITY_TVDPI, 64_MiB},
    {LCD_DENSITY_MDPI, 32_MiB},     {0, 16_MiB},
};
constexpr DensityHeapThreshold kApi21DefaultHeap[] = {
    {LCD_DENSITY_XXXHDPI, 256_MiB},
    {LCD_DENSITY_560DPI, 192_MiB},
    {LCD_DENSITY_XXHDPI, 128_MiB},
    {LCD_DENSITY_400DPI, 96_MiB},
    {LCD_DENSITY_XHDPI, 64_MiB},
    {LCD_DENSITY_TVDPI, 32_MiB},
    {0, 16_MiB},
};

constexpr ApiHeapConfig kApiHeapConfigs[] = {
    {23, kApi23XlargeHeap, kApi23LargeHeap, kApi23DefaultHeap},
    {22, kApi22XlargeHeap, kApi22LargeHeap, kApi22DefaultHeap},
    {21, kApi21XlargeHeap, kApi21LargeHeap, kApi21DefaultHeap},
};
static_assert(AreApiHeapConfigsValid(kApiHeapConfigs));

StorageCapacity AndroidHwConfigGetMinVmHeapSize(const HardwareConfig& config, int api_level) {
    // Taken from requirements in CDD Documents on VM/Runtime Compatibility.
    // API levels < 21 are rejected earlier by CalculateMinimumRam.
    // TODO: android wear minimums
    const ApiHeapConfig* selected = &kApiHeapConfigs[std::size(kApiHeapConfigs) - 1];
    for (const ApiHeapConfig& api_config : kApiHeapConfigs) {
        if (api_level >= api_config.min_api_level) {
            selected = &api_config;
            break;
        }
    }
    const hwLcd_screenSize_t screen_size = AndroidHwConfigGetScreenSize(config);
    if (screen_size >= LCD_SIZE_XLARGE) {
        return LookupMinHeapByDensity(selected->xlarge, config.hw_lcd_density);
    }
    if (screen_size >= LCD_SIZE_LARGE) {
        return LookupMinHeapByDensity(selected->large, config.hw_lcd_density);
    }
    return LookupMinHeapByDensity(selected->normal, config.hw_lcd_density);
}
}  // namespace

absl::StatusOr<StorageCapacity> MemoryConfig::CalculateMinimumRam(const HardwareConfig& hw,
                                                                  int api_level,
                                                                  DeviceType device_type) {
    if (api_level < 21) {
        return absl::InvalidArgumentError(absl::StrCat(
                "We do not support api level < 21. Current API level is: ", api_level));
    }

    StorageCapacity min_ram = 1024_MiB;
    if (api_level >= 37) {
        min_ram = 4096_MiB;
    } else if (api_level >= 34) {
        min_ram = 2560_MiB;
    } else if (api_level >= 29) {
        min_ram = 2048_MiB;
    } else if (api_level >= 26) {
        min_ram = 1536_MiB;
    }

    const bool is_foldable = hw.hw_sensor_hinge || hw.hw_sensor_roll;
    const bool is_large_screen =
            (static_cast<long long>(hw.hw_lcd_width) * static_cast<long long>(hw.hw_lcd_height)) >=
            3LL * 1000LL * 1000LL;

    if (api_level >= 33 && (is_foldable || is_large_screen)) {
        min_ram = std::max(min_ram, 4096_MiB);
    }

    switch (device_type) {
    case DeviceType::kTv:
        min_ram = std::max(min_ram, 1024_MiB);
        break;
    case DeviceType::kXr:
        min_ram = std::max(min_ram, 4096_MiB);
        break;
    case DeviceType::kWear:
        min_ram = std::min(min_ram, 2048_MiB);
        break;
    case DeviceType::kPhone:
    case DeviceType::kAndroidAuto:
    case DeviceType::kDesktop:
    case DeviceType::kGlasses:
    case DeviceType::kUnknown:
        break;
    }

    return min_ram;
}

absl::Status MemoryConfig::FinalizeRamAndHeapSize(HardwareConfig& hw, int api_level,
                                                  DeviceType device_type) {
    StorageCapacity memory_size = hw.hw_ramSize;
    if (memory_size == 0_B) {
        LOG(WARNING) << "RAM size not specified in AVD, defaulting to 2GiB";
        memory_size = 2_GiB;
    }

    // enforce CDD minimums
    ASSIGN_OR_RETURN(StorageCapacity min_ram, CalculateMinimumRam(hw, api_level, device_type));

    if (memory_size < min_ram) {
        LOG(INFO) << "Enforcing minimum RAM requirement; "
                  << "[reason='api_or_device_constraint', "
                  << "original_mib=" << memory_size.MiB() << ", "
                  << "target_mib=" << min_ram.MiB() << ", "
                  << "api_level=" << api_level << "]";
        memory_size = min_ram;
    }

    hw.hw_ramSize = memory_size;
    VLOG(1) << "Physical RAM size: " << memory_size;

    const StorageCapacity min_api_level_vm_heap_size =
            AndroidHwConfigGetMinVmHeapSize(hw, api_level);
    const StorageCapacity min_ram_vm_heap_size(hw.hw_ramSize.MiB() / 4U,
                                               StorageCapacity::Unit::kMiB);
    StorageCapacity min_vm_heap_size = std::max(min_ram_vm_heap_size, min_api_level_vm_heap_size);
    constexpr StorageCapacity kMaxVmHeapCap = 576_MiB;
    const StorageCapacity max_vm_heap_size =
            min_vm_heap_size >=
                            StorageCapacity(kMaxVmHeapCap.MiB() / 4U, StorageCapacity::Unit::kMiB)
                    ? kMaxVmHeapCap
                    : 4ULL * min_vm_heap_size;

    min_vm_heap_size = std::min(min_vm_heap_size, max_vm_heap_size);

    if (hw.vm_heapSize < min_vm_heap_size) {
        LOG(INFO) << "VM heap size " << hw.vm_heapSize << " is below hardware specified minimum of "
                  << min_vm_heap_size << ", setting it to that value";

        hw.vm_heapSize = min_vm_heap_size;

        const StorageCapacity min_ram_size = min_vm_heap_size * 2ULL;
        if (hw.hw_ramSize < min_ram_size) {
            hw.hw_ramSize = min_ram_size;
            LOG(INFO) << "Increasing RAM to " << min_ram_size << " to accommodate min VM heap";
        }
    }

    if (hw.vm_heapSize > max_vm_heap_size) {
        LOG(INFO) << "VM heap size " << hw.vm_heapSize << " is above maximum supported "
                  << max_vm_heap_size << ", setting it to that value";
        hw.vm_heapSize = max_vm_heap_size;
    }

    return absl::OkStatus();
}

}  // namespace android::goldfish
