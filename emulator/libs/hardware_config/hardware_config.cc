// Copyright 2024 The Android Open Source Project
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

#include <cstdint>
#include <filesystem>
#include <string>

#include "android/goldfish/ini_file.h"
#include "goldfish/storage/storage_capacity.h"

namespace android::goldfish {

using base::operator""_B;
using base::operator""_KiB;
using base::operator""_MiB;
using base::operator""_GiB;
using base::operator""_TiB;

HardwareConfig::HardwareConfig() {
#define HWCFG_BOOL(n, s, d, a, t) n = d;
#define HWCFG_INT(n, s, d, a, t) n = d;
#define HWCFG_STRING(n, s, d, a, t) n = d;
#define HWCFG_DOUBLE(n, s, d, a, t) n = d;
#define HWCFG_DISKSIZE(n, s, d, a, t, u) n = d;

#include "avd/hw-config-defs.h"
}

void HardwareConfig::Load(const IniFile& ini) {
    /* use the magic of macros to implement the hardware configuration loaded */
#define HWCFG_BOOL(n, s, d, a, t) (n) = ini.GetBool(s, d);
#define HWCFG_INT(n, s, d, a, t) (n) = ini.GetInt(s, d);
#define HWCFG_STRING(n, s, d, a, t) (n) = ini.GetString(s, d);
#define HWCFG_DOUBLE(n, s, d, a, t) (n) = ini.GetDouble(s, d);
#define HWCFG_DISKSIZE(n, s, d, a, t, u) (n) = ini.GetDiskSize(s, d, u);

#include "avd/hw-config-defs.h"
}

void HardwareConfig::ApplyDefaults(const fs::path& sdk_root_path, const fs::path& avd_home_path) {
    if (android_sdk_root.empty()) {
        android_sdk_root = sdk_root_path.string();
    }
    if (android_avd_home.empty()) {
        android_avd_home = avd_home_path.string();
    }

    /* Bug: 307296354
       when config.ini does not specify orientation, set it to natural
       orientation: for phone, it is still portrait, for tablet landscape
    */
    if (hw_initialOrientation == "natural") {
        if (hw_lcd_width > hw_lcd_height) {
            hw_initialOrientation = "landscape";
        } else {
            hw_initialOrientation = "portrait";
        }
    }

    // If minigbm (always the case for this version of the emulator).
    hw_gltransport = "virtio-gpu-pipe";
}

std::string HardwareConfig::FormatDiskSize(StorageCapacity value,
                                           StorageCapacity::Unit default_unit) {
    constexpr uint64_t kMiBMask = (1ULL << 20U) - 1ULL;
    if (default_unit == StorageCapacity::Unit::kMiB && (value.Bytes() & kMiBMask) == 0U) {
        return std::to_string(value.MiB());
    }
    return value.String();
}

void HardwareConfig::Write(IniFile* ini) const {
#define HWCFG_BOOL(n, s, d, a, t) ini->SetBool(s, n);
#define HWCFG_INT(n, s, d, a, t) ini->SetInt(s, n);
#define HWCFG_STRING(n, s, d, a, t) ini->SetString(s, n);
#define HWCFG_DOUBLE(n, s, d, a, t) ini->SetDouble(s, n);
#define HWCFG_DISKSIZE(n, s, d, a, t, u) ini->SetString(s, FormatDiskSize(n, u));

#include "avd/hw-config-defs.h"
}

}  // namespace android::goldfish
