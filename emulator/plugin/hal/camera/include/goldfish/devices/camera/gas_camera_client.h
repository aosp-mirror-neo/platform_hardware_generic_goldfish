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

namespace goldfish::devices::camera {

inline constexpr uint32_t MakeV4l2Fourcc(char a, char b, char c, char d) {
    return static_cast<uint32_t>(static_cast<uint8_t>(a)) |
           (static_cast<uint32_t>(static_cast<uint8_t>(b)) << 8) |
           (static_cast<uint32_t>(static_cast<uint8_t>(c)) << 16) |
           (static_cast<uint32_t>(static_cast<uint8_t>(d)) << 24);
}

// Implements the legacy Goldfish Address Space (GAS) camera wire protocol used
// by API 30-36 Android guests (`GasQemuCamera` / `EmulatedQemuCamera3`):
//   connect / start / frame dim=WxH pix=<fourcc> offset=<uint64> ... / stop / disconnect
// Frames are written directly into guest-shared BAR 1 memory via `IGrallocDetails`.
class GasCameraClient : public CameraDeviceBase {
  public:
    static constexpr uint32_t kV4l2PixFmtRgb32 = MakeV4l2Fourcc('R', 'G', 'B', '4');   // 876758866
    static constexpr uint32_t kV4l2PixFmtYuv420 = MakeV4l2Fourcc('Y', 'U', '1', '2');  // 842093913
    static constexpr uint32_t kV4l2PixFmtYvu420 = MakeV4l2Fourcc('Y', 'V', '1', '2');  // 842094169
    static constexpr uint32_t kV4l2PixFmtNv12 = MakeV4l2Fourcc('N', 'V', '1', '2');    // 842094158
    static constexpr uint32_t kV4l2PixFmtNv21 = MakeV4l2Fourcc('N', 'V', '2', '1');    // 825382478

    static_assert(kV4l2PixFmtRgb32 == 876758866U);
    static_assert(kV4l2PixFmtYuv420 == 842093913U);
    static_assert(kV4l2PixFmtYvu420 == 842094169U);
    static_assert(kV4l2PixFmtNv12 == 842094158U);
    static_assert(kV4l2PixFmtNv21 == 825382478U);

    static constexpr uint32_t kMaxStreamDim = 16384;

    GasCameraClient(SocketPtr socket, void* image_provider, const CameraImageProviderVtbl* vtbl,
                    GrallocDetailsPtr gralloc_details,
                    std::vector<CameraImageProviderRect> supported_frame_sizes);

    ~GasCameraClient() override;

  protected:
    bool processQuery(std::string_view query, std::string_view params) override;
    int imageSink(const CameraImageProviderStreamCaptureInfo& sci, const void* framebuffer_ptr,
                  size_t framebuffer_size) override;

  private:
    struct PixelFormatSpec;
    struct FrameCaptureContext;

    void Start();
    void Capture(std::string_view params);
    void Stop();

    const CameraImageProviderStreamConfig* EnsureStreamConfig(uint16_t width, uint16_t height,
                                                              ImageFormat format);

    static bool ResolvePixelFormat(uint32_t v4l2_format, uint32_t width, uint32_t height,
                                   PixelFormatSpec* out_spec);

    const std::vector<CameraImageProviderRect> supported_frame_sizes_;
    std::vector<CameraImageProviderStreamConfig> stream_cfgs_;
    std::vector<uint8_t> conversion_buffer_;
    int32_t next_stream_id_ = 0;
    bool using_bootstrap_config_ = false;
    bool started_ = false;
};

}  // namespace goldfish::devices::camera
