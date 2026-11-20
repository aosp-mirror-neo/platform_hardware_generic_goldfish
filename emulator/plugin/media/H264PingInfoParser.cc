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

#include "goldfish/media/H264PingInfoParser.h"

#include <cstring>

namespace goldfish::media {

namespace {

constexpr size_t kReturnBlockOffset = 256;

template <class T>
T ReadAt(const void* ptr, size_t offset) {
    T value;
    std::memcpy(&value, static_cast<const uint8_t*>(ptr) + offset, sizeof(value));
    return value;
}

template <class T>
T* FieldAt(uint8_t* base, size_t offset) {
    return reinterpret_cast<T*>(base + offset);
}

}  // namespace

H264PingInfoParser::H264PingInfoParser(const void* ptr) : version_(ParseVersion(ptr)) {}

H264PingInfoParser::H264PingInfoParser(uint32_t version) : version_(version) {}

uint32_t H264PingInfoParser::ParseVersion(const void* ptr) {
    return ReadAt<uint32_t>(ptr, 0);
}

uint64_t H264PingInfoParser::ParseHostDecoderId(const void* ptr) {
    if (ptr == nullptr) {
        return 0;
    }
    return ReadAt<uint64_t>(ptr, 0);
}

uint8_t* H264PingInfoParser::GetReturnAddress(void* ptr) {
    return static_cast<uint8_t*>(ptr) + kReturnBlockOffset;
}

int32_t H264PingInfoParser::ParseHostColorBufferId(const void* ptr) {
    // Guest will pass us the host color buffer id to send decoded frame to
    return ReadAt<int32_t>(ptr, 16);
}

void H264PingInfoParser::ParseInitContextParams(void* ptr, InitContextParam& param) const {
    param.version = ReadAt<uint32_t>(ptr, 0);
    param.width = ReadAt<uint32_t>(ptr, 8);
    param.height = ReadAt<uint32_t>(ptr, 16);
    param.output_width = ReadAt<uint32_t>(ptr, 24);
    param.output_height = ReadAt<uint32_t>(ptr, 32);
    param.output_pixel_format = static_cast<PixelFormat>(ReadAt<uint8_t>(ptr, 40));
    param.host_decoder_id = FieldAt<uint64_t>(GetReturnAddress(ptr), 0);
}

void H264PingInfoParser::ParseDecodeFrameParams(void* ptr, size_t capacity,
                                                DecodeFrameParam& param) const {
    param.host_decoder_id = ParseHostDecoderId(ptr);
    param.data_offset = ReadAt<uint64_t>(ptr, 8);
    param.size = ReadAt<uint64_t>(ptr, 16);
    param.data = (param.data_offset <= capacity && param.size <= capacity - param.data_offset)
                         ? static_cast<const uint8_t*>(ptr) + param.data_offset
                         : nullptr;
    param.pts = ReadAt<uint64_t>(ptr, 24);
    uint8_t* ret = GetReturnAddress(ptr);
    param.consumed_bytes = FieldAt<uint64_t>(ret, 0);
    param.decoder_error_code = FieldAt<int32_t>(ret, 8);
}

void H264PingInfoParser::ParseResetParams(void* ptr, ResetParam& param) const {
    param.host_decoder_id = ParseHostDecoderId(ptr);
    param.width = ReadAt<uint32_t>(ptr, 8);
    param.height = ReadAt<uint32_t>(ptr, 16);
    param.output_width = ReadAt<uint32_t>(ptr, 24);
    param.output_height = ReadAt<uint32_t>(ptr, 32);
    param.output_pixel_format = static_cast<PixelFormat>(ReadAt<uint8_t>(ptr, 40));
}

void H264PingInfoParser::ParseGetImageParams(void* ptr, size_t capacity,
                                             GetImageParam& param) const {
    param.host_decoder_id = ParseHostDecoderId(ptr);
    param.host_color_buffer_id = version_ >= 200 ? ParseHostColorBufferId(ptr) : -1;

    uint8_t* ret = GetReturnAddress(ptr);
    param.decoder_error_code = FieldAt<int32_t>(ret, 0);
    param.ret_width = FieldAt<uint32_t>(ret, 8);
    param.ret_height = FieldAt<uint32_t>(ret, 16);
    param.ret_pts = FieldAt<uint64_t>(ret, 24);
    param.ret_color_primaries = FieldAt<uint32_t>(ret, 32);
    param.ret_color_range = FieldAt<uint32_t>(ret, 40);
    param.ret_color_transfer = FieldAt<uint32_t>(ret, 48);
    param.ret_color_space = FieldAt<uint32_t>(ret, 56);

    param.output_offset = ReadAt<uint64_t>(ptr, 8);
    param.decoded_frame = param.output_offset <= capacity
                                  ? static_cast<uint8_t*>(ptr) + param.output_offset
                                  : nullptr;
}

void H264PingInfoParser::ParseMetadataParams(void* ptr, MetadataParam& param) const {
    param.type = ReadAt<uint64_t>(ptr, 8);
    param.primaries = ReadAt<uint64_t>(ptr, 16);
    param.range = ReadAt<uint64_t>(ptr, 24);
    param.transfer = ReadAt<uint64_t>(ptr, 32);
}

}  // namespace goldfish::media
