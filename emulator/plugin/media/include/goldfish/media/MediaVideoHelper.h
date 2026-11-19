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
#include <list>
#include <string>

#include "goldfish/media/MediaSnapshotState.h"

namespace goldfish::media {

// A video decoder backend: compressed packets in, 8-bit I420 frames out.
// MediaFfmpegVideoHelper is the implementation (software libavcodec, or a
// libavcodec hwaccel with readback to system memory).
class MediaVideoHelper {
  public:
    MediaVideoHelper() = default;
    virtual ~MediaVideoHelper() = default;

    // return true if success; false otherwise
    virtual bool Init() { return false; }
    virtual void Decode(const uint8_t* frame, size_t size, uint64_t input_pts) {}
    virtual void Flush() {}
    virtual void DeInit() {}

    // Pops the oldest decoded frame; returns false when there is none.
    bool ReceiveFrame(MediaSnapshotState::FrameInfo* frame_info);

    // While ignoring, decoded frames are dropped instead of queued (used when
    // replaying packets after a snapshot load).
    void SetIgnoreDecodedFrames() { ignore_decoder_output_ = true; }
    void SetSaveDecodedFrames() { ignore_decoder_output_ = false; }

    // Software fallback of a hardware backend. When a hardware decoder fails
    // mid-stream the helper reopens itself in software mode and returns true
    // from TakeSoftwareFallbackRequest() exactly once: the owner must then
    // re-feed the packets since the last key frame (it keeps them for
    // snapshots) between BeginFallbackReplay() and EndFallbackReplay(), and
    // the packet whose Decode() triggered the fallback once more after that.
    // During the replay, the exact number of frames already decoded in the
    // current GOP are dropped, so the guest sees neither a gap nor a duplicate
    // regardless of negative, duplicate, or out-of-order PTS values.
    virtual bool TakeSoftwareFallbackRequest() { return false; }
    void BeginFallbackReplay() {
        in_fallback_replay_ = true;
        drop_decoded_frames_ = gop_decoded_frames_;
        gop_decoded_frames_ = 0;
    }
    void EndFallbackReplay() {
        in_fallback_replay_ = false;
        drop_decoded_frames_ = 0;
    }

    // Marks the next non-replay Decode() call as the start of a new GOP in
    // the caller's saved packet history.
    void ArmNewGopForNextPacket() { next_packet_starts_gop_ = true; }

    // Notifies the helper that the caller cleared its saved GOP packet list.
    void AcknowledgeGopReset() {
        next_packet_starts_gop_ = false;
        if (gop_advanced_for_last_packet_) {
            gop_advanced_for_last_packet_ = false;
            return;
        }
        AdvanceGop();
    }

    void ResetDeliveryState() {
        gop_decoded_frames_ = 0;
        drop_decoded_frames_ = 0;
        prev_gop_decoded_frames_ = 0;
        in_fallback_replay_ = false;
        next_packet_starts_gop_ = false;
        gop_advanced_for_last_packet_ = false;
        AdvanceGop();
    }

    // A human readable name of the active backend ("software", "vaapi", ...).
    virtual std::string BackendName() const { return "software"; }
    // A stable tag of the active backend for snapshots: 0 for software,
    // otherwise the AVHWDeviceType value. Only informative; a loaded snapshot
    // always re-selects the backend for the current host.
    virtual uint32_t BackendTag() const { return 0; }

    virtual int Error() const { return 0; }
    virtual bool Good() const { return true; }
    virtual bool Fatal() const { return false; }

  protected:
    // Queues a decoded frame, honoring the ignore / fallback-replay rules.
    void PushDecodedFrame(MediaSnapshotState::FrameInfo frame, bool in_current_gop = true);
    // Counts a decoded frame produced while ignore_decoder_output_ is set
    // (e.g. during snapshot load packet replay).
    void RecordIgnoredFrame(bool in_current_gop = true);
    // Returns the GOP tag to stamp onto the next outgoing AVPacket, advancing
    // the GOP counter when ArmNewGopForNextPacket() was set.
    uint32_t PreparePacketGopId();
    // Rolls back a GOP advance if the packet that started the new GOP failed
    // before the caller committed it to saved_packets_.
    void RollbackUncommittedGopAdvance();
    bool IsGopIdCurrent(uint32_t gop_id) const { return gop_id == 0U || gop_id == current_gop_id_; }

    bool ignore_decoder_output_ = false;

    std::list<MediaSnapshotState::FrameInfo> saved_decoded_frames_;

  private:
    void AdvanceGop() {
        ++current_gop_id_;
        if (current_gop_id_ == 0U) {
            current_gop_id_ = 1U;
        }
        gop_decoded_frames_ = 0;
    }

    size_t gop_decoded_frames_ = 0;
    size_t drop_decoded_frames_ = 0;
    size_t prev_gop_decoded_frames_ = 0;
    uint32_t current_gop_id_ = 1U;
    uint32_t prev_gop_id_ = 1U;
    bool in_fallback_replay_ = false;
    bool next_packet_starts_gop_ = false;
    bool gop_advanced_for_last_packet_ = false;
};

}  // namespace goldfish::media
