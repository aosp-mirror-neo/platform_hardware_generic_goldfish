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

#include "goldfish/media/VpxPingInfoParser.h"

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

VpxPingInfoParser::VpxPingInfoParser(const void* ptr) : version_(ParseVersion(ptr)) {}

VpxPingInfoParser::VpxPingInfoParser(uint32_t version) : version_(version) {}

uint32_t VpxPingInfoParser::ParseVersion(const void* ptr) {
    return ReadAt<uint32_t>(ptr, 8);
}

uint64_t VpxPingInfoParser::ParseId(const void* ptr) {
    if (ptr == nullptr) {
        return 0;
    }
    return ReadAt<uint64_t>(ptr, 0);
}

uint8_t* VpxPingInfoParser::GetReturnAddress(void* ptr) {
    return static_cast<uint8_t*>(ptr) + kReturnBlockOffset;
}

void VpxPingInfoParser::ParseInitContextParams(void* ptr, InitContextParam& param) const {
    param.id = ParseId(ptr);
    param.version = ParseVersion(ptr);
}

void VpxPingInfoParser::ParseDecodeFrameParams(void* ptr, size_t capacity,
                                               DecodeFrameParam& param) const {
    param.id = ParseId(ptr);
    param.data_offset = ReadAt<uint64_t>(ptr, 8);
    param.size = ReadAt<uint64_t>(ptr, 16);
    param.data = (param.data_offset <= capacity && param.size <= capacity - param.data_offset)
                         ? static_cast<const uint8_t*>(ptr) + param.data_offset
                         : nullptr;
    param.user_priv = ReadAt<uint64_t>(ptr, 24);
}

void VpxPingInfoParser::ParseGetImageParams(void* ptr, size_t capacity,
                                            GetImageParam& param) const {
    param.id = ParseId(ptr);
    param.output_buffer_width = ReadAt<uint64_t>(ptr, 8);
    param.output_buffer_height = ReadAt<uint64_t>(ptr, 16);
    param.width = ReadAt<uint64_t>(ptr, 24);
    param.height = ReadAt<uint64_t>(ptr, 32);
    param.bpp = ReadAt<uint64_t>(ptr, 40);
    param.host_color_buffer_id = version_ >= 200 ? ReadAt<int32_t>(ptr, 48) : -1;
    param.dst_offset = ReadAt<uint64_t>(ptr, 56);
    param.dst =
            param.dst_offset <= capacity ? static_cast<uint8_t*>(ptr) + param.dst_offset : nullptr;

    // return
    uint8_t* ret = GetReturnAddress(ptr);
    param.error = FieldAt<int32_t>(ret, 0);
    param.fmt = FieldAt<uint32_t>(ret, 8);
    param.d_w = FieldAt<uint32_t>(ret, 16);
    param.d_h = FieldAt<uint32_t>(ret, 24);
    param.user_priv = FieldAt<uint64_t>(ret, 32);
    param.color_primaries = FieldAt<uint32_t>(ret, 40);
    param.color_range = FieldAt<uint32_t>(ret, 44);
    param.color_space = FieldAt<uint32_t>(ret, 48);
    param.color_transfer = FieldAt<uint32_t>(ret, 52);
}

void VpxPingInfoParser::ParseDestroyParams(void* ptr, DestroyParam& param) const {
    param.id = ParseId(ptr);
}

void VpxPingInfoParser::ParseFlushParams(void* ptr, FlushParam& param) const {
    param.id = ParseId(ptr);
}

void VpxPingInfoParser::ParseMetadataParams(void* ptr, MetadataParam& param) const {
    param.type = ReadAt<uint64_t>(ptr, 8);
    param.primaries = ReadAt<uint64_t>(ptr, 16);
    param.range = ReadAt<uint64_t>(ptr, 24);
    param.transfer = ReadAt<uint64_t>(ptr, 32);
}

}  // namespace goldfish::media
