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
#include <gmock/gmock.h>

#include <filesystem>
#include <optional>
#include <string>

#include "absl/status/statusor.h"
#include "absl/time/time.h"

#include "android/goldfish/avd.h"
#include "android/goldfish/hardware_config.h"

namespace android::goldfish {
namespace fs = std::filesystem;

class MockAvd : public Avd {
  public:
    MockAvd() {
        ON_CALL(*this, DeviceType()).WillByDefault([]() {
            return android::goldfish::DeviceType::kPhone;
        });
        ON_CALL(*this, Name()).WillByDefault([]() { return std::string("mock_avd"); });
        ON_CALL(*this, GetSystemImagePaths())
                .WillByDefault(testing::ReturnRef(default_system_image_paths_));
        ON_CALL(*this, Hw()).WillByDefault(testing::ReturnRef(default_hw_));
    }

    using Avd::PrepareWritableState;

    MOCK_METHOD(std::string, Details, (bool verbose), (const, override));
    MOCK_METHOD(std::string, Name, (), (const, override));
    MOCK_METHOD(android::goldfish::DeviceType, DeviceType, (), (const, override));
    MOCK_METHOD(fs::path, GetContentPath, (), (const, override));
    MOCK_METHOD(std::optional<absl::Time>, CreationTime, (), (const, override));
    MOCK_METHOD(absl::Status, PrepareWritableState, (const AvdWritableOptions& options),
                (override));
    MOCK_METHOD(const SystemImagePaths&, GetSystemImagePaths, (), (const, override));
    MOCK_METHOD(CpuArchitecture, Arch, (), (const, override));

    MOCK_METHOD(const HardwareConfig&, Hw, (), (const, override));
    MOCK_METHOD(int, ApiLevel, (), (const, override));
    MOCK_METHOD(std::string, Dessert, (), (const, override));
    MOCK_METHOD(std::string, ApiDescription, (), (const, override));
    MOCK_METHOD(std::string, DisplayName, (), (const, override));
    MOCK_METHOD(std::string, SkinName, (), (const, override));
    MOCK_METHOD(std::string, Id, (), (const, override));
    MOCK_METHOD(std::string, Abi, (), (const, override));
    MOCK_METHOD(std::string, BuildSdk, (), (const, override));
    MOCK_METHOD(std::string, BuildSdkFull, (), (const, override));
    MOCK_METHOD(std::string, BuildId, (), (const, override));
    MOCK_METHOD(std::string, BuildFingerprint, (), (const, override));
    MOCK_METHOD(int64_t, BuildTimestamp, (), (const, override));
    MOCK_METHOD(std::string, BuildType, (), (const, override));
    MOCK_METHOD(std::string, BuildFlavor, (), (const, override));
    MOCK_METHOD(std::string, BuildNumber, (), (const, override));
    MOCK_METHOD(std::string, VendorProperty, (std::string_view key, std::string_view default_value),
                (const, override));
    MOCK_METHOD(absl::StatusOr<std::optional<int>>, GetLastRunQemuVersion, (), (const, override));
    MOCK_METHOD(absl::Status, SetLastRunQemuVersion, (int version), (override));
    MOCK_METHOD(android_studio::EmulatorAvdInfo::EmulatorAvdImageKind, ImageKind, (),
                (const, override));
    MOCK_METHOD(std::vector<SnapshotInfo>, ListSnapshots, (ImageInspector), (const, override));
    MOCK_METHOD(std::string, BuildProductName, (), (const, override));
    MOCK_METHOD(int, ForcedTrampolineVersion, (), (const, override));

  private:
    SystemImagePaths default_system_image_paths_{};
    HardwareConfig default_hw_{};
};

}  // namespace android::goldfish
