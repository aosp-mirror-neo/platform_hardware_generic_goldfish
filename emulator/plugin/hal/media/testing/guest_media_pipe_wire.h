// Verbatim copy of device/generic/goldfish
// codecs/c2/decoders/base/include/goldfish_media_pipe_wire.h (the guest side
// of the "media" pipe framing); keep in sync. Only media_unittests includes
// it, to prove the guest encoder/decoder interoperates with IMediaDevice.

// Copyright 2025 The Android Open Source Project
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

// Framing of the API >= 37 host video decoder transport: the qemu_pipe
// "media" service (one connection per memory slot, see
// goldfish_media_utils.cpp). The constants mirror the host definition in
// hardware/generic/goldfish/emulator/plugin/hal/media/include/goldfish/
// devices/media/media_wire.h (same names and values); keep them in sync.
//
// All integers are little-endian. Every request is answered by exactly one
// response, in order.
//
//   Request:  u32 magic = kRequestMagic ('GFMD')
//             u32 version = kVersion
//             u32 total_len   bytes after this field
//                             (= 8 + kParamsSize + 4 + payload_len)
//             u64 metadata    same encoding as the goldfish_address_space
//                             ping (codec = bits 56..63, slot = bits 8..15,
//                             op = bits 0..7)
//             u8  params[kParamsSize]   the slot's parameter block
//             u32 payload_len           bitstream bytes for DecodeImage,
//                                       0 for every other operation
//             u8  payload[payload_len]
//
//   Response: u32 magic = kResponseMagic ('GFMR')
//             u32 version = kVersion
//             u32 total_len   bytes after this field
//                             (= 4 + kParamsSize + 4 + output_len)
//             u32 status      kStatusOk, or an error (the request was not
//                             executed and ret_params is all zero)
//             u8  ret_params[kParamsSize]  the slot's host return block
//             u32 output_len  size of the decoded I420 frame copied back
//                             to the guest (GetImage with hostColorBufferId
//                             < 0, or when the host GPU path is
//                             unavailable), 0 otherwise
//             u8  output[output_len]
//
// This header is dependency free (<cstddef>, <cstdint>, <cstring> only) so
// the host can compile it verbatim in its wire compatibility test.

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace goldfish::media::c2::wire {

inline constexpr uint32_t kRequestMagic = 0x444D4647;   // 'GFMD'
inline constexpr uint32_t kResponseMagic = 0x524D4647;  // 'GFMR'
inline constexpr uint32_t kVersion = 1;

// Size of the parameter and of the return block exchanged per request.
inline constexpr size_t kParamsSize = 256;

// Largest DecodeImage payload: fits compressed 4K I-frames and raw 4K 10-bit
// encoder input frames.
inline constexpr uint32_t kMaxPayloadSize = 32U << 20;

// Largest output (decoded I420 frame) a response may carry.
inline constexpr uint32_t kMaxOutputSize = 32U << 20;

// Byte offsets inside a request.
inline constexpr size_t kRequestMagicOffset = 0;
inline constexpr size_t kRequestVersionOffset = 4;
inline constexpr size_t kRequestTotalLenOffset = 8;
inline constexpr size_t kRequestMetadataOffset = 12;
inline constexpr size_t kRequestParamsOffset = 20;
inline constexpr size_t kRequestPayloadLenOffset = kRequestParamsOffset + kParamsSize;  // 276
inline constexpr size_t kRequestPayloadOffset = kRequestPayloadLenOffset + 4;           // 280
// Everything up to and including total_len.
inline constexpr size_t kRequestPrefixSize = kRequestMetadataOffset;  // 12
// total_len of a request without payload.
inline constexpr uint32_t kRequestFixedTotalLen = 8 + kParamsSize + 4;  // 268
inline constexpr size_t kMaxRequestSize =
        kRequestPrefixSize + kRequestFixedTotalLen + kMaxPayloadSize;

// Byte offsets inside a response.
inline constexpr size_t kResponseMagicOffset = 0;
inline constexpr size_t kResponseVersionOffset = 4;
inline constexpr size_t kResponseTotalLenOffset = 8;
inline constexpr size_t kResponseStatusOffset = 12;
inline constexpr size_t kResponseParamsOffset = 16;
inline constexpr size_t kResponseOutputLenOffset = kResponseParamsOffset + kParamsSize;  // 272
inline constexpr size_t kResponseOutputOffset = kResponseOutputLenOffset + 4;            // 276
inline constexpr size_t kResponsePrefixSize = kResponseStatusOffset;                     // 12
// total_len of a response without output.
inline constexpr uint32_t kResponseFixedTotalLen = 4 + kParamsSize + 4;  // 264
inline constexpr size_t kMaxResponseSize =
        kResponsePrefixSize + kResponseFixedTotalLen + kMaxOutputSize;

// Response status values (errno-like, but fixed so Windows hosts agree).
inline constexpr uint32_t kStatusOk = 0;
// The host could not queue the request (too many requests in flight).
inline constexpr uint32_t kStatusQueueFull = 11;  // EAGAIN
// The parameter block is inconsistent with the request (e.g. the DecodeImage
// size exceeds payload_len).
inline constexpr uint32_t kStatusInvalidRequest = 22;  // EINVAL

inline void StoreLe32(uint8_t* p, uint32_t v) {
    p[0] = static_cast<uint8_t>(v);
    p[1] = static_cast<uint8_t>(v >> 8);
    p[2] = static_cast<uint8_t>(v >> 16);
    p[3] = static_cast<uint8_t>(v >> 24);
}

inline void StoreLe64(uint8_t* p, uint64_t v) {
    StoreLe32(p, static_cast<uint32_t>(v));
    StoreLe32(p + 4, static_cast<uint32_t>(v >> 32));
}

inline uint32_t LoadLe32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

// Size of the request EncodeRequest() produces for `payload_len` bytes.
inline constexpr size_t RequestSize(uint32_t payload_len) {
    return kRequestPayloadOffset + payload_len;
}

// Writes a request into `out`. `params256` points at the slot's kParamsSize
// parameter block; `payload` may be null when `payload_len` is 0. Returns
// the number of bytes written, or 0 when `out_cap` is too small or
// `payload_len` exceeds kMaxPayloadSize.
inline size_t EncodeRequest(uint64_t metadata, const uint8_t* params256, const uint8_t* payload,
                            uint32_t payload_len, uint8_t* out, size_t out_cap) {
    if (params256 == nullptr || out == nullptr || payload_len > kMaxPayloadSize ||
        (payload == nullptr && payload_len != 0)) {
        return 0;
    }
    const size_t size = RequestSize(payload_len);
    if (out_cap < size) {
        return 0;
    }
    StoreLe32(out + kRequestMagicOffset, kRequestMagic);
    StoreLe32(out + kRequestVersionOffset, kVersion);
    StoreLe32(out + kRequestTotalLenOffset, kRequestFixedTotalLen + payload_len);
    StoreLe64(out + kRequestMetadataOffset, metadata);
    memcpy(out + kRequestParamsOffset, params256, kParamsSize);
    StoreLe32(out + kRequestPayloadLenOffset, payload_len);
    if (payload_len != 0) {
        memcpy(out + kRequestPayloadOffset, payload, payload_len);
    }
    return size;
}

// Validates the kResponsePrefixSize leading bytes of a response (magic,
// version, total_len range) and returns total_len, i.e. how many more bytes
// follow the prefix.
inline bool DecodeResponseHeader(const uint8_t* prefix, size_t len, uint32_t* total_len) {
    if (prefix == nullptr || total_len == nullptr || len < kResponsePrefixSize) {
        return false;
    }
    if (LoadLe32(prefix + kResponseMagicOffset) != kResponseMagic ||
        LoadLe32(prefix + kResponseVersionOffset) != kVersion) {
        return false;
    }
    const uint32_t total = LoadLe32(prefix + kResponseTotalLenOffset);
    if (total < kResponseFixedTotalLen || total > kResponseFixedTotalLen + kMaxOutputSize) {
        return false;
    }
    *total_len = total;
    return true;
}

// Parses a complete response of `len` bytes (prefix included). On success
// `*ret_params` points at the kParamsSize return block and `*output` at the
// `*output_len` output bytes (null when there are none), both inside `buf`.
inline bool ParseResponse(const uint8_t* buf, size_t len, uint32_t* status,
                          const uint8_t** ret_params, const uint8_t** output,
                          uint32_t* output_len) {
    uint32_t total_len = 0;
    if (status == nullptr || ret_params == nullptr || output == nullptr || output_len == nullptr ||
        !DecodeResponseHeader(buf, len, &total_len)) {
        return false;
    }
    if (len != kResponsePrefixSize + static_cast<size_t>(total_len)) {
        return false;
    }
    const uint32_t out_len = LoadLe32(buf + kResponseOutputLenOffset);
    if (total_len != kResponseFixedTotalLen + out_len) {
        return false;
    }
    *status = LoadLe32(buf + kResponseStatusOffset);
    *ret_params = buf + kResponseParamsOffset;
    *output_len = out_len;
    *output = out_len != 0 ? buf + kResponseOutputOffset : nullptr;
    return true;
}

}  // namespace goldfish::media::c2::wire
