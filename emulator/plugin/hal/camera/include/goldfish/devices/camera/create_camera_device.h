/* Copyright 2026 The Android Open Source Project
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

#include <string_view>

#include "goldfish/devices/cable/cable.h"
#include "goldfish/devices/camera/camera_image_provider_registry.h"
#include "goldfish/devices/camera/register_device.h"

namespace goldfish::devices::camera {

// Creates a camera protocol plug (`CameraDevice`, `GasCameraClient`, or a
// `ko`-replying error plug) based on the active gralloc backend and AVD API level.
cable::PlugPtr CreateCameraDevicePlug(cable::SocketPtr socket, std::string_view params,
                                      const CameraImageProviderRegistry& registry, int avdApi,
                                      const GrallocProvider& grallocProvider);

}  // namespace goldfish::devices::camera
