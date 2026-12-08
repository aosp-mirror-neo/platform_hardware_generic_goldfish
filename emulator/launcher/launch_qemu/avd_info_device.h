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

#pragma once

#include <string>
#include <string_view>
#include <vector>

#include "absl/status/status.h"

#include "device.h"

namespace android::goldfish {

// Developer overrides of the host video decoders, read by the launcher and
// handed to the plugin as avdstart properties (hw_video_decode,
// vaapi_device).
inline constexpr std::string_view kHwVideoDecodeEnv = "ANDROID_EMU_MEDIA_HW_DECODE";
inline constexpr std::string_view kVaapiDeviceEnv = "ANDROID_EMU_VAAPI_DEVICE";

class AvdInfoDevice : public Device {
  public:
    // |factory_boot| is true if the userdata partition of the guest is new, see IsUserdataNew().
    explicit AvdInfoDevice(bool factory_boot) : Device("avd_info"), factory_boot_(factory_boot) {}

    absl::Status initialize(const EmulatorConfig& emulator) override;
    std::vector<std::string> getQemuParameters(const EmulatorConfig& emulator) const override;

  private:
    const bool factory_boot_;
    std::string mAvdParams;
};

}  // namespace android::goldfish
