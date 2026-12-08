// Copyright 2026 The Android Open Source Project
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
// http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include "encoder_frame_convert.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

#include "absl/log/log.h"

#include "MediaFfmpegUtils.h"
#include "goldfish/media/GoldfishMediaDefs.h"
#include "goldfish/media/MediaVideoEncoder.h"

namespace goldfish::media {
namespace {

void PreparePaddedI420(const uint8_t* src_i420, uint32_t src_w, uint32_t src_h, uint32_t width,
                       uint32_t height, uint32_t coded_width, uint32_t coded_height,
                       std::vector<uint8_t>* out_i420) {
    const size_t y_size = static_cast<size_t>(coded_width) * coded_height;
    const uint32_t uv_w = coded_width / 2U;
    const uint32_t uv_h = coded_height / 2U;
    const size_t uv_size = static_cast<size_t>(uv_w) * uv_h;
    out_i420->resize(y_size + 2U * uv_size);

    if (src_w == coded_width && src_h == coded_height && coded_width == width &&
        coded_height == height) {
        std::memcpy(out_i420->data(), src_i420, out_i420->size());
        return;
    }

    const uint8_t* src_y = src_i420;
    const uint32_t src_uv_stride = src_w / 2U;
    const uint32_t src_uv_rows = src_h / 2U;
    const uint8_t* src_u = src_y + static_cast<size_t>(src_w) * src_h;
    const uint8_t* src_v = src_u + static_cast<size_t>(src_uv_stride) * src_uv_rows;

    uint8_t* dst_y = out_i420->data();
    uint8_t* dst_u = dst_y + y_size;
    uint8_t* dst_v = dst_u + uv_size;

    for (uint32_t y = 0; y < coded_height; ++y) {
        const uint32_t sy = std::min(y, height - 1U);
        uint8_t* dst_row = dst_y + static_cast<size_t>(y) * coded_width;
        const uint8_t* src_row = src_y + static_cast<size_t>(sy) * src_w;
        std::memcpy(dst_row, src_row, width);
        if (coded_width > width) {
            dst_row[width] = src_row[width - 1U];
        }
    }
    const uint32_t copy_uv_w = std::min<uint32_t>((width + 1U) / 2U, src_uv_stride);
    const uint32_t copy_uv_h = std::min<uint32_t>((height + 1U) / 2U, src_uv_rows);
    for (uint32_t y = 0; y < uv_h; ++y) {
        const uint32_t sy = copy_uv_h > 0 ? std::min<uint32_t>(y, copy_uv_h - 1U) : 0U;
        uint8_t* dst_u_row = dst_u + static_cast<size_t>(y) * uv_w;
        uint8_t* dst_v_row = dst_v + static_cast<size_t>(y) * uv_w;
        for (uint32_t x = 0; x < uv_w; ++x) {
            const uint32_t sx = copy_uv_w > 0 ? std::min<uint32_t>(x, copy_uv_w - 1U) : 0U;
            dst_u_row[x] = (copy_uv_w > 0 && copy_uv_h > 0)
                                   ? src_u[static_cast<size_t>(sy) * src_uv_stride + sx]
                                   : 128U;
            dst_v_row[x] = (copy_uv_w > 0 && copy_uv_h > 0)
                                   ? src_v[static_cast<size_t>(sy) * src_uv_stride + sx]
                                   : 128U;
        }
    }
}

}  // namespace

AVColorRange AvColorRangeFromC2(uint32_t c2_range) {
    switch (c2_range) {
    case 1:  // C2Color::RANGE_FULL
        return AVCOL_RANGE_JPEG;
    case 2:  // C2Color::RANGE_LIMITED
        return AVCOL_RANGE_MPEG;
    default:
        return AVCOL_RANGE_UNSPECIFIED;
    }
}

AVColorPrimaries AvColorPrimariesFromC2(uint32_t c2_primaries) {
    switch (c2_primaries) {
    case 1:  // C2Color::PRIMARIES_BT709
        return AVCOL_PRI_BT709;
    case 2:  // C2Color::PRIMARIES_BT470_M
        return AVCOL_PRI_BT470M;
    case 3:  // C2Color::PRIMARIES_BT601_625
        return AVCOL_PRI_BT470BG;
    case 4:  // C2Color::PRIMARIES_BT601_525
        return AVCOL_PRI_SMPTE170M;
    case 5:  // C2Color::PRIMARIES_GENERIC_FILM
        return AVCOL_PRI_FILM;
    case 6:  // C2Color::PRIMARIES_BT2020
        return AVCOL_PRI_BT2020;
    default:
        return AVCOL_PRI_UNSPECIFIED;
    }
}

AVColorTransferCharacteristic AvColorTransferFromC2(uint32_t c2_transfer) {
    switch (c2_transfer) {
    case 1:  // C2Color::TRANSFER_LINEAR
        return AVCOL_TRC_LINEAR;
    case 2:  // C2Color::TRANSFER_SRGB
        return AVCOL_TRC_IEC61966_2_1;
    case 3:  // C2Color::TRANSFER_170M
        return AVCOL_TRC_SMPTE170M;
    case 4:  // C2Color::TRANSFER_GAMMA22
        return AVCOL_TRC_GAMMA22;
    case 5:  // C2Color::TRANSFER_GAMMA28
        return AVCOL_TRC_GAMMA28;
    case 6:  // C2Color::TRANSFER_ST2084
        return AVCOL_TRC_SMPTE2084;
    case 7:  // C2Color::TRANSFER_HLG
        return AVCOL_TRC_ARIB_STD_B67;
    case 8:  // C2Color::TRANSFER_240M
        return AVCOL_TRC_SMPTE240M;
    default:
        return AVCOL_TRC_UNSPECIFIED;
    }
}

AVColorSpace AvColorSpaceFromC2(uint32_t c2_matrix, uint32_t c2_primaries) {
    switch (c2_matrix) {
    case 1:  // C2Color::MATRIX_BT709
        return AVCOL_SPC_BT709;
    case 2:  // C2Color::MATRIX_FCC47_73_682
        return AVCOL_SPC_FCC;
    case 3:  // C2Color::MATRIX_BT601
        return c2_primaries == 3 ? AVCOL_SPC_BT470BG : AVCOL_SPC_SMPTE170M;
    case 4:  // C2Color::MATRIX_240M
        return AVCOL_SPC_SMPTE240M;
    case 5:  // C2Color::MATRIX_BT2020
        return AVCOL_SPC_BT2020_NCL;
    case 6:  // C2Color::MATRIX_BT2020_CONSTANT
        return AVCOL_SPC_BT2020_CL;
    default:
        return AVCOL_SPC_UNSPECIFIED;
    }
}

bool ConvertEncoderInputToPaddedI420(const uint8_t* src, size_t data_size, uint32_t input_format,
                                     uint32_t src_w, uint32_t src_h, uint32_t width,
                                     uint32_t height, uint32_t coded_width, uint32_t coded_height,
                                     uint32_t color_range, uint32_t color_matrix,
                                     std::vector<uint8_t>* out_i420) {
    const size_t y_size = static_cast<size_t>(coded_width) * coded_height;
    const uint32_t uv_w = coded_width / 2U;
    const uint32_t uv_h = coded_height / 2U;
    const size_t uv_size = static_cast<size_t>(uv_w) * uv_h;

    switch (input_format) {
    case MediaVideoEncoder::kInputFormatI420: {
        const size_t expected_size = I420FrameSize(src_w, src_h);
        if (data_size < expected_size) {
            LOG(ERROR) << "MediaVideoEncoder: I420 input buffer too small (" << data_size << " < "
                       << expected_size << ")";
            return false;
        }
        PreparePaddedI420(src, src_w, src_h, width, height, coded_width, coded_height, out_i420);
        return true;
    }
    case MediaVideoEncoder::kInputFormatNv12: {
        if ((src_w & 1U) != 0 || (src_h & 1U) != 0) {
            LOG(ERROR) << "MediaVideoEncoder: NV12 requires even dimensions, got " << src_w << "x"
                       << src_h;
            return false;
        }
        const size_t y_plane_bytes = static_cast<size_t>(src_w) * src_h;
        const size_t uv_plane_bytes = static_cast<size_t>(src_w) * (src_h / 2U);
        if (data_size < y_plane_bytes + uv_plane_bytes) {
            LOG(ERROR) << "MediaVideoEncoder: NV12 buffer too small (" << data_size << " < "
                       << (y_plane_bytes + uv_plane_bytes) << ")";
            return false;
        }
        out_i420->resize(y_size + 2U * uv_size);
        uint8_t* dst_y = out_i420->data();
        uint8_t* dst_u = dst_y + y_size;
        uint8_t* dst_v = dst_u + uv_size;
        const uint8_t* src_y = src;
        const uint8_t* src_uv = src + y_plane_bytes;
        for (uint32_t y = 0; y < coded_height; ++y) {
            const uint32_t sy = std::min(y, height - 1U);
            std::memcpy(dst_y + static_cast<size_t>(y) * coded_width,
                        src_y + static_cast<size_t>(sy) * src_w, width);
            if (coded_width > width) {
                dst_y[static_cast<size_t>(y) * coded_width + width] =
                        src_y[static_cast<size_t>(sy) * src_w + width - 1U];
            }
        }
        const uint32_t src_uv_w = std::min<uint32_t>((width + 1U) / 2U, src_w / 2U);
        const uint32_t src_uv_h = std::min<uint32_t>((height + 1U) / 2U, src_h / 2U);
        for (uint32_t y = 0; y < uv_h; ++y) {
            const uint32_t sy = src_uv_h > 0 ? std::min<uint32_t>(y, src_uv_h - 1U) : 0U;
            const uint8_t* row_uv = src_uv + static_cast<size_t>(sy) * src_w;
            uint8_t* row_u = dst_u + static_cast<size_t>(y) * uv_w;
            uint8_t* row_v = dst_v + static_cast<size_t>(y) * uv_w;
            for (uint32_t x = 0; x < uv_w; ++x) {
                const uint32_t sx = src_uv_w > 0 ? std::min<uint32_t>(x, src_uv_w - 1U) : 0U;
                const size_t uv_off = static_cast<size_t>(sx) * 2U;
                row_u[x] = row_uv[uv_off];
                row_v[x] = row_uv[uv_off + 1U];
            }
        }
        return true;
    }
    case MediaVideoEncoder::kInputFormatYv12: {
        if ((src_w & 1U) != 0 || (src_h & 1U) != 0) {
            LOG(ERROR) << "MediaVideoEncoder: YV12 requires even dimensions, got " << src_w << "x"
                       << src_h;
            return false;
        }
        const uint32_t y_stride = (src_w + 31U) & ~31U;
        const uint32_t uv_stride = y_stride / 2U;
        const size_t y_plane_bytes = static_cast<size_t>(y_stride) * src_h;
        const size_t v_plane_bytes = static_cast<size_t>(uv_stride) * (src_h / 2U);
        if (data_size < y_plane_bytes + 2U * v_plane_bytes) {
            LOG(ERROR) << "MediaVideoEncoder: YV12 buffer too small (" << data_size << " < "
                       << (y_plane_bytes + 2U * v_plane_bytes) << ")";
            return false;
        }
        out_i420->resize(y_size + 2U * uv_size);
        uint8_t* dst_y = out_i420->data();
        uint8_t* dst_u = dst_y + y_size;
        uint8_t* dst_v = dst_u + uv_size;
        const uint8_t* src_y = src;
        const uint8_t* src_v = src_y + y_plane_bytes;
        const uint8_t* src_u = src_v + v_plane_bytes;
        for (uint32_t y = 0; y < coded_height; ++y) {
            const uint32_t sy = std::min(y, height - 1U);
            std::memcpy(dst_y + static_cast<size_t>(y) * coded_width,
                        src_y + static_cast<size_t>(sy) * y_stride, width);
            if (coded_width > width) {
                dst_y[static_cast<size_t>(y) * coded_width + width] =
                        src_y[static_cast<size_t>(sy) * y_stride + width - 1U];
            }
        }
        const uint32_t src_uv_w = std::min<uint32_t>((width + 1U) / 2U, src_w / 2U);
        const uint32_t src_uv_h = std::min<uint32_t>((height + 1U) / 2U, src_h / 2U);
        for (uint32_t y = 0; y < uv_h; ++y) {
            const uint32_t sy = src_uv_h > 0 ? std::min<uint32_t>(y, src_uv_h - 1U) : 0U;
            uint8_t* dst_u_row = dst_u + static_cast<size_t>(y) * uv_w;
            uint8_t* dst_v_row = dst_v + static_cast<size_t>(y) * uv_w;
            for (uint32_t x = 0; x < uv_w; ++x) {
                const uint32_t sx = src_uv_w > 0 ? std::min<uint32_t>(x, src_uv_w - 1U) : 0U;
                dst_u_row[x] = src_u[static_cast<size_t>(sy) * uv_stride + sx];
                dst_v_row[x] = src_v[static_cast<size_t>(sy) * uv_stride + sx];
            }
        }
        return true;
    }
    case MediaVideoEncoder::kInputFormatRgba:
    case MediaVideoEncoder::kInputFormatBgra: {
        const size_t expected_size = static_cast<size_t>(src_w) * src_h * 4U;
        if (data_size < expected_size) {
            LOG(ERROR) << "MediaVideoEncoder: RGBA/BGRA buffer too small (" << data_size << " < "
                       << expected_size << ")";
            return false;
        }
        static constexpr int16_t kBt601Matrix[2][3][3] = {
            {{77, 150, 29}, {-43, -85, 128}, {128, -107, -21}},
            {{66, 129, 25}, {-38, -74, 112}, {112, -94, -18}},
        };
        static constexpr int16_t kBt709Matrix[2][3][3] = {
            {{54, 183, 19}, {-29, -99, 128}, {128, -116, -12}},
            {{47, 157, 16}, {-26, -86, 112}, {112, -102, -10}},
        };
        const uint32_t range_idx = (color_range == 1U) ? 0U : 1U;
        const auto& weights =
                (color_matrix == 1U) ? kBt709Matrix[range_idx] : kBt601Matrix[range_idx];
        const int32_t zero_lvl = (color_range == 1U) ? 0 : 16;
        const int32_t max_luma = (color_range == 1U) ? 255 : 235;
        const int32_t max_chroma = (color_range == 1U) ? 255 : 240;
        const bool is_bgra = (input_format == MediaVideoEncoder::kInputFormatBgra);

        out_i420->resize(y_size + 2U * uv_size);
        uint8_t* dst_y = out_i420->data();
        uint8_t* dst_u = dst_y + y_size;
        uint8_t* dst_v = dst_u + uv_size;
        for (uint32_t y = 0; y < coded_height; ++y) {
            const uint32_t sy = std::min(y, height - 1U);
            uint8_t* dst_y_row = dst_y + static_cast<size_t>(y) * coded_width;
            for (uint32_t x = 0; x < coded_width; ++x) {
                const uint32_t sx = std::min(x, width - 1U);
                const uint8_t* px = src + (static_cast<size_t>(sy) * src_w + sx) * 4U;
                const int32_t r = is_bgra ? px[2] : px[0];
                const int32_t g = px[1];
                const int32_t b = is_bgra ? px[0] : px[2];
                const int32_t luma =
                        ((r * weights[0][0] + g * weights[0][1] + b * weights[0][2] + 128) >> 8) +
                        zero_lvl;
                dst_y_row[x] = static_cast<uint8_t>(std::clamp(luma, zero_lvl, max_luma));
                if ((x & 1U) == 0 && (y & 1U) == 0) {
                    const int32_t u =
                            ((r * weights[1][0] + g * weights[1][1] + b * weights[1][2] + 128) >>
                             8) +
                            128;
                    const int32_t v =
                            ((r * weights[2][0] + g * weights[2][1] + b * weights[2][2] + 128) >>
                             8) +
                            128;
                    const size_t chroma_idx = static_cast<size_t>(y / 2U) * uv_w + (x / 2U);
                    dst_u[chroma_idx] = static_cast<uint8_t>(std::clamp(u, zero_lvl, max_chroma));
                    dst_v[chroma_idx] = static_cast<uint8_t>(std::clamp(v, zero_lvl, max_chroma));
                }
            }
        }
        return true;
    }
    case MediaVideoEncoder::kInputFormatP010: {
        if ((src_w & 1U) != 0 || (src_h & 1U) != 0) {
            LOG(ERROR) << "MediaVideoEncoder: P010 requires even dimensions, got " << src_w << "x"
                       << src_h;
            return false;
        }
        const size_t y_plane_bytes = static_cast<size_t>(src_w) * src_h * 2U;
        const size_t uv_plane_bytes = static_cast<size_t>(src_w) * (src_h / 2U) * 2U;
        if (data_size < y_plane_bytes + uv_plane_bytes) {
            LOG(ERROR) << "MediaVideoEncoder: P010 buffer too small (" << data_size << " < "
                       << (y_plane_bytes + uv_plane_bytes) << ")";
            return false;
        }
        out_i420->resize(y_size + 2U * uv_size);
        uint8_t* dst_y = out_i420->data();
        uint8_t* dst_u = dst_y + y_size;
        uint8_t* dst_v = dst_u + uv_size;
        const uint8_t* src_y = src;
        const uint8_t* src_uv = src + y_plane_bytes;
        for (uint32_t y = 0; y < coded_height; ++y) {
            const uint32_t sy = std::min(y, height - 1U);
            const uint8_t* row_y = src_y + static_cast<size_t>(sy) * src_w * 2U;
            uint8_t* dst_row = dst_y + static_cast<size_t>(y) * coded_width;
            for (uint32_t x = 0; x < coded_width; ++x) {
                const uint32_t sx = std::min(x, width - 1U);
                uint16_t sample = 0;
                std::memcpy(&sample, row_y + static_cast<size_t>(sx) * 2U, sizeof(sample));
                dst_row[x] = static_cast<uint8_t>(sample >> 8);
            }
        }
        const uint32_t src_uv_w = std::min<uint32_t>((width + 1U) / 2U, src_w / 2U);
        const uint32_t src_uv_h = std::min<uint32_t>((height + 1U) / 2U, src_h / 2U);
        for (uint32_t y = 0; y < uv_h; ++y) {
            const uint32_t sy = src_uv_h > 0 ? std::min<uint32_t>(y, src_uv_h - 1U) : 0U;
            const uint8_t* row_uv = src_uv + static_cast<size_t>(sy) * src_w * 2U;
            uint8_t* dst_u_row = dst_u + static_cast<size_t>(y) * uv_w;
            uint8_t* dst_v_row = dst_v + static_cast<size_t>(y) * uv_w;
            for (uint32_t x = 0; x < uv_w; ++x) {
                const uint32_t sx = src_uv_w > 0 ? std::min<uint32_t>(x, src_uv_w - 1U) : 0U;
                uint16_t u_sample = 0;
                uint16_t v_sample = 0;
                const size_t pair_off = static_cast<size_t>(sx) * 4U;
                std::memcpy(&u_sample, row_uv + pair_off, sizeof(u_sample));
                std::memcpy(&v_sample, row_uv + pair_off + 2U, sizeof(v_sample));
                dst_u_row[x] = static_cast<uint8_t>(u_sample >> 8);
                dst_v_row[x] = static_cast<uint8_t>(v_sample >> 8);
            }
        }
        return true;
    }
    case MediaVideoEncoder::kInputFormatAbgr2101010:
    case MediaVideoEncoder::kInputFormatYuv420p10: {
        std::vector<uint16_t> yuv10;
        if (!ConvertEncoderInputToPaddedYuv420p10(src, data_size, input_format, src_w, src_h, width,
                                                  height, coded_width, coded_height, color_range,
                                                  color_matrix, &yuv10)) {
            return false;
        }
        out_i420->resize(yuv10.size());
        for (size_t i = 0; i < yuv10.size(); ++i) {
            (*out_i420)[i] = static_cast<uint8_t>(std::min<uint16_t>(yuv10[i], 1023U) >> 2);
        }
        return true;
    }
    default:
        LOG(ERROR) << "MediaVideoEncoder: unsupported input format " << input_format;
        return false;
    }
}

bool ConvertEncoderInputToPaddedYuv420p10(const uint8_t* src, size_t data_size,
                                          uint32_t input_format, uint32_t src_w, uint32_t src_h,
                                          uint32_t width, uint32_t height, uint32_t coded_width,
                                          uint32_t coded_height, uint32_t color_range,
                                          uint32_t color_matrix,
                                          std::vector<uint16_t>* out_yuv420p10) {
    const size_t y_size = static_cast<size_t>(coded_width) * coded_height;
    const uint32_t uv_w = coded_width / 2U;
    const uint32_t uv_h = coded_height / 2U;
    const size_t uv_size = static_cast<size_t>(uv_w) * uv_h;

    switch (input_format) {
    case MediaVideoEncoder::kInputFormatP010: {
        if ((src_w & 1U) != 0 || (src_h & 1U) != 0) {
            LOG(ERROR) << "MediaVideoEncoder: P010 requires even dimensions, got " << src_w << "x"
                       << src_h;
            return false;
        }
        const size_t y_plane_bytes = static_cast<size_t>(src_w) * src_h * 2U;
        const size_t uv_plane_bytes = static_cast<size_t>(src_w) * (src_h / 2U) * 2U;
        if (data_size < y_plane_bytes + uv_plane_bytes) {
            LOG(ERROR) << "MediaVideoEncoder: P010 buffer too small (" << data_size << " < "
                       << (y_plane_bytes + uv_plane_bytes) << ")";
            return false;
        }
        out_yuv420p10->resize(y_size + 2U * uv_size);
        uint16_t* dst_y = out_yuv420p10->data();
        uint16_t* dst_u = dst_y + y_size;
        uint16_t* dst_v = dst_u + uv_size;
        const uint8_t* src_y = src;
        const uint8_t* src_uv = src + y_plane_bytes;
        for (uint32_t y = 0; y < coded_height; ++y) {
            const uint32_t sy = std::min(y, height - 1U);
            const uint8_t* row_y = src_y + static_cast<size_t>(sy) * src_w * 2U;
            uint16_t* dst_row = dst_y + static_cast<size_t>(y) * coded_width;
            for (uint32_t x = 0; x < coded_width; ++x) {
                const uint32_t sx = std::min(x, width - 1U);
                uint16_t sample = 0;
                std::memcpy(&sample, row_y + static_cast<size_t>(sx) * 2U, sizeof(sample));
                dst_row[x] = static_cast<uint16_t>(sample >> 6);
            }
        }
        const uint32_t src_uv_w = std::min<uint32_t>((width + 1U) / 2U, src_w / 2U);
        const uint32_t src_uv_h = std::min<uint32_t>((height + 1U) / 2U, src_h / 2U);
        for (uint32_t y = 0; y < uv_h; ++y) {
            const uint32_t sy = src_uv_h > 0 ? std::min<uint32_t>(y, src_uv_h - 1U) : 0U;
            const uint8_t* row_uv = src_uv + static_cast<size_t>(sy) * src_w * 2U;
            uint16_t* dst_u_row = dst_u + static_cast<size_t>(y) * uv_w;
            uint16_t* dst_v_row = dst_v + static_cast<size_t>(y) * uv_w;
            for (uint32_t x = 0; x < uv_w; ++x) {
                const uint32_t sx = src_uv_w > 0 ? std::min<uint32_t>(x, src_uv_w - 1U) : 0U;
                uint16_t u_sample = 0;
                uint16_t v_sample = 0;
                const size_t pair_off = static_cast<size_t>(sx) * 4U;
                std::memcpy(&u_sample, row_uv + pair_off, sizeof(u_sample));
                std::memcpy(&v_sample, row_uv + pair_off + 2U, sizeof(v_sample));
                dst_u_row[x] = static_cast<uint16_t>(u_sample >> 6);
                dst_v_row[x] = static_cast<uint16_t>(v_sample >> 6);
            }
        }
        return true;
    }
    case MediaVideoEncoder::kInputFormatYuv420p10: {
        const size_t src_y_elems = static_cast<size_t>(src_w) * src_h;
        const uint32_t src_uv_w = (src_w + 1U) / 2U;
        const uint32_t src_uv_h = (src_h + 1U) / 2U;
        const size_t src_uv_elems = static_cast<size_t>(src_uv_w) * src_uv_h;
        const size_t expected_bytes = (src_y_elems + 2U * src_uv_elems) * 2U;
        if (data_size < expected_bytes) {
            LOG(ERROR) << "MediaVideoEncoder: YUV420P10 buffer too small (" << data_size << " < "
                       << expected_bytes << ")";
            return false;
        }
        out_yuv420p10->resize(y_size + 2U * uv_size);
        uint16_t* dst_y = out_yuv420p10->data();
        uint16_t* dst_u = dst_y + y_size;
        uint16_t* dst_v = dst_u + uv_size;
        const uint8_t* src_y = src;
        const uint8_t* src_u = src_y + src_y_elems * 2U;
        const uint8_t* src_v = src_u + src_uv_elems * 2U;
        for (uint32_t y = 0; y < coded_height; ++y) {
            const uint32_t sy = std::min(y, height - 1U);
            const uint8_t* row_y = src_y + static_cast<size_t>(sy) * src_w * 2U;
            uint16_t* dst_row = dst_y + static_cast<size_t>(y) * coded_width;
            for (uint32_t x = 0; x < coded_width; ++x) {
                const uint32_t sx = std::min(x, width - 1U);
                uint16_t sample = 0;
                std::memcpy(&sample, row_y + static_cast<size_t>(sx) * 2U, sizeof(sample));
                dst_row[x] = std::min<uint16_t>(sample, 1023U);
            }
        }
        const uint32_t copy_uv_w = std::min<uint32_t>((width + 1U) / 2U, src_uv_w);
        const uint32_t copy_uv_h = std::min<uint32_t>((height + 1U) / 2U, src_uv_h);
        for (uint32_t y = 0; y < uv_h; ++y) {
            const uint32_t sy = copy_uv_h > 0 ? std::min<uint32_t>(y, copy_uv_h - 1U) : 0U;
            const uint8_t* row_u = src_u + static_cast<size_t>(sy) * src_uv_w * 2U;
            const uint8_t* row_v = src_v + static_cast<size_t>(sy) * src_uv_w * 2U;
            uint16_t* dst_u_row = dst_u + static_cast<size_t>(y) * uv_w;
            uint16_t* dst_v_row = dst_v + static_cast<size_t>(y) * uv_w;
            for (uint32_t x = 0; x < uv_w; ++x) {
                const uint32_t sx = copy_uv_w > 0 ? std::min<uint32_t>(x, copy_uv_w - 1U) : 0U;
                uint16_t u_sample = 512U;
                uint16_t v_sample = 512U;
                if (copy_uv_w > 0 && copy_uv_h > 0) {
                    std::memcpy(&u_sample, row_u + static_cast<size_t>(sx) * 2U, sizeof(u_sample));
                    std::memcpy(&v_sample, row_v + static_cast<size_t>(sx) * 2U, sizeof(v_sample));
                }
                dst_u_row[x] = std::min<uint16_t>(u_sample, 1023U);
                dst_v_row[x] = std::min<uint16_t>(v_sample, 1023U);
            }
        }
        return true;
    }
    case MediaVideoEncoder::kInputFormatAbgr2101010: {
        const size_t expected_size = static_cast<size_t>(src_w) * src_h * 4U;
        if (data_size < expected_size) {
            LOG(ERROR) << "MediaVideoEncoder: ABGR2101010 buffer too small (" << data_size << " < "
                       << expected_size << ")";
            return false;
        }
        static constexpr int16_t kBt709Matrix10[2][3][3] = {
            {{218, 732, 74}, {-117, -395, 512}, {512, -465, -47}},
            {{186, 627, 63}, {-103, -345, 448}, {448, -407, -41}},
        };
        static constexpr int16_t kBt2020Matrix10[2][3][3] = {
            {{269, 694, 61}, {-143, -369, 512}, {512, -471, -41}},
            {{230, 594, 52}, {-125, -323, 448}, {448, -412, -36}},
        };
        const uint32_t range_idx = (color_range == 1U) ? 0U : 1U;
        const auto& weights =
                (color_matrix == 1U) ? kBt709Matrix10[range_idx] : kBt2020Matrix10[range_idx];
        const int32_t zero_lvl = (color_range == 1U) ? 0 : 64;
        const int32_t max_luma = (color_range == 1U) ? 1023 : 940;
        const int32_t max_chroma = (color_range == 1U) ? 1023 : 960;

        out_yuv420p10->resize(y_size + 2U * uv_size);
        uint16_t* dst_y = out_yuv420p10->data();
        uint16_t* dst_u = dst_y + y_size;
        uint16_t* dst_v = dst_u + uv_size;
        for (uint32_t y = 0; y < coded_height; ++y) {
            const uint32_t sy = std::min(y, height - 1U);
            uint16_t* dst_y_row = dst_y + static_cast<size_t>(y) * coded_width;
            for (uint32_t x = 0; x < coded_width; ++x) {
                const uint32_t sx = std::min(x, width - 1U);
                uint32_t px = 0;
                std::memcpy(&px, src + (static_cast<size_t>(sy) * src_w + sx) * 4U, sizeof(px));
                const int32_t r = static_cast<int32_t>(px & 0x3FFU);
                const int32_t g = static_cast<int32_t>((px >> 10) & 0x3FFU);
                const int32_t b = static_cast<int32_t>((px >> 20) & 0x3FFU);
                const int32_t luma =
                        ((r * weights[0][0] + g * weights[0][1] + b * weights[0][2] + 512) >> 10) +
                        zero_lvl;
                dst_y_row[x] = static_cast<uint16_t>(std::clamp(luma, zero_lvl, max_luma));
                if ((x & 1U) == 0 && (y & 1U) == 0) {
                    const int32_t u =
                            ((r * weights[1][0] + g * weights[1][1] + b * weights[1][2] + 512) >>
                             10) +
                            512;
                    const int32_t v =
                            ((r * weights[2][0] + g * weights[2][1] + b * weights[2][2] + 512) >>
                             10) +
                            512;
                    const size_t chroma_idx = static_cast<size_t>(y / 2U) * uv_w + (x / 2U);
                    dst_u[chroma_idx] = static_cast<uint16_t>(std::clamp(u, zero_lvl, max_chroma));
                    dst_v[chroma_idx] = static_cast<uint16_t>(std::clamp(v, zero_lvl, max_chroma));
                }
            }
        }
        return true;
    }
    default: {
        std::vector<uint8_t> i420;
        if (!ConvertEncoderInputToPaddedI420(src, data_size, input_format, src_w, src_h, width,
                                             height, coded_width, coded_height, color_range,
                                             color_matrix, &i420)) {
            return false;
        }
        out_yuv420p10->resize(i420.size());
        for (size_t i = 0; i < i420.size(); ++i) {
            (*out_yuv420p10)[i] = static_cast<uint16_t>(i420[i]) << 2;
        }
        return true;
    }
    }
}

bool FillEncoderSoftwareFrame(AVFrame* frame, AVPixelFormat pix_fmt, const uint8_t* direct_nv12,
                              uint32_t src_w, uint32_t src_h,
                              const std::vector<uint8_t>& padded_i420, uint32_t width,
                              uint32_t height, uint32_t coded_width, uint32_t coded_height,
                              uint64_t pts_us, bool force_key, const AVCodecContext* avctx) {
    av_frame_unref(frame);
    frame->format = pix_fmt;
    frame->width = static_cast<int>(coded_width);
    frame->height = static_cast<int>(coded_height);
    if (av_frame_get_buffer(frame, 32) < 0) {
        return false;
    }
    if (av_frame_make_writable(frame) < 0) {
        return false;
    }

    const uint32_t uv_w = coded_width / 2U;
    const uint32_t uv_h = coded_height / 2U;
    if (direct_nv12 != nullptr && pix_fmt == AV_PIX_FMT_NV12) {
        const uint8_t* src_y = direct_nv12;
        const uint8_t* src_uv = direct_nv12 + static_cast<size_t>(src_w) * src_h;
        for (uint32_t y = 0; y < coded_height; ++y) {
            const uint32_t sy = std::min(y, height - 1U);
            uint8_t* dst_row = frame->data[0] + static_cast<ptrdiff_t>(y) * frame->linesize[0];
            std::memcpy(dst_row, src_y + static_cast<size_t>(sy) * src_w, width);
            if (coded_width > width) {
                dst_row[width] = src_y[static_cast<size_t>(sy) * src_w + width - 1U];
            }
        }
        const uint32_t src_uv_w = std::min<uint32_t>((width + 1U) / 2U, src_w / 2U);
        const uint32_t src_uv_h = std::min<uint32_t>((height + 1U) / 2U, src_h / 2U);
        for (uint32_t y = 0; y < uv_h; ++y) {
            const uint32_t sy = src_uv_h > 0 ? std::min<uint32_t>(y, src_uv_h - 1U) : 0U;
            uint8_t* dst_uv = frame->data[1] + static_cast<ptrdiff_t>(y) * frame->linesize[1];
            const uint8_t* row_uv = src_uv + static_cast<size_t>(sy) * src_w;
            if (src_uv_w == uv_w) {
                std::memcpy(dst_uv, row_uv, static_cast<size_t>(uv_w) * 2U);
            } else {
                for (uint32_t x = 0; x < uv_w; ++x) {
                    const uint32_t sx = src_uv_w > 0 ? std::min<uint32_t>(x, src_uv_w - 1U) : 0U;
                    dst_uv[static_cast<size_t>(x) * 2U] = row_uv[static_cast<size_t>(sx) * 2U];
                    dst_uv[static_cast<size_t>(x) * 2U + 1U] =
                            row_uv[static_cast<size_t>(sx) * 2U + 1U];
                }
            }
        }
    } else {
        const uint8_t* src_y = padded_i420.data();
        const uint8_t* src_u = src_y + static_cast<size_t>(coded_width) * coded_height;
        const uint8_t* src_v = src_u + static_cast<size_t>(uv_w) * uv_h;

        for (uint32_t y = 0; y < coded_height; ++y) {
            std::memcpy(frame->data[0] + static_cast<ptrdiff_t>(y) * frame->linesize[0],
                        src_y + static_cast<size_t>(y) * coded_width, coded_width);
        }
        if (pix_fmt == AV_PIX_FMT_YUV420P) {
            for (uint32_t y = 0; y < uv_h; ++y) {
                std::memcpy(frame->data[1] + static_cast<ptrdiff_t>(y) * frame->linesize[1],
                            src_u + static_cast<size_t>(y) * uv_w, uv_w);
                std::memcpy(frame->data[2] + static_cast<ptrdiff_t>(y) * frame->linesize[2],
                            src_v + static_cast<size_t>(y) * uv_w, uv_w);
            }
        } else if (pix_fmt == AV_PIX_FMT_NV12) {
            for (uint32_t y = 0; y < uv_h; ++y) {
                uint8_t* dst_uv = frame->data[1] + static_cast<ptrdiff_t>(y) * frame->linesize[1];
                const uint8_t* row_u = src_u + static_cast<size_t>(y) * uv_w;
                const uint8_t* row_v = src_v + static_cast<size_t>(y) * uv_w;
                for (uint32_t x = 0; x < uv_w; ++x) {
                    dst_uv[static_cast<size_t>(x) * 2U] = row_u[x];
                    dst_uv[static_cast<size_t>(x) * 2U + 1U] = row_v[x];
                }
            }
        }
    }
    frame->pts = static_cast<int64_t>(pts_us);
    if (avctx != nullptr) {
        frame->color_range = avctx->color_range;
        frame->color_primaries = avctx->color_primaries;
        frame->color_trc = avctx->color_trc;
        frame->colorspace = avctx->colorspace;
    }
    frame->pict_type = force_key ? AV_PICTURE_TYPE_I : AV_PICTURE_TYPE_NONE;
    if (force_key) {
        frame->flags |= AV_FRAME_FLAG_KEY;
    } else {
        frame->flags &= ~AV_FRAME_FLAG_KEY;
    }
    return true;
}

bool FillEncoderSoftwareFrame10Bit(AVFrame* frame, const std::vector<uint16_t>& padded_yuv420p10,
                                   uint32_t coded_width, uint32_t coded_height, uint64_t pts_us,
                                   bool force_key, const AVCodecContext* avctx) {
    av_frame_unref(frame);
    frame->format = AV_PIX_FMT_YUV420P10LE;
    frame->width = static_cast<int>(coded_width);
    frame->height = static_cast<int>(coded_height);
    if (const int err = av_frame_get_buffer(frame, 32); err < 0) {
        LOG(ERROR) << "MediaVideoEncoder: av_frame_get_buffer(10-bit) failed: "
                   << AvErrorString(err);
        return false;
    }
    if (const int err = av_frame_make_writable(frame); err < 0) {
        LOG(ERROR) << "MediaVideoEncoder: av_frame_make_writable(10-bit) failed: "
                   << AvErrorString(err);
        return false;
    }

    const size_t y_size = static_cast<size_t>(coded_width) * coded_height;
    const uint32_t uv_w = coded_width / 2U;
    const uint32_t uv_h = coded_height / 2U;
    const size_t uv_size = static_cast<size_t>(uv_w) * uv_h;
    if (padded_yuv420p10.size() < y_size + 2U * uv_size) {
        LOG(ERROR) << "MediaVideoEncoder: 10-bit YUV buffer too small (" << padded_yuv420p10.size()
                   << " < " << (y_size + 2U * uv_size) << ")";
        return false;
    }
    const uint16_t* src_y = padded_yuv420p10.data();
    const uint16_t* src_u = src_y + y_size;
    const uint16_t* src_v = src_u + uv_size;

    for (uint32_t y = 0; y < coded_height; ++y) {
        std::memcpy(frame->data[0] + static_cast<ptrdiff_t>(y) * frame->linesize[0],
                    src_y + static_cast<size_t>(y) * coded_width,
                    static_cast<size_t>(coded_width) * sizeof(uint16_t));
    }
    for (uint32_t y = 0; y < uv_h; ++y) {
        std::memcpy(frame->data[1] + static_cast<ptrdiff_t>(y) * frame->linesize[1],
                    src_u + static_cast<size_t>(y) * uv_w,
                    static_cast<size_t>(uv_w) * sizeof(uint16_t));
        std::memcpy(frame->data[2] + static_cast<ptrdiff_t>(y) * frame->linesize[2],
                    src_v + static_cast<size_t>(y) * uv_w,
                    static_cast<size_t>(uv_w) * sizeof(uint16_t));
    }
    frame->pts = static_cast<int64_t>(pts_us);
    if (avctx != nullptr) {
        frame->color_range = avctx->color_range;
        frame->color_primaries = avctx->color_primaries;
        frame->color_trc = avctx->color_trc;
        frame->colorspace = avctx->colorspace;
    }
    frame->pict_type = force_key ? AV_PICTURE_TYPE_I : AV_PICTURE_TYPE_NONE;
    if (force_key) {
        frame->flags |= AV_FRAME_FLAG_KEY;
    } else {
        frame->flags &= ~AV_FRAME_FLAG_KEY;
    }
    return true;
}

}  // namespace goldfish::media
