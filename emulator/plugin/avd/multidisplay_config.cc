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

#include "goldfish/avd/multidisplay_config.h"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "android/goldfish/constants.h"
#include "android/goldfish/device_type.h"

namespace goldfish::avd {

std::optional<std::string> GuestMultiDisplayStartCommand(const AvdProperties& props) {
    // API 37+ system images start MultiDisplayService on BOOT_COMPLETED
    // themselves; earlier multi-display-capable images (API 30..36) only
    // listen for the explicit com.android.emulator.multidisplay.START
    // broadcast.
    constexpr int32_t kFirstApiStartingMultiDisplayServiceOnBoot = 37;
    if (props.avd_api >= kFirstApiStartingMultiDisplayServiceOnBoot ||
        props.avd_api < ::android::goldfish::kMinMultiDisplayApiLevel) {
        return std::nullopt;
    }
    if (props.avd_type == ::android::goldfish::DeviceType::kTv ||
        props.avd_type == ::android::goldfish::DeviceType::kWear) {
        return std::nullopt;
    }
    if (props.avd_type == ::android::goldfish::DeviceType::kAndroidAuto && props.avd_api <= 33) {
        return "am broadcast -a com.android.emulator.multidisplay.START "
               "-n com.android.emulator.multidisplay/.MultiDisplayServiceReceiver";
    }
    return "am broadcast --user 0 -a com.android.emulator.multidisplay.START "
           "-n com.android.emulator.multidisplay/.MultiDisplayServiceReceiver";
}

std::vector<ConfiguredSecondaryDisplay> ConfiguredSecondaryDisplays(const AvdProperties& props) {
    const auto& hw = props.hw_config;
    if ((props.avd_api > 0 && props.avd_api < ::android::goldfish::kMinMultiDisplayApiLevel) ||
        hw.hw_sensor_hinge || props.avd_type == ::android::goldfish::DeviceType::kTv ||
        props.avd_type == ::android::goldfish::DeviceType::kWear) {
        return {};
    }

    struct RawDisplayEntry {
        uint32_t id;
        int width;
        int height;
        int density;
        int flag;
    };
    const RawDisplayEntry entries[] = {
        {1, hw.hw_display1_width, hw.hw_display1_height, hw.hw_display1_density,
         hw.hw_display1_flag},
        {2, hw.hw_display2_width, hw.hw_display2_height, hw.hw_display2_density,
         hw.hw_display2_flag},
        {3, hw.hw_display3_width, hw.hw_display3_height, hw.hw_display3_density,
         hw.hw_display3_flag},
    };
    const uint32_t fallback_dpi =
            hw.hw_lcd_density > 0 ? static_cast<uint32_t>(hw.hw_lcd_density) : 0U;

    std::vector<ConfiguredSecondaryDisplay> result;
    for (const RawDisplayEntry& entry : entries) {
        if (entry.width <= 0 || entry.height <= 0) {
            continue;
        }
        const uint32_t dpi =
                entry.density > 0 ? static_cast<uint32_t>(entry.density) : fallback_dpi;
        const uint32_t flags = entry.flag >= 0 ? static_cast<uint32_t>(entry.flag) : 0U;
        result.push_back(ConfiguredSecondaryDisplay{
            .id = entry.id,
            .width = static_cast<uint32_t>(entry.width),
            .height = static_cast<uint32_t>(entry.height),
            .dpi = dpi,
            .flags = flags,
        });
    }
    return result;
}

}  // namespace goldfish::avd
