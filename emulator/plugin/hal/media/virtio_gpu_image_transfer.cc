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
#include "goldfish/devices/media/virtio_gpu_image_transfer.h"

#include <cstdint>
#include <memory>

#include "goldfish/devices/virtio_gpu_gfxstream/virtio_gpu_glue.h"

namespace goldfish::devices::media {
namespace {

class VirtioGpuImageTransfer final : public IImageTransfer {
  public:
    int32_t TransferNv12(uint32_t resource_id, uint32_t width, uint32_t height, uint32_t stride,
                         const void* nv12, uint32_t size) override {
        // Resolved lazily: the device is only realized after the HALs register.
        VirtioGpuGlue* gpu = virtioGpuGlueGetInstance();
        if (gpu == nullptr) {
            return -1;
        }
        return virtioGpuGlueImageTransfer(gpu, resource_id, width, height, stride, nv12, size);
    }

    int32_t ReadColorBuffer(uint32_t resource_id, uint32_t width, uint32_t height, uint32_t stride,
                            void* out, uint32_t size) override {
        VirtioGpuGlue* gpu = virtioGpuGlueGetInstance();
        if (gpu == nullptr) {
            return -1;
        }
        return virtioGpuGlueImageRead(gpu, resource_id, width, height, stride, out, size);
    }
};

}  // namespace

std::shared_ptr<IImageTransfer> MakeVirtioGpuImageTransfer() {
    return std::make_shared<VirtioGpuImageTransfer>();
}

}  // namespace goldfish::devices::media
