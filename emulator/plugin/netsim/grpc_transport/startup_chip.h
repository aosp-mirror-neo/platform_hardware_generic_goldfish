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

#include "emulator/plugin/netsim/packet_transport.h"
#include "netsim/startup.pb.h"

namespace goldfish::netsim {

/**
 * @brief Converts a `ChipConfig` into a `netsim::startup::Chip` descriptor.
 *
 * `ChipConfig::cellular_properties` (`sim_profile`, `phone_number`) is
 * serialized inside `Chip.cellular_properties` rather than the deprecated
 * top-level `sim_profile` field.
 *
 * @param chip_config Chip metadata and optional cellular startup properties.
 * @return Startup chip protobuf ready for `PacketRequest.initial_info`.
 */
::netsim::startup::Chip BuildStartupChip(const ChipConfig& chip_config);

}  // namespace goldfish::netsim
