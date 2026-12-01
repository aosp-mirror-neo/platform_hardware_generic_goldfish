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
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "android/camera/camera_image_provider_api.h"
#include "image_format.h"

namespace goldfish::devices::camera {

/**
 * @brief Packs four ASCII characters into a little-endian V4L2 fourcc code.
 * @param a First (least-significant) fourcc byte.
 * @param b Second fourcc byte.
 * @param c Third fourcc byte.
 * @param d Fourth (most-significant) fourcc byte.
 * @return Packed 32-bit V4L2 pixel format code.
 */
constexpr uint32_t MakeV4l2Fourcc(const char a, const char b, const char c, const char d) {
    return static_cast<uint32_t>(static_cast<uint8_t>(a)) |
           (static_cast<uint32_t>(static_cast<uint8_t>(b)) << 8U) |
           (static_cast<uint32_t>(static_cast<uint8_t>(c)) << 16U) |
           (static_cast<uint32_t>(static_cast<uint8_t>(d)) << 24U);
}

/// V4L2 fourcc for packed 32-bit RGBA (`V4L2_PIX_FMT_RGB32`).
constexpr uint32_t kV4l2PixFmtRgb32 = MakeV4l2Fourcc('R', 'G', 'B', '4');
/// V4L2 fourcc for planar 4:2:0 Y, U, V (`V4L2_PIX_FMT_YUV420`).
constexpr uint32_t kV4l2PixFmtYuv420 = MakeV4l2Fourcc('Y', 'U', '1', '2');
/// V4L2 fourcc for planar 4:2:0 Y, V, U (`V4L2_PIX_FMT_YVU420`).
constexpr uint32_t kV4l2PixFmtYvu420 = MakeV4l2Fourcc('Y', 'V', '1', '2');
/// V4L2 fourcc for semi-planar 4:2:0 Y + interleaved UV (`V4L2_PIX_FMT_NV12`).
constexpr uint32_t kV4l2PixFmtNv12 = MakeV4l2Fourcc('N', 'V', '1', '2');
/// V4L2 fourcc for semi-planar 4:2:0 Y + interleaved VU (`V4L2_PIX_FMT_NV21`).
constexpr uint32_t kV4l2PixFmtNv21 = MakeV4l2Fourcc('N', 'V', '2', '1');

static_assert(kV4l2PixFmtRgb32 == 876758866U);
static_assert(kV4l2PixFmtYuv420 == 842093913U);
static_assert(kV4l2PixFmtYvu420 == 842094169U);
static_assert(kV4l2PixFmtNv12 == 842094158U);
static_assert(kV4l2PixFmtNv21 == 825382478U);

/// Maximum width or height accepted by legacy camera wire protocols.
constexpr uint32_t kLegacyCameraMaxStreamDim = 16384U;

/// Neutral white-balance gains applied when a `frame` query omits `whiteb=`.
constexpr CameraImageProviderWhiteBalance kDefaultCameraWhiteBalance = {
    .red = 1.0F,
    .green = 1.0F,
    .blue = 1.0F,
};

/**
 * @brief Rounds a non-negative byte count up to the next multiple of 16.
 * @param value Value to align.
 * @return Smallest multiple of 16 greater than or equal to @p value.
 */
constexpr size_t AlignUp16(const size_t value) {
    return (value + 15U) & ~size_t{15U};
}

/**
 * @brief Row-stride layout rule for `V4L2_PIX_FMT_YUV420` (`YU12`) frames.
 *
 * `GasCameraClient` uses packed 1-byte-aligned planes (matching legacy goldfish
 * gralloc `YCbCr_420_888`), whereas `SerialCameraClient` uses 16-byte-aligned
 * Y and chroma strides (matching `qemu-now` and API <= 29 `EmulatedCameraDevice`).
 * `V4L2_PIX_FMT_YVU420` (`YV12`) always uses 16-byte row alignment.
 */
enum class Yuv420PlanarLayout : uint8_t {
    kPacked = 0,     ///< Packed Y, U, V planes (`width * height * 3 / 2` bytes).
    kAligned16 = 1,  ///< 16-byte row-aligned Y and chroma strides (`AlignUp16`).
};

/**
 * @brief Outcome of resolving a V4L2 pixel format and dimensions.
 */
enum class PixelFormatResolveStatus : uint8_t {
    kOk = 0,                 ///< Format and dimensions are valid.
    kOutOfBounds = 1,        ///< Width or height is zero, exceeds max, or overflows size_t.
    kUnsupportedFormat = 2,  ///< V4L2 fourcc is not supported.
    kOddYuvDimensions = 3,   ///< YUV 4:2:0 format requested with odd width or height.
};

/**
 * @brief Resolved image-provider format and expected guest buffer size in bytes.
 */
struct LegacyPixelFormatSpec {
    imaging::ImageFormat provider_format =
            imaging::ImageFormat::kNone;  ///< Format requested from the image provider.
    size_t guest_frame_size = 0;          ///< Exact byte size expected by the guest.
};

/**
 * @brief Resolves a V4L2 pixel format and dimensions to a provider format and byte size.
 * @param v4l2_format V4L2 fourcc requested by the guest.
 * @param width Frame width in pixels.
 * @param height Frame height in pixels.
 * @param yuv420_layout Alignment rule for `kV4l2PixFmtYuv420`.
 * @param out_spec Non-null output spec populated only when `kOk` is returned.
 * @return Resolution status distinguishing bounds, format, and odd-YUV errors.
 */
PixelFormatResolveStatus ResolveLegacyPixelFormat(uint32_t v4l2_format, uint32_t width,
                                                  uint32_t height, Yuv420PlanarLayout yuv420_layout,
                                                  LegacyPixelFormatSpec* out_spec);

/**
 * @brief Parses a strictly positive, finite decimal float with no surrounding whitespace.
 * @param str Input token.
 * @return Parsed float value, or `std::nullopt` if invalid, non-finite, or `<= 0`.
 */
std::optional<float> ParsePositiveFloat(std::string_view str);

/**
 * @brief Parses a `<width>x<height>` dimension string with strictly positive integers.
 * @param str Input token.
 * @return `(width, height)` pair, or `std::nullopt` on parse error or zero dimension.
 */
std::optional<std::pair<uint32_t, uint32_t>> ParseDim(std::string_view str);

/**
 * @brief Parses a `<red>,<green>,<blue>` triple of positive finite white-balance gains.
 * @param str Input token.
 * @return Parsed white-balance struct, or `std::nullopt` on error.
 */
std::optional<CameraImageProviderWhiteBalance> ParseWhiteBalance(std::string_view str);

/**
 * @brief Parses a `"0"` or `"1"` boolean query flag.
 * @param str Input token.
 * @return `false` for `"0"`, `true` for `"1"`, or `std::nullopt` otherwise.
 */
std::optional<bool> ParseBoolFlag(std::string_view str);

/**
 * @brief Parses optional `whiteb=` and `expcomp=` query parameters into capture options.
 *
 * Defaults to `kDefaultCameraWhiteBalance` (`1.0, 1.0, 1.0`) and `expComp = 1.0F` when omitted.
 *
 * @param params Query parameter string (`key=value` tokens separated by spaces).
 * @param out_opts Non-null output capture options populated on success.
 * @param out_error Non-null error message string populated when `false` is returned.
 * @return True if both optional parameters are absent or valid; false on parse error.
 */
bool ParseCaptureOpts(std::string_view params, CameraImageProviderCaptureOpts* out_opts,
                      std::string* out_error);

/**
 * @brief Formats a `ko:` payload for a missing required query parameter.
 * @param name Parameter key name.
 * @return Formatted error string.
 */
std::string FormatMissingParameterError(std::string_view name);

/**
 * @brief Formats a `ko:` payload for an invalid query parameter value.
 * @param name Parameter key name.
 * @param value Offending value token.
 * @return Formatted error string.
 */
std::string FormatInvalidParameterError(std::string_view name, std::string_view value);

/**
 * @brief Formats a bounded, C-escaped `ko:` payload for an unknown legacy camera command.
 * @param query Unknown command verb.
 * @return Formatted error string listing valid commands.
 */
std::string FormatUnknownLegacyQueryError(std::string_view query);

/**
 * @brief Converts packed I420 (`Y, U, V`) into 16-byte row-aligned planar YUV/YVU.
 *
 * Trailing row-padding bytes are explicitly zeroed.
 *
 * @param src Packed I420 input buffer of at least `width * height * 3 / 2` bytes. Must be non-null.
 * @param width Even frame width in pixels (`1..kLegacyCameraMaxStreamDim`).
 * @param height Even frame height in pixels (`1..kLegacyCameraMaxStreamDim`).
 * @param swap_uv If true, outputs YV12 (`Y, V, U`); if false, outputs YU12 (`Y, U, V`).
 * @param dst Caller-owned output buffer. Must be non-null.
 * @param dst_size Byte size of @p dst; must equal `y_stride * height + 2 * uv_stride * (height/2)`.
 * @return True on success, false if inputs are null, dimensions are invalid/out of bounds, or
 * @p dst_size mismatches.
 */
bool ConvertPackedI420ToAlignedPlanar(const uint8_t* src, size_t width, size_t height, bool swap_uv,
                                      uint8_t* dst, size_t dst_size);

/**
 * @brief Converts packed I420 (`Y, U, V`) into packed NV21 (`Y`, interleaved `VU`).
 * @param src Packed I420 input buffer of at least `width * height * 3 / 2` bytes. Must be non-null.
 * @param width Even frame width in pixels (`1..kLegacyCameraMaxStreamDim`).
 * @param height Even frame height in pixels (`1..kLegacyCameraMaxStreamDim`).
 * @param dst Caller-owned output buffer. Must be non-null.
 * @param dst_size Byte size of @p dst; must equal `width * height * 3 / 2`.
 * @return True on success, false on invalid/out-of-bounds arguments or `libyuv::I420ToNV21` error.
 */
bool ConvertPackedI420ToNv21(const uint8_t* src, size_t width, size_t height, uint8_t* dst,
                             size_t dst_size);

}  // namespace goldfish::devices::camera
