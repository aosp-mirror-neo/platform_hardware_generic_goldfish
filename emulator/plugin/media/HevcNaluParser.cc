// Copyright (C) 2022 The Android Open Source Project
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

#include "goldfish/media/HevcNaluParser.h"

#include <array>

#include "absl/log/log.h"

namespace goldfish::media {

namespace {

const std::array<std::string, 65> kNaluTypesStrings = {
    "0: TRAIL_N",
    "1: TRAIL_R",  // P frame
    "2: TSA_N",
    "3: TSA_R",
    "4: STSA_N",
    "5: STSA_R",
    "6: RADL_N",
    "7: RADL_R",
    "8: RASL_N",
    "9: RASL_R",
    "10: RSV_VCL_N10",
    "11: RSV_VCL_N11",
    "12: RSV_VCL_N12",
    "13: RSV_VCL_N13",
    "14: RSV_VCL_N14",
    "15: RSV_VCL_N15",
    "16: BLA_W_LP",
    "17: BLA_W_RADL",
    "18: BLA_N_LP",
    "19: IDR_W_RADL",
    "20: IDR_N_LP",
    "21: CRA_NUT",
    "22: RSV_IRAP_VCL22",
    "23: RSV_IRAP_VCL23",
    "24: RSV_IRAP_VCL24",
    "25: RSV_IRAP_VCL25",
    "26: RSV_IRAP_VCL26",
    "27: RSV_IRAP_VCL27",
    "28: RSV_IRAP_VCL28",
    "29: RSV_IRAP_VCL29",
    "30: RSV_IRAP_VCL30",
    "31: RSV_IRAP_VCL31",
    "32: VPS(NON-VCL)",
    "33: SPS(NON-VCL)",
    "34: PPS(NON-VCL)",
    "35: AUD_NUT(NON-VCL)",
    "36: EOS_NUT(NON-VCL)",
    "37: EOB_NUT(NON-VCL)",
    "38: FD_NUT(NON-VCL)",
    "39: SEI_PREFIX(NON-VCL)",
    "40: SEI_SUFFIX(NON-VCL)",
    "41: RSV_NVCL41",
    "42: RSV_NVCL42",
    "43: RSV_NVCL43",
    "44: RSV_NVCL44",
    "45: RSV_NVCL45",
    "46: RSV_NVCL46",
    "47: RSV_NVCL47",
    "48: RSV_NVCL48",
    "49: RSV_NVCL49",
    "50: RSV_NVCL50",
    "51: RSV_NVCL51",
    "52: RSV_NVCL52",
    "53: RSV_NVCL53",
    "54: RSV_NVCL54",
    "55: RSV_NVCL55",
    "56: RSV_NVCL56",
    "57: RSV_NVCL57",
    "58: RSV_NVCL58",
    "59: RSV_NVCL59",
    "60: RSV_NVCL60",
    "61: RSV_NVCL61",
    "62: RSV_NVCL62",
    "63: RSV_NVCL63",
    "64: Undefined",
};

}  // namespace

const std::string& HevcNaluParser::NaluTypeToString(HevcNaluType n) {
    const auto idx = static_cast<uint8_t>(n);
    return kNaluTypesStrings[idx < kNaluTypesStrings.size() ? idx : kNaluTypesStrings.size() - 1];
}

bool HevcNaluParser::CheckSpsFrame(const uint8_t* frame, size_t size) {
    return GetFrameNaluType(frame, size) == HevcNaluType::SPS;
}

bool HevcNaluParser::CheckIFrame(const uint8_t* frame, size_t size) {
    // Any IRAP picture (BLA, IDR or CRA, NAL unit types 16..21): decoding
    // can restart there, so earlier packets are not needed in a snapshot.
    const HevcNaluType type = GetFrameNaluType(frame, size);
    return type >= HevcNaluType::BLA_W_LP && type <= HevcNaluType::CRA_NUT;
}

bool HevcNaluParser::CheckPpsFrame(const uint8_t* frame, size_t size) {
    return GetFrameNaluType(frame, size) == HevcNaluType::PPS;
}

bool HevcNaluParser::CheckVpsFrame(const uint8_t* frame, size_t size) {
    return GetFrameNaluType(frame, size) == HevcNaluType::VPS;
}

HevcNaluParser::HevcNaluType HevcNaluParser::GetFrameNaluType(const uint8_t* frame, size_t size,
                                                              const uint8_t** data) {
    if (frame == nullptr || size < 4) {
        VLOG(2) << "Not enough bytes for start code header and NALU type";
        return HevcNaluType::Undefined;
    }

    if (frame[0] != 0 || frame[1] != 0) {
        VLOG(2) << "First two bytes of start code header are not zero";
        return HevcNaluType::Undefined;
    }

    // check for 4-byte start code header
    if (frame[2] == 0 && frame[3] == 1) {
        if (size == 4) {
            VLOG(2) << "Got start code header but no NALU type";
            return HevcNaluType::Undefined;
        }
        const bool forbidden_bit_is_invalid = (0x80 & frame[4]) != 0;
        if (forbidden_bit_is_invalid) {
            VLOG(2) << "Forbidden zero bit is set";
            return HevcNaluType::Undefined;
        }
        // nalu type is the lower 6 bits after shifting right by 1 bit
        const uint8_t nalu_type = 0x3f & (frame[4] >> 1);
        if (data) {
            *data = &frame[4];
        }
        return (nalu_type < static_cast<uint8_t>(HevcNaluType::Undefined))
                       ? static_cast<HevcNaluType>(nalu_type)
                       : HevcNaluType::Undefined;
    }

    // check for three-byte start code header
    if (frame[2] == 1) {
        const bool forbidden_bit_is_invalid = (0x80 & frame[3]) != 0;
        if (forbidden_bit_is_invalid) {
            VLOG(2) << "Forbidden zero bit is set";
            return HevcNaluType::Undefined;
        }
        const uint8_t nalu_type = 0x3f & (frame[3] >> 1);
        if (data) {
            *data = &frame[3];
        }
        return (nalu_type < static_cast<uint8_t>(HevcNaluType::Undefined))
                       ? static_cast<HevcNaluType>(nalu_type)
                       : HevcNaluType::Undefined;
    }

    VLOG(2) << "Frame did not have a start code header";
    return HevcNaluType::Undefined;
}

const uint8_t* HevcNaluParser::GetNextStartCodeHeader(const uint8_t* frame, size_t size) {
    // Start code can either be 0x000001 or 0x00000001. The stream is big
    // endian, so a sliding 32-bit window is used instead of casting.
    constexpr uint32_t kStartHeaderMask = 0x00000001;
    uint32_t window = 0;

    if (frame == nullptr || size < 3) {
        VLOG(2) << "Not enough bytes for a start code header";
        return nullptr;
    }

    window |= static_cast<uint32_t>(frame[0]) << 16;
    window |= static_cast<uint32_t>(frame[1]) << 8;
    window |= frame[2];

    if (window == kStartHeaderMask) {
        return &frame[0];
    }
    if (size == 3) {
        return nullptr;
    }

    size_t remaining = size - 3;
    while (remaining > 0) {
        window = (window << 8) | static_cast<uint32_t>(frame[size - remaining]);
        if (window == kStartHeaderMask) {
            // four-byte header match
            return &frame[size - remaining - 3];
        }
        if ((window & 0x00ffffff) == kStartHeaderMask) {
            // three-byte header match
            return &frame[size - remaining - 2];
        }
        --remaining;
    }
    return nullptr;
}

}  // namespace goldfish::media
