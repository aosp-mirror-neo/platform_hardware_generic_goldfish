// Copyright 2019 The Android Open Source Project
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

namespace goldfish::media {

// Maximum width or height accepted for decoded video frames (16K).
constexpr uint32_t kMaxFrameDimension = 16384U;

// Layout of the I420 frames the host hands to the guest, shared with the
// guest's C2 decoders (copyImageData in C2GoldfishAvcDec / HevcDec / VpxDec):
// a Y plane of width * height bytes, then a U plane and a V plane of
// (width / 2) * (height / 2) bytes each. Odd dimensions floor the chroma
// planes (there is no padding row or column).
constexpr size_t I420ChromaPlaneSize(uint32_t width, uint32_t height) {
    return (static_cast<size_t>(width) / 2U) * (static_cast<size_t>(height) / 2U);
}

constexpr size_t I420FrameSize(uint32_t width, uint32_t height) {
    return static_cast<size_t>(width) * static_cast<size_t>(height) +
           2U * I420ChromaPlaneSize(width, height);
}

// Layout of 10-bit planar YUV 4:2:0 frames (VPX_IMG_FMT_I42016, 16-bit
// little-endian samples with 10 significant bits in the LSBs): a Y plane of
// width * height uint16_t samples, followed by U and V planes of
// ceil(width / 2) * ceil(height / 2) uint16_t samples each.
constexpr size_t I42016ChromaPlaneSize(uint32_t width, uint32_t height) {
    return ((static_cast<size_t>(width) + 1U) / 2U) * ((static_cast<size_t>(height) + 1U) / 2U) *
           sizeof(uint16_t);
}

constexpr size_t I42016FrameSize(uint32_t width, uint32_t height) {
    return static_cast<size_t>(width) * static_cast<size_t>(height) * sizeof(uint16_t) +
           2U * I42016ChromaPlaneSize(width, height);
}

// libvpx image format tags returned in VpxPingInfoParser::GetImageParam::fmt;
// part of the guest ABI (device/generic/goldfish/.../goldfish_vpx_defs.h).
constexpr uint32_t kVpxImgFmtI420 = 0x102U;
constexpr uint32_t kVpxImgFmtI42016 = 0x902U;

// These enums are part of the guest ABI and must stay in sync with the guest
// side code (device/generic/goldfish/codecs/goldfish_common/goldfish_media_utils.h).
// The 64-bit ping metadata is laid out as:
//   bits 56..63: MediaCodecType
//   bits  8..15: index of the 1 MiB slot inside the shared region
//   bits  0..7 : MediaOperation
enum class MediaCodecType : uint8_t {
    VP8Codec = 0,
    VP9Codec = 1,
    H264Codec = 2,
    HevcCodec = 3,
    Av1Codec = 4,
    VP8Encoder = 5,
    VP9Encoder = 6,
    H264Encoder = 7,
    HevcEncoder = 8,
    Av1Encoder = 9,
    Max = 10,
};

constexpr bool IsEncoder(MediaCodecType type) {
    return type >= MediaCodecType::VP8Encoder && type < MediaCodecType::Max;
}

enum class MediaOperation : uint8_t {
    InitContext = 0,
    DestroyContext = 1,
    DecodeImage = 2,
    GetImage = 3,
    Flush = 4,
    Reset = 5,
    SendMetadata = 6,
    Max = 7,
};

// Color aspects sent by the guest with MediaOperation::SendMetadata.
struct MetadataParam {
    // input
    uint64_t type;
    uint64_t primaries;
    uint64_t range;
    uint64_t transfer;
};

// The (range, primaries) combinations the host converts correctly
// (gfxstream's YUVConverter has a matrix for each; everything else would be
// rendered with the BT.601 limited-range default, so it is dropped here):
// BT.601 (4) and BT.709 (1) in limited (2) and full (1) range, BT.2020 (6)
// in both ranges. The YUV -> RGB matrix depends on the primaries and the
// range only, so the transfer function (SMPTE 170M, PQ, HLG, ...) is passed
// through without gating on it.
inline bool IsSupportedColorMetadata(const MetadataParam& param) {
    if (param.range != 1 && param.range != 2) {
        return false;
    }
    return param.primaries == 1 || param.primaries == 3 || param.primaries == 4 ||
           param.primaries == 6;
}

// Android ColorAspects primaries (the numbering of MetadataParam::primaries
// and MediaColorMetadata::primaries) for an ffmpeg AVColorSpace (matrix
// coefficients): BT709 (1) -> BT.709 (1); BT470BG (5) and SMPTE170M (6) ->
// BT.601 (4); BT2020_NCL (9) and BT2020_CL (10) -> BT.2020 (6). Returns 0 for
// anything else (unspecified or without a host matrix), which callers treat
// as "keep the current value".
inline uint32_t AndroidPrimariesFromAvColorSpace(uint32_t av_color_space) {
    switch (av_color_space) {
    case 1:
        return 1;
    case 5:
    case 6:
        return 4;
    case 9:
    case 10:
        return 6;
    default:
        return 0;
    }
}

// Same for an ffmpeg AVColorPrimaries: BT709 (1) -> 1, BT470BG (5) and
// SMPTE170M (6) -> 4, BT2020 (9) -> 6, else 0.
inline uint32_t AndroidPrimariesFromAvColorPrimaries(uint32_t av_color_primaries) {
    switch (av_color_primaries) {
    case 1:
        return 1;
    case 5:
    case 6:
        return 4;
    case 9:
        return 6;
    default:
        return 0;
    }
}

// Android ColorAspects transfer numbering (MetadataParam::transfer and
// MediaColorMetadata::transfer) for an ffmpeg AVColorTransferCharacteristic:
// LINEAR (8) -> 1, IEC61966_2_1 / sRGB (13) -> 2, BT709 (1) / SMPTE170M (6) /
// BT2020_10 (14) / BT2020_12 (15) -> 3, GAMMA22 (4) -> 4, GAMMA28 (5) -> 5,
// SMPTE2084 / PQ (16) -> 6, ARIB_STD_B67 / HLG (18) -> 7, SMPTE240M (7) -> 8,
// else 0 (unspecified).
inline uint32_t AndroidTransferFromAvColorTransfer(uint32_t av_color_trc) {
    switch (av_color_trc) {
    case 1:
    case 6:
    case 14:
    case 15:
        return 3;
    case 4:
        return 4;
    case 5:
        return 5;
    case 7:
        return 8;
    case 8:
        return 1;
    case 13:
        return 2;
    case 16:
        return 6;
    case 18:
        return 7;
    default:
        return 0;
    }
}

}  // namespace goldfish::media
