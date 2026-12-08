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
#include <vector>

namespace goldfish::media {

struct X265EncoderConfig {
    uint32_t coded_width = 0;
    uint32_t coded_height = 0;
    uint32_t fps = 30;
    uint32_t gop_size = 30;
    uint32_t bitrate_bps = 2000000;
    uint32_t color_range = 0;
    uint32_t color_primaries = 0;
    uint32_t color_transfer = 0;
    uint32_t color_matrix = 0;
    uint32_t level_idc = 0;
};

struct X265EncodedOutput {
    std::vector<uint8_t> data;
    uint64_t pts_us = 0;
    bool is_key = false;
};

// Optional runtime-loaded libx265 HEVC encoder backend (POSIX hosts with a
// system libx265 installed). Returns false from Open() on Windows or when
// libx265 is unavailable or has an unrecognized ABI layout, allowing the
// caller to fall back cleanly to the self-contained HEVC I_PCM encoder.
class X265DynamicEncoder {
  public:
    X265DynamicEncoder() = default;
    ~X265DynamicEncoder();

    X265DynamicEncoder(const X265DynamicEncoder&) = delete;
    X265DynamicEncoder& operator=(const X265DynamicEncoder&) = delete;

    bool Open(const X265EncoderConfig& config);
    void Close();
    bool EncodeI420(const uint8_t* i420, uint64_t pts_us, bool force_key, X265EncodedOutput* out);
    bool Flush(std::vector<X265EncodedOutput>* out);

  private:
#if !defined(_WIN32)
    uint32_t coded_width_ = 0;
    uint32_t coded_height_ = 0;
    void* param_ = nullptr;
    void* encoder_ = nullptr;
    void* pic_in_ = nullptr;
    void* pic_out_ = nullptr;
    size_t planes_off_ = 0;
    size_t stride_off_ = 0;
    size_t slice_type_off_ = 0;
#endif
};

}  // namespace goldfish::media
