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

#include <array>
#include <string>

extern "C" {
#include <libavutil/error.h>
#include <libavutil/hwcontext.h>
}

namespace goldfish::media {

inline std::string AvErrorString(int err) {
    std::array<char, AV_ERROR_MAX_STRING_SIZE> buf{};
    av_strerror(err, buf.data(), buf.size());
    return buf.data();
}

inline const char* HwDeviceTypeName(AVHWDeviceType type) {
    const char* name = av_hwdevice_get_type_name(type);
    return name != nullptr ? name : "unknown";
}

}  // namespace goldfish::media
