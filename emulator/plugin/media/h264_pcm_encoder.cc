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

#include "h264_pcm_encoder.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

extern "C" {
#include <libavutil/pixfmt.h>
}

#include "encoder_frame_convert.h"
#include "rbsp_bit_writer.h"

namespace goldfish::media {
namespace {

using BitWriter = RbspBitWriter;

uint8_t ChooseDefaultH264LevelIdc(uint32_t mbs_w, uint32_t mbs_h) {
    const uint64_t mbs = uint64_t{mbs_w} * mbs_h;
    const uint32_t max_dim_mbs = std::max(mbs_w, mbs_h);
    struct LevelLimit {
        uint8_t level_idc;
        uint64_t max_fs;
        uint32_t max_dim;
    };
    constexpr LevelLimit kLimits[] = {
        {10, 99, 28},     {11, 396, 56},    {21, 792, 79},      {30, 1620, 113},
        {31, 3600, 169},  {32, 5120, 202},  {40, 8192, 256},    {42, 8704, 263},
        {50, 22080, 420}, {51, 36864, 543}, {60, 139264, 1055},
    };
    for (const LevelLimit& lim : kLimits) {
        if (mbs <= lim.max_fs && max_dim_mbs <= lim.max_dim) {
            return lim.level_idc;
        }
    }
    return 62;
}

void PackH264AnnexBNal(uint8_t nal_ref_idc, uint8_t nal_type, const std::vector<uint8_t>& rbsp,
                       std::vector<uint8_t>* out) {
    out->push_back(0x00);
    out->push_back(0x00);
    out->push_back(0x00);
    out->push_back(0x01);
    out->push_back(static_cast<uint8_t>(((nal_ref_idc & 0x03U) << 5) | (nal_type & 0x1FU)));
    AppendRbspWithEmulationPrevention(rbsp, out);
}

void BuildH264PcmHeaders(const H264PcmFrameParams& params, uint32_t profile_idc, uint32_t bit_depth,
                         uint32_t crop_target_w, uint32_t crop_target_h, uint32_t mbs_w,
                         uint32_t mbs_h, std::vector<uint8_t>* out) {
    const uint32_t padded_w = mbs_w * 16U;
    const uint32_t padded_h = mbs_h * 16U;

    const bool is_baseline_or_main = (profile_idc == 66U || profile_idc == 77U);
    const bool level_1b_flag = (params.level_idc == 9U && is_baseline_or_main);
    uint8_t sps_level_idc = 0;
    if (params.level_idc == 9U) {
        sps_level_idc = is_baseline_or_main ? 11U : 9U;
    } else if (params.level_idc > 0U && params.level_idc <= 255U) {
        sps_level_idc = static_cast<uint8_t>(params.level_idc);
    } else {
        sps_level_idc = ChooseDefaultH264LevelIdc(mbs_w, mbs_h);
    }

    // 1. SPS (nal_ref_idc = 3, nal_unit_type = 7)
    {
        BitWriter bw;
        bw.PutBits(profile_idc, 8);
        bw.PutBit(profile_idc == 66U ? 1U : 0U);  // constraint_set0_flag
        bw.PutBit(profile_idc == 66U ? 1U : 0U);  // constraint_set1_flag
        bw.PutBit(0);                             // constraint_set2_flag
        bw.PutBit(level_1b_flag ? 1U : 0U);       // constraint_set3_flag
        bw.PutBit(0);                             // constraint_set4_flag
        bw.PutBit(0);                             // constraint_set5_flag
        bw.PutBits(0, 2);                         // reserved_zero_2bits
        bw.PutBits(sps_level_idc, 8);             // level_idc
        bw.PutUe(0);                              // seq_parameter_set_id = 0

        if (profile_idc == 100U || profile_idc == 110U) {
            bw.PutUe(1);               // chroma_format_idc = 1 (4:2:0)
            bw.PutUe(bit_depth - 8U);  // bit_depth_luma_minus8
            bw.PutUe(bit_depth - 8U);  // bit_depth_chroma_minus8
            bw.PutBit(0);              // qpprime_y_zero_transform_bypass_flag = 0
            bw.PutBit(0);              // seq_scaling_matrix_present_flag = 0
        }

        bw.PutUe(0);           // log2_max_frame_num_minus4 = 0 (max_frame_num = 16)
        bw.PutUe(2);           // pic_order_cnt_type = 2
        bw.PutUe(1);           // max_num_ref_frames = 1
        bw.PutBit(0);          // gaps_in_frame_num_value_allowed_flag = 0
        bw.PutUe(mbs_w - 1U);  // pic_width_in_mbs_minus1
        bw.PutUe(mbs_h - 1U);  // pic_height_in_map_units_minus1
        bw.PutBit(1);          // frame_mbs_only_flag = 1
        bw.PutBit(1);          // direct_8x8_inference_flag = 1

        if (padded_w != crop_target_w || padded_h != crop_target_h) {
            bw.PutBit(1);  // frame_cropping_flag = 1
            bw.PutUe(0);   // frame_crop_left_offset = 0
            bw.PutUe((padded_w - crop_target_w) / 2U);
            bw.PutUe(0);  // frame_crop_top_offset = 0
            bw.PutUe((padded_h - crop_target_h) / 2U);
        } else {
            bw.PutBit(0);  // frame_cropping_flag = 0
        }

        // vui_parameters()
        bw.PutBit(1);  // vui_parameters_present_flag = 1
        bw.PutBit(0);  // aspect_ratio_info_present_flag = 0
        bw.PutBit(0);  // overscan_info_present_flag = 0

        const AVColorRange av_range = AvColorRangeFromC2(params.color_range);
        const AVColorPrimaries av_prim = AvColorPrimariesFromC2(params.color_primaries);
        const AVColorTransferCharacteristic av_trc = AvColorTransferFromC2(params.color_transfer);
        const AVColorSpace av_spc = AvColorSpaceFromC2(params.color_matrix, params.color_primaries);
        const bool has_color_desc =
                (av_prim != AVCOL_PRI_UNSPECIFIED || av_trc != AVCOL_TRC_UNSPECIFIED ||
                 av_spc != AVCOL_SPC_UNSPECIFIED);
        const bool has_video_signal = (av_range != AVCOL_RANGE_UNSPECIFIED || has_color_desc);
        bw.PutBit(has_video_signal ? 1U : 0U);  // video_signal_type_present_flag
        if (has_video_signal) {
            bw.PutBits(5U, 3);                                  // video_format = 5 (Unspecified)
            bw.PutBit(av_range == AVCOL_RANGE_JPEG ? 1U : 0U);  // video_full_range_flag
            bw.PutBit(has_color_desc ? 1U : 0U);                // colour_description_present_flag
            if (has_color_desc) {
                bw.PutBits(static_cast<uint32_t>(av_prim), 8);
                bw.PutBits(static_cast<uint32_t>(av_trc), 8);
                bw.PutBits(static_cast<uint32_t>(av_spc), 8);
            }
        }

        bw.PutBit(0);  // chroma_loc_info_present_flag = 0
        bw.PutBit(0);  // timing_info_present_flag = 0
        bw.PutBit(0);  // nal_hrd_parameters_present_flag = 0
        bw.PutBit(0);  // vcl_hrd_parameters_present_flag = 0
        bw.PutBit(0);  // pic_struct_present_flag = 0
        bw.PutBit(1);  // bitstream_restriction_flag = 1
        bw.PutBit(1);  // motion_vectors_over_pic_boundaries_flag = 1
        bw.PutUe(0);   // max_bytes_per_pic_denom = 0 (unlimited)
        bw.PutUe(0);   // max_bits_per_mb_denom = 0 (unlimited, allows I_PCM)
        bw.PutUe(10);  // log2_max_mv_length_horizontal = 10
        bw.PutUe(10);  // log2_max_mv_length_vertical = 10
        bw.PutUe(0);   // max_num_reorder_frames = 0 (zero-latency output)
        bw.PutUe(1);   // max_dec_frame_buffering = 1
        bw.RbspTrailingBits();
        PackH264AnnexBNal(/*nal_ref_idc=*/3, /*nal_type=*/7, bw.Bytes(), out);
    }

    // 2. PPS (nal_ref_idc = 3, nal_unit_type = 8)
    {
        BitWriter bw;
        bw.PutUe(0);       // pic_parameter_set_id = 0
        bw.PutUe(0);       // seq_parameter_set_id = 0
        bw.PutBit(0);      // entropy_coding_mode_flag = 0 (CAVLC)
        bw.PutBit(0);      // bottom_field_pic_order_in_frame_present_flag = 0
        bw.PutUe(0);       // num_slice_groups_minus1 = 0
        bw.PutUe(0);       // num_ref_idx_l0_default_active_minus1 = 0
        bw.PutUe(0);       // num_ref_idx_l1_default_active_minus1 = 0
        bw.PutBit(0);      // weighted_pred_flag = 0
        bw.PutBits(0, 2);  // weighted_bipred_idc = 0
        bw.PutSe(0);       // pic_init_qp_minus26 = 0
        bw.PutSe(0);       // pic_init_qs_minus26 = 0
        bw.PutSe(0);       // chroma_qp_index_offset = 0
        bw.PutBit(1);      // deblocking_filter_control_present_flag = 1
        bw.PutBit(0);      // constrained_intra_pred_flag = 0
        bw.PutBit(0);      // redundant_pic_cnt_present_flag = 0
        bw.RbspTrailingBits();
        PackH264AnnexBNal(/*nal_ref_idc=*/3, /*nal_type=*/8, bw.Bytes(), out);
    }
}

void WriteH264PcmSliceHeader(BitWriter* bw, bool is_idr, uint32_t frame_num, uint32_t idr_pic_id) {
    bw->PutUe(0);                                       // first_mb_in_slice = 0
    bw->PutUe(7);                                       // slice_type = 7 (all-I slice)
    bw->PutUe(0);                                       // pic_parameter_set_id = 0
    bw->PutBits(is_idr ? 0U : (frame_num & 0x0FU), 4);  // frame_num
    if (is_idr) {
        bw->PutUe(idr_pic_id & 0xFFFFU);  // idr_pic_id
        bw->PutBit(0);                    // no_output_of_prior_pics_flag = 0
        bw->PutBit(0);                    // long_term_reference_flag = 0
    } else {
        bw->PutBit(0);  // adaptive_ref_pic_marking_mode_flag = 0
    }
    bw->PutSe(0);  // slice_qp_delta = 0
    bw->PutUe(1);  // disable_deblocking_filter_idc = 1 (bit-exact lossless I_PCM)
}

template <typename SampleT, uint32_t kBitDepth>
std::vector<uint8_t> EncodeH264PcmFrameImpl(const SampleT* src, const H264PcmFrameParams& params,
                                            uint32_t profile_idc, uint32_t stride_uv,
                                            uint32_t rows_uv) {
    const uint32_t stride_y =
            params.coded_width >= params.width ? params.coded_width : params.width;
    const uint32_t rows_y =
            params.coded_height >= params.height ? params.coded_height : params.height;
    const uint32_t vis_y_w = std::min(params.width, stride_y);
    const uint32_t vis_y_h = std::min(params.height, rows_y);
    const uint32_t vis_uv_w = std::min<uint32_t>((params.width + 1U) / 2U, stride_uv);
    const uint32_t vis_uv_h = std::min<uint32_t>((params.height + 1U) / 2U, rows_uv);

    const uint32_t crop_target_w = std::max<uint32_t>(2U, (params.width + 1U) & ~1U);
    const uint32_t crop_target_h = std::max<uint32_t>(2U, (params.height + 1U) & ~1U);
    const uint32_t mbs_w = (crop_target_w + 15U) / 16U;
    const uint32_t mbs_h = (crop_target_h + 15U) / 16U;

    std::vector<uint8_t> packet;
    if (params.include_headers) {
        BuildH264PcmHeaders(params, profile_idc, kBitDepth, crop_target_w, crop_target_h, mbs_w,
                            mbs_h, &packet);
    }

    const SampleT* y_plane = src;
    const SampleT* u_plane = y_plane + static_cast<size_t>(stride_y) * rows_y;
    const SampleT* v_plane = u_plane + static_cast<size_t>(stride_uv) * rows_uv;

    BitWriter slice_bw;
    constexpr size_t kBytesPerMb = kBitDepth == 8U ? 386U : 482U;
    slice_bw.ReserveBytes(static_cast<size_t>(mbs_w) * mbs_h * kBytesPerMb + 16U);
    WriteH264PcmSliceHeader(&slice_bw, params.is_idr, params.frame_num, params.idr_pic_id);

    constexpr uint32_t kMaxSample = (1U << kBitDepth) - 1U;
    constexpr uint32_t kNeutralChroma = 1U << (kBitDepth - 1U);
    auto emit_plane = [&](const SampleT* plane, uint32_t block_size, uint32_t cx, uint32_t cy,
                          uint32_t stride, uint32_t vis_w, uint32_t vis_h, uint32_t fallback,
                          uint8_t** dst8) {
        for (uint32_t dy = 0; dy < block_size; ++dy) {
            const uint32_t sy = vis_h > 0U ? std::min(cy * block_size + dy, vis_h - 1U) : 0U;
            for (uint32_t dx = 0; dx < block_size; ++dx) {
                const uint32_t sx = vis_w > 0U ? std::min(cx * block_size + dx, vis_w - 1U) : 0U;
                const uint32_t sample =
                        (vis_w > 0U && vis_h > 0U)
                                ? std::min<uint32_t>(plane[static_cast<size_t>(sy) * stride + sx],
                                                     kMaxSample)
                                : fallback;
                if constexpr (kBitDepth == 8U) {
                    *(*dst8)++ = static_cast<uint8_t>(sample);
                } else {
                    slice_bw.PutBits(sample, static_cast<int>(kBitDepth));
                }
            }
        }
    };

    std::array<uint8_t, 384> pcm_block{};
    for (uint32_t cy = 0; cy < mbs_h; ++cy) {
        for (uint32_t cx = 0; cx < mbs_w; ++cx) {
            slice_bw.PutUe(25);  // mb_type = 25 (I_PCM)
            slice_bw.AlignZeroBits();

            uint8_t* dst8 = pcm_block.data();
            emit_plane(y_plane, 16U, cx, cy, stride_y, vis_y_w, vis_y_h, 0U, &dst8);
            emit_plane(u_plane, 8U, cx, cy, stride_uv, vis_uv_w, vis_uv_h, kNeutralChroma, &dst8);
            emit_plane(v_plane, 8U, cx, cy, stride_uv, vis_uv_w, vis_uv_h, kNeutralChroma, &dst8);
            if constexpr (kBitDepth == 8U) {
                slice_bw.AppendBytes(pcm_block.data(), pcm_block.size());
            }
        }
    }
    slice_bw.RbspTrailingBits();
    PackH264AnnexBNal(/*nal_ref_idc=*/3, params.is_idr ? 5U : 1U, slice_bw.Bytes(), &packet);
    return packet;
}

}  // namespace

std::vector<uint8_t> EncodeH264PcmFrame(const uint8_t* i420, const H264PcmFrameParams& params) {
    if (i420 == nullptr || params.width == 0U || params.height == 0U) {
        return {};
    }
    const uint32_t stride_y =
            params.coded_width >= params.width ? params.coded_width : params.width;
    const uint32_t rows_y =
            params.coded_height >= params.height ? params.coded_height : params.height;
    const uint32_t profile_idc =
            (params.profile_idc == 66U || params.profile_idc == 77U || params.profile_idc == 100U)
                    ? params.profile_idc
                    : 66U;
    return EncodeH264PcmFrameImpl<uint8_t, 8U>(i420, params, profile_idc, stride_y / 2U,
                                               rows_y / 2U);
}

std::vector<uint8_t> EncodeH264PcmFrame10Bit(const uint16_t* yuv420p10,
                                             const H264PcmFrameParams& params) {
    if (yuv420p10 == nullptr || params.width == 0U || params.height == 0U) {
        return {};
    }
    const uint32_t stride_y =
            params.coded_width >= params.width ? params.coded_width : params.width;
    const uint32_t rows_y =
            params.coded_height >= params.height ? params.coded_height : params.height;
    return EncodeH264PcmFrameImpl<uint16_t, 10U>(yuv420p10, params, /*profile_idc=*/110U,
                                                 (stride_y + 1U) / 2U, (rows_y + 1U) / 2U);
}

}  // namespace goldfish::media
