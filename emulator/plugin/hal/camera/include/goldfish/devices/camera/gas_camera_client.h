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

#include <cstddef>
#include <cstdint>
#include <string_view>
#include <vector>

#include "goldfish/devices/camera/camera_device_base.h"
#include "goldfish/devices/camera/gralloc_details.h"
#include "goldfish/devices/camera/legacy_camera_utils.h"

namespace goldfish::devices::camera {

// Implements the legacy Goldfish Address Space (GAS) camera wire protocol used
// by API 30-36 Android guests (`GasQemuCamera` / `EmulatedQemuCamera3`):
//   connect / start / frame dim=WxH pix=<fourcc> offset=<uint64> ... / stop / disconnect
// Frames are written directly into guest-shared BAR 1 memory via `IGrallocDetails`.
class GasCameraClient : public CameraDeviceBase {
  public:
    static constexpr uint32_t kV4l2PixFmtRgb32 = camera::kV4l2PixFmtRgb32;    // 876758866
    static constexpr uint32_t kV4l2PixFmtYuv420 = camera::kV4l2PixFmtYuv420;  // 842093913
    static constexpr uint32_t kV4l2PixFmtYvu420 = camera::kV4l2PixFmtYvu420;  // 842094169
    static constexpr uint32_t kV4l2PixFmtNv12 = camera::kV4l2PixFmtNv12;      // 842094158
    static constexpr uint32_t kV4l2PixFmtNv21 = camera::kV4l2PixFmtNv21;      // 825382478

    static constexpr uint32_t kMaxStreamDim = kLegacyCameraMaxStreamDim;

    GasCameraClient(SocketPtr socket, void* image_provider, const CameraImageProviderVtbl* vtbl,
                    GrallocDetailsPtr gralloc_details,
                    std::vector<CameraImageProviderRect> supported_frame_sizes);

    ~GasCameraClient() override;

  protected:
    bool processQuery(std::string_view query, std::string_view params) override;
    int imageSink(const CameraImageProviderStreamCaptureInfo& sci, const void* framebuffer_ptr,
                  size_t framebuffer_size) override;

  private:
    struct FrameCaptureContext;

    void Start();
    void Capture(std::string_view params);
    void Stop();

    const CameraImageProviderStreamConfig* EnsureStreamConfig(uint16_t width, uint16_t height,
                                                              imaging::ImageFormat format);

    const GrallocDetailsPtr gralloc_details_;
    const std::vector<CameraImageProviderRect> supported_frame_sizes_;
    std::vector<CameraImageProviderStreamConfig> stream_cfgs_;
    std::vector<uint8_t> conversion_buffer_;
    int32_t next_stream_id_ = 0;
    bool using_bootstrap_config_ = false;
    bool started_ = false;
};

}  // namespace goldfish::devices::camera
