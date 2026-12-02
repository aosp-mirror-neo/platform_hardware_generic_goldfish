// Copyright 2025 The Android Open Source Project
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

#include "avd_info_device.h"

#include <optional>
#include <string>
#include <vector>

#include "absl/log/log.h"
#include "absl/status/status.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_join.h"

#include "android/base/system.h"
#include "android/goldfish/constants.h"
#include "android/status/status_macros.h"
#include "goldfish/metrics/configure_metrics_writer.h"
#include "goldfish/timezone/host_timezone.h"
#include "snapshot_device.h"

namespace android::goldfish {

namespace {
// Returns the timezone that the guest switches to on this boot: the -timezone value if it is a
// zoneinfo name, otherwise the host timezone on a factory boot only, since it replaces the
// timezone selected in the guest (b/532790747).
std::optional<std::string> GetTimezoneToSet(const EmulatorConfig& emulator, bool factory_boot) {
    if (const char* requested = emulator.opts().timezone; requested != nullptr) {
        if (::goldfish::timezone::IsZoneinfoName(requested)) {
            return requested;
        }
        LOG(WARNING) << "Ignoring -timezone '" << requested
                     << "': must be a zoneinfo name such as Europe/Paris (see -help-timezone)";
    }
    if (!factory_boot) {
        return std::nullopt;
    }
    if (!emulator.host_timezone().has_value()) {
        LOG(WARNING) << "Could not determine the host timezone, so it is not reported to the "
                        "guest (see -help-timezone)";
    }
    return emulator.host_timezone();
}

void AppendMetricsConfigString(std::string* s, const MetricsConfig& config) {
    absl::StrAppend(s, ",metrics_session=", Device::EscapeQemuOptionValue(config.session_id));
    absl::StrAppend(s, ",metrics_writer=", static_cast<uint32_t>(config.writer_config.type));
    switch (config.writer_config.type) {
        using enum ::goldfish::metrics::MetricsWriterType;
    case kFile:
        absl::StrAppend(s, ",metrics_file_path=",
                        Device::EscapeQemuOptionValue(config.writer_config.file_path.string()));
        break;
    case kStudio:
        absl::StrAppend(
                s, ",metrics_spool_dir=",
                Device::EscapeQemuOptionValue(config.writer_config.studio_spool_dir.string()));
        break;
    case kPlaystore:
        absl::StrAppend(s, ",metrics_playstore_url=",
                        Device::EscapeQemuOptionValue(config.writer_config.playstore_url));
        absl::StrAppend(s, ",metrics_user_id=",
                        Device::EscapeQemuOptionValue(config.writer_config.user_id));
        break;
    case kNone:
    case kConsole:
        break;
    }
}
// A boolean developer override: `env_name`=0 / 1 wins over `flag_default`.
bool EnvOverride(std::string_view env_name, bool flag_default) {
    const std::string env = android::base::System::Get()->EnvGet(env_name);
    if (env == "0") {
        return false;
    }
    if (env == "1") {
        return true;
    }
    if (!env.empty()) {
        LOG(WARNING) << "Ignoring " << env_name << "=" << env << ": expected 0 or 1; using "
                     << (flag_default ? "1" : "0");
    }
    return flag_default;
}

// Whether the host video decoders may use the GPU: on unless the user
// passed -no-hw-video-decode; ANDROID_EMU_MEDIA_HW_DECODE=0 / 1 is the
// developer override and wins over the flag.
bool HwVideoDecodeEnabled(const EmulatorConfig& emulator) {
    return EnvOverride(kHwVideoDecodeEnv, !emulator.opts().no_hw_video_decode);
}
}  // namespace

absl::Status AvdInfoDevice::initialize(const EmulatorConfig& emulator) {
    std::vector<std::pair<std::string, std::string>> params{
        {"serial_number", absl::StrCat(emulator.serial_number())},
        {"adb_port", absl::StrCat(emulator.adb_port())},
        {"avd_display_name", emulator.avd().DisplayName()},
        {"avd_id", emulator.avd().Id()},
        {"avd_abi", emulator.avd().Abi()},
        {"avd_api", absl::StrCat(emulator.avd().ApiLevel())},
        {"avd_api_str", emulator.avd().ApiDescription()},
        {"avd_type", absl::StrCat(static_cast<int32_t>(emulator.avd().DeviceType()))},
        {"avd_dir", emulator.avd().GetContentPath().string()},
        {"tmp_dir", emulator.user_paths().tmp_directory.string()},
        {"build_sdk", emulator.avd().BuildSdk()},
        {"build_id", emulator.avd().BuildId()},
        {"build_flavor", emulator.avd().BuildFlavor()},
        {"build_fingerprint", emulator.avd().BuildFingerprint()},
    };

    if (char* perf_stat = emulator.opts().perf_stat) {
        fs::path perf_stat_path(perf_stat);
        params.emplace_back("dump_perf_stat_path", perf_stat_path.string());
    }

    if (const char* icc_profile = emulator.opts().icc_profile) {
        params.emplace_back("icc_profile", icc_profile);
    }

    if (UseLegacyLogcatPipe(emulator.avd().ApiLevel()) &&
        emulator.opts().logcat_output != nullptr && *emulator.opts().logcat_output != '\0' &&
        SupportsLogcatOutput(emulator.avd().BuildType())) {
        params.emplace_back("logcat_output", emulator.opts().logcat_output);
    }

    if (emulator.opts().monitor_adb) {
        params.emplace_back("monitor_adb", "true");
    }

    // The plugin sets it as the timezone of the guest.
    if (const std::optional<std::string> timezone = GetTimezoneToSet(emulator, factory_boot_);
        timezone.has_value()) {
        params.emplace_back("timezone", *timezone);
    }

    if (const std::optional<std::string>& host_timezone = emulator.host_timezone();
        host_timezone.has_value() && !host_timezone->empty()) {
        params.emplace_back("host_timezone", *host_timezone);
    }

    std::string_view snapshot_name = SnapshotDevice::get_snapshot_name(emulator);
    params.emplace_back("snapshot_name", snapshot_name);
    params.emplace_back("snapshot_update_time",
                        emulator.opts().no_snapshot_update_time ? "false" : "true");
    params.emplace_back("snapshots_enabled",
                        SnapshotDevice::are_snapshots_enabled(emulator) ? "true" : "false");
    params.emplace_back("snapshot_version", absl::StrCat(kSnapshotVersion));

    params.emplace_back("hw_video_decode", HwVideoDecodeEnabled(emulator) ? "true" : "false");
    // The VAAPI render node (Linux); empty lets FFmpeg pick /dev/dri/renderD128.
    if (const std::string device = android::base::System::Get()->EnvGet(kVaapiDeviceEnv);
        !device.empty()) {
        params.emplace_back("vaapi_device", device);
    }

    // QEMU splits -device options on single commas, so commas inside values (e.g. in the AVD
    // display name or a path) must be escaped to keep each value in its own property.
    mAvdParams = absl::StrJoin(params, ",", [](std::string* s, const auto& pair) {
        absl::StrAppend(s, pair.first, "=", EscapeQemuOptionValue(pair.second));
    });

    if (char* quit_after_boot = emulator.opts().quit_after_boot) {
        if (int timeout; absl::SimpleAtoi(quit_after_boot, &timeout)) {
            absl::StrAppend(&mAvdParams, ",quit_after_boot_timeout=", timeout);
        } else {
            return absl::InvalidArgumentError(absl::StrCat(
                    "Failed to parse -quit-after-boot parameter as int: ", quit_after_boot));
        }
    }

    AppendMetricsConfigString(&mAvdParams, emulator.metrics_config());

    return absl::OkStatus();
}

std::vector<std::string> AvdInfoDevice::getQemuParameters(const EmulatorConfig& emulator) const {
    return {"-device", absl::StrCat("avdstart,", mAvdParams)};
}

}  // namespace android::goldfish
