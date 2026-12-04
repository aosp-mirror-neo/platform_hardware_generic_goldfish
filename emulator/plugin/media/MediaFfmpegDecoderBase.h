// Copyright (C) 2026 The Android Open Source Project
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
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "absl/status/status.h"

#include "goldfish/archive/reader.h"
#include "goldfish/media/GoldfishMediaDefs.h"
#include "goldfish/media/MediaHostRenderer.h"
#include "goldfish/media/MediaSnapshotHelper.h"
#include "goldfish/media/MediaSnapshotState.h"
#include "goldfish/media/MediaVideoHelper.h"
#include "goldfish/media/media_codec_options.h"
#include "goldfish/media/media_frame_sink.h"

namespace goldfish::media {

// Shared FFmpeg-backed video decoder session base used by the H.264, HEVC,
// VP8, VP9, and AV1 decoders. Owns the MediaFfmpegVideoHelper lifecycle,
// hardware-to-software fallback replay, frame queue & snapshot replay, and the
// host-color-buffer / guest-memory frame delivery pipeline.
class MediaFfmpegDecoderBase {
  public:
    struct DeliveredFrameInfo {
        size_t frame_size = 0;
        int width = 0;
        int height = 0;
        uint64_t pts = 0;
        MediaSnapshotState::ColorAspects color;
        bool is_16bit = false;
    };

    MediaFfmpegDecoderBase(int ffmpeg_type, MediaSnapshotHelper::CodecType snapshot_codec_type,
                           std::string log_tag, MediaFrameSink* sink, MediaCodecOptions options);
    virtual ~MediaFfmpegDecoderBase();

    MediaFfmpegDecoderBase(const MediaFfmpegDecoderBase&) = delete;
    MediaFfmpegDecoderBase& operator=(const MediaFfmpegDecoderBase&) = delete;

  protected:
    void InitVideoHelper(int threads);
    void ResetSnapshotHelper(MediaSnapshotHelper::CodecType snapshot_codec_type);
    void DestroyVideoContext();

    void DecodePacketInternal(const uint8_t* data, size_t len, uint64_t pts,
                              bool starts_new_gop = false);

    enum class ParamSetNaluKind { kVps, kSps, kPps, kOther };

    struct ParameterSetReorderState {
        bool require_vps = false;
        bool has_vps = false;
        bool has_sps = false;
        std::vector<uint8_t> pending_sps;
        std::vector<uint8_t> pending_pps;

        void Reset() {
            has_vps = !require_vps;
            has_sps = false;
            pending_sps.clear();
            pending_pps.clear();
        }

        void RestoreFromSnapshot(const MediaSnapshotHelper& helper) {
            has_vps = !require_vps || helper.HasVps();
            has_sps = has_vps && helper.HasSps();
            pending_sps.clear();
            pending_pps.clear();
            if (!has_vps && !helper.SavedSps().empty()) {
                pending_sps = helper.SavedSps();
            }
            if (!has_sps && !helper.SavedPps().empty()) {
                pending_pps = helper.SavedPps();
            }
        }
    };

    // Buffers out-of-order Annex-B parameter sets (PPS before SPS, or SPS/PPS
    // before VPS) until their prerequisite arrives, then forwards them in
    // canonical order to DecodePacketInternal().
    void DecodeWithParameterSetOrdering(
            ParameterSetReorderState* state, const uint8_t* data, size_t len, uint64_t pts,
            bool starts_new_gop,
            const std::function<ParamSetNaluKind(const uint8_t*, size_t)>& classify);
    void FetchAllFrames();
    void FlushVideo();

    // Resolves effective color metadata for host color buffer rendering:
    // the range signalled by the bitstream (VUI / header) wins; primaries and
    // transfer are the container values from SendMetadata, or BT.601 / SMPTE
    // 170M when the guest sent none.
    static MetadataParam ResolveEffectiveColorMetadata(
            const std::optional<MetadataParam>& container,
            const MediaSnapshotState::ColorAspects& bitstream);

    // Delivers snapshot_helper_.FrontFrame() via host color buffer upload or
    // bounded guest memory copy, then discards the front frame. Returns false
    // if no frame was queued or delivery failed (dropping the undeliverable
    // frame).
    bool DeliverFrontFrame(bool gpu_render, int32_t host_color_buffer_id, uint64_t output_offset,
                           uint8_t* output_dst, size_t capacity, const MetadataParam* metadata,
                           DeliveredFrameInfo* out, bool prefer_16bit);

    // Loads snapshot_helper_ state and replays saved packets through the
    // active video helper (handling software fallback if triggered mid-replay).
    absl::Status LoadSnapshotAndReplay(archive::IReader& r);

    bool HasVideoContext() const { return video_helper_ != nullptr; }
    uint32_t BackendTag() const {
        return video_helper_ != nullptr ? video_helper_->BackendTag() : 0U;
    }
    const std::string& LogTag() const { return log_tag_; }
    MediaSnapshotHelper& SnapshotHelper() { return snapshot_helper_; }
    const MediaSnapshotHelper& SnapshotHelper() const { return snapshot_helper_; }

  private:
    void BindSnapshotHelperCallbacks();
    void HandleSoftwareFallback(bool flush = false);
    void OneShotDecode(const uint8_t* data, size_t len, uint64_t pts, bool* fallback_triggered);

    const int ffmpeg_type_;
    const std::string log_tag_;
    const MediaCodecOptions options_;
    MediaHostRenderer renderer_;
    MediaSnapshotHelper snapshot_helper_;
    std::unique_ptr<MediaVideoHelper> video_helper_;
    // Hardware decoding failed for this instance: stay in software.
    bool hw_decode_failed_ = false;
};

}  // namespace goldfish::media
