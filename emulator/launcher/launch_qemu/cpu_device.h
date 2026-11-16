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
#include <string>
#include <string_view>
#include <vector>

#include "device.h"

namespace android::goldfish {

// Returns true for the classic emulator's `android64` CPU models, which QEMU Next doesn't define.
bool IsLegacyAndroidCpuModel(std::string_view cpu_model);

// Returns the model of the last `-cpu <model>` in the space separated `-qemu` passthrough value,
// skipping legacy classic-emulator models, or an empty view if there is none.
std::string_view FindQemuPassthroughCpuModel(std::string_view qemu_args);

// Configures the cpu for qemu.
class CpuDevice : public Device {
  public:
    explicit CpuDevice() : Device("cpu") {}

    absl::Status initialize(const EmulatorConfig& emulator) override;
    std::vector<std::string> getQemuParameters(const EmulatorConfig& emulator) const override;
    absl::flat_hash_map<std::string, std::string> getQemuEnv(
            const EmulatorConfig& emulator) const override;

    const std::string& accelerator() const { return mAccelerator; }

    // Splits the space separated `-qemu` passthrough value into QEMU arguments, dropping the `-cpu`
    // arguments that CpuDevice handles: legacy classic-emulator models and, with
    // `allow_snapshot_migration`, the model that CpuDevice pins.
    static std::vector<std::string> FilterQemuPassthroughArgs(std::string_view qemu_args,
                                                              bool allow_snapshot_migration);

    static void forceHostArch_TestOnly(Avd::CpuArchitecture arch);

  private:
    std::string mAccelerator;
    std::string mCpu;
    uint64_t mCores{0};
};
}  // namespace android::goldfish
