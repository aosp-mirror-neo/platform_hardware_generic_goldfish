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
#include <memory>

#include "goldfish/media/GoldfishMediaDefs.h"
#include "goldfish/media/MediaCodec.h"
#include "goldfish/media/media_codec_options.h"

namespace goldfish::media {

// Host video encoder handling all guest encoder instances
// (c2.goldfish.{vp8,vp9,h264,hevc,av1}.encoder).
//
// Wire protocol over the 1 MiB slot (parameter block at +0, return block at
// +256, payload/output at guest-supplied slot-relative offsets):
//
//   InitContext (0):
//     param[0]  = session_id
//     param[1]  = width
//     param[2]  = height
//     param[3]  = bitrate_bps
//     param[4]  = fps
//     param[5]  = gop_size (sync frame period in frames)
//     param[6]  = bitrate_mode (0 = VBR, 1 = CBR, 2 = CQ)
//     param[7]  = color_range (C2Color::range_t, 0 = unspecified)
//     param[8]  = color_primaries (C2Color::primaries_t, 0 = unspecified)
//     param[9]  = color_transfer (C2Color::transfer_t, 0 = unspecified)
//     param[10] = color_matrix (C2Color::matrix_t, 0 = unspecified)
//     param[11] = profile (codec-native profile id, 0 = auto)
//     param[12] = level (codec-native level idc, 0 = auto)
//     param[13] = bit_depth (0 or 8 = 8-bit, 10 = 10-bit)
//     ret + 0   = int32_t status (0 = ok, < 0 = error)
//
//   DestroyContext (1):
//     param[0] = session_id
//
//   DecodeImage (2) [Encode frame]:
//     param[0]  = session_id
//     param[1]  = data_offset (slot-relative input buffer)
//     param[2]  = data_size
//     param[3]  = pts_us
//     param[4]  = flags (bit 0 = kFlagKeyFrame, bit 2 = kFlagUseHostColorBuffer,
//                        bit 3 = kFlagInlineOutput, bit 4 = kFlagEndOfStream,
//                        bits 8..15 = kInputFormat*)
//     param[5]  = bitrate_bps (dynamic bitrate update, 0 = unchanged)
//     param[6]  = width       (dynamic width update, 0 = unchanged)
//     param[7]  = height      (dynamic height update, 0 = unchanged)
//     param[8]  = host_color_buffer_id (low 32) | (buf_width << 32)
//     param[9]  = buf_height (low 32) | (transfer_size << 32)
//     param[11] = dst_offset  (slot-relative inline output buffer when kFlagInlineOutput)
//     ret + 0   = int32_t status (0 = ok, -2 = kStatusColorBufferReadFailed, < 0 = error)
//     ret + 4   = uint32_t ack_flags (bit 3 = kFlagInlineOutput when inline output is active)
//     ret + 8   = uint32_t queued_packets (remaining after any inline packet)
//     ret + 16  = uint32_t inline_packet_size (0 if none)
//     ret + 24  = uint32_t inline_pkt_flags
//     ret + 32  = uint64_t inline_pts_us
//
//   GetImage (3) [Pop next encoded packet]:
//     param[0] = session_id
//     param[7] = dst_offset (slot-relative output buffer, offset 56)
//     ret + 0  = int32_t status (0 = packet written, 1 = empty, < 0 = error)
//     ret + 8  = uint32_t packet_size
//     ret + 16 = uint32_t pkt_flags (bit 0 = kFlagKeyFrame, bit 1 = kFlagCodecConfig)
//     ret + 24 = uint64_t pts_us
//
//   Flush (4) / Reset (5):
//     param[0] = session_id
//     ret + 0  = int32_t status (0 = ok)
class MediaVideoEncoder : public MediaCodec {
  public:
    static constexpr uint32_t kFlagKeyFrame = 1U << 0;
    static constexpr uint32_t kFlagCodecConfig = 1U << 1;
    static constexpr uint32_t kFlagUseHostColorBuffer = 1U << 2;
    static constexpr uint32_t kFlagInlineOutput = 1U << 3;
    static constexpr uint32_t kFlagEndOfStream = 1U << 4;

    static constexpr uint32_t kInputFormatShift = 8;
    static constexpr uint32_t kInputFormatMask = 0xFFU;
    static constexpr uint32_t kInputFormatI420 = 0;
    static constexpr uint32_t kInputFormatNv12 = 1;
    static constexpr uint32_t kInputFormatYv12 = 2;
    static constexpr uint32_t kInputFormatRgba = 3;
    static constexpr uint32_t kInputFormatBgra = 4;
    static constexpr uint32_t kInputFormatP010 = 5;
    static constexpr uint32_t kInputFormatAbgr2101010 = 6;
    static constexpr uint32_t kInputFormatYuv420p10 = 7;

    static constexpr int32_t kStatusColorBufferReadFailed = -2;

    // Maps a guest/Codec2 decimal AV1 level (20..73, where major = level / 10 in
    // 2..7 and minor = level % 10 in 0..3) onto the AV1 bitstream seq_level_idx
    // (0..23), or returns -1 when unset or out of range.
    static constexpr int Av1SeqLevelIdxFromGuestLevel(uint32_t guest_level) {
        if (guest_level >= 20U && guest_level <= 73U && (guest_level % 10U) <= 3U) {
            return static_cast<int>(((guest_level / 10U) - 2U) * 4U + (guest_level % 10U));
        }
        return -1;
    }

    static std::unique_ptr<MediaVideoEncoder> Create(MediaCodecOptions options = {});

    virtual void SetForceH264PcmForTesting(bool /*force*/) {}

    ~MediaVideoEncoder() override = default;
};

}  // namespace goldfish::media
