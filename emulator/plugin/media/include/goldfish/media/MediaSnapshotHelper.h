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
#include <functional>
#include <vector>

#include "absl/status/status.h"

#include "goldfish/archive/reader.h"
#include "goldfish/archive/writer.h"
#include "goldfish/media/MediaSnapshotState.h"

namespace goldfish::media {

// Tracks, per codec, which compressed packets must be replayed to rebuild the
// decoder after a snapshot load (parameter sets plus everything since the
// last key frame), and queues decoded frames until the guest fetches them.
class MediaSnapshotHelper {
  public:
    enum class CodecType {
        H264 = 1,
        VP8 = 2,
        VP9 = 3,
        HEVC = 4,
        AV1 = 5,
    };

    using OneShotDecode = std::function<void(const uint8_t* data, size_t len, uint64_t pts)>;
    using GopResetCallback = std::function<void()>;

    explicit MediaSnapshotHelper(CodecType type) : type_(type) {}
    ~MediaSnapshotHelper() = default;

    void SetGopResetCallback(GopResetCallback cb) { on_gop_reset_ = std::move(cb); }

    // True when SavePacket(compressed_frame, len, ...) will clear saved_packets_
    // to begin a new GOP.
    bool WillStartNewGop(const uint8_t* compressed_frame, size_t len) const;

    void SavePacket(const uint8_t* compressed_frame, size_t len, uint64_t pts);

    void Save(archive::IWriter& w) const;

    void SaveDecodedFrame(MediaSnapshotState::FrameInfo frame) {
        snapshot_state_.SaveDecodedFrame(std::move(frame));
    }

    MediaSnapshotState::FrameInfo* FrontFrame() { return snapshot_state_.FrontFrame(); }

    void DiscardFrontFrame() { snapshot_state_.DiscardFrontFrame(); }

    // Drops compressed picture packets saved before a Flush() while keeping
    // parameter sets (VPS/SPS/PPS) and queued decoded frames intact.
    void ClearSavedPackets() { StartNewGop(); }

    size_t SavedPacketsCount() const { return snapshot_state_.SavedPacketsCount(); }
    size_t SavedFramesCount() const { return snapshot_state_.SavedFramesCount(); }

    bool HasVps() const { return !snapshot_state_.vps_.empty(); }
    bool HasSps() const { return !snapshot_state_.sps_.empty(); }
    const std::vector<uint8_t>& SavedSps() const { return snapshot_state_.sps_; }
    const std::vector<uint8_t>& SavedPps() const { return snapshot_state_.pps_; }

    // Feeds the saved parameter sets and packets to `one_shot_decode`.
    void Replay(const OneShotDecode& one_shot_decode);

    // Loads the state written by Save() and replays it into `one_shot_decode`.
    absl::Status Load(archive::IReader& r, const OneShotDecode& one_shot_decode);

  private:
    void StartNewGop() {
        snapshot_state_.saved_packets_.clear();
        if (on_gop_reset_) {
            on_gop_reset_();
        }
    }

    void SaveVpxPacket(const uint8_t* compressed_frame, size_t len, uint64_t pts);
    void SaveH264Packet(const uint8_t* compressed_frame, size_t len, uint64_t pts);
    void SaveHevcPacket(const uint8_t* compressed_frame, size_t len, uint64_t pts);

    CodecType type_ = CodecType::H264;
    MediaSnapshotState snapshot_state_;
    GopResetCallback on_gop_reset_;
};

}  // namespace goldfish::media
