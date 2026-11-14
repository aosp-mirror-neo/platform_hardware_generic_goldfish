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

#include "absl/status/status.h"

#include "android/goldfish/hardware_config.h"
#include "goldfish/archive/reader.h"
#include "goldfish/archive/writer.h"

namespace goldfish::avd {

// Writes the snapshot-relevant hardware config properties to `writer`. Host-specific properties
// (paths, SDK and AVD home directories, first-boot flags) are not written.
void SaveHwConfigProps(archive::IWriter& writer, const android::goldfish::HardwareConfig& hw);

// Reads the properties written by `SaveHwConfigProps` and compares them with `hw`.
//
// The AVD instance identity (`avd_id`, `avd_name`) is read but not compared, so a snapshot stays
// loadable under a different `-id` or AVD name.
//
// Returns:
// - `OkStatus` if every compared property matches.
// - `FailedPreconditionError` if a property differs.
// - `DataLossError` if the stream ends or can't be read.
absl::Status VerifyHwConfigProps(archive::IReader& reader,
                                 const android::goldfish::HardwareConfig& hw);

}  // namespace goldfish::avd
