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

#include "hw_config_snapshot_props.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include "absl/status/status.h"
#include "absl/status/status_matchers.h"

#include "android/goldfish/hardware_config.h"
#include "goldfish/archive/deque_archive.h"

namespace goldfish::avd {
namespace {

using ::absl_testing::IsOk;
using ::absl_testing::StatusIs;
using ::android::goldfish::HardwareConfig;

HardwareConfig MakeConfig() {
    HardwareConfig hw;
    hw.avd_name = "pixel_9.adb.10790";
    hw.avd_id = "pixel_9.adb.10790";
    hw.hw_lcd_width = 1080;
    hw.hw_sdCard = true;
    hw.disk_systemPartition_initPath = "/tmp/build/system.img";
    return hw;
}

TEST(HwConfigSnapshotPropsTest, MatchingConfigVerifies) {
    archive::DequeArchive archive;
    const HardwareConfig hw = MakeConfig();
    SaveHwConfigProps(archive, hw);

    EXPECT_THAT(VerifyHwConfigProps(archive, hw), IsOk());
    EXPECT_TRUE(archive.Empty());
}

TEST(HwConfigSnapshotPropsTest, IgnoresDifferentAvdNameAndId) {
    archive::DequeArchive archive;
    SaveHwConfigProps(archive, MakeConfig());

    HardwareConfig loaded = MakeConfig();
    loaded.avd_name = "pixel_9.adb.10000";
    loaded.avd_id = "pixel_9.adb.10000";

    EXPECT_THAT(VerifyHwConfigProps(archive, loaded), IsOk());
    // The identity strings are still read, so the stream is fully consumed.
    EXPECT_TRUE(archive.Empty());
}

TEST(HwConfigSnapshotPropsTest, IgnoresDifferentPaths) {
    archive::DequeArchive archive;
    SaveHwConfigProps(archive, MakeConfig());

    HardwareConfig loaded = MakeConfig();
    loaded.disk_systemPartition_initPath = "/tmp/test/system.img";

    EXPECT_THAT(VerifyHwConfigProps(archive, loaded), IsOk());
}

TEST(HwConfigSnapshotPropsTest, RejectsHardwareMismatch) {
    archive::DequeArchive archive;
    SaveHwConfigProps(archive, MakeConfig());

    HardwareConfig loaded = MakeConfig();
    loaded.hw_lcd_width = 720;

    EXPECT_THAT(VerifyHwConfigProps(archive, loaded),
                StatusIs(absl::StatusCode::kFailedPrecondition));
}

TEST(HwConfigSnapshotPropsTest, RejectsBoolMismatch) {
    archive::DequeArchive archive;
    SaveHwConfigProps(archive, MakeConfig());

    HardwareConfig loaded = MakeConfig();
    loaded.hw_sdCard = false;

    EXPECT_THAT(VerifyHwConfigProps(archive, loaded),
                StatusIs(absl::StatusCode::kFailedPrecondition));
}

TEST(HwConfigSnapshotPropsTest, TruncatedStreamIsDataLoss) {
    archive::DequeArchive archive;
    SaveHwConfigProps(archive, MakeConfig());
    archive.storage.resize(archive.storage.size() / 2);

    EXPECT_THAT(VerifyHwConfigProps(archive, MakeConfig()), StatusIs(absl::StatusCode::kDataLoss));
}

}  // namespace
}  // namespace goldfish::avd
