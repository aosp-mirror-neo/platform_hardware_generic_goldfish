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
#include "virtio_gpu_frame_sink.h"

#include <cstring>
#include <utility>

#include "absl/strings/str_cat.h"

#include "goldfish/media/GoldfishMediaDefs.h"

namespace goldfish::devices::media {

void ConvertI420ToNv12(const uint8_t* i420, uint32_t width, uint32_t height,
                       std::vector<uint8_t>* nv12) {
    const size_t luma = static_cast<size_t>(width) * height;
    const size_t chroma_w = width / 2;
    const size_t chroma_h = height / 2;
    nv12->resize(Nv12FrameSize(width, height));
    std::memcpy(nv12->data(), i420, luma);
    const uint8_t* u = i420 + luma;
    const uint8_t* v = u + goldfish::media::I420ChromaPlaneSize(width, height);
    uint8_t* uv = nv12->data() + luma;
    for (size_t j = 0; j < chroma_h; ++j) {
        const uint8_t* u_row = u + j * chroma_w;
        const uint8_t* v_row = v + j * chroma_w;
        uint8_t* uv_row = uv + j * width;
        for (size_t i = 0; i < chroma_w; ++i) {
            uv_row[2 * i] = u_row[i];
            uv_row[2 * i + 1] = v_row[i];
        }
        if (width % 2 != 0) {
            uv_row[width - 1] = 0x80;  // padding byte of an odd-width row
        }
    }
}

absl::Status VirtioGpuFrameSink::UploadI420(uint32_t handle, uint32_t width, uint32_t height,
                                            const uint8_t* i420, size_t size,
                                            const goldfish::media::MediaColorMetadata& /*meta*/) {
    if (transfer_ == nullptr) {
        return absl::FailedPreconditionError("no virtio-gpu upload path (-gpu off)");
    }
    if (width == 0 || height == 0 || width > goldfish::media::kMaxFrameDimension ||
        height > goldfish::media::kMaxFrameDimension ||
        size < goldfish::media::I420FrameSize(width, height)) {
        return absl::InvalidArgumentError(
                absl::StrCat("bad I420 frame: ", width, "x", height, ", ", size, " bytes"));
    }
    PendingNv12Frame frame;
    frame.resource_id = handle;
    frame.width = width;
    frame.height = height;
    ConvertI420ToNv12(i420, width, height, &frame.nv12);
    pending_ = std::move(frame);
    return absl::OkStatus();
}

std::optional<PendingNv12Frame> VirtioGpuFrameSink::TakePendingFrame() {
    std::optional<PendingNv12Frame> frame = std::move(pending_);
    pending_.reset();
    return frame;
}

}  // namespace goldfish::devices::media
