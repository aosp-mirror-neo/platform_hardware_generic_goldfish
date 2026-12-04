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
#include <memory>

#include "absl/base/thread_annotations.h"
#include "absl/status/status.h"
#include "absl/synchronization/mutex.h"

#include "goldfish/archive/reader.h"
#include "goldfish/archive/writer.h"
#include "goldfish/media/GoldfishMediaDefs.h"
#include "goldfish/media/MediaCodec.h"
#include "goldfish/media/media_codec_options.h"
#include "goldfish/media/media_frame_sink.h"

namespace goldfish::media {

// GPU-agnostic host side of the guest video codecs
// (c2.goldfish.{h264,hevc,vp8,vp9,av1}.{decoder,encoder}). A transport
// (goldfish_address_space for API <= 36, a HalPlug for API >= 37) owns one
// core per guest connection and forwards every guest ping to HandlePing().
//
// The guest shares a region of kRegionSize bytes split into 32 slots of 1 MiB
// (plus one trailing page): slot `s` has its 256-byte parameter block at
// `s << 20`, the host's return block at `(s << 20) + 256` and its bitstream /
// output data at `(s << 20) + 4096`.
class MediaCodecCore {
  public:
    // 32 x 1 MiB slots + 4 KiB, the legacy guest allocation (8193 pages).
    static constexpr size_t kRegionSize = 8193U * 4096U;
    static constexpr size_t kSlotSize = 1U << 20;
    static constexpr size_t kNumSlots = 32;

    // `sink` may be null: GPU uploads then fail and frames are always copied
    // to the slot's output area (guest CPU rendering). It must outlive the core.
    // `options` applies to every codec this core creates.
    explicit MediaCodecCore(MediaFrameSink* sink, MediaCodecOptions options = DefaultOptions());
    ~MediaCodecCore();

    MediaCodecCore(const MediaCodecCore&) = delete;
    MediaCodecCore& operator=(const MediaCodecCore&) = delete;

    // Process-wide options for cores created without explicit ones: the
    // legacy goldfish_address_space media subdevice is created on a guest
    // ping deep inside the device model, where the AVD configuration is not
    // at hand, so the emulator sets them once at startup. Hardware codecs
    // are off until then.
    static void SetDefaultOptions(const MediaCodecOptions& options);
    static MediaCodecOptions DefaultOptions();

    const MediaCodecOptions& options() const { return options_; }

    // `metadata` is the raw 64-bit ping metadata (see GoldfishMediaDefs.h),
    // `region` the base of the guest-shared region and `region_size` its
    // size in bytes (kRegionSize for the legacy guest allocation; a transport
    // may pass a larger host buffer whose tail holds decoded frames). Pings
    // whose slot does not fit entirely inside the region are dropped; the
    // codecs bound every guest-supplied offset by the bytes that remain from
    // the slot base to the end of the region.
    // Dispatches exactly like the legacy address_space_host_media.cpp.
    void HandlePing(uint64_t metadata, uint8_t* region, size_t region_size)
            ABSL_LOCKS_EXCLUDED(mutex_);

    void Save(archive::IWriter& w) const ABSL_LOCKS_EXCLUDED(mutex_);
    absl::Status Load(archive::IReader& r) ABSL_LOCKS_EXCLUDED(mutex_);

    // Decoding of the ping metadata.
    static MediaCodecType CodecTypeOf(uint64_t metadata);
    static MediaOperation OperationOf(uint64_t metadata);
    static uint32_t SlotOf(uint64_t metadata);

  private:
    MediaCodec* CodecFor(MediaCodecType type) ABSL_EXCLUSIVE_LOCKS_REQUIRED(mutex_);

    MediaFrameSink* const sink_;
    const MediaCodecOptions options_;
    mutable absl::Mutex mutex_;
    std::unique_ptr<MediaCodec> vpx_decoder_ ABSL_GUARDED_BY(mutex_);
    std::unique_ptr<MediaCodec> h264_decoder_ ABSL_GUARDED_BY(mutex_);
    std::unique_ptr<MediaCodec> hevc_decoder_ ABSL_GUARDED_BY(mutex_);
    std::unique_ptr<MediaCodec> video_encoder_ ABSL_GUARDED_BY(mutex_);
};

}  // namespace goldfish::media
