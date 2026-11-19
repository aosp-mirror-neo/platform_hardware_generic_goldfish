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

#include <cstdint>
#include <memory>
#include <string_view>

#include "goldfish/async/event_loop.h"
#include "goldfish/devices/connector_registry.h"
#include "goldfish/devices/internal/hal_plug.h"
#include "goldfish/devices/media/image_transfer.h"
#include "goldfish/media/media_codec_options.h"

namespace goldfish::devices::media {

// Host side of the API >= 37 guest video codec transport (vsock HalPlug
// "media"). Every guest C2 decoder/encoder component opens one connection and
// sends framed requests (see media_wire.h); each connection owns one
// goldfish::media::MediaCodecCore driven by a dedicated worker thread, so a
// slow software codec never stalls the shared client loop.
//
// Decoded frames either travel back to the guest inside the response
// (hostColorBufferId < 0, or no GPU) or are uploaded straight into the
// virtio-gpu resource the guest named, as NV12, from the QEMU loop.
class IMediaDevice : public HalPlug {
  public:
    static constexpr std::string_view kServiceName = "media";

    // `client_loop` runs the HalPlug callbacks, `qemu_loop` the GPU uploads
    // through `transfer` (image_transfer.h; production binds the
    // virtio-gpu-gfxstream glue with MakeVirtioGpuImageTransfer(), tests
    // inject a fake). A null `transfer` means -gpu off: every frame is then
    // returned to the guest in the response. `options` configures every
    // codec (hardware acceleration).
    static void RegisterDevice(IConnectorRegistry* registry, async::EventLoop* client_loop,
                               async::EventLoop* qemu_loop,
                               std::shared_ptr<IImageTransfer> transfer,
                               ::goldfish::media::MediaCodecOptions options = {});
};

}  // namespace goldfish::devices::media
