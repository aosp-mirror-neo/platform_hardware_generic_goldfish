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

#include "goldfish/devices/camera/camera_device_base.h"
#include "goldfish/devices/camera/gralloc_details.h"

namespace goldfish::devices::camera {

struct CameraDevice : public CameraDeviceBase {
    CameraDevice(SocketPtr socket, void* imageProvider, const CameraImageProviderVtbl* vtbl,
                 GrallocDetailsPtr grallocDetails);

  protected:
    using StreamCfgs = std::vector<CameraImageProviderStreamConfig>;

    bool processQuery(const std::string_view query, const std::string_view params) override;
    int imageSink(const CameraImageProviderStreamCaptureInfo& sci, const void* framebufferPtr,
                  size_t framebufferSize) override;
    void configure(const std::string_view params);
    void capture(const std::string_view params);

    // TODO: think about snapshots

    const GrallocDetailsPtr mGrallocDetails;
    StreamCfgs mStreamCfgs;
};

}  // namespace goldfish::devices::camera
