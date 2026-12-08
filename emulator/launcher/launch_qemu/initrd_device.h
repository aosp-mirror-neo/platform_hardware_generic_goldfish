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
#pragma once
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include "device.h"
#include "gpu_device.h"
#include "snapshot_device.h"

namespace android::goldfish {

/**
 * @brief Validates a custom Android serial number from `-android-serialno`.
 *
 * Checks that @p serialno is non-empty, 7-bit ASCII, and matches the Android
 * CDD serial number pattern `^[a-zA-Z0-9._,-]+$`.
 *
 * @param serialno Candidate serial number string.
 * @return `true` if @p serialno is valid, `false` otherwise.
 */
bool IsValidAndroidSerialNo(std::string_view serialno);

// Exposed for testing.
std::vector<std::pair<std::string, std::string>> getBootProperties(const EmulatorConfig& emulator,
                                                                   std::string_view vk_icd);

/**
 * @brief Represents the initial RAM disk (initrd) used by the kernel.
 *
 * This class manages configuring the initial ramdisk and providing the
 * configuration properties necessary for the emulator to boot.
 */
class InitrdDevice : public Device {
  public:
    InitrdDevice(const GpuDevice& gpu_device, const SnapshotDevice& snapshot_device)
            : Device("initrd"), mGpuDevice(gpu_device), mSnapshotDevice(snapshot_device) {}

    absl::Status initialize(const EmulatorConfig& emulator) override;
    std::vector<std::string> getQemuParameters(const EmulatorConfig& emulator) const override;

  private:
    const GpuDevice& mGpuDevice;
    const SnapshotDevice& mSnapshotDevice;
    fs::path mUserRamdisk;
};

}  // namespace android::goldfish
