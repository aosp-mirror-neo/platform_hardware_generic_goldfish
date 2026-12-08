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

#include <gtest/gtest.h>

#include "google/protobuf/descriptor.h"
#include "google/protobuf/message.h"

#include "emulator/plugin/netsim/packet_transport.h"
#include "netsim/common.pb.h"
#include "netsim/startup.pb.h"

namespace goldfish::netsim {
namespace {

// Uses reflection so removing legacy Chip.sim_profile (b/589804636) does not
// break this test with deprecation or missing-accessor errors.
bool HasLegacySimProfile(const ::netsim::startup::Chip& chip) {
    const google::protobuf::FieldDescriptor* field =
            chip.GetDescriptor()->FindFieldByName("sim_profile");
    return field != nullptr && chip.GetReflection()->HasField(chip, field);
}

TEST(StartupChipTest, SetsPhoneNumberInCellularProperties) {
    const ::netsim::startup::Chip chip = BuildStartupChip({
        .kind = ChipKind::kCellular,
        .cellular_properties = CellularProperties{.phone_number = "+15551234567"},
    });

    EXPECT_EQ(chip.kind(), ::netsim::common::CELLULAR);
    ASSERT_TRUE(chip.has_cellular_properties());
    EXPECT_EQ(chip.cellular_properties().phone_number(), "+15551234567");
    EXPECT_FALSE(chip.cellular_properties().has_sim_profile());
    EXPECT_FALSE(HasLegacySimProfile(chip));
}

TEST(StartupChipTest, MigratesSimProfileToCellularProperties) {
    const ::netsim::startup::Chip chip = BuildStartupChip({
        .kind = ChipKind::kCellular,
        .cellular_properties = CellularProperties{.sim_profile = "<IccProfile/>"},
    });

    ASSERT_TRUE(chip.has_cellular_properties());
    EXPECT_EQ(chip.cellular_properties().sim_profile(), "<IccProfile/>");
    EXPECT_FALSE(chip.cellular_properties().has_phone_number());
    EXPECT_FALSE(HasLegacySimProfile(chip));
}

TEST(StartupChipTest, SetsBothSimProfileAndPhoneNumberInCellularProperties) {
    const ::netsim::startup::Chip chip = BuildStartupChip({
        .kind = ChipKind::kCellular,
        .cellular_properties =
                CellularProperties{.sim_profile = "<IccProfile/>", .phone_number = "15551234567"},
    });

    ASSERT_TRUE(chip.has_cellular_properties());
    EXPECT_EQ(chip.cellular_properties().sim_profile(), "<IccProfile/>");
    EXPECT_EQ(chip.cellular_properties().phone_number(), "15551234567");
    EXPECT_FALSE(HasLegacySimProfile(chip));
}

TEST(StartupChipTest, OmitsCellularPropertiesWhenUnset) {
    const ::netsim::startup::Chip chip = BuildStartupChip({
        .kind = ChipKind::kBluetooth,
        .id = "bt-0",
        .manufacturer = "Android",
        .product_name = "Goldfish",
        .address = "00:11:22:33:44:55",
        .loopback = true,
    });

    EXPECT_EQ(chip.kind(), ::netsim::common::BLUETOOTH);
    EXPECT_EQ(chip.id(), "bt-0");
    EXPECT_EQ(chip.manufacturer(), "Android");
    EXPECT_EQ(chip.product_name(), "Goldfish");
    EXPECT_EQ(chip.address(), "00:11:22:33:44:55");
    EXPECT_TRUE(chip.loopback());
    EXPECT_FALSE(chip.has_cellular_properties());
    EXPECT_FALSE(HasLegacySimProfile(chip));
}

TEST(StartupChipTest, OmitsCellularPropertiesWhenEmpty) {
    const ::netsim::startup::Chip chip = BuildStartupChip({
        .kind = ChipKind::kCellular,
        .cellular_properties = CellularProperties{},
    });

    EXPECT_EQ(chip.kind(), ::netsim::common::CELLULAR);
    EXPECT_FALSE(chip.has_cellular_properties());
    EXPECT_FALSE(HasLegacySimProfile(chip));
}

}  // namespace
}  // namespace goldfish::netsim
