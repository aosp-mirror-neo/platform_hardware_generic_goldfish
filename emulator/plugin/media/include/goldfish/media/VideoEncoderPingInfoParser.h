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
#include <cstring>

#include "goldfish/media/MediaVideoEncoder.h"

namespace goldfish::media {

// Shared parser/writer for the guest <-> host video encoder slot parameter and
// return blocks. Used by both MediaVideoEncoder and the HalPlug media_device
// transport so field offsets are defined in one place.
class VideoEncoderPingInfoParser {
  public:
    static constexpr size_t kParamBlockSize = 256;
    static constexpr size_t kReturnBlockOffset = 256;
    static constexpr size_t kReturnBlockSize = 256;
    static constexpr size_t kMinSlotBytes = kReturnBlockOffset + kReturnBlockSize;

    // Common parameter offset.
    static constexpr size_t kSessionIdOffset = 0;

    // InitContext parameter offsets.
    static constexpr size_t kInitWidthOffset = 8;
    static constexpr size_t kInitHeightOffset = 16;
    static constexpr size_t kInitBitrateOffset = 24;
    static constexpr size_t kInitFpsOffset = 32;
    static constexpr size_t kInitGopSizeOffset = 40;
    static constexpr size_t kInitBitrateModeOffset = 48;
    static constexpr size_t kInitColorRangeOffset = 56;
    static constexpr size_t kInitColorPrimariesOffset = 64;
    static constexpr size_t kInitColorTransferOffset = 72;
    static constexpr size_t kInitColorMatrixOffset = 80;
    static constexpr size_t kInitProfileOffset = 88;
    static constexpr size_t kInitLevelOffset = 96;
    static constexpr size_t kInitBitDepthOffset = 104;

    // DecodeImage (encode frame) parameter offsets.
    static constexpr size_t kEncodeDataOffsetField = 8;
    static constexpr size_t kEncodeDataSizeField = 16;
    static constexpr size_t kEncodePtsUsOffset = 24;
    static constexpr size_t kEncodeFlagsOffset = 32;
    static constexpr size_t kEncodeBitrateOffset = 40;
    static constexpr size_t kEncodeWidthOffset = 48;
    static constexpr size_t kEncodeHeightOffset = 56;
    static constexpr size_t kEncodeColorBufferMeta0Offset = 64;
    static constexpr size_t kEncodeColorBufferMeta1Offset = 72;
    static constexpr size_t kEncodeInlineOutputOffsetField = 88;

    // GetImage (pop encoded packet) parameter offsets.
    static constexpr size_t kGetPacketOutputOffsetField = 56;

    // Return block offsets (relative to slot + kReturnBlockOffset).
    static constexpr size_t kRetStatusOffset = 0;
    static constexpr size_t kRetAckFlagsOffset = 4;
    static constexpr size_t kRetEncodeQueuedPacketsOffset = 8;
    static constexpr size_t kRetEncodeInlinePacketSizeOffset = 16;
    static constexpr size_t kRetEncodeInlineFlagsOffset = 24;
    static constexpr size_t kRetEncodeInlinePtsUsOffset = 32;

    static constexpr size_t kRetGetPacketSizeOffset = 8;
    static constexpr size_t kRetGetPacketFlagsOffset = 16;
    static constexpr size_t kRetGetPacketPtsUsOffset = 24;

    struct InitParams {
        uint64_t session_id = 0;
        uint64_t width_raw = 0;
        uint64_t height_raw = 0;
        uint64_t bitrate_raw = 0;
        uint64_t fps_raw = 0;
        uint64_t gop_raw = 0;
        uint32_t bitrate_mode = 0;
        uint32_t color_range = 0;
        uint32_t color_primaries = 0;
        uint32_t color_transfer = 0;
        uint32_t color_matrix = 0;
        uint32_t profile = 0;
        uint32_t level = 0;
        uint32_t bit_depth = 0;
    };

    struct ColorBufferReadParams {
        uint32_t resource_id = 0;
        uint32_t buf_width = 0;
        uint32_t buf_height = 0;
        uint32_t transfer_size = 0;
    };

    struct EncodeParams {
        uint64_t session_id = 0;
        uint64_t data_offset = 0;
        uint64_t data_size = 0;
        uint64_t pts_us = 0;
        uint32_t flags = 0;
        uint32_t bitrate_bps = 0;
        uint64_t width_raw = 0;
        uint64_t height_raw = 0;
        ColorBufferReadParams color_buffer;
        uint64_t inline_output_offset = 0;
    };

    struct GetPacketParams {
        uint64_t session_id = 0;
        uint64_t dst_offset = 0;
    };

    static uint64_t ParseSessionId(const void* slot) {
        return ReadAt<uint64_t>(static_cast<const uint8_t*>(slot), kSessionIdOffset);
    }

    static InitParams ParseInitParams(const void* slot) {
        const auto* base = static_cast<const uint8_t*>(slot);
        InitParams p;
        p.session_id = ReadAt<uint64_t>(base, kSessionIdOffset);
        p.width_raw = ReadAt<uint64_t>(base, kInitWidthOffset);
        p.height_raw = ReadAt<uint64_t>(base, kInitHeightOffset);
        p.bitrate_raw = ReadAt<uint64_t>(base, kInitBitrateOffset);
        p.fps_raw = ReadAt<uint64_t>(base, kInitFpsOffset);
        p.gop_raw = ReadAt<uint64_t>(base, kInitGopSizeOffset);
        p.bitrate_mode = static_cast<uint32_t>(ReadAt<uint64_t>(base, kInitBitrateModeOffset));
        p.color_range = static_cast<uint32_t>(ReadAt<uint64_t>(base, kInitColorRangeOffset));
        p.color_primaries =
                static_cast<uint32_t>(ReadAt<uint64_t>(base, kInitColorPrimariesOffset));
        p.color_transfer = static_cast<uint32_t>(ReadAt<uint64_t>(base, kInitColorTransferOffset));
        p.color_matrix = static_cast<uint32_t>(ReadAt<uint64_t>(base, kInitColorMatrixOffset));
        p.profile = static_cast<uint32_t>(ReadAt<uint64_t>(base, kInitProfileOffset));
        p.level = static_cast<uint32_t>(ReadAt<uint64_t>(base, kInitLevelOffset));
        p.bit_depth = static_cast<uint32_t>(ReadAt<uint64_t>(base, kInitBitDepthOffset));
        return p;
    }

    static bool RequestsColorBufferRead(const void* params) {
        const auto flags = static_cast<uint32_t>(
                ReadAt<uint64_t>(static_cast<const uint8_t*>(params), kEncodeFlagsOffset));
        return (flags & MediaVideoEncoder::kFlagUseHostColorBuffer) != 0;
    }

    static ColorBufferReadParams ParseColorBufferReadParams(const void* params) {
        const auto* base = static_cast<const uint8_t*>(params);
        const uint64_t meta0 = ReadAt<uint64_t>(base, kEncodeColorBufferMeta0Offset);
        const uint64_t meta1 = ReadAt<uint64_t>(base, kEncodeColorBufferMeta1Offset);
        return ColorBufferReadParams{
            .resource_id = static_cast<uint32_t>(meta0 & 0xFFFFFFFFULL),
            .buf_width = static_cast<uint32_t>(meta0 >> 32),
            .buf_height = static_cast<uint32_t>(meta1 & 0xFFFFFFFFULL),
            .transfer_size = static_cast<uint32_t>(meta1 >> 32),
        };
    }

    static EncodeParams ParseEncodeParams(const void* slot) {
        const auto* base = static_cast<const uint8_t*>(slot);
        EncodeParams p;
        p.session_id = ReadAt<uint64_t>(base, kSessionIdOffset);
        p.data_offset = ReadAt<uint64_t>(base, kEncodeDataOffsetField);
        p.data_size = ReadAt<uint64_t>(base, kEncodeDataSizeField);
        p.pts_us = ReadAt<uint64_t>(base, kEncodePtsUsOffset);
        p.flags = static_cast<uint32_t>(ReadAt<uint64_t>(base, kEncodeFlagsOffset));
        p.bitrate_bps = static_cast<uint32_t>(ReadAt<uint64_t>(base, kEncodeBitrateOffset));
        p.width_raw = ReadAt<uint64_t>(base, kEncodeWidthOffset);
        p.height_raw = ReadAt<uint64_t>(base, kEncodeHeightOffset);
        p.color_buffer = ParseColorBufferReadParams(base);
        p.inline_output_offset = ReadAt<uint64_t>(base, kEncodeInlineOutputOffsetField);
        return p;
    }

    static GetPacketParams ParseGetPacketParams(const void* slot) {
        const auto* base = static_cast<const uint8_t*>(slot);
        return GetPacketParams{
            .session_id = ReadAt<uint64_t>(base, kSessionIdOffset),
            .dst_offset = ReadAt<uint64_t>(base, kGetPacketOutputOffsetField),
        };
    }

    static void SetEncodeDataSize(void* params, uint64_t size) {
        WriteAt<uint64_t>(static_cast<uint8_t*>(params), kEncodeDataSizeField, size);
    }

    static void SetEncodeInlineOutputOffset(void* slot, uint64_t offset) {
        WriteAt<uint64_t>(static_cast<uint8_t*>(slot), kEncodeInlineOutputOffsetField, offset);
    }

    static void SetGetPacketOutputOffset(void* slot, uint64_t offset) {
        WriteAt<uint64_t>(static_cast<uint8_t*>(slot), kGetPacketOutputOffsetField, offset);
    }

    static void WriteStatus(void* slot, int32_t status) {
        WriteAt<int32_t>(ReturnBlock(slot), kRetStatusOffset, status);
    }

    static void WriteEncodeReturn(void* slot, int32_t status, uint32_t ack_flags,
                                  uint32_t queued_packets, uint32_t inline_packet_size,
                                  uint32_t inline_flags, uint64_t inline_pts_us) {
        uint8_t* ret = ReturnBlock(slot);
        WriteAt<int32_t>(ret, kRetStatusOffset, status);
        WriteAt<uint32_t>(ret, kRetAckFlagsOffset, ack_flags);
        WriteAt<uint32_t>(ret, kRetEncodeQueuedPacketsOffset, queued_packets);
        WriteAt<uint32_t>(ret, kRetEncodeInlinePacketSizeOffset, inline_packet_size);
        WriteAt<uint32_t>(ret, kRetEncodeInlineFlagsOffset, inline_flags);
        WriteAt<uint64_t>(ret, kRetEncodeInlinePtsUsOffset, inline_pts_us);
    }

    static void WriteGetPacketReturn(void* slot, int32_t status, uint32_t packet_size,
                                     uint32_t flags, uint64_t pts_us) {
        uint8_t* ret = ReturnBlock(slot);
        WriteAt<int32_t>(ret, kRetStatusOffset, status);
        WriteAt<uint32_t>(ret, kRetAckFlagsOffset, 0);
        WriteAt<uint32_t>(ret, kRetGetPacketSizeOffset, packet_size);
        WriteAt<uint32_t>(ret, kRetGetPacketFlagsOffset, flags);
        WriteAt<uint64_t>(ret, kRetGetPacketPtsUsOffset, pts_us);
    }

    static uint32_t ReadEncodeInlinePacketSize(const void* ret_block) {
        const auto* ret = static_cast<const uint8_t*>(ret_block);
        if (ReadAt<int32_t>(ret, kRetStatusOffset) != 0) {
            return 0;
        }
        return ReadAt<uint32_t>(ret, kRetEncodeInlinePacketSizeOffset);
    }

    static uint32_t ReadGetPacketSize(const void* ret_block) {
        const auto* ret = static_cast<const uint8_t*>(ret_block);
        if (ReadAt<int32_t>(ret, kRetStatusOffset) != 0) {
            return 0;
        }
        return ReadAt<uint32_t>(ret, kRetGetPacketSizeOffset);
    }

  private:
    static uint8_t* ReturnBlock(void* slot) {
        return static_cast<uint8_t*>(slot) + kReturnBlockOffset;
    }

    template <class T>
    static T ReadAt(const uint8_t* base, size_t offset) {
        T val{};
        std::memcpy(&val, base + offset, sizeof(T));
        return val;
    }

    template <class T>
    static void WriteAt(uint8_t* base, size_t offset, T val) {
        std::memcpy(base + offset, &val, sizeof(T));
    }
};

}  // namespace goldfish::media
