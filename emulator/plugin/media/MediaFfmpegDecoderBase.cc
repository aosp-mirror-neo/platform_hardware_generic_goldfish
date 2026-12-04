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

#include "MediaFfmpegDecoderBase.h"

#include <algorithm>
#include <cstring>
#include <utility>

#include "absl/log/log.h"

#include "goldfish/media/H264NaluParser.h"
#include "goldfish/media/MediaFfmpegVideoHelper.h"

namespace goldfish::media {

MediaFfmpegDecoderBase::MediaFfmpegDecoderBase(int ffmpeg_type,
                                               MediaSnapshotHelper::CodecType snapshot_codec_type,
                                               std::string log_tag, MediaFrameSink* sink,
                                               MediaCodecOptions options)
        : ffmpeg_type_(ffmpeg_type)
        , log_tag_(std::move(log_tag))
        , options_(std::move(options))
        , renderer_(sink)
        , snapshot_helper_(snapshot_codec_type) {
    BindSnapshotHelperCallbacks();
}

MediaFfmpegDecoderBase::~MediaFfmpegDecoderBase() {
    DestroyVideoContext();
}

void MediaFfmpegDecoderBase::BindSnapshotHelperCallbacks() {
    snapshot_helper_.SetGopResetCallback([this]() {
        if (video_helper_ != nullptr) {
            video_helper_->AcknowledgeGopReset();
        }
    });
}

void MediaFfmpegDecoderBase::InitVideoHelper(int threads) {
    MediaFfmpegVideoHelper::HwOptions hw;
    hw.enabled = options_.allow_hw_decode && !hw_decode_failed_;
    hw.device = options_.hw_device;
    hw.simulate_hw_failure_at_packet = options_.simulate_hw_failure_at_packet;
    hw.simulate_hw_failure_on_flush = options_.simulate_hw_failure_on_flush;
    hw.log_tag = log_tag_;
    auto helper = std::make_unique<MediaFfmpegVideoHelper>(ffmpeg_type_, threads, std::move(hw));
    if (!helper->Init()) {
        LOG(ERROR) << "failed to create ffmpeg decoder for " << log_tag_;
        return;
    }
    video_helper_ = std::move(helper);
}

void MediaFfmpegDecoderBase::ResetSnapshotHelper(
        MediaSnapshotHelper::CodecType snapshot_codec_type) {
    snapshot_helper_ = MediaSnapshotHelper(snapshot_codec_type);
    BindSnapshotHelperCallbacks();
}

void MediaFfmpegDecoderBase::DestroyVideoContext() {
    while (snapshot_helper_.FrontFrame() != nullptr) {
        snapshot_helper_.DiscardFrontFrame();
    }
    if (video_helper_ != nullptr) {
        video_helper_->DeInit();
        video_helper_.reset();
    }
}

void MediaFfmpegDecoderBase::DecodePacketInternal(const uint8_t* data, size_t len, uint64_t pts,
                                                  bool starts_new_gop) {
    if (video_helper_ == nullptr) {
        LOG(WARNING) << log_tag_ << " has no video helper, dropping packet";
        return;
    }
    if (starts_new_gop) {
        video_helper_->ArmNewGopForNextPacket();
    }
    video_helper_->Decode(data, len, pts);
    if (video_helper_->TakeSoftwareFallbackRequest()) {
        HandleSoftwareFallback();
        if (starts_new_gop) {
            video_helper_->ArmNewGopForNextPacket();
        }
        video_helper_->Decode(data, len, pts);  // the packet that hit the failure
    }
}

void MediaFfmpegDecoderBase::HandleSoftwareFallback(bool flush) {
    // The helper reopened itself in software mode with no decoder state:
    // feed it the parameter sets and the packets since the last key frame
    // (kept for snapshots). Frames the guest already received are
    // filtered by the helper, the rest is queued like any other output.
    hw_decode_failed_ = true;
    video_helper_->BeginFallbackReplay();
    snapshot_helper_.Replay([this](const uint8_t* data, size_t len, uint64_t pts) {
        video_helper_->Decode(data, len, pts);
        FetchAllFrames();
    });
    if (flush) {
        video_helper_->Flush();
    }
    video_helper_->EndFallbackReplay();
}

void MediaFfmpegDecoderBase::FetchAllFrames() {
    if (video_helper_ == nullptr) {
        return;
    }
    MediaSnapshotState::FrameInfo frame;
    while (video_helper_->ReceiveFrame(&frame)) {
        snapshot_helper_.SaveDecodedFrame(std::move(frame));
        frame = MediaSnapshotState::FrameInfo{};
    }
}

void MediaFfmpegDecoderBase::FlushVideo() {
    if (video_helper_ != nullptr) {
        video_helper_->Flush();
        if (video_helper_->TakeSoftwareFallbackRequest()) {
            HandleSoftwareFallback(/*flush=*/true);
        }
        FetchAllFrames();
    }
    snapshot_helper_.ClearSavedPackets();
}

// static
MetadataParam MediaFfmpegDecoderBase::ResolveEffectiveColorMetadata(
        const std::optional<MetadataParam>& container,
        const MediaSnapshotState::ColorAspects& bitstream) {
    MetadataParam effective{.type = 1, .primaries = 0, .range = 0, .transfer = 0};
    if (container.has_value()) {
        effective = *container;
        effective.type = 1;
    }
    // As in the legacy emulator: the range the bitstream signals wins over the
    // container's (until the guest has seen the first decoded frame it only
    // knows, and sends, its default), while primaries and transfer come from
    // the guest only. Bitstream primaries are not used: Android 12 software
    // encoders tag 720p streams BT.709 but convert with the BT.601 matrix.
    if (bitstream.range == 1 || bitstream.range == 2) {
        effective.range = 3U - bitstream.range;
    } else if (effective.range == 0) {
        effective.range = 2U;
    }
    if (effective.primaries == 0) {
        effective.primaries = 4U;
    }
    if (effective.transfer == 0) {
        effective.transfer = 3U;
    }
    return effective;
}

bool MediaFfmpegDecoderBase::DeliverFrontFrame(bool gpu_render, int32_t host_color_buffer_id,
                                               uint64_t output_offset, uint8_t* output_dst,
                                               size_t capacity, const MetadataParam* metadata,
                                               DeliveredFrameInfo* out, bool prefer_16bit) {
    MediaSnapshotState::FrameInfo* frame = snapshot_helper_.FrontFrame();
    if (frame == nullptr) {
        return false;
    }

    bool need_to_copy_to_guest = true;

    const bool deliver_16bit = !gpu_render && prefer_16bit && !frame->data16.empty();
    const size_t frame_size = deliver_16bit ? I42016FrameSize(frame->width, frame->height)
                                            : I420FrameSize(frame->width, frame->height);

    if (need_to_copy_to_guest && gpu_render) {
        VLOG(2) << "rendering to host side color buffer with id " << host_color_buffer_id;
        const absl::Status status =
                renderer_.RenderToHostColorBuffer(host_color_buffer_id, frame->width, frame->height,
                                                  frame->data.data(), frame->data.size(), metadata);
        if (!status.ok()) {
            // The guest renders from the color buffer and never reads the
            // output area in this mode: do not pretend a frame was delivered.
            LOG_EVERY_N_SEC(WARNING, 5)
                    << log_tag_ << ": cannot render frame to host color buffer "
                    << host_color_buffer_id << ", dropping the frame: " << status;
            snapshot_helper_.DiscardFrontFrame();
            return false;
        }
        need_to_copy_to_guest = false;
    }

    if (need_to_copy_to_guest) {
        const std::vector<uint8_t>& src_data = deliver_16bit ? frame->data16 : frame->data;
        if (output_offset > capacity || frame_size > capacity - output_offset) {
            // The guest cannot receive this frame; drop it so it does not
            // keep asking for a frame it can never fetch.
            LOG_EVERY_N_SEC(ERROR, 5)
                    << log_tag_ << ": GetImage output (offset " << output_offset << ", size "
                    << frame_size << ") lies outside the shared region (" << capacity
                    << " bytes from the slot), discarding the frame";
            snapshot_helper_.DiscardFrontFrame();
            return false;
        }
        std::memcpy(output_dst, src_data.data(), std::min(frame_size, src_data.size()));
    }

    out->frame_size = frame_size;
    out->width = frame->width;
    out->height = frame->height;
    out->pts = frame->pts;
    out->color = frame->color;
    out->is_16bit = deliver_16bit;
    snapshot_helper_.DiscardFrontFrame();
    return true;
}

void MediaFfmpegDecoderBase::OneShotDecode(const uint8_t* data, size_t len, uint64_t pts,
                                           bool* fallback_triggered) {
    if (*fallback_triggered || video_helper_ == nullptr) {
        return;
    }
    video_helper_->Decode(data, len, pts);
    if (video_helper_->TakeSoftwareFallbackRequest()) {
        hw_decode_failed_ = true;
        *fallback_triggered = true;
        return;
    }
    MediaSnapshotState::FrameInfo frame;
    while (video_helper_->ReceiveFrame(&frame)) {
    }
}

absl::Status MediaFfmpegDecoderBase::LoadSnapshotAndReplay(archive::IReader& r) {
    if (video_helper_ != nullptr) {
        video_helper_->SetIgnoreDecodedFrames();
    }
    bool fallback_triggered = false;
    auto replay_fn = [this, &fallback_triggered](const uint8_t* data, size_t len, uint64_t pts) {
        OneShotDecode(data, len, pts, &fallback_triggered);
    };
    const absl::Status status = snapshot_helper_.Load(r, replay_fn);
    if (status.ok() && fallback_triggered && video_helper_ != nullptr) {
        fallback_triggered = false;
        video_helper_->ResetDeliveryState();
        snapshot_helper_.Replay(replay_fn);
    }
    if (video_helper_ != nullptr) {
        video_helper_->SetSaveDecodedFrames();
    }
    return status;
}

void MediaFfmpegDecoderBase::DecodeWithParameterSetOrdering(
        ParameterSetReorderState* state, const uint8_t* data, size_t len, uint64_t pts,
        bool starts_new_gop,
        const std::function<ParamSetNaluKind(const uint8_t*, size_t)>& classify) {
    constexpr size_t kMaxPendingParamSetBytes = size_t{64} * 1024;
    if (state->has_vps && state->has_sps) {
        DecodePacketInternal(data, len, pts, starts_new_gop);
        return;
    }

    std::vector<uint8_t> vps_nals;
    std::vector<uint8_t> sps_nals;
    std::vector<uint8_t> pps_nals;
    std::vector<uint8_t> other_nals;
    bool out_of_order = false;
    const bool found_nalus =
            H264NaluParser::ForEachAnnexBNalu(data, len, [&](const uint8_t* nalu, size_t nalu_len) {
                switch (classify(nalu, nalu_len)) {
                case ParamSetNaluKind::kVps:
                    vps_nals.insert(vps_nals.end(), nalu, nalu + nalu_len);
                    break;
                case ParamSetNaluKind::kSps:
                    if (!state->has_vps && vps_nals.empty()) {
                        out_of_order = true;
                    }
                    sps_nals.insert(sps_nals.end(), nalu, nalu + nalu_len);
                    break;
                case ParamSetNaluKind::kPps:
                    if (!state->has_sps && sps_nals.empty()) {
                        out_of_order = true;
                    }
                    pps_nals.insert(pps_nals.end(), nalu, nalu + nalu_len);
                    break;
                case ParamSetNaluKind::kOther:
                    other_nals.insert(other_nals.end(), nalu, nalu + nalu_len);
                    break;
                }
            });

    if (!found_nalus) {
        DecodePacketInternal(data, len, pts, starts_new_gop);
        return;
    }

    const bool now_has_vps = state->has_vps || !vps_nals.empty();
    const bool now_has_sps =
            now_has_vps && (state->has_sps || !state->pending_sps.empty() || !sps_nals.empty());
    if (!out_of_order && state->pending_sps.empty() && state->pending_pps.empty() &&
        (now_has_vps || sps_nals.empty()) && (now_has_sps || pps_nals.empty())) {
        state->has_vps = now_has_vps;
        state->has_sps = now_has_sps;
        DecodePacketInternal(data, len, pts, starts_new_gop);
        return;
    }

    std::vector<uint8_t> reordered;
    if (!vps_nals.empty()) {
        reordered.insert(reordered.end(), vps_nals.begin(), vps_nals.end());
        state->has_vps = true;
    }
    if (state->has_vps) {
        if (!state->pending_sps.empty()) {
            reordered.insert(reordered.end(), state->pending_sps.begin(), state->pending_sps.end());
            state->pending_sps.clear();
            state->has_sps = true;
        }
        if (!sps_nals.empty()) {
            reordered.insert(reordered.end(), sps_nals.begin(), sps_nals.end());
            state->has_sps = true;
        }
    } else if (!sps_nals.empty()) {
        if (state->pending_sps.size() + sps_nals.size() <= kMaxPendingParamSetBytes) {
            VLOG(2) << LogTag() << ": buffering " << sps_nals.size()
                    << " bytes of SPS received before VPS";
            state->pending_sps.insert(state->pending_sps.end(), sps_nals.begin(), sps_nals.end());
        } else {
            LOG(WARNING) << LogTag() << ": dropping " << sps_nals.size()
                         << " bytes of pending SPS (buffered " << state->pending_sps.size() << " + "
                         << sps_nals.size() << " > cap " << kMaxPendingParamSetBytes << ")";
        }
    }
    if (state->has_sps) {
        if (!state->pending_pps.empty()) {
            reordered.insert(reordered.end(), state->pending_pps.begin(), state->pending_pps.end());
            state->pending_pps.clear();
        }
        if (!pps_nals.empty()) {
            reordered.insert(reordered.end(), pps_nals.begin(), pps_nals.end());
        }
    } else if (!pps_nals.empty()) {
        if (state->pending_pps.size() + pps_nals.size() <= kMaxPendingParamSetBytes) {
            VLOG(2) << LogTag() << ": buffering " << pps_nals.size()
                    << " bytes of PPS received before SPS";
            state->pending_pps.insert(state->pending_pps.end(), pps_nals.begin(), pps_nals.end());
        } else {
            LOG(WARNING) << LogTag() << ": dropping " << pps_nals.size()
                         << " bytes of pending PPS (buffered " << state->pending_pps.size() << " + "
                         << pps_nals.size() << " > cap " << kMaxPendingParamSetBytes << ")";
        }
    }
    if (!other_nals.empty()) {
        reordered.insert(reordered.end(), other_nals.begin(), other_nals.end());
    }
    if (!reordered.empty()) {
        DecodePacketInternal(reordered.data(), reordered.size(), pts, starts_new_gop);
    }
}

}  // namespace goldfish::media
