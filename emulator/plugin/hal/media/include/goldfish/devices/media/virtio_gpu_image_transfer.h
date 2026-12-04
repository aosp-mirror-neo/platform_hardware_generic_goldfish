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

#include <memory>

#include "goldfish/devices/media/image_transfer.h"

namespace goldfish::devices::media {

// The production IImageTransfer: uploads (NV12 bytes) and color buffer reads
// through the virtioGpuGlue* helpers of the realized virtio-gpu-gfxstream
// device. The device is looked up on every call (it only exists once QEMU
// realized it); the calls return -1 while there is none (-gpu off). The
// uploads must run on the QEMU loop, see image_transfer.h.
std::shared_ptr<IImageTransfer> MakeVirtioGpuImageTransfer();

}  // namespace goldfish::devices::media
