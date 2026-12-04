// Copyright 2026 The Android Open Source Project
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

#include <cerrno>
#include <cstdint>

namespace goldfish::devices::media {

// How the media HAL writes decoded frames into virtio-gpu resources.
// Production binds the virtio-gpu-gfxstream glue (MakeVirtioGpuImageTransfer,
// virtio_gpu_image_transfer.h); tests inject a fake. Return values are 0 or
// a negative errno.
//
// Threads: TransferNv12 and ReadColorBuffer run on the QEMU loop (BQL held;
// or the QEMU thread inside SaveToSnapshot).
class IImageTransfer {
  public:
    virtual ~IImageTransfer() = default;

    // Uploads an NV12 image (Y plane followed by interleaved UV, `stride`
    // bytes per Y row, `size` = stride * height * 3 / 2) into `resource_id`.
    virtual int32_t TransferNv12(uint32_t resource_id, uint32_t width, uint32_t height,
                                 uint32_t stride, const void* nv12, uint32_t size) = 0;

    // Reads `size` bytes from `resource_id` (`width` x `height`, `stride`
    // bytes per row, or 0 for default transfer layout) into `out`. Runs on the
    // QEMU loop.
    virtual int32_t ReadColorBuffer(uint32_t resource_id, uint32_t width, uint32_t height,
                                    uint32_t stride, void* out, uint32_t size) {
        return -ENOTSUP;
    }
};

}  // namespace goldfish::devices::media
