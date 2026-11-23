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

#include "android/cmdline_option.h"
#include "android/goldfish/feature_flags.h"
#include "device.h"
#include "snapshot_device.h"

namespace android::goldfish {

/// Effective Vulkan and GuestAngle enablement shared by `GpuDevice` and `InitrdDevice`.
struct GpuVulkanState {
    bool vulkan_enabled = false;
    bool guest_angle_enabled = false;
};

/// Resolves whether host Vulkan and GuestAngle are effectively enabled for a guest at
/// `api_level`, accounting for the legacy API level gate (`>= 31`), `Vulkan:enabled` /
/// `Vulkan:disabled` overrides in `opts.renderer_features`, `-no-guest-angle`, and the
/// `GuestAngle` feature flag.
GpuVulkanState ResolveGpuVulkanState(int api_level, const AndroidOptions& opts,
                                     const FeatureFlags& feature_flags);

// Configures the virtio-gpu-gfxstream graphics card.
// The gpu card lives in the first pci slot (01.0)
class GpuDevice : public PciDevice {
  public:
    explicit GpuDevice(std::string_view gpu_name, const SnapshotDevice& snapshot_device)
            : PciDevice(std::string(gpu_name), "01.0"), mSnapshotDevice(snapshot_device) {}

    absl::Status initialize(const EmulatorConfig& emulator) override;
    std::vector<std::string> getQemuParameters(const EmulatorConfig& emulator) const override;
    absl::flat_hash_map<std::string, std::string> getQemuEnv(
            const EmulatorConfig& emulator) const override;

    std::string_view getVulkanIcd() const { return mVulkanIcd; }

  private:
    const SnapshotDevice& mSnapshotDevice;
    std::string mEmuRenderer;
    std::string mVulkanIcd;
};

}  // namespace android::goldfish
