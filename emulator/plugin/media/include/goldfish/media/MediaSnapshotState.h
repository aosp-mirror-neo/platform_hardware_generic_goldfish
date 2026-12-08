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
#include <vector>

#include "absl/status/status.h"

#include "goldfish/archive/reader.h"
#include "goldfish/archive/writer.h"

namespace goldfish::media {

class MediaSnapshotHelper;

// The part of a decoder's state that is written to a snapshot: the parameter
// sets and compressed packets needed to rebuild the codec context (replayed
// on load), plus the decoded frames the guest has not fetched yet.
class MediaSnapshotState {
  public:
    static constexpr size_t kMaxSavedFrames = 1024;

    struct ColorAspects {
        uint32_t primaries = 0;
        uint32_t range = 0;
        uint32_t transfer = 0;
        uint32_t space = 0;
    };

    struct PacketInfo {
        std::vector<uint8_t> data;
        uint64_t pts = 0;
    };

    struct FrameInfo {
        // 8-bit I420 of width x height.
        std::vector<uint8_t> data;
        int width = 0;
        int height = 0;
        uint64_t pts = 0;
        ColorAspects color;
        // Optional 10-bit planar I42016 (I42016FrameSize(width, height) bytes)
        // retained for 10-bit AV1 bytebuffer output; empty for 8-bit frames.
        std::vector<uint8_t> data16;
    };

    // Appends a compressed packet for replay on snapshot restore / fallback.
    bool SavePacket(std::vector<uint8_t> data, uint64_t pts = 0);
    void SaveVps(std::vector<uint8_t> vps) { vps_ = std::move(vps); }
    void SaveSps(std::vector<uint8_t> sps) { sps_ = std::move(sps); }
    void SavePps(std::vector<uint8_t> pps) { pps_ = std::move(pps); }

    void SaveDecodedFrame(FrameInfo frame);
    size_t SavedFramesCount() const { return saved_frames_.size(); }
    size_t SavedPacketsCount() const { return saved_packets_.size(); }

    void Save(archive::IWriter& w) const;
    absl::Status Load(archive::IReader& r);

    FrameInfo* FrontFrame() { return saved_frames_.empty() ? nullptr : &saved_frames_.front(); }

    void DiscardFrontFrame() {
        if (!saved_frames_.empty()) {
            saved_frames_.pop_front();
        }
    }

    friend MediaSnapshotHelper;

  private:
    static void SaveFrameInfo(archive::IWriter& w, const FrameInfo& frame);
    static void SavePacketInfo(archive::IWriter& w, const PacketInfo& pkt);
    static void SaveColor(archive::IWriter& w, const ColorAspects& color);
    static absl::Status LoadFrameInfo(archive::IReader& r, FrameInfo& frame);
    static absl::Status LoadPacketInfo(archive::IReader& r, PacketInfo& pkt);
    static absl::Status LoadColor(archive::IReader& r, ColorAspects& color);

    std::vector<uint8_t> vps_;  // vps NALU (HEVC only)
    std::vector<uint8_t> sps_;  // sps NALU
    std::vector<uint8_t> pps_;  // pps NALU
    std::vector<PacketInfo> saved_packets_;
    std::list<FrameInfo> saved_frames_;
};

void WriteByteBuffer(archive::IWriter& w, const std::vector<uint8_t>& buf);
absl::Status ReadByteBuffer(archive::IReader& r, std::vector<uint8_t>* out, size_t max_bytes);

}  // namespace goldfish::media
