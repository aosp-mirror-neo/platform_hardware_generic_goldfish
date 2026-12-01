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

#include "goldfish/devices/camera/legacy_camera_utils.h"

#include <cctype>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "absl/strings/escaping.h"
#include "absl/strings/numbers.h"
#include "absl/strings/str_cat.h"

#include "goldfish/parsing/from_chars.h"
#include "goldfish/parsing/get_key_value_str.h"
#include "libyuv/convert_from.h"

namespace goldfish::devices::camera {
namespace {

using namespace std::literals;

using imaging::ImageFormat;
using parsing::FromChars;
using parsing::GetKeyValueStr;

constexpr std::string_view kParamWhiteBalance = "whiteb"sv;
constexpr std::string_view kParamExpComp = "expcomp"sv;
constexpr size_t kMaxErrorQueryPrefix = 64U;

void CopyPlaneAligned(uint8_t* const dst_plane, const size_t dst_stride,
                      const uint8_t* const src_plane, const size_t src_width, const size_t rows) {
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
}

uint64_t ComputeAlignedPlanar420Size(const uint64_t width, const uint64_t height) {
    const uint64_t y_stride = AlignUp16(static_cast<size_t>(width));
    const uint64_t uv_stride = AlignUp16(static_cast<size_t>(y_stride / 2ULL));
    return y_stride * height + 2ULL * uv_stride * (height / 2ULL);
}

}  // namespace

PixelFormatResolveStatus ResolveLegacyPixelFormat(const uint32_t v4l2_format, const uint32_t width,
                                                  const uint32_t height,
                                                  const Yuv420PlanarLayout yuv420_layout,
                                                  LegacyPixelFormatSpec* const out_spec) {
    if (out_spec == nullptr || width == 0U || width > kLegacyCameraMaxStreamDim || height == 0U ||
        height > kLegacyCameraMaxStreamDim) {
        return PixelFormatResolveStatus::kOutOfBounds;
    }

    const uint64_t w = width;
    const uint64_t h = height;
    const bool is_even = ((width | height) & 1U) == 0U;

    switch (v4l2_format) {
    case kV4l2PixFmtRgb32: {
        const uint64_t bytes = w * h * 4ULL;
        if (bytes > std::numeric_limits<size_t>::max()) {
            return PixelFormatResolveStatus::kOutOfBounds;
        }
        out_spec->provider_format = ImageFormat::kRgba8888;
        out_spec->guest_frame_size = static_cast<size_t>(bytes);
        return PixelFormatResolveStatus::kOk;
    }

    case kV4l2PixFmtYuv420: {
        if (!is_even) {
            return PixelFormatResolveStatus::kOddYuvDimensions;
        }
        const uint64_t bytes = (yuv420_layout == Yuv420PlanarLayout::kAligned16)
                                       ? ComputeAlignedPlanar420Size(w, h)
                                       : ((w * h * 3ULL) / 2ULL);
        if (bytes > std::numeric_limits<size_t>::max()) {
            return PixelFormatResolveStatus::kOutOfBounds;
        }
        out_spec->provider_format = ImageFormat::kYuV4203P;
        out_spec->guest_frame_size = static_cast<size_t>(bytes);
        return PixelFormatResolveStatus::kOk;
    }

    case kV4l2PixFmtYvu420: {
        // Android ImageFormat.YV12 always requires 16-byte row alignment on Y and chroma planes.
        if (!is_even) {
            return PixelFormatResolveStatus::kOddYuvDimensions;
        }
        const uint64_t bytes = ComputeAlignedPlanar420Size(w, h);
        if (bytes > std::numeric_limits<size_t>::max()) {
            return PixelFormatResolveStatus::kOutOfBounds;
        }
        out_spec->provider_format = ImageFormat::kYuV4203P;
        out_spec->guest_frame_size = static_cast<size_t>(bytes);
        return PixelFormatResolveStatus::kOk;
    }

    case kV4l2PixFmtNv12: {
        if (!is_even) {
            return PixelFormatResolveStatus::kOddYuvDimensions;
        }
        const uint64_t bytes = (w * h * 3ULL) / 2ULL;
        if (bytes > std::numeric_limits<size_t>::max()) {
            return PixelFormatResolveStatus::kOutOfBounds;
        }
        out_spec->provider_format = ImageFormat::kYuV420NV12;
        out_spec->guest_frame_size = static_cast<size_t>(bytes);
        return PixelFormatResolveStatus::kOk;
    }

    case kV4l2PixFmtNv21: {
        if (!is_even) {
            return PixelFormatResolveStatus::kOddYuvDimensions;
        }
        const uint64_t bytes = (w * h * 3ULL) / 2ULL;
        if (bytes > std::numeric_limits<size_t>::max()) {
            return PixelFormatResolveStatus::kOutOfBounds;
        }
        out_spec->provider_format = ImageFormat::kYuV4203P;
        out_spec->guest_frame_size = static_cast<size_t>(bytes);
        return PixelFormatResolveStatus::kOk;
    }

    default:
        return PixelFormatResolveStatus::kUnsupportedFormat;
    }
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

    const std::optional<uint32_t> maybe_height = FromChars<uint32_t>(str.substr(xpos + 1U));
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

    const size_t comma2 = str.find(',', comma1 + 1U);
    if (comma2 == std::string_view::npos) {
        return std::nullopt;
    }

    const std::optional<float> green =
            ParsePositiveFloat(str.substr(comma1 + 1U, comma2 - comma1 - 1U));
    if (!green) {
        return std::nullopt;
    }

    const std::optional<float> blue = ParsePositiveFloat(str.substr(comma2 + 1U));
    if (!blue) {
        return std::nullopt;
    }

    return CameraImageProviderWhiteBalance{
        .red = *red,
        .green = *green,
        .blue = *blue,
    };
}

std::optional<bool> ParseBoolFlag(const std::string_view str) {
    if (str == "0"sv) {
        return false;
    }
    if (str == "1"sv) {
        return true;
    }
    return std::nullopt;
}

bool ParseCaptureOpts(const std::string_view params, CameraImageProviderCaptureOpts* const out_opts,
                      std::string* const out_error) {
    if (out_opts == nullptr || out_error == nullptr) {
        return false;
    }

    CameraImageProviderWhiteBalance white_balance = kDefaultCameraWhiteBalance;
    if (const std::optional<std::string_view> maybe_wb_str =
                GetKeyValueStr(params, kParamWhiteBalance)) {
        const std::optional<CameraImageProviderWhiteBalance> parsed_wb =
                ParseWhiteBalance(*maybe_wb_str);
        if (!parsed_wb) {
            *out_error = FormatInvalidParameterError(kParamWhiteBalance, *maybe_wb_str);
            return false;
        }
        white_balance = *parsed_wb;
    }

    float exp_comp = 1.0F;
    if (const std::optional<std::string_view> maybe_exp_str =
                GetKeyValueStr(params, kParamExpComp)) {
        const std::optional<float> parsed_exp = ParsePositiveFloat(*maybe_exp_str);
        if (!parsed_exp) {
            *out_error = FormatInvalidParameterError(kParamExpComp, *maybe_exp_str);
            return false;
        }
        exp_comp = *parsed_exp;
    }

    out_opts->whiteBalance = white_balance;
    out_opts->expComp = exp_comp;
    return true;
}

std::string FormatMissingParameterError(const std::string_view name) {
    return absl::StrCat("Missing required parameter: '", name, "'");
}

std::string FormatInvalidParameterError(const std::string_view name, const std::string_view value) {
    return absl::StrCat("Invalid '", name, "' parameter: '", value, "'");
}

std::string FormatUnknownLegacyQueryError(const std::string_view query) {
    const std::string_view prefix = query.substr(0, kMaxErrorQueryPrefix);
    const std::string_view suffix = query.size() > kMaxErrorQueryPrefix ? "..."sv : ""sv;
    return absl::StrCat("Unknown query '", absl::CEscape(prefix), suffix,
                        "'; valid commands: connect, disconnect, start, stop, frame");
}

bool ConvertPackedI420ToAlignedPlanar(const uint8_t* const src, const size_t width,
                                      const size_t height, const bool swap_uv, uint8_t* const dst,
                                      const size_t dst_size) {
    if (src == nullptr || dst == nullptr || width == 0U || height == 0U ||
        width > kLegacyCameraMaxStreamDim || height > kLegacyCameraMaxStreamDim ||
        ((width | height) & 1U) != 0U) {
        return false;
    }

    const size_t y_stride = AlignUp16(width);
    const size_t uv_width = width / 2U;
    const size_t uv_height = height / 2U;
    const size_t uv_stride = AlignUp16(y_stride / 2U);

    const size_t y_dst_plane_size = y_stride * height;
    const size_t uv_dst_plane_size = uv_stride * uv_height;
    if (dst_size != y_dst_plane_size + 2U * uv_dst_plane_size) {
        return false;
    }

    const uint8_t* const src_y = src;
    const uint8_t* const src_u = src_y + width * height;
    const uint8_t* const src_v = src_u + uv_width * uv_height;

    uint8_t* const dst_y = dst;
    uint8_t* const dst_chroma_first = dst_y + y_dst_plane_size;
    uint8_t* const dst_chroma_second = dst_chroma_first + uv_dst_plane_size;

    CopyPlaneAligned(dst_y, y_stride, src_y, width, height);
    if (swap_uv) {
        CopyPlaneAligned(dst_chroma_first, uv_stride, src_v, uv_width, uv_height);
        CopyPlaneAligned(dst_chroma_second, uv_stride, src_u, uv_width, uv_height);
    } else {
        CopyPlaneAligned(dst_chroma_first, uv_stride, src_u, uv_width, uv_height);
        CopyPlaneAligned(dst_chroma_second, uv_stride, src_v, uv_width, uv_height);
    }
    return true;
}

bool ConvertPackedI420ToNv21(const uint8_t* const src, const size_t width, const size_t height,
                             uint8_t* const dst, const size_t dst_size) {
    if (src == nullptr || dst == nullptr || width == 0U || height == 0U ||
        width > kLegacyCameraMaxStreamDim || height > kLegacyCameraMaxStreamDim ||
        ((width | height) & 1U) != 0U) {
        return false;
    }

    const size_t y_size = width * height;
    const size_t uv_width = width / 2U;
    const size_t chroma_samples = uv_width * (height / 2U);
    if (dst_size != y_size + 2U * chroma_samples) {
        return false;
    }

    const uint8_t* const src_y = src;
    const uint8_t* const src_u = src_y + y_size;
    const uint8_t* const src_v = src_u + chroma_samples;

    uint8_t* const dst_y = dst;
    uint8_t* const dst_vu = dst_y + y_size;

    const int w = static_cast<int>(width);
    const int h = static_cast<int>(height);
    const int uv_stride = static_cast<int>(uv_width);
    return libyuv::I420ToNV21(src_y, w, src_u, uv_stride, src_v, uv_stride, dst_y, w, dst_vu, w, w,
                              h) == 0;
}

}  // namespace goldfish::devices::camera
