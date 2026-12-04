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
#pragma once

#include <cstddef>
#include <string_view>

namespace android::goldfish {

// TODO(b/579556831): Finish end-to-end verification for API 25 quickboot
// (`default_boot` snapshot save at exit) and API 24.
constexpr int kMinSupportedApiLevel = 24;

// Minimum Android API level whose guest kernel builds in CONFIG_VIRTIO_INPUT.
// Earlier APIs (API 24-28) lack a virtio_input driver and require the legacy
// goldfish-events ("qwerty2", ACPI GFSH0002) SysBus device.
constexpr int kVirtioInputMinApiLevel = 29;

// Minimum Android API level whose system image ships MultiDisplayService
// (com.android.emulator.multidisplay) and enables MultiDisplay in
// advancedFeatures.ini.
constexpr int kMinMultiDisplayApiLevel = 30;

// Minimum Android API level where adb keys are delivered through bootconfig.
constexpr int kAdbKeysInBootconfigApiLevel = 31;

// Minimum Android API level where virtio-vsock is available and used by adbd
// and vendor HALs. Earlier APIs (API 24-30) disable virtio-vsock and use
// goldfish_pipe ("pipe:qemud:adb:<port>") for ADB.
constexpr int kVirtioVsockMinApiLevel = 31;

/**
 * @brief Minimum Android API level whose guest `goldfish-logcat` service writes
 *        to `/dev/hvc1` (virtconsole) instead of `pipe:logcat` (`logcat -Q`).
 */
constexpr int kVirtconsoleLogcatMinApiLevel = 31;

/**
 * @brief Reports whether guest logcat streams over the legacy `pipe:logcat` pipe.
 *
 * Returns true for API 24-30 guests, which run `/system/bin/logcat -Q` with
 * `androidboot.consolepipe=qemu_pipe,pipe:logcat`. API 31+ (and unknown API <= 0)
 * stream through `/dev/hvc1` (`forhvc1` virtconsole chardev).
 *
 * @param api_level Guest Android API level (`Avd::ApiLevel()`).
 * @return True when the legacy `pipe:logcat` service should handle logcat streaming.
 */
constexpr bool UseLegacyLogcatPipe(int api_level) {
    return api_level > 0 && api_level < kVirtconsoleLogcatMinApiLevel;
}

/**
 * @brief Reports whether a guest build type permits host `-logcat-output` streaming.
 *
 * Production `user` (e.g. Play Store) system images restrict `logcat` access to
 * `logd`, so `-logcat-output` is supported only on `userdebug` and `eng` images.
 *
 * @param build_type Guest build type (`Avd::BuildType()`).
 * @return True when @p build_type is `"userdebug"` or `"eng"`.
 */
constexpr bool SupportsLogcatOutput(std::string_view build_type) {
    return build_type == "userdebug" || build_type == "eng";
}

// Minimum Android API level with dual-screen foldable support
// (SupportPixelFold, HWC external foldable display, and misc/pixel_fold data).
constexpr int kMinFoldableApiLevel = 34;

// Minimum Android API level with resizable AVD support (hw.resizable.configs:
// HWC multi-configs on display 0 and display mode switches). Below it the
// resizable configs are ignored and the AVD boots as a fixed hw.lcd display.
constexpr int kMinResizableApiLevel = 34;

// Minimum Android API level whose system image knows the DESKTOP resizable
// mode (hw.resizable.configs id 3). Older images were built against the
// classic emulator, which only registers the PHONE, FOLDABLE and TABLET
// configs with the guest (its PRESET_SIZE_MAX is 3 and it ignores desktop),
// and their SurfaceFlinger mode table is sized and indexed accordingly
// (guest mode = 2 - mode): offering a 4th config confuses the guest's mode
// selection. Below this level the desktop config is dropped.
constexpr int kMinResizableDesktopModeApiLevel = 37;

// Whether a resizable AVD of `api_level` gets the DESKTOP mode.
constexpr bool SupportsResizableDesktopMode(int api_level) {
    return api_level >= kMinResizableDesktopModeApiLevel;
}

// Minimum Android API level where virtio-gpu (minigbm/gfxstream) and modern
// virtio devices replace legacy goldfish_pipe, goldfish_sync, and
// goldfish_address_space.
constexpr int kVirtioReadyApiLevel = 37;

// Whether graphics use the modern virtio-gpu (minigbm/gfxstream) path rather
// than the legacy goldfish_pipe/goldfish_sync/goldfish_address_space GPU path.
// Enabled by default from `kVirtioReadyApiLevel`, or on earlier API levels when
// the `Minigbm` feature flag is enabled (e.g. via `-feature Minigbm`).
constexpr bool UseVirtioGpu(int api_level, bool minigbm_enabled) {
    return api_level >= kVirtioReadyApiLevel || minigbm_enabled;
}

// Minimum Android API level whose goldfish radio HAL
// (android.hardware.radio-service.ranchu) works with netsimd's cellular modem.
// Earlier images abort on the empty operator strings netsimd returns while
// unregistered (unguarded `operatorNumeric.substr(3)` in getMcc()/getMnc()),
// so they use the in-process modem simulator, as the classic emulator did.
constexpr int kNetsimModemMinApiLevel = 37;

// Whether telephony goes through netsimd's cellular modem (otherwise the
// launcher starts the in-process modem simulator). `api_level` is
// `Avd::ApiLevel()`.
constexpr bool UseNetsimModem(bool no_netsim_modem_opt, int api_level) {
    return !no_netsim_modem_opt && api_level >= kNetsimModemMinApiLevel;
}

// Android 37.2 (26Q4) SDK zips omit vendor-build.prop, so ro.vendor.uwb.dev
// is missing. Pre-cut 37.2 builds in 260804-260820 (including 37.2_r04
// CP41.260814.003.B1) expect virtconsole (/dev/hvc2); 260821+ switched to
// /dev/uwb0, and earlier 26Q4 builds were 37.1, so dates outside
// [260804, 260821) fall through to virtserialport.
constexpr bool UseUwbVirtserialport(std::string_view vendor_uwb_dev, std::string_view sdk_full,
                                    std::string_view build_id) {
    if (!vendor_uwb_dev.empty()) {
        return vendor_uwb_dev == "/dev/uwb0";
    }
    if (sdk_full != "37.2") {
        return false;
    }
    const std::size_t dot = build_id.find('.');
    if (dot == std::string_view::npos) {
        return true;
    }
    const std::string_view rest = build_id.substr(dot + 1);
    const std::string_view date = rest.substr(0, rest.find('.'));
    if (date.size() != 6) {
        return true;
    }
    int yymmdd = 0;
    for (const char c : date) {
        if (c < '0' || c > '9') {
            return true;
        }
        yymmdd = yymmdd * 10 + (c - '0');
    }
    return yymmdd < 260804 || yymmdd >= 260821;
}

}  // namespace android::goldfish
