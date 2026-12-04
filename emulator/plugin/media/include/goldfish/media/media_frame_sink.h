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

#include <cstddef>
#include <cstdint>

#include "absl/status/status.h"

namespace goldfish::media {

struct MediaColorMetadata {
    uint32_t primaries = 4;
    uint32_t range = 2;
    uint32_t transfer = 3;
};

// Where decoded frames go when the guest renders from a host color buffer.
// All methods are called on the thread that drives
// MediaCodecCore::HandlePing; none may block on the VM.
class MediaFrameSink {
  public:
    virtual ~MediaFrameSink() = default;

    // Uploads an 8-bit planar I420 frame (Y plane followed by U then V in
    // the I420FrameSize() layout of GoldfishMediaDefs.h, `size` ==
    // I420FrameSize(width, height)) into the color buffer / resource
    // `handle`. A non-OK status makes the core drop the frame.
    virtual absl::Status UploadI420(uint32_t handle, uint32_t width, uint32_t height,
                                    const uint8_t* i420, size_t size,
                                    const MediaColorMetadata& meta) = 0;
};

}  // namespace goldfish::media
