// Copyright (C) 2019 The Android Open Source Project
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

#include "goldfish/media/H264NaluParser.h"

#include <array>

#include "absl/log/log.h"

namespace goldfish::media {

namespace {

const std::array<std::string, 33> kNaluTypesStrings = {
    "0: Unspecified (non-VCL)",
    "1: Coded slice of a non-IDR picture (VCL)",  // P frame
    "2: Coded slice data partition A (VCL)",
    "3: Coded slice data partition B (VCL)",
    "4: Coded slice data partition C (VCL)",
    "5: Coded slice of an IDR picture (VCL)",  // I frame
    "6: Supplemental enhancement information (SEI) (non-VCL)",
    "7: Sequence parameter set (non-VCL)",  // SPS parameter
    "8: Picture parameter set (non-VCL)",   // PPS parameter
    "9: Access unit delimiter (non-VCL)",
    "10: End of sequence (non-VCL)",
    "11: End of stream (non-VCL)",
    "12: Filler data (non-VCL)",
    "13: Sequence parameter set extension (non-VCL)",
    "14: Prefix NAL unit (non-VCL)",
    "15: Subset sequence parameter set (non-VCL)",
    "16: Reserved (non-VCL)",
    "17: Reserved (non-VCL)",
    "18: Reserved (non-VCL)",
    "19: Coded slice of an auxiliary coded picture without partitioning (non-VCL)",
    "20: Coded slice extension (non-VCL)",
    "21: Coded slice extension for depth view components (non-VCL)",
    "22: Reserved (non-VCL)",
    "23: Reserved (non-VCL)",
    "24: STAP-A Single-time aggregation packet (non-VCL)",
    "25: STAP-B Single-time aggregation packet (non-VCL)",
    "26: MTAP16 Multi-time aggregation packet (non-VCL)",
    "27: MTAP24 Multi-time aggregation packet (non-VCL)",
    "28: FU-A Fragmentation unit (non-VCL)",
    "29: FU-B Fragmentation unit (non-VCL)",
    "30: Unspecified (non-VCL)",
    "31: Unspecified (non-VCL)",
    "32: Undefined",
};

}  // namespace

const std::string& H264NaluParser::NaluTypeToString(H264NaluType n) {
    const auto idx = static_cast<uint8_t>(n);
    return kNaluTypesStrings[idx < kNaluTypesStrings.size() ? idx : kNaluTypesStrings.size() - 1];
}

bool H264NaluParser::CheckSpsFrame(const uint8_t* frame, size_t size) {
    return GetFrameNaluType(frame, size) == H264NaluType::SPS;
}

bool H264NaluParser::CheckIFrame(const uint8_t* frame, size_t size) {
    return GetFrameNaluType(frame, size) == H264NaluType::CodedSliceIDR;
}

bool H264NaluParser::CheckPpsFrame(const uint8_t* frame, size_t size) {
    return GetFrameNaluType(frame, size) == H264NaluType::PPS;
}

H264NaluParser::H264NaluType H264NaluParser::GetFrameNaluType(const uint8_t* frame, size_t size,
                                                              const uint8_t** data) {
    if (frame == nullptr || size < 4) {
        VLOG(2) << "Not enough bytes for start code header and NALU type";
        return H264NaluType::Undefined;
    }

    if (frame[0] != 0 || frame[1] != 0) {
        VLOG(2) << "First two bytes of start code header are not zero";
        return H264NaluType::Undefined;
    }

    // check for 4-byte start code header
    if (frame[2] == 0 && frame[3] == 1) {
        if (size == 4) {
            VLOG(2) << "Got start code header but no NALU type";
            return H264NaluType::Undefined;
        }
        // nalu type is the lower 5 bits
        const uint8_t nalu_type = 0x1f & frame[4];
        if (data) {
            *data = &frame[4];
        }
        return (nalu_type < static_cast<uint8_t>(H264NaluType::Undefined))
                       ? static_cast<H264NaluType>(nalu_type)
                       : H264NaluType::Undefined;
    }

    // check for three-byte start code header
    if (frame[2] == 1) {
        const uint8_t nalu_type = 0x1f & frame[3];
        if (data) {
            *data = &frame[3];
        }
        return (nalu_type < static_cast<uint8_t>(H264NaluType::Undefined))
                       ? static_cast<H264NaluType>(nalu_type)
                       : H264NaluType::Undefined;
    }

    VLOG(2) << "Frame did not have a start code header";
    return H264NaluType::Undefined;
}

const uint8_t* H264NaluParser::GetNextStartCodeHeader(const uint8_t* frame, size_t size) {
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
