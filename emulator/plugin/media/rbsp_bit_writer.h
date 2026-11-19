// Copyright (C) 2026 The Android Open Source Project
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
#include <vector>

namespace goldfish::media {

class RbspBitWriter {
  public:
    void ReserveBytes(size_t bytes) { buf_.reserve(bytes); }

    void PutBit(uint32_t b) {
        cur_ = static_cast<uint8_t>((cur_ << 1) | (b & 1U));
        if (++bits_ == 8) {
            buf_.push_back(cur_);
            cur_ = 0;
            bits_ = 0;
        }
    }

    void PutBits(uint32_t val, int n) {
        for (int i = n - 1; i >= 0; --i) {
            PutBit((val >> i) & 1U);
        }
    }

    void PutUe(uint32_t val) {
        const uint32_t code = val + 1U;
        int len = 0;
        for (uint32_t tmp = code; tmp > 0U; tmp >>= 1) {
            ++len;
        }
        for (int i = 0; i < len - 1; ++i) {
            PutBit(0);
        }
        PutBits(code, len);
    }

    void PutSe(int32_t val) {
        const uint32_t code =
                val <= 0 ? static_cast<uint32_t>(-2 * val) : static_cast<uint32_t>(2 * val - 1);
        PutUe(code);
    }

    void AlignZeroBits() {
        while (bits_ != 0) {
            PutBit(0);
        }
    }

    void RbspTrailingBits() {
        PutBit(1);
        AlignZeroBits();
    }

    void AppendBytes(const uint8_t* data, size_t len) { buf_.insert(buf_.end(), data, data + len); }

    const std::vector<uint8_t>& Bytes() const { return buf_; }

  private:
    std::vector<uint8_t> buf_;
    uint8_t cur_ = 0;
    int bits_ = 0;
};

// Appends `rbsp` with 0x03 emulation-prevention stuffing to an Annex-B buffer
// after the caller has pushed the start code and NAL header bytes.
inline void AppendRbspWithEmulationPrevention(const std::vector<uint8_t>& rbsp,
                                              std::vector<uint8_t>* out) {
    out->reserve(out->size() + rbsp.size() + rbsp.size() / 64U);
    int zeros = 0;
    for (uint8_t b : rbsp) {
        if (zeros == 2 && b <= 0x03U) {
            out->push_back(0x03);
            zeros = 0;
        }
        out->push_back(b);
        if (b == 0x00) {
            ++zeros;
        } else {
            zeros = 0;
        }
    }
}

}  // namespace goldfish::media
