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
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/log/check.h"
#include "absl/log/log.h"
#include "absl/strings/escaping.h"
#include "absl/strings/numbers.h"
#include "absl/strings/str_cat.h"

#include "goldfish/imaging/image_ref.h"
#include "goldfish/parsing/from_chars.h"
#include "goldfish/parsing/get_key_value_str.h"
#include "libyuv/convert_from.h"

namespace goldfish::devices::camera {
using namespace std::literals;

using imaging::ImageFormat;
using imaging::ImageRef;
using imaging::Rect;
using parsing::FromChars;
using parsing::GetKeyValueStr;

namespace {

constexpr std::string_view kQueryConnect = "connect"sv;
constexpr std::string_view kQueryStart = "start"sv;
constexpr std::string_view kQueryFrame = "frame"sv;
constexpr std::string_view kQueryStop = "stop"sv;
constexpr std::string_view kQueryDisconnect = "disconnect"sv;

constexpr std::string_view kParamDim = "dim"sv;
constexpr std::string_view kParamPix = "pix"sv;
constexpr std::string_view kParamOffset = "offset"sv;
constexpr std::string_view kParamWhiteBalance = "whiteb"sv;
constexpr std::string_view kParamExpComp = "expcomp"sv;

constexpr size_t kMaxCachedStreamConfigs = 128;
constexpr size_t kMaxErrorQueryPrefix = 64;

constexpr CameraImageProviderWhiteBalance kDefaultWhiteBalance = {
    .red = 1.0F,
    .green = 1.0F,
    .blue = 1.0F,
};

constexpr size_t AlignUp16(const size_t value) {
    return (value + 15U) & ~size_t{15U};
}

std::optional<float> ParsePositiveFloat(const std::string_view str) {
    if (str.empty() || std::isspace(static_cast<unsigned char>(str.front())) != 0 ||
        std::isspace(static_cast<unsigned char>(str.back())) != 0) {
        return std::nullopt;
    }

    float value = 0.0F;
    if (!absl::SimpleAtof(str, &value)) {
        return std::nullopt;
    }
    if (!std::isfinite(value) || value <= 0.0F) {
        return std::nullopt;
    }
    return value;
}

std::optional<std::pair<uint32_t, uint32_t>> ParseDim(const std::string_view str) {
    const size_t xpos = str.find('x');
    if (xpos == std::string_view::npos) {
        return std::nullopt;
    }

    const std::optional<uint32_t> maybe_width = FromChars<uint32_t>(str.substr(0, xpos));
    if (!maybe_width || *maybe_width == 0U) {
        return std::nullopt;
    }

    const std::optional<uint32_t> maybe_height = FromChars<uint32_t>(str.substr(xpos + 1));
    if (!maybe_height || *maybe_height == 0U) {
        return std::nullopt;
    }

    return std::make_pair(*maybe_width, *maybe_height);
}

std::optional<CameraImageProviderWhiteBalance> ParseWhiteBalance(const std::string_view str) {
    const size_t comma1 = str.find(',');
    if (comma1 == std::string_view::npos) {
        return std::nullopt;
    }

    const std::optional<float> red = ParsePositiveFloat(str.substr(0, comma1));
    if (!red) {
        return std::nullopt;
    }

    const size_t comma2 = str.find(',', comma1 + 1);
    if (comma2 == std::string_view::npos) {
        return std::nullopt;
    }

    const std::optional<float> green =
            ParsePositiveFloat(str.substr(comma1 + 1, comma2 - comma1 - 1));
    if (!green) {
        return std::nullopt;
    }

    const std::optional<float> blue = ParsePositiveFloat(str.substr(comma2 + 1));
    if (!blue) {
        return std::nullopt;
    }

    return CameraImageProviderWhiteBalance{
        .red = *red,
        .green = *green,
        .blue = *blue,
    };
}

// Converts packed I420 (Y, U, V) into 16-byte row-aligned YV12 (Y, V, U)
// matching Android's ImageFormat.YV12 and goldfish gralloc's alignment rules.
void ConvertPackedI420ToAlignedYv12(const uint8_t* const src, const size_t width,
                                    const size_t height, std::vector<uint8_t>* const dst) {
    const size_t y_stride = AlignUp16(width);
    const size_t uv_width = width / 2;
    const size_t uv_height = height / 2;
    const size_t uv_stride = AlignUp16(y_stride / 2);

    const size_t y_dst_plane_size = y_stride * height;
    const size_t uv_dst_plane_size = uv_stride * uv_height;
    dst->resize(y_dst_plane_size + 2U * uv_dst_plane_size);

    const uint8_t* const src_y = src;
    const uint8_t* const src_u = src_y + width * height;
    const uint8_t* const src_v = src_u + uv_width * uv_height;

    uint8_t* const dst_y = dst->data();
    uint8_t* const dst_v = dst_y + y_dst_plane_size;
    uint8_t* const dst_u = dst_v + uv_dst_plane_size;

    auto copy_plane = [](uint8_t* dst_plane, const size_t dst_stride, const uint8_t* src_plane,
                         const size_t src_width, const size_t rows) {
        if (dst_stride == src_width) {
            std::memcpy(dst_plane, src_plane, src_width * rows);
            return;
        }
        const size_t pad = dst_stride - src_width;
        for (size_t row = 0; row < rows; ++row) {
            uint8_t* const dst_row = dst_plane + row * dst_stride;
            std::memcpy(dst_row, src_plane + row * src_width, src_width);
            std::memset(dst_row + src_width, 0, pad);
        }
    };

    copy_plane(dst_y, y_stride, src_y, width, height);
    copy_plane(dst_v, uv_stride, src_v, uv_width, uv_height);
    copy_plane(dst_u, uv_stride, src_u, uv_width, uv_height);
}

// Converts packed I420 (Y, U, V) into packed NV21 (Y, interleaved VU).
bool ConvertPackedI420ToNv21(const uint8_t* const src, const size_t width, const size_t height,
                             std::vector<uint8_t>* const dst) {
    const size_t y_size = width * height;
    const size_t uv_width = width / 2U;
    const size_t chroma_samples = uv_width * (height / 2U);
    dst->resize(y_size + 2U * chroma_samples);

    const uint8_t* const src_y = src;
    const uint8_t* const src_u = src_y + y_size;
    const uint8_t* const src_v = src_u + chroma_samples;

    uint8_t* const dst_y = dst->data();
    uint8_t* const dst_vu = dst_y + y_size;

    const int w = static_cast<int>(width);
    const int h = static_cast<int>(height);
    const int uv_stride = static_cast<int>(uv_width);
    return libyuv::I420ToNV21(src_y, w, src_u, uv_stride, src_v, uv_stride, dst_y, w, dst_vu, w, w,
                              h) == 0;
}

std::string FormatMissingParameterError(const std::string_view name) {
    return absl::StrCat("Missing required parameter: '", name, "'");
}

std::string FormatInvalidParameterError(const std::string_view name, const std::string_view value) {
    return absl::StrCat("Invalid '", name, "' parameter: '", value, "'");
}

}  // namespace

struct GasCameraClient::PixelFormatSpec {
    ImageFormat provider_format = ImageFormat::kNone;
    size_t guest_frame_size = 0;
};

struct GasCameraClient::FrameCaptureContext {
    std::string_view offset_str;
    uint32_t v4l2_format = 0;
    size_t guest_frame_size = 0;
};

GasCameraClient::GasCameraClient(SocketPtr socket, void* image_provider,
                                 const CameraImageProviderVtbl* vtbl,
                                 GrallocDetailsPtr gralloc_details,
                                 std::vector<CameraImageProviderRect> supported_frame_sizes)
        : CameraDeviceBase(std::move(socket), image_provider, *vtbl, std::move(gralloc_details))
        , supported_frame_sizes_(std::move(supported_frame_sizes)) {}

GasCameraClient::~GasCameraClient() {
    Stop();
}

bool GasCameraClient::ResolvePixelFormat(const uint32_t v4l2_format, const uint32_t width,
                                         const uint32_t height, PixelFormatSpec* const out_spec) {
    if (width == 0U || width > kMaxStreamDim || height == 0U || height > kMaxStreamDim) {
        return false;
    }

    const uint64_t w = width;
    const uint64_t h = height;
    const bool is_even = ((width | height) & 1U) == 0U;

    switch (v4l2_format) {
    case kV4l2PixFmtRgb32: {
        const uint64_t bytes = w * h * 4ULL;
        if (bytes > std::numeric_limits<size_t>::max()) {
            return false;
        }
        out_spec->provider_format = ImageFormat::kRgba8888;
        out_spec->guest_frame_size = static_cast<size_t>(bytes);
        return true;
    }

    case kV4l2PixFmtYuv420: {
        // Legacy goldfish gralloc (allocator.cpp) and gfxstream (GfxstreamFormat::YV21)
        // both use packed 1-byte-aligned Y, U, V planes for HAL_PIXEL_FORMAT_YCbCr_420_888.
        if (!is_even) {
            return false;
        }
        const uint64_t bytes = (w * h * 3ULL) / 2ULL;
        if (bytes > std::numeric_limits<size_t>::max()) {
            return false;
        }
        out_spec->provider_format = ImageFormat::kYuV4203P;
        out_spec->guest_frame_size = static_cast<size_t>(bytes);
        return true;
    }

    case kV4l2PixFmtYvu420: {
        // Android ImageFormat.YV12 requires 16-byte row alignment on Y and chroma planes.
        if (!is_even) {
            return false;
        }
        const uint64_t y_stride = AlignUp16(static_cast<size_t>(w));
        const uint64_t uv_stride = AlignUp16(static_cast<size_t>(y_stride / 2ULL));
        const uint64_t bytes = y_stride * h + 2ULL * uv_stride * (h / 2ULL);
        if (bytes > std::numeric_limits<size_t>::max()) {
            return false;
        }
        out_spec->provider_format = ImageFormat::kYuV4203P;
        out_spec->guest_frame_size = static_cast<size_t>(bytes);
        return true;
    }

    case kV4l2PixFmtNv12: {
        if (!is_even) {
            return false;
        }
        const uint64_t bytes = (w * h * 3ULL) / 2ULL;
        if (bytes > std::numeric_limits<size_t>::max()) {
            return false;
        }
        out_spec->provider_format = ImageFormat::kYuV420NV12;
        out_spec->guest_frame_size = static_cast<size_t>(bytes);
        return true;
    }

    case kV4l2PixFmtNv21: {
        if (!is_even) {
            return false;
        }
        const uint64_t bytes = (w * h * 3ULL) / 2ULL;
        if (bytes > std::numeric_limits<size_t>::max()) {
            return false;
        }
        out_spec->provider_format = ImageFormat::kYuV4203P;
        out_spec->guest_frame_size = static_cast<size_t>(bytes);
        return true;
    }

    default:
        return false;
    }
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
        const std::string_view prefix = query.substr(0, kMaxErrorQueryPrefix);
        const std::string_view suffix = query.size() > kMaxErrorQueryPrefix ? "..."sv : ""sv;
        sendResponse(/*okko=*/false,
                     absl::StrCat("Unknown query '", absl::CEscape(prefix), suffix,
                                  "'; valid commands: connect, disconnect, start, stop, frame"));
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

    PixelFormatSpec format_spec;
    if (!ResolvePixelFormat(pix_format, width, height, &format_spec)) {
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

    if (!isRangeValid(offset_str, format_spec.guest_frame_size)) {
        sendResponse(/*okko=*/false, FormatInvalidParameterError(kParamOffset, offset_str));
        return;
    }

    CameraImageProviderWhiteBalance white_balance = kDefaultWhiteBalance;
    if (const std::optional<std::string_view> maybe_wb_str =
                GetKeyValueStr(params, kParamWhiteBalance)) {
        const std::optional<CameraImageProviderWhiteBalance> parsed_wb =
                ParseWhiteBalance(*maybe_wb_str);
        if (!parsed_wb) {
            sendResponse(/*okko=*/false,
                         FormatInvalidParameterError(kParamWhiteBalance, *maybe_wb_str));
            return;
        }
        white_balance = *parsed_wb;
    }

    float exp_comp = 1.0F;
    if (const std::optional<std::string_view> maybe_exp_str =
                GetKeyValueStr(params, kParamExpComp)) {
        const std::optional<float> parsed_exp = ParsePositiveFloat(*maybe_exp_str);
        if (!parsed_exp) {
            sendResponse(/*okko=*/false,
                         FormatInvalidParameterError(kParamExpComp, *maybe_exp_str));
            return;
        }
        exp_comp = *parsed_exp;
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
    const CameraImageProviderCaptureOpts opts = {
        .whiteBalance = white_balance,
        .expComp = exp_comp,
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
        ConvertPackedI420ToAlignedYv12(static_cast<const uint8_t*>(framebuffer_ptr), width, height,
                                       &conversion_buffer_);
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
        if (!ConvertPackedI420ToNv21(static_cast<const uint8_t*>(framebuffer_ptr), width, height,
                                     &conversion_buffer_)) {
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

    return transferImage(ctx.offset_str, ImageRef(static_cast<ImageFormat>(cfg.format), size_rect,
                                                  out_ptr, out_size));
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
