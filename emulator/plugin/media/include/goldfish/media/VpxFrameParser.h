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

// A parser for the uncompressed header of a VP8 / VP9 / AV1 frame.

#pragma once

#include <cstddef>
#include <cstdint>

namespace goldfish::media {

// Reads an AV1 unsigned LEB128 integer (up to 8 bytes, value <= UINT32_MAX).
// Returns false on truncated input, unterminated encoding, or overflow.
bool ReadAv1Leb128(const uint8_t* data, size_t size, size_t* offset, uint64_t* value);

class VpxFrameParser {
  public:
    // `vpx_type` is 8 for VP8, 9 for VP9, and 1 for AV1.
    VpxFrameParser(int vpx_type, const uint8_t* data, size_t size);
    ~VpxFrameParser() = default;

    bool IsKeyFrame() const { return is_key_frame_; }

  private:
    static constexpr int kKeyFrame = 0;
    static constexpr int kInterFrame = 1;

    bool TryReadBit(int* out);
    bool TryReadLiteral(int bits, int* out);

    void ParseVp9UncompressedHeader();
    void ParseVp8UncompressedHeader();
    void ParseAv1UncompressedHeader(const uint8_t* data, size_t size);

    const uint8_t* bit_buffer_ = nullptr;
    const uint8_t* bit_buffer_end_ = nullptr;
    size_t bit_offset_ = 0;

    bool is_key_frame_ = false;
};

}  // namespace goldfish::media
