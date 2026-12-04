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
#include <optional>
#include <vector>

#include "absl/status/status.h"

#include "goldfish/devices/media/image_transfer.h"
#include "goldfish/media/media_frame_sink.h"

namespace goldfish::devices::media {

struct PendingNv12Frame {
    uint32_t resource_id = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    // Y plane (width * height bytes) followed by height / 2 rows of
    // interleaved U/V, both with a stride of width bytes (Nv12FrameSize()).
    std::vector<uint8_t> nv12;
};

inline size_t Nv12FrameSize(uint32_t width, uint32_t height) {
    const size_t luma = static_cast<size_t>(width) * height;
    const size_t chroma = static_cast<size_t>(width) * (height / 2);
    return luma + chroma;
}

void ConvertI420ToNv12(const uint8_t* i420, uint32_t width, uint32_t height,
                       std::vector<uint8_t>* nv12);

// The decoder thread's MediaFrameSink: converts / parks one frame per
// GetImage for the QEMU loop (MediaDevice takes it with TakePendingFrame()
// after HandlePing). A null `transfer` disables every upload.
class VirtioGpuFrameSink final : public goldfish::media::MediaFrameSink {
  public:
    explicit VirtioGpuFrameSink(IImageTransfer* transfer) : transfer_(transfer) {}

    absl::Status UploadI420(uint32_t handle, uint32_t width, uint32_t height, const uint8_t* i420,
                            size_t size, const goldfish::media::MediaColorMetadata& meta) override;

    // The frame parked by the last UploadI420(), if any.
    std::optional<PendingNv12Frame> TakePendingFrame();

  private:
    IImageTransfer* const transfer_;
    std::optional<PendingNv12Frame> pending_;
};

}  // namespace goldfish::devices::media
