// Copyright (C) 2021 The Android Open Source Project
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

#include "goldfish/media/GoldfishMediaDefs.h"
#include "goldfish/media/media_frame_sink.h"

namespace goldfish::media {

// Helper to render decoded frames to the host color buffer the guest named
// in GetImage. It is a thin wrapper around the injected MediaFrameSink; the
// hardware texture path of the legacy emulator was dropped.
class MediaHostRenderer {
  public:
    // `sink` may be null, in which case every render fails and the caller
    // drops the frame (the guest renders from the color buffer and would not
    // look at a copy in guest memory).
    explicit MediaHostRenderer(MediaFrameSink* sink) : sink_(sink) {}
    ~MediaHostRenderer() = default;

    bool HasSink() const { return sink_ != nullptr; }

    // `decoded_frame` is 8-bit I420 of output_width x output_height in the
    // I420FrameSize() layout; `decoded_frame_size` is the number of bytes
    // behind it (at least I420FrameSize(), otherwise INVALID_ARGUMENT).
    // `metadata` is the guest's SendMetadata payload or null for defaults.
    absl::Status RenderToHostColorBuffer(int host_color_buffer_id, unsigned int output_width,
                                         unsigned int output_height, const uint8_t* decoded_frame,
                                         size_t decoded_frame_size, const MetadataParam* metadata);

  private:
    static MediaColorMetadata ColorMetadataOf(const MetadataParam* metadata);

    MediaFrameSink* const sink_;
};

}  // namespace goldfish::media
