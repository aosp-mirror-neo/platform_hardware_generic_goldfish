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

// A parser for H.264 ping info from guest. It will know where to extract
// the specified data.

#pragma once

#include <cstddef>
#include <cstdint>

#include "goldfish/media/GoldfishMediaDefs.h"
#include "goldfish/media/MediaH264Decoder.h"

namespace goldfish::media {

// Layout of the guest parameter block (`ptr` is the start of the slot):
//   InitContext:  +0 version(u32) +8 width +16 height +24 outputWidth
//                 +32 outputHeight +40 outputPixelFormat(u8)
//                 -> ret+0 hostDecoderId(u64)
//   DecodeImage:  +0 id(u64) +8 data offset(u64, relative to ptr) +16 size
//                 +24 pts -> ret+0 consumed bytes, ret+8 error code(i32)
//   GetImage:     +0 id +8 output offset(u64) +16 hostColorBufferId(i32,
//                 version 200 only) -> ret+0 err/size(i32) +8 width +16 height
//                 +24 pts(u64) +32 primaries +40 range +48 transfer +56 space
//   Reset:        like InitContext but +0 is the id
//   SendMetadata: +0 id +8 type +16 primaries +24 range +32 transfer
// The return block starts at ptr + 256.
class H264PingInfoParser {
  public:
    using PixelFormat = MediaH264Decoder::PixelFormat;

    struct InitContextParam {
        // input
        uint32_t version;
        unsigned int width;
        unsigned int height;
        unsigned int output_width;
        unsigned int output_height;
        PixelFormat output_pixel_format;
        // output
        uint64_t* host_decoder_id;
    };

    struct DecodeFrameParam {
        // input
        uint64_t host_decoder_id;
        uint64_t data_offset;  // guest-supplied, relative to the slot base
        const uint8_t* data;   // slot base + data_offset when in bounds, else nullptr
        size_t size;
        uint64_t pts;
        // output
        uint64_t* consumed_bytes;
        int32_t* decoder_error_code;
    };

    struct ResetParam {
        // input
        uint64_t host_decoder_id;
        unsigned int width;
        unsigned int height;
        unsigned int output_width;
        unsigned int output_height;
        PixelFormat output_pixel_format;
    };

    struct GetImageParam {
        // input
        uint64_t host_decoder_id;
        int32_t host_color_buffer_id;

        // output
        int32_t* decoder_error_code;
        uint32_t* ret_width;
        uint32_t* ret_height;
        uint64_t* ret_pts;
        uint32_t* ret_color_primaries;
        uint32_t* ret_color_range;
        uint32_t* ret_color_transfer;
        uint32_t* ret_color_space;
        uint64_t output_offset;  // guest-supplied, relative to the slot base
        uint8_t* decoded_frame;  // slot base + output_offset when offset <= capacity, else nullptr
    };

    // get the decoder id on the host side that is requested to do the work by
    // the guest
    static uint32_t ParseVersion(const void* ptr);
    static uint64_t ParseHostDecoderId(const void* ptr);

    void ParseInitContextParams(void* ptr, InitContextParam& param) const;
    void ParseDecodeFrameParams(void* ptr, size_t capacity, DecodeFrameParam& param) const;
    void ParseGetImageParams(void* ptr, size_t capacity, GetImageParam& param) const;
    void ParseResetParams(void* ptr, ResetParam& param) const;
    void ParseMetadataParams(void* ptr, MetadataParam& param) const;

    explicit H264PingInfoParser(const void* ptr);
    explicit H264PingInfoParser(uint32_t version);
    ~H264PingInfoParser() = default;

    uint32_t version() const { return version_; }

  private:
    static int32_t ParseHostColorBufferId(const void* ptr);
    static uint8_t* GetReturnAddress(void* ptr);
    uint32_t version_ = 100;
};

}  // namespace goldfish::media
