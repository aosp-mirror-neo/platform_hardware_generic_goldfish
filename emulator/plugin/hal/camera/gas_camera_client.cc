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

#include "goldfish/devices/camera/gas_camera_client.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/log/check.h"
#include "absl/log/log.h"
#include "absl/strings/str_cat.h"

#include "goldfish/devices/camera/legacy_camera_utils.h"
#include "goldfish/imaging/image_ref.h"
#include "goldfish/parsing/from_chars.h"
#include "goldfish/parsing/get_key_value_str.h"

namespace goldfish::devices::camera {
namespace {

using namespace std::literals;

using imaging::ImageFormat;
using imaging::ImageRef;
using imaging::Rect;
using parsing::FromChars;
using parsing::GetKeyValueStr;

constexpr std::string_view kQueryConnect = "connect"sv;
constexpr std::string_view kQueryStart = "start"sv;
constexpr std::string_view kQueryFrame = "frame"sv;
constexpr std::string_view kQueryStop = "stop"sv;
constexpr std::string_view kQueryDisconnect = "disconnect"sv;

constexpr std::string_view kParamDim = "dim"sv;
constexpr std::string_view kParamPix = "pix"sv;
constexpr std::string_view kParamOffset = "offset"sv;

constexpr size_t kMaxCachedStreamConfigs = 128U;

}  // namespace

struct GasCameraClient::FrameCaptureContext {
    std::string_view offset_str;
    uint32_t v4l2_format = 0;
    size_t guest_frame_size = 0;
};

GasCameraClient::GasCameraClient(SocketPtr socket, void* const image_provider,
                                 const CameraImageProviderVtbl* const vtbl,
                                 GrallocDetailsPtr gralloc_details,
                                 std::vector<CameraImageProviderRect> supported_frame_sizes)
        : CameraDeviceBase(std::move(socket), image_provider, *vtbl)
        , gralloc_details_(std::move(gralloc_details))
        , supported_frame_sizes_(std::move(supported_frame_sizes)) {
    DCHECK(gralloc_details_);
}

GasCameraClient::~GasCameraClient() {
    Stop();
}

bool GasCameraClient::processQuery(const std::string_view query, const std::string_view params) {
    if (query == kQueryFrame) {
        Capture(params);
    } else if (query == kQueryConnect) {
        sendResponse(/*okko=*/true, /*response=*/{});
    } else if (query == kQueryStart) {
        Start();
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

void GasCameraClient::Start() {
    if (started_) {
        sendResponse(/*okko=*/true, /*response=*/{});
        return;
    }

    // Bootstrap the provider using only the first valid supported frame size
    // (typically 640x480 preview) rather than all supported sizes, because
    // VirtualsceneImageProvider renders at the largest configured stream area.
    // Pre-registering 1280x960 up front would render 4x as many pixels and
    // run CPU scaling on every 640x480 preview frame. Additional resolutions
    // are added lazily in EnsureStreamConfig().
    std::optional<CameraImageProviderRect> bootstrap_size;
    for (const CameraImageProviderRect rect : supported_frame_sizes_) {
        if (rect.width > 0U && rect.height > 0U && rect.width <= kMaxStreamDim &&
            rect.height <= kMaxStreamDim) {
            bootstrap_size = rect;
            break;
        }
    }
    if (!bootstrap_size) {
        sendResponse(
                /*okko=*/false,
                absl::StrCat("Cannot start the camera: no supported frame size within 1..",
                             kMaxStreamDim, " (", supported_frame_sizes_.size(), " configured)"));
        return;
    }

    std::vector<CameraImageProviderStreamConfig> initial_cfgs;
    int32_t next_id = 0;
    initial_cfgs.push_back({
        .id = next_id++,
        .format = static_cast<GOLDFISH_IMAGE_FORMAT>(ImageFormat::kRgba8888),
        .size = *bootstrap_size,
    });
    if (((bootstrap_size->width | bootstrap_size->height) & 1U) == 0U) {
        initial_cfgs.push_back({
            .id = next_id++,
            .format = static_cast<GOLDFISH_IMAGE_FORMAT>(ImageFormat::kYuV4203P),
            .size = *bootstrap_size,
        });
        initial_cfgs.push_back({
            .id = next_id++,
            .format = static_cast<GOLDFISH_IMAGE_FORMAT>(ImageFormat::kYuV420NV12),
            .size = *bootstrap_size,
        });
    }

    if (!startCapturingImpl(initial_cfgs.data(), initial_cfgs.size())) {
        sendResponse(/*okko=*/false,
                     absl::StrCat("Cannot start the camera: image provider startCapturing "
                                  "failed for ",
                                  bootstrap_size->width, "x", bootstrap_size->height));
        return;
    }

    stream_cfgs_ = std::move(initial_cfgs);
    next_stream_id_ = next_id;
    using_bootstrap_config_ = true;
    started_ = true;
    sendResponse(/*okko=*/true, /*response=*/{});
}

const CameraImageProviderStreamConfig* GasCameraClient::EnsureStreamConfig(
        const uint16_t width, const uint16_t height, const ImageFormat format) {
    const auto matches = [width, height, format](const CameraImageProviderStreamConfig& cfg) {
        return cfg.size.width == width && cfg.size.height == height &&
               static_cast<ImageFormat>(cfg.format) == format;
    };

    const auto it = std::find_if(stream_cfgs_.begin(), stream_cfgs_.end(), matches);
    if (it != stream_cfgs_.end()) {
        using_bootstrap_config_ = false;
        return &*it;
    }

    std::vector<CameraImageProviderStreamConfig> next_cfgs;
    int32_t next_id = 0;
    // If no frame has matched the bootstrap config yet, or if the stream cache
    // hit its cap, start fresh with just the requested resolution so unused
    // larger streams do not permanently inflate the render target size.
    if (using_bootstrap_config_ || stream_cfgs_.size() >= kMaxCachedStreamConfigs) {
        next_cfgs.reserve(1);
        next_id = 0;
    } else {
        next_cfgs = stream_cfgs_;
        next_id = next_stream_id_;
    }

    next_cfgs.push_back({
        .id = next_id++,
        .format = static_cast<GOLDFISH_IMAGE_FORMAT>(format),
        .size = {.width = width, .height = height},
    });

    if (!startCapturingImpl(next_cfgs.data(), next_cfgs.size())) {
        return nullptr;
    }

    stream_cfgs_ = std::move(next_cfgs);
    next_stream_id_ = next_id;
    using_bootstrap_config_ = false;
    return &stream_cfgs_.back();
}

void GasCameraClient::Capture(const std::string_view params) {
    if (!started_) {
        sendResponse(/*okko=*/false, "Camera is not started"sv);
        return;
    }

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
        sendResponse(/*okko=*/false, absl::StrCat("'dim' is out of bounds: ", width, "x", height));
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

    // Legacy goldfish gralloc (allocator.cpp) and gfxstream (GfxstreamFormat::YV21)
    // both use packed 1-byte-aligned Y, U, V planes for HAL_PIXEL_FORMAT_YCbCr_420_888.
    LegacyPixelFormatSpec format_spec;
    if (ResolveLegacyPixelFormat(pix_format, width, height, Yuv420PlanarLayout::kPacked,
                                 &format_spec) != PixelFormatResolveStatus::kOk) {
        sendResponse(/*okko=*/false, absl::StrCat("Invalid 'pix' (", pix_format, ") or 'dim' (",
                                                  width, "x", height, ") parameter"));
        return;
    }

    const std::optional<std::string_view> maybe_offset_str = GetKeyValueStr(params, kParamOffset);
    if (!maybe_offset_str) {
        sendResponse(/*okko=*/false, FormatMissingParameterError(kParamOffset));
        return;
    }

    const std::string_view offset_str = *maybe_offset_str;

    if (!gralloc_details_->IsRangeValid(offset_str, format_spec.guest_frame_size)) {
        sendResponse(/*okko=*/false, FormatInvalidParameterError(kParamOffset, offset_str));
        return;
    }

    CameraImageProviderCaptureOpts opts = {};
    std::string parse_error;
    if (!ParseCaptureOpts(params, &opts, &parse_error)) {
        sendResponse(/*okko=*/false, parse_error);
        return;
    }

    const CameraImageProviderStreamConfig* const stream_cfg =
            EnsureStreamConfig(static_cast<uint16_t>(width), static_cast<uint16_t>(height),
                               format_spec.provider_format);
    if (stream_cfg == nullptr) {
        sendResponse(/*okko=*/false, "Cannot configure camera stream"sv);
        return;
    }

    const FrameCaptureContext ctx = {
        .offset_str = offset_str,
        .v4l2_format = pix_format,
        .guest_frame_size = format_spec.guest_frame_size,
    };

    const CameraImageProviderStreamCaptureInfo sci = {
        .cfg = stream_cfg,
        .bufOpaque = &ctx,
    };

    if (!captureImpl(opts, &sci, /*scisSize=*/1)) {
        sendResponse(/*okko=*/false, "Unable to obtain video frame from the camera"sv);
        return;
    }

    sendResponse(/*okko=*/true, /*response=*/{});
}

int GasCameraClient::imageSink(const CameraImageProviderStreamCaptureInfo& sci,
                               const void* const framebuffer_ptr, const size_t framebuffer_size) {
    DCHECK(framebuffer_ptr);
    DCHECK(framebuffer_size > 0);
    DCHECK(sci.bufOpaque);
    DCHECK(sci.cfg);

    const FrameCaptureContext& ctx = *static_cast<const FrameCaptureContext*>(sci.bufOpaque);
    const CameraImageProviderStreamConfig& cfg = *sci.cfg;
    const size_t width = cfg.size.width;
    const size_t height = cfg.size.height;
    const Rect<uint32_t> size_rect(cfg.size.width, cfg.size.height);

    const void* out_ptr = framebuffer_ptr;
    size_t out_size = ctx.guest_frame_size;

    switch (ctx.v4l2_format) {
    case kV4l2PixFmtYvu420: {
        const size_t required_src_bytes = width * height * 3U / 2U;
        if (framebuffer_size < required_src_bytes) {
            VLOG(1) << "GasCameraClient: short I420 frame (" << framebuffer_size << " < "
                    << required_src_bytes << ") for YV12 conversion";
            return -1;
        }
        conversion_buffer_.resize(ctx.guest_frame_size);
        if (!ConvertPackedI420ToAlignedPlanar(static_cast<const uint8_t*>(framebuffer_ptr), width,
                                              height, /*swap_uv=*/true, conversion_buffer_.data(),
                                              conversion_buffer_.size())) {
            VLOG(1) << "GasCameraClient: YV12 conversion failed for " << width << "x" << height;
            return -1;
        }
        out_ptr = conversion_buffer_.data();
        out_size = conversion_buffer_.size();
        break;
    }

    case kV4l2PixFmtNv21: {
        const size_t required_src_bytes = width * height * 3U / 2U;
        if (framebuffer_size < required_src_bytes) {
            VLOG(1) << "GasCameraClient: short I420 frame (" << framebuffer_size << " < "
                    << required_src_bytes << ") for NV21 conversion";
            return -1;
        }
        conversion_buffer_.resize(ctx.guest_frame_size);
        if (!ConvertPackedI420ToNv21(static_cast<const uint8_t*>(framebuffer_ptr), width, height,
                                     conversion_buffer_.data(), conversion_buffer_.size())) {
            VLOG(1) << "GasCameraClient: libyuv::I420ToNV21 failed for " << width << "x" << height;
            return -1;
        }
        out_ptr = conversion_buffer_.data();
        out_size = conversion_buffer_.size();
        break;
    }

    case kV4l2PixFmtRgb32:
    case kV4l2PixFmtYuv420:
    case kV4l2PixFmtNv12:
        if (framebuffer_size < ctx.guest_frame_size) {
            VLOG(1) << "GasCameraClient: short frame (" << framebuffer_size << " < "
                    << ctx.guest_frame_size << ")";
            return -1;
        }
        break;

    default:
        VLOG(1) << "GasCameraClient: unexpected pixel format " << ctx.v4l2_format;
        return -1;
    }

    return gralloc_details_->Transfer(ctx.offset_str, ImageRef(static_cast<ImageFormat>(cfg.format),
                                                               size_rect, out_ptr, out_size));
}

void GasCameraClient::Stop() {
    if (!started_) {
        return;
    }

    stopCapturingImpl();
    stream_cfgs_.clear();
    conversion_buffer_.clear();
    conversion_buffer_.shrink_to_fit();
    next_stream_id_ = 0;
    using_bootstrap_config_ = false;
    started_ = false;
}

}  // namespace goldfish::devices::camera
