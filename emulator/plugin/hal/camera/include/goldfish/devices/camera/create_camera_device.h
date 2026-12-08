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

/**
 * @brief Creates a camera protocol plug based on the active gralloc backend and AVD API level.
 *
 * Selects `CameraDevice` when `GrallocType::kVirtioGpu` is active, `SerialCameraClient` for
 * pre-GAS guests (`0 < avdApi < 30`), `GasCameraClient` when `GrallocType::kGoldfishAddressSpace`
 * is active for `avdApi == 0 || avdApi >= 30`, or a `ko`-replying error plug on invalid
 * parameters or unavailable backends.
 *
 * @param socket Transport socket for sending framed replies.
 * @param params Handshake arguments (expects `name=<index>`).
 * @param registry Registered camera image providers.
 * @param avdApi Guest Android API level (`0` if unknown).
 * @param grallocProvider Callback returning the active host gralloc wrapper (may be empty or
 *     return null for serial-protocol guests).
 * @return Non-null camera protocol plug.
 */
cable::PlugPtr CreateCameraDevicePlug(cable::SocketPtr socket, std::string_view params,
                                      const CameraImageProviderRegistry& registry, int avdApi,
                                      const GrallocProvider& grallocProvider);

}  // namespace goldfish::devices::camera
