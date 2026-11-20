// Copyright (C) 2020 The Android Open Source Project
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
//
// Frame parsing code is taken from the libvpx decoder:
/*
 *  Copyright (c) 2013 The WebM project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree. An additional intellectual property rights grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */

#include "goldfish/media/VpxFrameParser.h"

#include "absl/log/log.h"

namespace goldfish::media {

bool ReadAv1Leb128(const uint8_t* data, size_t size, size_t* offset, uint64_t* value) {
    uint64_t result = 0;
    for (unsigned int i = 0; i < 8; ++i) {
        if (*offset >= size) {
            return false;
        }
        const uint8_t byte = data[(*offset)++];
        result |= static_cast<uint64_t>(byte & 0x7f) << (i * 7);
        if ((byte & 0x80) == 0) {
            if (result > UINT32_MAX) {
                return false;
            }
            *value = result;
            return true;
        }
    }
    return false;
}

VpxFrameParser::VpxFrameParser(int vpx_type, const uint8_t* data, size_t size)
        : bit_buffer_(data), bit_buffer_end_(data != nullptr ? data + size : nullptr) {
    if (vpx_type == 8) {
        ParseVp8UncompressedHeader();
    } else if (vpx_type == 9) {
        ParseVp9UncompressedHeader();
    } else if (vpx_type == 1) {
        ParseAv1UncompressedHeader(data, size);
    }
}

bool VpxFrameParser::TryReadBit(int* out) {
    if (bit_buffer_ == nullptr || bit_buffer_ >= bit_buffer_end_) {
        return false;
    }
    const size_t off = bit_offset_;
    const size_t byte_index = off >> 3;
    const auto total_bytes = static_cast<size_t>(bit_buffer_end_ - bit_buffer_);
    if (byte_index >= total_bytes) {
        return false;
    }
    const int shift = 7 - static_cast<int>(off & 0x7U);
    *out = (bit_buffer_[byte_index] >> shift) & 1;
    bit_offset_ = off + 1;
    return true;
}

bool VpxFrameParser::TryReadLiteral(int bits, int* out) {
    int value = 0;
    for (int bit = bits - 1; bit >= 0; --bit) {
        int b = 0;
        if (!TryReadBit(&b)) {
            return false;
        }
        value |= b << bit;
    }
    *out = value;
    return true;
}

void VpxFrameParser::ParseVp9UncompressedHeader() {
    // http://downloads.webmproject.org/docs/vp9/vp9-bitstream_superframe-and-uncompressed-header_v1.0.pdf
    // FRAME_MARKER 2 bits (must be 2 / 0b10)
    // profile_low_bit 1 bit
    // profile_high_bit 1 bit
    // profile = (profile_high_bit << 1) | profile_low_bit
    // if profile == 3: reserved_zero 1 bit
    // show_existing_frame 1 bit (if 1, never a keyframe; no frame_type follows)
    // frame_type 1 bit (0 = keyframe)
    is_key_frame_ = false;
    if (bit_buffer_ == nullptr || bit_buffer_ >= bit_buffer_end_) {
        return;
    }
    int frame_marker = 0;
    int profile_low = 0;
    int profile_high = 0;
    if (!TryReadLiteral(2, &frame_marker) || frame_marker != 2 || !TryReadBit(&profile_low) ||
        !TryReadBit(&profile_high)) {
        return;
    }
    const int profile = (profile_high << 1) | profile_low;
    if (profile == 3) {
        int reserved = 0;
        if (!TryReadBit(&reserved)) {
            return;
        }
    }
    int show_existing_frame = 0;
    if (!TryReadBit(&show_existing_frame) || show_existing_frame != 0) {
        return;
    }
    int frame_type = 0;
    if (!TryReadBit(&frame_type)) {
        return;
    }
    is_key_frame_ = (frame_type == kKeyFrame);
    VLOG(2) << "found vp9 " << (is_key_frame_ ? "KEY" : "NON-KEY") << " frame";
}

void VpxFrameParser::ParseVp8UncompressedHeader() {
    // https://tools.ietf.org/html/rfc6386#section-9.1
    // Bit 0 (LSB) of byte 0 is frame_type (0 = keyframe, 1 = interframe).
    if (bit_buffer_ == nullptr || bit_buffer_ >= bit_buffer_end_) {
        is_key_frame_ = false;
        return;
    }
    is_key_frame_ = (bit_buffer_[0] & 1U) == 0;
    VLOG(2) << "found vp8 " << (is_key_frame_ ? "KEY" : "NON-KEY") << " frame";
}

void VpxFrameParser::ParseAv1UncompressedHeader(const uint8_t* data, size_t size) {
    if (data == nullptr || size == 0) {
        return;
    }
    constexpr uint8_t kObuSequenceHeader = 1;
    constexpr uint8_t kObuFrameHeader = 3;
    constexpr uint8_t kObuFrame = 6;
    constexpr uint8_t kObuRedundantFrameHeader = 7;

    bool reduced_still_picture_header = false;
    bool has_frame_header = false;
    bool frame_is_key = false;

    size_t offset = 0;
    while (offset < size) {
        const uint8_t header = data[offset++];
        if ((header & 0x80) != 0) {
            return;
        }
        const uint8_t obu_type = (header >> 3) & 0x0f;
        const bool extension_flag = (header & 0x04) != 0;
        const bool has_size_field = (header & 0x02) != 0;
        if (extension_flag) {
            if (offset >= size) {
                return;
            }
            ++offset;
        }
        uint64_t obu_size = size - offset;
        if (has_size_field) {
            if (!ReadAv1Leb128(data, size, &offset, &obu_size) || obu_size > size - offset) {
                return;
            }
        }
        if (obu_type == kObuSequenceHeader && obu_size >= 1) {
            const uint8_t first = data[offset];
            const uint8_t seq_profile = (first >> 5) & 0x07;
            if (seq_profile <= 2) {
                reduced_still_picture_header = ((first >> 3) & 0x01) != 0;
            }
        } else if ((obu_type == kObuFrameHeader || obu_type == kObuFrame ||
                    obu_type == kObuRedundantFrameHeader) &&
                   obu_size >= 1 && !has_frame_header) {
            has_frame_header = true;
            // AV1 Spec 5.9.2: when reduced_still_picture_header is 0, the first
            // bit is show_existing_frame (0) and the next two bits are
            // frame_type (KEY_FRAME = 0).
            frame_is_key = reduced_still_picture_header || ((data[offset] >> 5) & 0x07) == 0;
        }
        if (!has_size_field) {
            break;
        }
        offset += static_cast<size_t>(obu_size);
    }
    is_key_frame_ = has_frame_header && frame_is_key;
    VLOG(2) << "found av1 " << (is_key_frame_ ? "KEY" : "NON-KEY") << " frame";
}

}  // namespace goldfish::media
