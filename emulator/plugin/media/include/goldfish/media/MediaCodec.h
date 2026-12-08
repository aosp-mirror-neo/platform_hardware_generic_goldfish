// Copyright 2019 The Android Open Source Project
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

#include "absl/status/status.h"

#include "goldfish/archive/reader.h"
#include "goldfish/archive/writer.h"
#include "goldfish/media/GoldfishMediaDefs.h"

namespace goldfish::media {

// One host codec (all guest decoder instances of one codec family).
class MediaCodec {
  public:
    MediaCodec() = default;
    virtual ~MediaCodec() = default;

    // Handler called from the guest media device. `ptr` points at the 1 MiB
    // slot the guest selected: the 256-byte parameter block, followed by the
    // return block at +256 and the data area at +4096. `capacity` is the
    // number of bytes addressable from `ptr` (at least one slot); every
    // guest-supplied offset in the parameter block is bounded by it.
    virtual void HandlePing(MediaCodecType type, MediaOperation op, void* ptr, size_t capacity) = 0;

    // For snapshots
    virtual void Save(archive::IWriter& w) const = 0;
    virtual absl::Status Load(archive::IReader& r) = 0;
};

}  // namespace goldfish::media
