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

#include "goldfish/media/MediaSnapshotState.h"

#include <utility>

#include "absl/log/log.h"
#include "absl/strings/str_cat.h"

#include "android/status/status_macros.h"
#include "goldfish/archive/collections/span.h"
#include "goldfish/media/GoldfishMediaDefs.h"

namespace goldfish::media {

namespace {

// A frame of 8-bit I420 can never be larger than this; it bounds snapshot
// allocations against corrupted streams (16384 x 16384 x 1.5).
constexpr size_t kMaxFrameBytes =
        static_cast<size_t>(kMaxFrameDimension) * kMaxFrameDimension * 3ULL / 2ULL;
constexpr size_t kMaxPacketBytes = 32ULL * 1024ULL * 1024ULL;

}  // namespace

void WriteByteBuffer(archive::IWriter& w, const std::vector<uint8_t>& buf) {
    w << buf.size();
    if (!buf.empty()) {
        w.Write(buf.data(), buf.size());
    }
}

absl::Status ReadByteBuffer(archive::IReader& r, std::vector<uint8_t>* out, size_t max_bytes) {
    ASSIGN_OR_RETURN(const size_t size, archive::ReadOneValue<size_t>(r));
    if (size > max_bytes) {
        return absl::InvalidArgumentError(absl::StrCat("Archived media byte buffer size (", size,
                                                       ") exceeds maximum (", max_bytes, ")"));
    }
    std::vector<uint8_t> loaded(size);
    if (!loaded.empty()) {
        RETURN_IF_ERROR(r.Read(loaded.data(), loaded.size()));
    }
    *out = std::move(loaded);
    return absl::OkStatus();
}

bool MediaSnapshotState::SavePacket(std::vector<uint8_t> data, uint64_t pts) {
    if (saved_packets_.size() >= archive::kMaxArchiveElements) {
        LOG_EVERY_N_SEC(WARNING, 5) << "Media packet snapshot queue reached limit ("
                                    << archive::kMaxArchiveElements << "), dropping packet";
        return false;
    }
    saved_packets_.push_back(PacketInfo{std::move(data), pts});
    return true;
}

void MediaSnapshotState::SaveDecodedFrame(FrameInfo frame) {
    if (saved_frames_.size() >= kMaxSavedFrames) {
        LOG_EVERY_N_SEC(WARNING, 5) << "Decoded media frame queue reached limit ("
                                    << kMaxSavedFrames << "), dropping oldest frame";
        saved_frames_.pop_front();
    }
    saved_frames_.push_back(std::move(frame));
}

void MediaSnapshotState::SaveColor(archive::IWriter& w, const ColorAspects& color) {
    w << color.primaries << color.range << color.transfer << color.space;
}

absl::Status MediaSnapshotState::LoadColor(archive::IReader& r, ColorAspects& color) {
    return archive::ReadValue(r, color.primaries, color.range, color.transfer, color.space);
}

void MediaSnapshotState::SaveFrameInfo(archive::IWriter& w, const FrameInfo& frame) {
    WriteByteBuffer(w, frame.data);
    w << frame.width << frame.height;
    SaveColor(w, frame.color);
    w << frame.pts;
    WriteByteBuffer(w, frame.data16);
}

absl::Status MediaSnapshotState::LoadFrameInfo(archive::IReader& r, FrameInfo& frame) {
    RETURN_IF_ERROR(ReadByteBuffer(r, &frame.data, kMaxFrameBytes));
    RETURN_IF_ERROR(archive::ReadValue(r, frame.width, frame.height));
    RETURN_IF_ERROR(LoadColor(r, frame.color));
    RETURN_IF_ERROR(archive::ReadValue(r, frame.pts));
    if (frame.width <= 0 || frame.height <= 0 || frame.width > kMaxFrameDimension ||
        frame.height > kMaxFrameDimension || frame.data.size() > kMaxFrameBytes ||
        frame.data.size() < I420FrameSize(static_cast<uint32_t>(frame.width),
                                          static_cast<uint32_t>(frame.height))) {
        return absl::InvalidArgumentError(
                absl::StrCat("Corrupted media frame in snapshot: ", frame.width, "x", frame.height,
                             ", ", frame.data.size(), " bytes"));
    }
    const size_t expected_data16_bytes = I42016FrameSize(static_cast<uint32_t>(frame.width),
                                                         static_cast<uint32_t>(frame.height));
    RETURN_IF_ERROR(ReadByteBuffer(r, &frame.data16, expected_data16_bytes));
    if (!frame.data16.empty() && frame.data16.size() != expected_data16_bytes) {
        return absl::InvalidArgumentError(
                absl::StrCat("Corrupted 10-bit media frame in snapshot: ", frame.width, "x",
                             frame.height, ", ", frame.data16.size(), " bytes"));
    }
    return absl::OkStatus();
}

void MediaSnapshotState::SavePacketInfo(archive::IWriter& w, const PacketInfo& pkt) {
    WriteByteBuffer(w, pkt.data);
    w << pkt.pts;
}

absl::Status MediaSnapshotState::LoadPacketInfo(archive::IReader& r, PacketInfo& pkt) {
    RETURN_IF_ERROR(ReadByteBuffer(r, &pkt.data, kMaxPacketBytes));
    return archive::ReadValue(r, pkt.pts);
}

void MediaSnapshotState::Save(archive::IWriter& w) const {
    WriteByteBuffer(w, vps_);
    WriteByteBuffer(w, sps_);
    WriteByteBuffer(w, pps_);
    w << saved_packets_.size();
    for (const PacketInfo& pkt : saved_packets_) {
        SavePacketInfo(w, pkt);
    }
    w << saved_frames_.size();
    for (const FrameInfo& frame : saved_frames_) {
        SaveFrameInfo(w, frame);
    }
}

absl::Status MediaSnapshotState::Load(archive::IReader& r) {
    RETURN_IF_ERROR(ReadByteBuffer(r, &vps_, kMaxPacketBytes));
    RETURN_IF_ERROR(ReadByteBuffer(r, &sps_, kMaxPacketBytes));
    RETURN_IF_ERROR(ReadByteBuffer(r, &pps_, kMaxPacketBytes));

    ASSIGN_OR_RETURN(const size_t packet_count, archive::ReadOneValue<size_t>(r));
    if (packet_count > archive::kMaxArchiveElements) {
        return absl::InvalidArgumentError("Too many media packets in snapshot");
    }
    saved_packets_.clear();
    saved_packets_.resize(packet_count);
    for (PacketInfo& pkt : saved_packets_) {
        RETURN_IF_ERROR(LoadPacketInfo(r, pkt));
    }

    ASSIGN_OR_RETURN(const size_t frame_count, archive::ReadOneValue<size_t>(r));
    if (frame_count > kMaxSavedFrames) {
        return absl::InvalidArgumentError("Too many media frames in snapshot");
    }
    saved_frames_.clear();
    for (size_t i = 0; i < frame_count; ++i) {
        FrameInfo frame;
        RETURN_IF_ERROR(LoadFrameInfo(r, frame));
        saved_frames_.push_back(std::move(frame));
    }
    VLOG(2) << "loaded " << packet_count << " packets and " << frame_count << " frames";
    return absl::OkStatus();
}

}  // namespace goldfish::media
