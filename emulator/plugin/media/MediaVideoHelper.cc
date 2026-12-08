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

#include "goldfish/media/MediaVideoHelper.h"

#include <utility>

#include "absl/log/log.h"

namespace goldfish::media {

bool MediaVideoHelper::ReceiveFrame(MediaSnapshotState::FrameInfo* frame_info) {
    if (saved_decoded_frames_.empty()) {
        VLOG(2) << "no frame to return";
        return false;
    }
    std::swap(*frame_info, saved_decoded_frames_.front());
    saved_decoded_frames_.pop_front();
    VLOG(2) << "has frame to return";
    return true;
}

void MediaVideoHelper::PushDecodedFrame(MediaSnapshotState::FrameInfo frame, bool in_current_gop) {
    if (in_current_gop) {
        ++gop_decoded_frames_;
    } else if (gop_advanced_for_last_packet_) {
        ++prev_gop_decoded_frames_;
    }
    if (ignore_decoder_output_) {
        return;
    }
    if (drop_decoded_frames_ > 0) {
        --drop_decoded_frames_;
        VLOG(2) << "dropping replayed frame with pts " << frame.pts;
        return;
    }
    saved_decoded_frames_.push_back(std::move(frame));
}

void MediaVideoHelper::RecordIgnoredFrame(bool in_current_gop) {
    if (in_current_gop) {
        ++gop_decoded_frames_;
    } else if (gop_advanced_for_last_packet_) {
        ++prev_gop_decoded_frames_;
    }
}

uint32_t MediaVideoHelper::PreparePacketGopId() {
    if (!in_fallback_replay_) {
        gop_advanced_for_last_packet_ = false;
        if (next_packet_starts_gop_) {
            next_packet_starts_gop_ = false;
            prev_gop_id_ = current_gop_id_;
            prev_gop_decoded_frames_ = gop_decoded_frames_;
            AdvanceGop();
            gop_advanced_for_last_packet_ = true;
        }
    }
    return current_gop_id_;
}

void MediaVideoHelper::RollbackUncommittedGopAdvance() {
    if (gop_advanced_for_last_packet_) {
        current_gop_id_ = prev_gop_id_;
        gop_decoded_frames_ = prev_gop_decoded_frames_;
        gop_advanced_for_last_packet_ = false;
        next_packet_starts_gop_ = true;
    }
}

}  // namespace goldfish::media
