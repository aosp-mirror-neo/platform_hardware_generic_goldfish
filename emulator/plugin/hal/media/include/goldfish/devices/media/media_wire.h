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

// Wire format of the API >= 37 guest video decoder transport (vsock HalPlug
// "media", one connection per guest memory slot, i.e. per C2 decoder
// component). Header-only; the guest mirrors the constants in
// device/generic/goldfish codecs/c2/decoders/base/include/
// goldfish_media_pipe_wire.h, a verbatim copy of which lives in
// testing/guest_media_pipe_wire.h and drives the wire compatibility tests.
//
// All integers are little-endian. The pipe is a byte stream: the host
// reassembles requests and answers every request with exactly one response,
// in order. The guest serializes requests per connection (it waits for the
// response before sending the next request).
//
//   Request:  u32 magic = kRequestMagic ('GFMD')
//             u32 version = kVersion
//             u32 total_len   bytes after this field
//                             (= 8 + kParamsSize + 4 + payload_len)
//             u64 metadata    same encoding as the goldfish_address_space ping:
//                             codec = bits 56..63, slot = bits 8..15,
//                             op = bits 0..7 (see GoldfishMediaDefs.h)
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
//                             < 0, or when the host GPU path is unavailable),
//                             0 otherwise
//             u8  output[output_len]
//
// The guest keeps using its local slot layout (parameters at slot << 20,
// return block at +256, data at +4096); the "data offset" fields inside
// `params` are guest-local and are rewritten by the host, so the guest may
// leave them as they are.

#include <cstddef>
#include <cstdint>

namespace goldfish::devices::media::wire {

inline constexpr uint32_t kRequestMagic = 0x444D4647;   // 'GFMD'
inline constexpr uint32_t kResponseMagic = 0x524D4647;  // 'GFMR'
inline constexpr uint32_t kVersion = 1;

// Size of the parameter and of the return block exchanged per request.
inline constexpr size_t kParamsSize = 256;

// Largest DecodeImage payload: fits compressed 4K I-frames as well as raw
// 4K 10-bit encoder inputs (3840x2160 YUV420P10 = 23.7 MiB, RGBA = 31.6 MiB).
inline constexpr uint32_t kMaxPayloadSize = 32U << 20;

// Largest output (decoded I420 frame) a response may carry; fits 4K.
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

}  // namespace goldfish::devices::media::wire
