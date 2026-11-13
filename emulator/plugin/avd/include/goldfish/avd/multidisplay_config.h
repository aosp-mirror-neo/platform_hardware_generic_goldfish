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

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "goldfish/avd/avd_properties.h"

namespace goldfish::avd {

struct ConfiguredSecondaryDisplay {
    uint32_t id = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t dpi = 0;
    uint32_t flags = 0;

    bool operator==(const ConfiguredSecondaryDisplay&) const = default;
};

// Returns the ADB shell broadcast command needed to start the guest's
// MultiDisplayService on boot completion, or `std::nullopt` when the guest
// starts the service itself (API >= 37) or does not support multi-display
// (API < 30, TV, Wear).
std::optional<std::string> GuestMultiDisplayStartCommand(const AvdProperties& props);

// Returns the secondary displays (IDs 1..3) configured in `props.hw_config`
// (`hw.display1..3.*` from `config.ini` or `-multidisplay`). Returns an empty
// vector on API < 30, foldable hinge AVDs, TV, and Wear.
std::vector<ConfiguredSecondaryDisplay> ConfiguredSecondaryDisplays(const AvdProperties& props);

}  // namespace goldfish::avd
