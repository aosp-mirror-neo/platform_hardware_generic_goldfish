// Copyright (C) 2024 The Android Open Source Project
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
#include "status_service.h"

#include <cinttypes>

#include "absl/log/log.h"
#include "absl/strings/ascii.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_format.h"

#include "android/base/system.h"
#include "android/cpu/cpu_accelerator.h"
#include "android/goldfish/hardware_config.h"
#include "android/goldfish/ini_file.h"
#include "goldfish/avd/avd_info.h"
#include "goldfish/tools/aemu_version.h"

namespace android {
namespace emulation {
namespace control {

using android::base::System;

std::unordered_map<std::string, std::string> getQemuConfig(
        const int api_level, const android::goldfish::HardwareConfig& hw) {
    std::unordered_map<std::string, std::string> cfg;

    /* use the magic of macros to implement the hardware configuration loaded */
#define HWCFG_BOOL(n, s, d, a, t) cfg[s] = hw.n ? "true" : "false";
#define HWCFG_INT(n, s, d, a, t) cfg[s] = std::to_string(hw.n);
#define HWCFG_STRING(n, s, d, a, t) cfg[s] = hw.n;
#define HWCFG_DOUBLE(n, s, d, a, t) cfg[s] std::to_string(hw.n);
#define HWCFG_DISKSIZE(n, s, d, a, t, u) \
    cfg[s] = android::goldfish::HardwareConfig::FormatDiskSize(hw.n, u);

#include "avd/hw-config-defs.h"

    cfg["avd.api_level"] = std::to_string(api_level);

    return cfg;
}

StatusServiceImpl::StatusServiceImpl(GuestStatus& guest_status, const AvdProperties& avd_properties,
                                     const ::goldfish::avd::AvdUniverse* avd_universe)
        : guest_status_(guest_status)
        , avd_properties_(avd_properties)
        , avd_universe_(avd_universe) {}

grpc::Status StatusServiceImpl::getStatus(EmulatorStatus* reply) {
    // TODO(jansene): Get cpu count, hypervisor type.`
    reply->set_uptime(System::Get()->GetProcessTimes().wall_clock_ms);

    reply->set_booted(guest_status_.IsBootCompleted());
    reply->set_heartbeat(guest_status_.GetHeartbeatCounter());
    reply->set_version(absl::StrCat(::goldfish::version::GetEmulatorVersion(), " (",
                                    ::goldfish::version::GetEmulatorFullVersion(), ")"));
    reply->set_variant(EmulatorStatus::QEMU);

    auto cnf = getQemuConfig(avd_properties_.avd_api, avd_properties_.hw_config);

    auto entries = reply->mutable_hardwareconfig();
    auto platform = reply->mutable_platformconfig();
    for (const auto& entry : cnf) {
        VLOG(1) << "Key: " << entry.first << ", Value: " << entry.second;
        platform->insert(entry);
        auto response_entry = entries->add_entry();
        response_entry->set_key(entry.first);
        response_entry->set_value(entry.second);
    };

    VLOG(1) << "AVD ID: " << avd_properties_.hw_config.avd_id;
    VLOG(1) << "AVD Name: " << avd_properties_.hw_config.avd_name;
    VLOG(1) << "AVD Content Path: " << avd_properties_.avd_content_path.string();
    (*platform)["avd.content_path"] = avd_properties_.avd_content_path.string();

    if (avd_universe_) {
        if (auto endpoint = avd_universe_->GetNetsimEndpoint(); !endpoint.empty()) {
            (*platform)["netsim.endpoint"] = endpoint;
        }
    }

    auto& guest_config = *reply->mutable_guestconfig();

    bool multidisplay_available = false;
    const auto* universe =
            avd_universe_ != nullptr ? avd_universe_ : ::goldfish::avd::GetNullableAvd();
    if (universe != nullptr) {
        if (auto device = universe->GetActiveMultiDisplayDevice()) {
            multidisplay_available = device->IsConnected();
        }
    }
    guest_config["multidisplay"] = multidisplay_available ? "available" : "unavailable";

    // 1. Map Android API Version
    guest_config["androidVersion"] = avd_properties_.avd_api_str;

    // 2. Map Host CPU Hypervisor Version
    android::CpuAccelerator accel = android::GetCurrentCpuAccelerator();
    android::base::Version accel_version = android::GetCurrentCpuAcceleratorVersion();
    std::string hypervisor_ver = "None";
    if (accel_version.isValid()) {
        hypervisor_ver =
                absl::StrCat(android::CpuAcceleratorToString(accel), " ", accel_version.toString());
    }
    guest_config["hypervisorVersion"] = hypervisor_ver;

    // 3. Map Host System Metrics
    guest_config["hostOsName"] = System::Get()->GetOsName();
    guest_config["cpuModel"] = std::string(absl::StripAsciiWhitespace(android::GetCpuInfo().second));
    guest_config["totalMem"] = absl::StrFormat(
            "%" PRIu64, System::Get()->GetMemUsage().total_phys_memory / (1024ULL * 1024ULL));
    guest_config["gpu"] = avd_properties_.hw_config.hw_gpu_mode;

    // 4. Construct and Map complete AVD Details Configuration
    std::string avd_details;
    absl::StrAppendFormat(&avd_details, "Name: %s\n", avd_properties_.hw_config.avd_name);
    absl::StrAppendFormat(&avd_details, "CPU/ABI: %s\n", avd_properties_.avd_abi);
    absl::StrAppendFormat(&avd_details, "Path: %s\n", avd_properties_.avd_content_path.string());
    absl::StrAppendFormat(&avd_details, "Target: %s\n", avd_properties_.avd_api_str);
    absl::StrAppendFormat(&avd_details, "Build SDK: %s\n", avd_properties_.build_sdk);
    absl::StrAppendFormat(&avd_details, "Build ID: %s\n", avd_properties_.build_id);
    absl::StrAppendFormat(&avd_details, "Build Flavor: %s\n", avd_properties_.build_flavor);

    // Parse and append all keys from the local AVD config.ini file
    std::filesystem::path config_ini_path = avd_properties_.avd_content_path / "config.ini";
    android::goldfish::IniFile config_ini(config_ini_path);
    if (config_ini.Read()) {
        for (const auto& entry : config_ini) {
            // Ignore AVD name and ID properties to prevent redundant
            // duplication in client UI views, since these parameters are
            // already printed as explicit headers above or mapped as
            // first-class structured fields in platformconfig.
            if (entry.first != "AvdId" && entry.first != "avd.id" && entry.first != "avd.name") {
                absl::StrAppendFormat(&avd_details, "%s: %s\n", entry.first, entry.second);
            }
        }
    }
    guest_config["avdDetails"] = avd_details;

    if (!avd_properties_.build_fingerprint.empty()) {
        guest_config["buildFingerprint"] = avd_properties_.build_fingerprint;
    }

    return grpc::Status::OK;
}

}  // namespace control
}  // namespace emulation
}  // namespace android
