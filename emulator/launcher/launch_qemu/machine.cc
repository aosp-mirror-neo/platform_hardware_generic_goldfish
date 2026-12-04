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

#include "machine.h"

#include "absl/log/log.h"
#include "absl/status/status.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_format.h"

#include "android/goldfish/avd.h"
#include "android/goldfish/constants.h"
#include "android/goldfish/feature_flags.h"
#include "android/goldfish/hardware_config.h"

namespace android::goldfish {

namespace {

constexpr int kFirstStageFstabSystemMinApiLevel = 26;
constexpr int kDynamicPartitionMinApiLevel = 29;
constexpr uint32_t kFirstVirtioMmioBase = 0x0a003e00U;
constexpr uint32_t kVirtioMmioStride = 0x200U;
constexpr uint32_t kUserdataAndCacheDriveCount = 2U;

void AppendLegacyArmFstabProps(const Avd& avd, bool append_system, std::string& machine_arg) {
    // QEMU virt-8.2 assigns virtio-mmio transports in decreasing MMIO base
    // order starting at 0x0a003e00 (stride 0x200), matching the
    // pre-dynamic-partition drive order in configure_drives.cc.
    const auto& sys_img_paths = avd.GetSystemImagePaths();
    uint32_t slot = avd.Hw().hw_sdCard ? 1U : 0U;
    if (!sys_img_paths.vendor_image.empty()) {
        const uint32_t vendor_base = kFirstVirtioMmioBase - slot * kVirtioMmioStride;
        ++slot;
        absl::StrAppendFormat(&machine_arg,
                              ",vendor=/dev/block/platform/%x.virtio_mmio/by-name/vendor",
                              vendor_base);
    }
    if (!sys_img_paths.encryption_key_image.empty()) {
        ++slot;
    }
    // userdata + cache (real cache drive on API < 28, null placeholder on API 28).
    slot += kUserdataAndCacheDriveCount;
    if (append_system) {
        const uint32_t system_base = kFirstVirtioMmioBase - slot * kVirtioMmioStride;
        absl::StrAppendFormat(&machine_arg,
                              ",system=/dev/block/platform/%x.virtio_mmio/by-name/system",
                              system_base);
    }
}

void AppendLegacyFstabProps(const EmulatorConfig& emulator, std::string& machine_arg) {
    using S = android_studio::EmulatorFeatureFlagState;
    const Avd& avd = emulator.avd();
    const int api_level = avd.ApiLevel();
    const auto& ff = emulator.feature_flags();
    if (api_level <= 0 || api_level >= kDynamicPartitionMinApiLevel ||
        ff.IsEnabled(S::DYNAMIC_PARTITION)) {
        return;
    }

    const bool append_system =
            !ff.IsEnabled(S::SYSTEM_AS_ROOT) && api_level >= kFirstStageFstabSystemMinApiLevel;
    if (avd.Arch() == Avd::CpuArchitecture::kArm) {
        AppendLegacyArmFstabProps(avd, append_system, machine_arg);
        return;
    }
    if (avd.Arch() != Avd::CpuArchitecture::kX86) {
        return;
    }

    if (!avd.GetSystemImagePaths().vendor_image.empty()) {
        absl::StrAppend(&machine_arg,
                        ",vendor=/dev/block/pci/pci0000:00/0000:00:07.0/by-name/vendor");
    }
    if (append_system) {
        absl::StrAppend(&machine_arg,
                        ",system=/dev/block/pci/pci0000:00/0000:00:03.0/by-name/system");
    }
}

absl::StatusOr<std::string> machine(const EmulatorConfig& emulator) {
    const Avd& avd = emulator.avd();
    std::string machine_arg;

    const auto arch = avd.Arch();
    switch (arch) {
    case Avd::CpuArchitecture::kArm:
        machine_arg = "goldfish-arm";
        break;
    case Avd::CpuArchitecture::kX86:
        machine_arg = "goldfish";
        break;
    default:
        return absl::UnimplementedError(absl::StrCat("Machine type not supported: ", arch));
    }

    using S = android_studio::EmulatorFeatureFlagState;
    const int api_level = avd.ApiLevel();
    const bool use_virtio_gpu =
            UseVirtioGpu(api_level, emulator.feature_flags().IsEnabled(S::MINIGBM));
    if (!use_virtio_gpu) {
        absl::StrAppend(&machine_arg, ",goldfish-pipe=on");
        absl::StrAppend(&machine_arg, ",goldfish-sync=on");
    } else if (api_level > 0 && api_level < kVirtioVsockMinApiLevel) {
        // Below API 31, virtio-vsock is disabled so non-GPU HALs, ADB, and
        // logcat still require goldfish-pipe even when virtio-gpu is enabled.
        absl::StrAppend(&machine_arg, ",goldfish-pipe=on");
    }
    if (api_level > 0 && api_level < kVirtioInputMinApiLevel) {
        absl::StrAppend(&machine_arg, ",goldfish-events=on");
    }

    AppendLegacyFstabProps(emulator, machine_arg);
    return machine_arg;
}
}  // namespace

absl::Status Machine::initialize(const EmulatorConfig& emulator) {
    if (auto m = machine(emulator); m.ok()) {
        mMachine = *m;
        return absl::OkStatus();
    } else {
        return m.status();
    }
}

// TODO(jansene) add kernel versioning magic to add/subtract parameters,
std::vector<std::string> Machine::getQemuParameters(const EmulatorConfig& emulator) const {
    return {"-machine", mMachine};
}

}  // namespace android::goldfish
