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

#include "goldfish/devices/camera/serial_camera_client.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "absl/log/log.h"
#include "absl/strings/str_cat.h"

#include "goldfish/devices/camera/legacy_camera_utils.h"
#include "goldfish/parsing/from_chars.h"
#include "goldfish/parsing/get_key_value_str.h"

namespace goldfish::devices::camera {
namespace {

using namespace std::literals;

using parsing::FromChars;
using parsing::GetKeyValueStr;

constexpr std::string_view kQueryConnect = "connect"sv;
constexpr std::string_view kQueryStart = "start"sv;
constexpr std::string_view kQueryFrame = "frame"sv;
constexpr std::string_view kQueryStop = "stop"sv;
constexpr std::string_view kQueryDisconnect = "disconnect"sv;

constexpr std::string_view kParamDim = "dim"sv;
constexpr std::string_view kParamPix = "pix"sv;
constexpr std::string_view kParamVideoSize = "video"sv;
constexpr std::string_view kParamPreviewSize = "preview"sv;
constexpr std::string_view kParamSendFrameTime = "time"sv;

constexpr size_t kVideoStreamIndex = 0U;
constexpr size_t kPreviewStreamIndex = 1U;
constexpr int32_t kVideoStreamId = 0;
constexpr int32_t kPreviewStreamId = 1;

// CameraProtocolBase::sendResponse encodes `responseSize + 3` in an 8-digit hex prefix.
constexpr size_t kMaxResponsePayloadBytes = std::numeric_limits<uint32_t>::max() - 3U;

struct FrameRequest {
    size_t video_size = 0;
    size_t preview_size = 0;
    CameraImageProviderCaptureOpts opts = {};
};

bool ParseOptionalFrameSize(const std::string_view params, const std::string_view key,
                            size_t* const out_size, std::string* const out_error) {
    *out_size = 0;
    const std::optional<std::string_view> maybe_str = GetKeyValueStr(params, key);
    if (!maybe_str) {
        return true;
    }
    const std::optional<size_t> parsed = FromChars<size_t>(*maybe_str);
    if (!parsed) {
        *out_error = FormatInvalidParameterError(key, *maybe_str);
        return false;
    }
    *out_size = *parsed;
    return true;
}

bool ParseFrameRequest(const std::string_view params, const size_t expected_video_size,
                       const size_t expected_preview_size, FrameRequest* const out_request,
                       std::string* const out_error) {
    if (!ParseOptionalFrameSize(params, kParamVideoSize, &out_request->video_size, out_error) ||
        !ParseOptionalFrameSize(params, kParamPreviewSize, &out_request->preview_size, out_error)) {
        return false;
    }

    if (out_request->video_size == 0U && out_request->preview_size == 0U) {
        *out_error = "Nothing requested: 'video' and 'preview' sizes are both 0";
        return false;
    }

    if (out_request->video_size != 0U && out_request->video_size != expected_video_size) {
        *out_error = absl::StrCat("Video frame size mismatch: requested ", out_request->video_size,
                                  " bytes, expected ", expected_video_size, " bytes");
        return false;
    }
    if (out_request->preview_size != 0U && out_request->preview_size != expected_preview_size) {
        *out_error =
                absl::StrCat("Preview frame size mismatch: requested ", out_request->preview_size,
                             " bytes, expected ", expected_preview_size, " bytes");
        return false;
    }

    // Validate `time=0|1` when present, but intentionally omit the optional 8-byte host
    // timestamp trailer (matching GasCameraClient): without SensorDevice::time_offset_,
    // host virtual time is in a different clock domain from guest CLOCK_MONOTONIC, and
    // QemuClient::queryFrame cleanly sets `*frame_time = 0` so the guest falls back to
    // `systemTime(SYSTEM_TIME_MONOTONIC)`.
    if (const std::optional<std::string_view> maybe_time_str =
                GetKeyValueStr(params, kParamSendFrameTime)) {
        if (!ParseBoolFlag(*maybe_time_str)) {
            *out_error = FormatInvalidParameterError(kParamSendFrameTime, *maybe_time_str);
            return false;
        }
    }

    if (!ParseCaptureOpts(params, &out_request->opts, out_error)) {
        return false;
    }

    if (out_request->video_size > kMaxResponsePayloadBytes ||
        out_request->preview_size > kMaxResponsePayloadBytes - out_request->video_size) {
        *out_error = absl::StrCat("Requested frame payload (", out_request->video_size, " + ",
                                  out_request->preview_size, " bytes) exceeds max response size (",
                                  kMaxResponsePayloadBytes, " bytes)");
        return false;
    }

    return true;
}

}  // namespace

struct SerialCameraClient::StreamTarget {
    uint8_t* dst_ptr = nullptr;
    size_t dst_size = 0;
    bool* filled = nullptr;
    uint32_t v4l2_format = 0;
};

SerialCameraClient::SerialCameraClient(SocketPtr socket, void* const image_provider,
                                       const CameraImageProviderVtbl* const vtbl)
        : CameraDeviceBase(std::move(socket), image_provider, *vtbl) {}

SerialCameraClient::~SerialCameraClient() {
    Stop();
}

bool SerialCameraClient::processQuery(const std::string_view query, const std::string_view params) {
    if (query == kQueryFrame) {
        Capture(params);
    } else if (query == kQueryConnect) {
        sendResponse(/*okko=*/true, /*response=*/{});
    } else if (query == kQueryStart) {
        Start(params);
    } else if ((query == kQueryStop) || (query == kQueryDisconnect)) {
        Stop();
        sendResponse(/*okko=*/true, /*response=*/{});
    } else if (query.empty()) {
        sendResponse(/*okko=*/false, "Empty query"sv);
    } else {
        sendResponse(/*okko=*/false, FormatUnknownLegacyQueryError(query));
    }
    return true;
}

void SerialCameraClient::Start(const std::string_view params) {
    const std::optional<std::string_view> maybe_dim_str = GetKeyValueStr(params, kParamDim);
    if (!maybe_dim_str) {
        sendResponse(/*okko=*/false, FormatMissingParameterError(kParamDim));
        return;
    }

    const std::optional<std::pair<uint32_t, uint32_t>> maybe_dim = ParseDim(*maybe_dim_str);
    if (!maybe_dim) {
        sendResponse(/*okko=*/false, FormatInvalidParameterError(kParamDim, *maybe_dim_str));
        return;
    }
    const auto [width, height] = *maybe_dim;
    if (width > kMaxStreamDim || height > kMaxStreamDim) {
        sendResponse(/*okko=*/false,
                     absl::StrCat("'dim' is out of bounds: ", width, "x", height, " (max ",
                                  kMaxStreamDim, "x", kMaxStreamDim, ")"));
        return;
    }

    const std::optional<std::string_view> maybe_pix_str = GetKeyValueStr(params, kParamPix);
    if (!maybe_pix_str) {
        sendResponse(/*okko=*/false, FormatMissingParameterError(kParamPix));
        return;
    }

    const std::optional<uint32_t> maybe_pix = FromChars<uint32_t>(*maybe_pix_str);
    if (!maybe_pix) {
        sendResponse(/*okko=*/false, FormatInvalidParameterError(kParamPix, *maybe_pix_str));
        return;
    }
    const uint32_t pix_format = *maybe_pix;

    if (started_) {
        if (width == width_ && height == height_ && pix_format == pixel_format_) {
            sendResponse(/*okko=*/true, /*response=*/{});
            return;
        }
        sendResponse(/*okko=*/false,
                     absl::StrCat("Camera is already started with different capturing parameters "
                                  "(active: ",
                                  width_, "x", height_, " pix=", pixel_format_,
                                  ", requested: ", width, "x", height, " pix=", pix_format,
                                  "); send 'stop' before changing parameters"));
        return;
    }

    LegacyPixelFormatSpec video_spec;
    switch (ResolveLegacyPixelFormat(pix_format, width, height, Yuv420PlanarLayout::kAligned16,
                                     &video_spec)) {
    case PixelFormatResolveStatus::kOk:
        break;
    case PixelFormatResolveStatus::kUnsupportedFormat:
        sendResponse(/*okko=*/false, absl::StrCat("Unsupported 'pix' format: ", pix_format,
                                                  "; supported: RGB4, YU12, YV12, NV12, NV21"));
        return;
    case PixelFormatResolveStatus::kOddYuvDimensions:
        sendResponse(/*okko=*/false,
                     absl::StrCat("YUV 'pix' format ", pix_format, " requires even 'dim', got ",
                                  width, "x", height));
        return;
    case PixelFormatResolveStatus::kOutOfBounds:
        sendResponse(/*okko=*/false, absl::StrCat("'dim' is out of bounds: ", width, "x", height));
        return;
    }

    LegacyPixelFormatSpec preview_spec;
    if (ResolveLegacyPixelFormat(kV4l2PixFmtRgb32, width, height, Yuv420PlanarLayout::kAligned16,
                                 &preview_spec) != PixelFormatResolveStatus::kOk) {
        sendResponse(/*okko=*/false, absl::StrCat("Cannot compute preview frame size for 'dim' ",
                                                  width, "x", height));
        return;
    }

    const std::array<CameraImageProviderStreamConfig, 2> stream_cfgs = {{
        {
            .id = kVideoStreamId,
            .format = static_cast<GOLDFISH_IMAGE_FORMAT>(video_spec.provider_format),
            .size = {.width = static_cast<uint16_t>(width),
                     .height = static_cast<uint16_t>(height)},
        },
        {
            .id = kPreviewStreamId,
            .format = static_cast<GOLDFISH_IMAGE_FORMAT>(preview_spec.provider_format),
            .size = {.width = static_cast<uint16_t>(width),
                     .height = static_cast<uint16_t>(height)},
        },
    }};

    if (!startCapturingImpl(stream_cfgs.data(), stream_cfgs.size())) {
        sendResponse(/*okko=*/false,
                     absl::StrCat("Cannot start the camera: image provider startCapturing "
                                  "failed for ",
                                  width, "x", height));
        return;
    }

    stream_cfgs_ = stream_cfgs;
    video_frame_size_ = video_spec.guest_frame_size;
    preview_frame_size_ = preview_spec.guest_frame_size;
    width_ = width;
    height_ = height;
    pixel_format_ = pix_format;
    started_ = true;
    sendResponse(/*okko=*/true, /*response=*/{});
}

void SerialCameraClient::Capture(const std::string_view params) {
    if (!started_) {
        sendResponse(/*okko=*/false, "Camera is not started"sv);
        return;
    }

    FrameRequest request;
    std::string parse_error;
    if (!ParseFrameRequest(params, video_frame_size_, preview_frame_size_, &request,
                           &parse_error)) {
        sendResponse(/*okko=*/false, parse_error);
        return;
    }

    response_buffer_.resize(request.video_size + request.preview_size);

    std::array<bool, 2> filled = {false, false};
    std::array<StreamTarget, 2> targets = {};
    std::array<CameraImageProviderStreamCaptureInfo, 2> scis = {};
    size_t scis_count = 0;
    size_t write_offset = 0;

    if (request.video_size != 0U) {
        targets[scis_count] = {
            .dst_ptr = response_buffer_.data() + write_offset,
            .dst_size = request.video_size,
            .filled = &filled[scis_count],
            .v4l2_format = pixel_format_,
        };
        scis[scis_count] = {
            .cfg = &stream_cfgs_[kVideoStreamIndex],
            .bufOpaque = &targets[scis_count],
        };
        ++scis_count;
        write_offset += request.video_size;
    }
    if (request.preview_size != 0U) {
        targets[scis_count] = {
            .dst_ptr = response_buffer_.data() + write_offset,
            .dst_size = request.preview_size,
            .filled = &filled[scis_count],
            .v4l2_format = kV4l2PixFmtRgb32,
        };
        scis[scis_count] = {
            .cfg = &stream_cfgs_[kPreviewStreamIndex],
            .bufOpaque = &targets[scis_count],
        };
        ++scis_count;
    }

    if (!captureImpl(request.opts, scis.data(), scis_count)) {
        sendResponse(/*okko=*/false, "Unable to obtain video frame from the camera"sv);
        return;
    }

    for (size_t i = 0; i < scis_count; ++i) {
        if (!filled[i]) {
            VLOG(1) << "SerialCameraClient: image provider returned success without filling "
                       "requested stream index "
                    << i;
            sendResponse(/*okko=*/false, "Unable to obtain video frame from the camera"sv);
            return;
        }
    }

    sendResponse(/*okko=*/true, response_buffer_.data(), response_buffer_.size());
}

int SerialCameraClient::imageSink(const CameraImageProviderStreamCaptureInfo& sci,
                                  const void* const framebuffer_ptr,
                                  const size_t framebuffer_size) {
    if (framebuffer_ptr == nullptr || framebuffer_size == 0U || sci.bufOpaque == nullptr ||
        sci.cfg == nullptr) {
        VLOG(1) << "SerialCameraClient: invalid imageSink arguments";
        return -1;
    }

    const auto& target = *static_cast<const StreamTarget*>(sci.bufOpaque);
    const CameraImageProviderStreamConfig& cfg = *sci.cfg;
    const size_t width = cfg.size.width;
    const size_t height = cfg.size.height;

    switch (target.v4l2_format) {
    case kV4l2PixFmtYvu420:
    case kV4l2PixFmtYuv420: {
        const size_t required_src_bytes = width * height * 3U / 2U;
        if (framebuffer_size < required_src_bytes) {
            VLOG(1) << "SerialCameraClient: short I420 frame (" << framebuffer_size << " < "
                    << required_src_bytes << ") for aligned planar YUV conversion";
            return -1;
        }
        const bool swap_uv = (target.v4l2_format == kV4l2PixFmtYvu420);
        if (!ConvertPackedI420ToAlignedPlanar(static_cast<const uint8_t*>(framebuffer_ptr), width,
                                              height, swap_uv, target.dst_ptr, target.dst_size)) {
            VLOG(1) << "SerialCameraClient: aligned planar YUV conversion failed for " << width
                    << "x" << height;
            return -1;
        }
        *target.filled = true;
        return 0;
    }

    case kV4l2PixFmtNv21: {
        const size_t required_src_bytes = width * height * 3U / 2U;
        if (framebuffer_size < required_src_bytes) {
            VLOG(1) << "SerialCameraClient: short I420 frame (" << framebuffer_size << " < "
                    << required_src_bytes << ") for NV21 conversion";
            return -1;
        }
        if (!ConvertPackedI420ToNv21(static_cast<const uint8_t*>(framebuffer_ptr), width, height,
                                     target.dst_ptr, target.dst_size)) {
            VLOG(1) << "SerialCameraClient: libyuv::I420ToNV21 failed for " << width << "x"
                    << height;
            return -1;
        }
        *target.filled = true;
        return 0;
    }

    case kV4l2PixFmtRgb32:
    case kV4l2PixFmtNv12:
        if (framebuffer_size < target.dst_size) {
            VLOG(1) << "SerialCameraClient: short frame (" << framebuffer_size << " < "
                    << target.dst_size << ")";
            return -1;
        }
        std::memcpy(target.dst_ptr, framebuffer_ptr, target.dst_size);
        *target.filled = true;
        return 0;

    default:
        VLOG(1) << "SerialCameraClient: unexpected pixel format " << target.v4l2_format;
        return -1;
    }
}

void SerialCameraClient::Stop() {
    if (!started_) {
        return;
    }

    stopCapturingImpl();
    response_buffer_.clear();
    response_buffer_.shrink_to_fit();
    stream_cfgs_ = {};
    video_frame_size_ = 0;
    preview_frame_size_ = 0;
    width_ = 0;
    height_ = 0;
    pixel_format_ = 0;
    started_ = false;
}

}  // namespace goldfish::devices::camera
