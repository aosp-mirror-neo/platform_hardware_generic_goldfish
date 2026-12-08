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

#include "startup_chip.h"

#include "netsim/common.pb.h"

namespace goldfish::netsim {
namespace {

::netsim::common::ChipKind ToProto(ChipKind kind) {
    switch (kind) {
    case ChipKind::kBluetooth:
        return ::netsim::common::BLUETOOTH;
    case ChipKind::kWifi:
        return ::netsim::common::WIFI;
    case ChipKind::kUwb:
        return ::netsim::common::UWB;
    case ChipKind::kNfc:
        return ::netsim::common::NFC;
    case ChipKind::kCellular:
        return ::netsim::common::CELLULAR;
    case ChipKind::kCellularData:
        return ::netsim::common::CELLULAR_DATA;
    case ChipKind::kEthernet:
        return ::netsim::common::ETHERNET;
    }
    return ::netsim::common::UNSPECIFIED;
}

}  // namespace

::netsim::startup::Chip BuildStartupChip(const ChipConfig& chip_config) {
    ::netsim::startup::Chip chip;
    chip.set_kind(ToProto(chip_config.kind));
    chip.set_id(chip_config.id);
    chip.set_manufacturer(chip_config.manufacturer);
    chip.set_product_name(chip_config.product_name);
    chip.set_address(chip_config.address);
    if (chip_config.cellular_properties) {
        const CellularProperties& cellular = *chip_config.cellular_properties;
        if (cellular.sim_profile) {
            chip.mutable_cellular_properties()->set_sim_profile(*cellular.sim_profile);
        }
        if (cellular.phone_number) {
            chip.mutable_cellular_properties()->set_phone_number(*cellular.phone_number);
        }
    }
    chip.set_loopback(chip_config.loopback);
    return chip;
}

}  // namespace goldfish::netsim
