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

#include "goldfish/avd/avd_universe.h"

#include <memory>
#include <string>
#include <string_view>
#include <utility>

#include "absl/container/flat_hash_map.h"
#include "absl/strings/str_cat.h"
#include "absl/synchronization/mutex.h"
#include "absl/time/time.h"

#include "android/base/system.h"
#include "android/goldfish/constants.h"
#include "goldfish/storage/storage_capacity.h"

namespace goldfish::avd {

absl::flat_hash_map<std::string, std::string> BuildBootPropertiesMap(
        const AvdProperties& avd_props, std::string_view emulated_camera_prop) {
    using namespace std::string_literals;
    constexpr int kOpenGlEsMajorVersion = 3;
    constexpr int kOpenGlEsMajorShift = 16;
    const int opengles_minor =
            (avd_props.avd_api <= 0 ||
             android::goldfish::UseVirtioGpu(avd_props.avd_api, avd_props.minigbm))
                    ? 2
                    : 1;
    const int opengles_version = (kOpenGlEsMajorVersion << kOpenGlEsMajorShift) | opengles_minor;
    absl::flat_hash_map<std::string, std::string> boot_properties = {
        {"qemu.sf.fake_camera"s, std::string(emulated_camera_prop)},
        {"qemu.sf.lcd_density"s, absl::StrCat(avd_props.hw_config.hw_lcd_density)},
        // This is the same value that is passed to the virtio-wifi module.
        {"net.wifi_mac_prefix"s, absl::StrCat(avd_props.serial_number)},
        // Legacy guests (API <= 26) read ro.opengles.version from qemud
        // boot-properties rather than kernel cmdline; modern qemu-props ignores it.
        {"ro.opengles.version"s, absl::StrCat(opengles_version)},
    };
    if (avd_props.hw_config.vm_heapSize.MiB() > 0) {
        // Legacy guests (API <= 27) read dalvik.vm.heapsize from qemud
        // boot-properties; modern qemu-props ignores it in favor of bootconfig.
        boot_properties.emplace("dalvik.vm.heapsize"s,
                                absl::StrCat(avd_props.hw_config.vm_heapSize.MiB(), "m"));
    }
    if (!avd_props.timezone.empty()) {
        // The guest copies it into persist.sys.timezone.
        boot_properties.emplace("qemu.timezone"s, avd_props.timezone);
    }
    if (android::goldfish::UseLegacyLogcatPipe(avd_props.avd_api) &&
        !avd_props.logcat_output.empty()) {
        // Legacy guests (API 24-30) run `/system/bin/logcat -Q`, which reads
        // `qemu.cmdline` (falling back to `/proc/cmdline`) for
        // `androidboot.logcat=` and `androidboot.consolepipe=`. API 24-27 also
        // start `goldfish-logcat` when `qemu.logcat=start` is set.
        // Emit these only when `-logcat-output` is active so unrequested boots
        // do not keep `goldfish-logcat` attached to `logd` (which triggers API
        // 26 `logd`'s `logcat -c` busy bug; b/592478469).
        // Always emit `*:V` (matching classic emulator; b/132840817) so custom
        // `-logcat` filter strings cannot exceed `PROP_VALUE_MAX` (92 chars).
        boot_properties.emplace(
                "qemu.cmdline"s,
                "androidboot.logcat=*:V androidboot.consolepipe=qemu_pipe,pipe:logcat"s);
        boot_properties.emplace("qemu.logcat"s, "start"s);
    }
    return boot_properties;
}

AvdUniverse::AvdUniverse(std::unique_ptr<AvdProperties> props,
                         const ::goldfish::system::VirtualClock& virtual_clock)
        : props_(std::move(props)), sensors_physical_model_(props_->hw_config, virtual_clock) {
    guest_status_.Reset(
            absl::UnixEpoch() +
            absl::Milliseconds(android::base::System::Get()->GetProcessTimes().wall_clock_ms));
}

void AvdUniverse::SetActiveMultiDisplayDevice(
        std::shared_ptr<devices::multidisplay::MultiDisplayDevice> device) {
    absl::MutexLock lock(&device_mutex_);
    active_multi_display_device_ = std::move(device);
}

std::shared_ptr<devices::multidisplay::MultiDisplayDevice>
AvdUniverse::GetActiveMultiDisplayDevice() const {
    absl::MutexLock lock(&device_mutex_);
    return active_multi_display_device_;
}

void AvdUniverse::SetNetsimEndpoint(std::string_view endpoint) {
    absl::MutexLock lock(&device_mutex_);
    netsim_endpoint_ = endpoint;
}

std::string AvdUniverse::GetNetsimEndpoint() const {
    absl::MutexLock lock(&device_mutex_);
    return netsim_endpoint_;
}

}  // namespace goldfish::avd
