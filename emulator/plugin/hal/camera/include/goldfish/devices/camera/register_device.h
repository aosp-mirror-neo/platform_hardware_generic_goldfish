/* Copyright 2025 The Android Open Source Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 * http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#pragma once

#include <filesystem>
#include <functional>
#include <string>

#include "android/goldfish/hardware_config.h"
#include "goldfish/devices/camera/gralloc_details.h"
#include "goldfish/devices/connector_registry.h"

namespace goldfish::sensors {
class PhysicalModel;
}  // namespace goldfish::sensors

namespace goldfish::devices::camera {

using GrallocProvider = std::function<GrallocDetailsPtr()>;

void RegisterDevice(const sensors::PhysicalModel* physicalModel, IConnectorRegistry* registry,
                    std::string* emulatedCameraProp, const android::goldfish::HardwareConfig& hw,
                    const std::filesystem::path& avdContentPath, int avdApi,
                    GrallocProvider grallocProvider);

}  // namespace goldfish::devices::camera
