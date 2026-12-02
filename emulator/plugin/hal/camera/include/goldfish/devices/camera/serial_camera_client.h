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

#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>
#include <vector>

#include "android/camera/camera_image_provider_api.h"
#include "goldfish/devices/camera/camera_device_base.h"
#include "goldfish/devices/camera/legacy_camera_utils.h"

namespace goldfish::devices::camera {

/**
 * @brief Implements the legacy serial camera wire protocol for API < 30 Android guests.
 *
 * Handles `connect`, `start dim=WxH pix=FOURCC`,
 * `frame [video=SIZE] [preview=SIZE] [whiteb=R,G,B] [expcomp=FACTOR] [time=0|1]`,
 * `stop`, and `disconnect` queries from pre-GAS camera HALs (`EmulatedQemuCamera` and
 * `EmulatedQemuCamera3` / `QemuSensor`). Captured video and/or RGB32 preview frames are
 * transmitted inline over the QEMU pipe without using gralloc shared memory.
 *
 * Threading: All `IPlug` callbacks (`OnReceive`, `OnUnplug`) are serialized by the
 * transport (`HalPipeService` under QEMU BQL); this class is not internally locked.
 */
class SerialCameraClient : public CameraDeviceBase {
  public:
    /// V4L2 fourcc for packed 32-bit RGBA (`V4L2_PIX_FMT_RGB32`).
    static constexpr uint32_t kV4l2PixFmtRgb32 = camera::kV4l2PixFmtRgb32;
    /// V4L2 fourcc for 16-byte row-aligned planar Y, U, V (`V4L2_PIX_FMT_YUV420`).
    static constexpr uint32_t kV4l2PixFmtYuv420 = camera::kV4l2PixFmtYuv420;
    /// V4L2 fourcc for 16-byte row-aligned planar Y, V, U (`V4L2_PIX_FMT_YVU420`).
    static constexpr uint32_t kV4l2PixFmtYvu420 = camera::kV4l2PixFmtYvu420;
    /// V4L2 fourcc for packed semi-planar Y + interleaved UV (`V4L2_PIX_FMT_NV12`).
    static constexpr uint32_t kV4l2PixFmtNv12 = camera::kV4l2PixFmtNv12;
    /// V4L2 fourcc for packed semi-planar Y + interleaved VU (`V4L2_PIX_FMT_NV21`).
    static constexpr uint32_t kV4l2PixFmtNv21 = camera::kV4l2PixFmtNv21;

    /// Maximum supported stream width or height in pixels.
    static constexpr uint32_t kMaxStreamDim = kLegacyCameraMaxStreamDim;

    /**
     * @brief Constructs a serial camera client taking ownership of @p image_provider.
     * @param socket Transport socket used to send framed `ok`/`ko` replies.
     * @param image_provider Opaque image provider instance; destroyed by `~CameraDeviceBase`
     *     via `vtbl->dctor`. Must be non-null.
     * @param vtbl Image provider vtable. Must be non-null and outlive this instance.
     */
    SerialCameraClient(SocketPtr socket, void* image_provider, const CameraImageProviderVtbl* vtbl);

    /**
     * @brief Stops any active capture session before destroying the image provider.
     */
    ~SerialCameraClient() override;

  protected:
    bool processQuery(std::string_view query, std::string_view params) override;
    int imageSink(const CameraImageProviderStreamCaptureInfo& sci, const void* framebuffer_ptr,
                  size_t framebuffer_size) override;

  private:
    struct StreamTarget;

    void Start(std::string_view params);
    void Capture(std::string_view params);
    void Stop();

    std::vector<uint8_t> response_buffer_;
    size_t video_frame_size_ = 0;
    size_t preview_frame_size_ = 0;
    std::array<CameraImageProviderStreamConfig, 2> stream_cfgs_ = {};
    uint32_t width_ = 0;
    uint32_t height_ = 0;
    uint32_t pixel_format_ = 0;
    bool started_ = false;
};

}  // namespace goldfish::devices::camera
