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

#include <cstdint>
#include <vector>

namespace goldfish::media {

struct H264PcmFrameParams {
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t coded_width = 0;
    uint32_t coded_height = 0;
    uint32_t profile_idc = 66;     // 66 (Baseline), 77 (Main), 100 (High), 110 (High 10)
    uint32_t level_idc = 0;        // 0 = auto, 9 = Level 1b, 10..62
    uint32_t bit_depth = 8;        // 8 or 10
    uint32_t color_range = 0;      // C2Color::range_t (0 = unspec, 1 = full, 2 = limited)
    uint32_t color_primaries = 0;  // C2Color::primaries_t
    uint32_t color_transfer = 0;   // C2Color::transfer_t
    uint32_t color_matrix = 0;     // C2Color::matrix_t
    bool is_idr = true;
    bool include_headers = true;
    uint32_t frame_num = 0;
    uint32_t idr_pic_id = 0;
};

// Self-contained ITU-T H.264 CAVLC I_PCM (`mb_type = 25`) Annex-B fallback
// encoder used on platforms where `libx264` is absent (such as `windows-aarch64`).
// Emits standards-compliant SPS + PPS (with `entropy_coding_mode_flag = 0` and
// `deblocking_filter_control_present_flag = 1`) + IDR / non-IDR I-slice (with
// `disable_deblocking_filter_idc = 1`) decoded losslessly by FFmpeg's
// `ff_h264_decoder` and Android's `libavc`.
std::vector<uint8_t> EncodeH264PcmFrame(const uint8_t* i420, const H264PcmFrameParams& params);

// 10-bit High 10 Profile (`profile_idc = 110`) variant accepting tightly packed
// planar YUV420P10LE (`values in 0..1023`).
std::vector<uint8_t> EncodeH264PcmFrame10Bit(const uint16_t* yuv420p10,
                                             const H264PcmFrameParams& params);

}  // namespace goldfish::media
