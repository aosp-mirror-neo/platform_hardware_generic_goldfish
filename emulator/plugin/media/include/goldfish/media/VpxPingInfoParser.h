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

// A parser for vpx ping info from guest. It will know where to extract
// the specified data.

#pragma once

#include <cstddef>
#include <cstdint>

#include "goldfish/media/GoldfishMediaDefs.h"

namespace goldfish::media {

// Layout of the guest parameter block (`ptr` is the start of the slot):
//   InitContext:  +0 id(u64, chosen by the guest) +8 version(u32)
//   DecodeImage:  +0 id +8 data offset(u64, relative to ptr) +16 size
//                 +24 user_priv
//   GetImage:     +0 id +8 outputBufferWidth +16 outputBufferHeight +24 width
//                 +32 height +40 bpp +48 hostColorBufferId(i32, version 200
//                 only) +56 output offset(u64)
//                 -> ret+0 error(i32: 0 ok, 1 no frame) +8 fmt +16 d_w
//                 +24 d_h +32 user_priv(u64) +40 color_primaries(u32)
//                 +44 color_range(u32) +48 color_space(u32)
//                 +52 color_transfer(u32)
//   Flush/DestroyContext: +0 id
//   SendMetadata: +0 id +8 type +16 primaries +24 range +32 transfer
// The return block starts at ptr + 256.
class VpxPingInfoParser {
  public:
    struct InitContextParam {
        // input
        uint64_t id;       // unique id > 0
        uint32_t version;  // 100 or 200
    };

    struct FlushParam {
        uint64_t id;
    };

    struct DestroyParam {
        uint64_t id;
    };

    struct DecodeFrameParam {
        // input
        uint64_t id;
        uint64_t data_offset;  // guest-supplied, relative to the slot base
        const uint8_t* data;   // slot base + data_offset when in bounds, else nullptr
        size_t size;
        uint64_t user_priv;
    };

    struct GetImageParam {
        // input
        uint64_t id;
        size_t output_buffer_width;
        size_t output_buffer_height;
        size_t width;
        size_t height;
        size_t bpp;
        int32_t host_color_buffer_id;
        uint64_t dst_offset;  // guest-supplied, relative to the slot base
        uint8_t* dst;         // slot base + dst_offset when offset <= capacity, else nullptr

        // output
        int32_t* error;
        uint32_t* fmt;
        uint32_t* d_w;
        uint32_t* d_h;
        uint64_t* user_priv;
        uint32_t* color_primaries;
        uint32_t* color_range;
        uint32_t* color_space;
        uint32_t* color_transfer;
    };

    // get the decoder id on the host side that is requested to do the work by
    // the guest
    static uint32_t ParseVersion(const void* ptr);
    static uint64_t ParseId(const void* ptr);

    void ParseInitContextParams(void* ptr, InitContextParam& param) const;
    void ParseDecodeFrameParams(void* ptr, size_t capacity, DecodeFrameParam& param) const;
    void ParseGetImageParams(void* ptr, size_t capacity, GetImageParam& param) const;
    void ParseDestroyParams(void* ptr, DestroyParam& param) const;
    void ParseFlushParams(void* ptr, FlushParam& param) const;
    void ParseMetadataParams(void* ptr, MetadataParam& param) const;

    explicit VpxPingInfoParser(const void* ptr);
    explicit VpxPingInfoParser(uint32_t version);
    ~VpxPingInfoParser() = default;

    uint32_t version() const { return version_; }

  private:
    static uint8_t* GetReturnAddress(void* ptr);
    uint32_t version_ = 100;
};

}  // namespace goldfish::media
