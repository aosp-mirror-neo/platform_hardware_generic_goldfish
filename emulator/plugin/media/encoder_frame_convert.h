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
#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/frame.h>
#include <libavutil/pixfmt.h>
}

namespace goldfish::media {

// Maps Android Codec2 color aspect values onto FFmpeg AVColor* enums.
AVColorRange AvColorRangeFromC2(uint32_t c2_range);
AVColorPrimaries AvColorPrimariesFromC2(uint32_t c2_primaries);
AVColorTransferCharacteristic AvColorTransferFromC2(uint32_t c2_transfer);
AVColorSpace AvColorSpaceFromC2(uint32_t c2_matrix, uint32_t c2_primaries);

// Converts an encoder input frame (I420, NV12, YV12, RGBA, BGRA, P010,
// ABGR2101010, or YUV420P10) stored in a `src_w x src_h` buffer with visible
// size `width x height` into a tightly packed, edge-padded
// `coded_width x coded_height` 8-bit I420 frame.
bool ConvertEncoderInputToPaddedI420(const uint8_t* src, size_t data_size, uint32_t input_format,
                                     uint32_t src_w, uint32_t src_h, uint32_t width,
                                     uint32_t height, uint32_t coded_width, uint32_t coded_height,
                                     uint32_t color_range, uint32_t color_matrix,
                                     std::vector<uint8_t>* out_i420);

// Converts an encoder input frame into a tightly packed, edge-padded
// `coded_width x coded_height` 10-bit planar YUV420 (values in 0..1023,
// stored in uint16_t elements matching AV_PIX_FMT_YUV420P10LE).
bool ConvertEncoderInputToPaddedYuv420p10(const uint8_t* src, size_t data_size,
                                          uint32_t input_format, uint32_t src_w, uint32_t src_h,
                                          uint32_t width, uint32_t height, uint32_t coded_width,
                                          uint32_t coded_height, uint32_t color_range,
                                          uint32_t color_matrix,
                                          std::vector<uint16_t>* out_yuv420p10);

// Allocates buffers on `frame` and fills it as either `AV_PIX_FMT_YUV420P` or
// `AV_PIX_FMT_NV12`. When `direct_nv12` is non-null and `pix_fmt` is NV12,
// copies directly from the NV12 source without round-tripping through I420;
// otherwise reads from `padded_i420`.
bool FillEncoderSoftwareFrame(AVFrame* frame, AVPixelFormat pix_fmt, const uint8_t* direct_nv12,
                              uint32_t src_w, uint32_t src_h,
                              const std::vector<uint8_t>& padded_i420, uint32_t width,
                              uint32_t height, uint32_t coded_width, uint32_t coded_height,
                              uint64_t pts_us, bool force_key, const AVCodecContext* avctx);

// Allocates buffers on `frame` as `AV_PIX_FMT_YUV420P10LE` and fills it from
// `padded_yuv420p10`.
bool FillEncoderSoftwareFrame10Bit(AVFrame* frame, const std::vector<uint16_t>& padded_yuv420p10,
                                   uint32_t coded_width, uint32_t coded_height, uint64_t pts_us,
                                   bool force_key, const AVCodecContext* avctx);

}  // namespace goldfish::media
