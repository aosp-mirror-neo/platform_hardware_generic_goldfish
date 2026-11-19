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

#include "hevc_pcm_encoder.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "rbsp_bit_writer.h"

namespace goldfish::media {
namespace {

using BitWriter = RbspBitWriter;

void WriteProfileTierLevel(BitWriter* bw, uint32_t level_idc) {
    bw->PutBits(0, 2);  // general_profile_space = 0
    bw->PutBit(0);      // general_tier_flag = 0
    bw->PutBits(1, 5);  // general_profile_idc = 1 (Main)
    for (int i = 0; i < 32; ++i) {
        bw->PutBit(i == 1 ? 1 : 0);  // general_profile_compatibility_flag[1] = 1
    }
    bw->PutBit(1);  // general_progressive_source_flag
    bw->PutBit(0);  // general_interlaced_source_flag
    bw->PutBit(0);  // general_non_packed_constraint_flag
    bw->PutBit(1);  // general_frame_only_constraint_flag
    for (int i = 0; i < 44; ++i) {
        bw->PutBit(0);  // general_reserved_zero_44bits
    }
    const uint32_t clamped_level = (level_idc >= 30U && level_idc <= 255U) ? level_idc : 120U;
    bw->PutBits(clamped_level, 8);  // general_level_idc
}

void PackHevcAnnexBNal(uint8_t nal_type, const std::vector<uint8_t>& rbsp,
                       std::vector<uint8_t>* out) {
    out->push_back(0x00);
    out->push_back(0x00);
    out->push_back(0x00);
    out->push_back(0x01);
    out->push_back(static_cast<uint8_t>((nal_type << 1) & 0x7E));
    out->push_back(0x01);  // nuh_layer_id = 0, nuh_temporal_id_plus1 = 1
    AppendRbspWithEmulationPrevention(rbsp, out);
}

void BuildHevcPcmHeaders(uint32_t width, uint32_t height, uint32_t level_idc,
                         std::vector<uint8_t>* out) {
    const uint32_t padded_w = (width + 15U) & ~15U;
    const uint32_t padded_h = (height + 15U) & ~15U;

    // 1. VPS (NAL 32)
    {
        BitWriter bw;
        bw.PutBits(0, 4);        // vps_video_parameter_set_id = 0
        bw.PutBits(3, 2);        // vps_base_layer_internal_flag=1, vps_base_layer_available_flag=1
        bw.PutBits(0, 6);        // vps_max_layers_minus1 = 0
        bw.PutBits(0, 3);        // vps_max_sub_layers_minus1 = 0
        bw.PutBit(1);            // vps_temporal_id_nesting_flag = 1
        bw.PutBits(0xFFFF, 16);  // vps_reserved_0xffff_16bits
        WriteProfileTierLevel(&bw, level_idc);
        bw.PutBit(0);      // vps_sub_layer_ordering_info_present_flag = 0
        bw.PutUe(1);       // vps_max_dec_pic_buffering_minus1[0] = 1
        bw.PutUe(0);       // vps_max_num_reorder_pics[0] = 0
        bw.PutUe(0);       // vps_max_latency_increase_plus1[0] = 0
        bw.PutBits(0, 6);  // vps_max_layer_id = 0
        bw.PutUe(0);       // vps_num_layer_sets_minus1 = 0
        bw.PutBit(0);      // vps_timing_info_present_flag = 0
        bw.PutBit(0);      // vps_extension_flag = 0
        bw.RbspTrailingBits();
        PackHevcAnnexBNal(32, bw.Bytes(), out);
    }

    // 2. SPS (NAL 33)
    {
        BitWriter bw;
        bw.PutBits(0, 4);  // sps_video_parameter_set_id = 0
        bw.PutBits(0, 3);  // sps_max_sub_layers_minus1 = 0
        bw.PutBit(1);      // sps_temporal_id_nesting_flag = 1
        WriteProfileTierLevel(&bw, level_idc);
        bw.PutUe(0);  // sps_seq_parameter_set_id = 0
        bw.PutUe(1);  // chroma_format_idc = 1 (4:2:0)
        bw.PutUe(padded_w);
        bw.PutUe(padded_h);
        if (padded_w != width || padded_h != height) {
            bw.PutBit(1);  // conformance_window_flag = 1
            bw.PutUe(0);   // conf_win_left_offset
            bw.PutUe((padded_w - width) / 2U);
            bw.PutUe(0);  // conf_win_top_offset
            bw.PutUe((padded_h - height) / 2U);
        } else {
            bw.PutBit(0);  // conformance_window_flag = 0
        }
        bw.PutUe(0);       // bit_depth_luma_minus8 = 0
        bw.PutUe(0);       // bit_depth_chroma_minus8 = 0
        bw.PutUe(4);       // log2_max_pic_order_cnt_lsb_minus4 = 4
        bw.PutBit(0);      // sps_sub_layer_ordering_info_present_flag = 0
        bw.PutUe(1);       // sps_max_dec_pic_buffering_minus1[0] = 1
        bw.PutUe(0);       // sps_max_num_reorder_pics[0] = 0
        bw.PutUe(0);       // sps_max_latency_increase_plus1[0] = 0
        bw.PutUe(0);       // log2_min_luma_coding_block_size_minus3 = 0 (8x8)
        bw.PutUe(1);       // log2_diff_max_min_luma_coding_block_size = 1 (16x16 CTU)
        bw.PutUe(0);       // log2_min_luma_transform_block_size_minus2 = 0 (4x4)
        bw.PutUe(2);       // log2_diff_max_min_luma_transform_block_size = 2 (16x16)
        bw.PutUe(0);       // max_transform_hierarchy_depth_inter = 0
        bw.PutUe(0);       // max_transform_hierarchy_depth_intra = 0
        bw.PutBit(0);      // scaling_list_enabled_flag = 0
        bw.PutBit(0);      // amp_enabled_flag = 0
        bw.PutBit(0);      // sample_adaptive_offset_enabled_flag = 0 (no SAO bits!)
        bw.PutBit(1);      // pcm_enabled_flag = 1
        bw.PutBits(7, 4);  // pcm_sample_bit_depth_luma_minus1 = 7 (8-bit)
        bw.PutBits(7, 4);  // pcm_sample_bit_depth_chroma_minus1 = 7 (8-bit)
        bw.PutUe(1);       // log2_min_pcm_luma_coding_block_size_minus3 = 1 (16x16)
        bw.PutUe(0);       // log2_diff_max_min_pcm_luma_coding_block_size = 0 (16x16)
        bw.PutBit(1);      // pcm_loop_filter_disabled_flag = 1
        bw.PutUe(0);       // num_short_term_ref_pic_sets = 0
        bw.PutBit(0);      // long_term_ref_pics_present_flag = 0
        bw.PutBit(0);      // sps_temporal_mvp_enabled_flag = 0
        bw.PutBit(0);      // strong_intra_smoothing_enabled_flag = 0
        bw.PutBit(0);      // vui_parameters_present_flag = 0
        bw.PutBit(0);      // sps_extension_present_flag = 0
        bw.RbspTrailingBits();
        PackHevcAnnexBNal(33, bw.Bytes(), out);
    }

    // 3. PPS (NAL 34)
    {
        BitWriter bw;
        bw.PutUe(0);       // pps_pic_parameter_set_id = 0
        bw.PutUe(0);       // pps_seq_parameter_set_id = 0
        bw.PutBit(0);      // dependent_slice_segments_enabled_flag = 0
        bw.PutBit(0);      // output_flag_present_flag = 0
        bw.PutBits(0, 3);  // num_extra_slice_header_bits = 0
        bw.PutBit(0);      // sign_data_hiding_enabled_flag = 0
        bw.PutBit(0);      // cabac_init_present_flag = 0
        bw.PutUe(0);       // num_ref_idx_l0_default_active_minus1 = 0
        bw.PutUe(0);       // num_ref_idx_l1_default_active_minus1 = 0
        bw.PutSe(0);       // init_qp_minus26 = 0 (slice_qp = 26)
        bw.PutBit(0);      // constrained_intra_pred_flag = 0
        bw.PutBit(0);      // transform_skip_enabled_flag = 0
        bw.PutBit(0);      // cu_qp_delta_enabled_flag = 0
        bw.PutSe(0);       // pps_cb_qp_offset = 0
        bw.PutSe(0);       // pps_cr_qp_offset = 0
        bw.PutBit(0);      // pps_slice_chroma_qp_offsets_present_flag = 0
        bw.PutBit(0);      // weighted_pred_flag = 0
        bw.PutBit(0);      // weighted_bipred_flag = 0
        bw.PutBit(0);      // transquant_bypass_enable_flag = 0
        bw.PutBit(0);      // tiles_enabled_flag = 0
        bw.PutBit(0);      // entropy_coding_sync_enabled_flag = 0
        bw.PutBit(0);      // pps_loop_filter_across_slices_enabled_flag = 0
        bw.PutBit(1);      // deblocking_filter_control_present_flag = 1
        bw.PutBit(0);      // deblocking_filter_override_enabled_flag = 0
        bw.PutBit(1);      // pps_deblocking_filter_disabled_flag = 1
        bw.PutBit(0);      // pps_scaling_list_data_present_flag = 0
        bw.PutBit(0);      // lists_modification_present_flag = 0
        bw.PutUe(0);       // log2_parallel_merge_level_minus2 = 0
        bw.PutBit(0);      // slice_segment_header_extension_present_flag = 0
        bw.PutBit(0);      // pps_extension_present_flag = 0
        bw.RbspTrailingBits();
        PackHevcAnnexBNal(34, bw.Bytes(), out);
    }
}

}  // namespace

std::vector<uint8_t> EncodeHevcPcmFrame(const uint8_t* i420, uint32_t width, uint32_t height,
                                        uint32_t coded_width, uint32_t coded_height,
                                        uint32_t level_idc) {
    // LPS range table for ((range >> 6) & 3) == 3, indexed by pStateIdx (0..63).
    static constexpr std::array<uint8_t, 64> kLpsRangeRow3 = {
        240, 227, 216, 205, 195, 185, 175, 166, 158, 150, 142, 135, 128, 122, 116, 110,
        104, 99,  94,  89,  85,  80,  76,  72,  69,  65,  62,  59,  56,  53,  50,  48,
        45,  43,  41,  39,  37,  35,  33,  31,  30,  28,  27,  25,  24,  23,  22,  21,
        20,  19,  18,  17,  16,  15,  14,  14,  13,  12,  12,  11,  11,  10,  9,   2};

    std::vector<uint8_t> packet;
    BuildHevcPcmHeaders(width, height, level_idc, &packet);

    const uint32_t ctu_cols = (width + 15U) / 16U;
    const uint32_t ctu_rows = (height + 15U) / 16U;

    const uint8_t* y_plane = i420;
    const uint32_t uv_w = coded_width / 2U;
    const uint32_t uv_h = coded_height / 2U;
    const uint8_t* u_plane = y_plane + static_cast<size_t>(coded_width) * coded_height;
    const uint8_t* v_plane = u_plane + static_cast<size_t>(uv_w) * uv_h;

    // IDR_W_RADL (NAL 19) slice header + I_PCM CTUs
    BitWriter slice_bw;
    slice_bw.PutBit(1);  // first_slice_segment_in_pic_flag = 1
    slice_bw.PutBit(0);  // no_output_of_prior_pics_flag = 0
    slice_bw.PutUe(0);   // slice_pic_parameter_set_id = 0
    slice_bw.PutUe(2);   // slice_type = 2 (HEVC_SLICE_I)
    slice_bw.PutSe(0);   // slice_qp_delta = 0 (slice_qp = 26)
    slice_bw.RbspTrailingBits();

    uint32_t ctu_idx = 0;
    std::array<uint8_t, 384> pcm_block{};
    for (uint32_t cy = 0; cy < ctu_rows; ++cy) {
        for (uint32_t cx = 0; cx < ctu_cols; ++cx, ++ctu_idx) {
            const size_t p_idx = std::min<size_t>(ctu_idx, 62);
            const uint32_t start_range = (ctu_idx == 0) ? 510U : 508U;
            const uint32_t r1 = start_range - kLpsRangeRow3[p_idx];
            const uint16_t w = static_cast<uint16_t>((r1 - 1U) << 7);
            const uint8_t cabac_prefix[2] = {static_cast<uint8_t>(w >> 8),
                                             static_cast<uint8_t>(w & 0xFF)};
            slice_bw.AppendBytes(cabac_prefix, 2);

            // Fill 16x16 luma + 8x8 Cb + 8x8 Cr PCM samples.
            uint8_t* dst = pcm_block.data();
            for (uint32_t dy = 0; dy < 16; ++dy) {
                const uint32_t sy = std::min(cy * 16U + dy, coded_height - 1U);
                for (uint32_t dx = 0; dx < 16; ++dx) {
                    const uint32_t sx = std::min(cx * 16U + dx, coded_width - 1U);
                    *dst++ = y_plane[static_cast<size_t>(sy) * coded_width + sx];
                }
            }
            for (uint32_t dy = 0; dy < 8; ++dy) {
                const uint32_t sy = std::min(cy * 8U + dy, uv_h > 0 ? uv_h - 1U : 0U);
                for (uint32_t dx = 0; dx < 8; ++dx) {
                    const uint32_t sx = std::min(cx * 8U + dx, uv_w > 0 ? uv_w - 1U : 0U);
                    *dst++ = (uv_w > 0 && uv_h > 0) ? u_plane[static_cast<size_t>(sy) * uv_w + sx]
                                                    : 128U;
                }
            }
            for (uint32_t dy = 0; dy < 8; ++dy) {
                const uint32_t sy = std::min(cy * 8U + dy, uv_h > 0 ? uv_h - 1U : 0U);
                for (uint32_t dx = 0; dx < 8; ++dx) {
                    const uint32_t sx = std::min(cx * 8U + dx, uv_w > 0 ? uv_w - 1U : 0U);
                    *dst++ = (uv_w > 0 && uv_h > 0) ? v_plane[static_cast<size_t>(sy) * uv_w + sx]
                                                    : 128U;
                }
            }
            slice_bw.AppendBytes(pcm_block.data(), pcm_block.size());
        }
    }
    // After the final CTU's 384 PCM bytes, end_of_slice_flag = 1 + RBSP stop bit.
    // Must satisfy (508 << 17) <= c->low <= (510 << 17) so ff_init_cabac_decoder
    // succeeds (c->low <= 510 << 17) and get_cabac_terminate returns 1.
    const uint8_t end_of_slice[3] = {0xFE, 0x80, 0x00};
    slice_bw.AppendBytes(end_of_slice, sizeof(end_of_slice));
    PackHevcAnnexBNal(19, slice_bw.Bytes(), &packet);
    return packet;
}

}  // namespace goldfish::media
