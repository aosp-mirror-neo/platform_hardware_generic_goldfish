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

#pragma once

#include <cstdint>
#include <filesystem>
#include <string>

#include "android/goldfish/device_type.h"
#include "android/goldfish/hardware_config.h"
#include "goldfish/metrics/configure_metrics_writer.h"
#include "goldfish/metrics/uuid.h"

namespace goldfish::avd {

struct AvdProperties {
    int32_t serial_number{0};
    int32_t adb_port{0};
    std::string avd_display_name;
    std::string avd_id;
    std::string avd_abi;
    int32_t avd_api{0};
    std::string avd_api_str;
    android::goldfish::DeviceType avd_type{android::goldfish::DeviceType::kUnknown};
    std::filesystem::path avd_content_path;
    std::filesystem::path tmp_dir;
    std::string build_sdk;
    std::string build_id;
    std::string build_flavor;
    std::string build_fingerprint;
    std::string snapshot_name;
    bool snapshot_update_time{true};
    // False when the emulator was started with -no-snapshot: no snapshot may
    // be saved or loaded in this session.
    bool snapshots_enabled{true};
    bool monitor_adb{false};
    // The snapshot version this emulator writes and accepts, composed by the
    // launcher (see goldfish/snapshot/snapshot_store.h). 0 if not provided.
    int32_t snapshot_version{0};
    int32_t quit_after_boot_timeout_seconds{0};
    ::goldfish::metrics::Uuid metrics_session_id{::goldfish::metrics::Uuid::Zero()};
    ::goldfish::metrics::MetricsWriterConfig metrics_writer_config;
    std::filesystem::path dump_perf_stat_path;
    std::filesystem::path icc_profile;
    // Host destination path for legacy `pipe:logcat` streaming (API 24-30);
    // empty discards incoming guest logcat bytes.
    std::filesystem::path logcat_output;
    /// Optional SIM phone number (MSISDN) passed via `-phone-number`, or empty when unset.
    std::string phone_number;
    // The zoneinfo name of the timezone that the guest switches to when it boots (e.g.
    // "Europe/Paris"), or empty to keep the timezone of the guest.
    std::string timezone;
    std::string host_timezone;
    /// True when the `Minigbm` feature flag is enabled (selects virtio-gpu on API < 37).
    bool minigbm{false};
    // Host video decoders (//emulator/plugin/media) may use the GPU through
    // FFmpeg hwaccels; false = software only (-no-hw-video-decode).
    bool hw_video_decode{true};
    // VAAPI render node for hardware video decoding on Linux; empty = the
    // FFmpeg default (/dev/dri/renderD128).
    std::string vaapi_device;
    /// Device skin RRO overlay suffix to enable on boot (e.g.
    /// "pixel_9_pro_fold"), or empty when disabled.
    std::string device_skin_overlay;

    android::goldfish::HardwareConfig hw_config;
};

}  // namespace goldfish::avd
