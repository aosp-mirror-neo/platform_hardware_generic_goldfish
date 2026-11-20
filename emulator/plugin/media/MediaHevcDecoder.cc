// Copyright (C) 2022 The Android Open Source Project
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

#include "goldfish/media/MediaHevcDecoder.h"

#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <unordered_map>
#include <utility>
#include <vector>

#include "absl/log/log.h"
#include "absl/status/status.h"
#include "absl/strings/str_cat.h"

#include "MediaFfmpegDecoderBase.h"
#include "android/status/status_macros.h"
#include "goldfish/archive/reader.h"
#include "goldfish/archive/writer.h"
#include "goldfish/media/GoldfishMediaDefs.h"
#include "goldfish/media/H264NaluParser.h"
#include "goldfish/media/HevcNaluParser.h"
#include "goldfish/media/HevcPingInfoParser.h"
#include "goldfish/media/MediaSnapshotHelper.h"

namespace goldfish::media {
namespace {

using PixelFormat = MediaHevcDecoder::PixelFormat;
using Err = MediaHevcDecoder::Err;
using InitContextParam = HevcPingInfoParser::InitContextParam;
using DecodeFrameParam = HevcPingInfoParser::DecodeFrameParam;
using ResetParam = HevcPingInfoParser::ResetParam;
using GetImageParam = HevcPingInfoParser::GetImageParam;

constexpr int kFfmpegType = 265;
// Bounds the number of decoder instances restored from a snapshot.
constexpr size_t kMaxDecoders = 1024;
// Legacy snapshot plugin tag for the FFmpeg-backed decoder (PLUGIN_TYPE_GENERIC).
constexpr uint32_t kSnapshotPluginTypeGeneric = 5U;

class HevcDecoderSession final : public MediaFfmpegDecoderBase {
  public:
    HevcDecoderSession(uint64_t id, HevcPingInfoParser parser, MediaFrameSink* sink,
                       MediaCodecOptions options)
            : MediaFfmpegDecoderBase(kFfmpegType, MediaSnapshotHelper::CodecType::HEVC,
                                     absl::StrCat("hevc decoder ", id), sink, std::move(options))
            , parser_(parser) {
        VLOG(2) << "allocated HevcDecoderSession " << this << " with version " << parser_.version();
    }

    ~HevcDecoderSession() override {
        VLOG(2) << "destroyed HevcDecoderSession " << this;
        DestroyContext();
    }

    void InitContext(void* ptr) {
        InitContextParam param{};
        parser_.ParseInitContextParams(ptr, param);
        InitContextInternal(param.width, param.height, param.output_width, param.output_height,
                            param.output_pixel_format);
    }

    void Reset(void* ptr) {
        DestroyContext();
        ResetParam param{};
        parser_.ParseResetParams(ptr, param);
        InitContextInternal(param.width, param.height, param.output_width, param.output_height,
                            param.output_pixel_format);
    }

    void DecodeFrame(void* ptr, size_t capacity) {
        DecodeFrameParam param{};
        parser_.ParseDecodeFrameParams(ptr, capacity, param);
        const uint8_t* frame = param.data;
        const size_t size = param.size;
        const uint64_t input_pts = param.pts;

        // The guest chose both the offset and the size: never read past the
        // bytes addressable from the slot.
        if (frame == nullptr) {
            LOG_EVERY_N_SEC(ERROR, 5)
                    << LogTag() << ": DecodeFrame data (offset " << param.data_offset << ", size "
                    << size << ") lies outside the shared region (" << capacity
                    << " bytes from the slot), dropping it";
            *param.consumed_bytes = 0;
            *param.decoder_error_code = static_cast<int32_t>(Err::NALUIgnored);
            return;
        }

        VLOG(2) << "DecodeFrame(frame=" << static_cast<const void*>(frame) << ", sz=" << size
                << " pts " << input_pts << ")";

        const bool starts_new_gop = SnapshotHelper().WillStartNewGop(frame, size);
        DecodeWithParameterSetOrdering(frame, size, input_pts, starts_new_gop);
        SnapshotHelper().SavePacket(frame, size, input_pts);
        FetchAllFrames();

        *param.consumed_bytes = size;
        *param.decoder_error_code = static_cast<int32_t>(Err::NoErr);
        VLOG(2) << "done decoding this frame";
    }

    void Flush() {
        VLOG(2) << "Flushing...";
        FlushVideo();
        VLOG(2) << "Flushing done";
    }

    void GetImage(void* ptr, size_t capacity) {
        VLOG(2) << "GetImage " << ptr;
        GetImageParam param{};
        parser_.ParseGetImageParams(ptr, capacity, param);

        MediaSnapshotState::FrameInfo* frame = SnapshotHelper().FrontFrame();
        if (frame == nullptr) {
            VLOG(2) << "there is no image";
            *param.decoder_error_code = static_cast<int32_t>(Err::NoDecodedFrame);
            return;
        }

        const MetadataParam effective_metadata =
                ResolveEffectiveColorMetadata(metadata_, frame->color);
        const bool gpu_render = parser_.version() >= 200 && param.host_color_buffer_id >= 0;
        const bool prefer_16bit = !gpu_render && out_pix_fmt_ == PixelFormat::YUV420P16;
        DeliveredFrameInfo delivered;
        if (!DeliverFrontFrame(gpu_render, param.host_color_buffer_id, param.output_offset,
                               param.decoded_frame, capacity, &effective_metadata, &delivered,
                               prefer_16bit) ||
            delivered.frame_size > static_cast<size_t>(std::numeric_limits<int32_t>::max())) {
            *param.decoder_error_code = static_cast<int32_t>(Err::NoDecodedFrame);
            return;
        }

        *param.decoder_error_code = static_cast<int32_t>(delivered.frame_size);
        *param.ret_width = delivered.width;
        *param.ret_height = delivered.height;
        *param.ret_pts = delivered.pts;
        *param.ret_color_primaries = delivered.color.primaries;
        *param.ret_color_range = delivered.color.range;
        *param.ret_color_space = delivered.color.space;
        *param.ret_color_transfer = delivered.color.transfer;

        VLOG(2) << "Copying completed pts " << *param.ret_pts << " w " << *param.ret_width << " h "
                << *param.ret_height << " ow " << output_width_ << " oh " << output_height_;
    }

    void SendMetadata(void* ptr) {
        VLOG(2) << "SendMetadata " << ptr;
        MetadataParam param{};
        parser_.ParseMetadataParams(ptr, param);

        if (!IsSupportedColorMetadata(param)) {
            VLOG(2) << "invalid values in SendMetadata, ignore: range " << param.range
                    << " primaries " << param.primaries << " transfer " << param.transfer;
            return;
        }

        metadata_ = param;
        VLOG(2) << "range " << metadata_->range << " primaries " << metadata_->primaries
                << " transfer " << metadata_->transfer;
    }

    void Save(archive::IWriter& w) const {
        w << parser_.version();
        w << width_ << height_ << output_width_ << output_height_;
        w << static_cast<uint32_t>(out_pix_fmt_);

        const bool has_context = HasVideoContext();
        w << has_context;
        // Informative only; Load() re-selects the backend for the host it runs on.
        w << BackendTag();

        w << metadata_.has_value();
        if (metadata_.has_value()) {
            w << metadata_->type << metadata_->primaries << metadata_->range << metadata_->transfer;
        }

        SnapshotHelper().Save(w);
    }

    absl::Status Load(archive::IReader& r) {
        ASSIGN_OR_RETURN(const uint32_t version, archive::ReadOneValue<uint32_t>(r));
        parser_ = HevcPingInfoParser{version};

        RETURN_IF_ERROR(archive::ReadValue(r, width_, height_, output_width_, output_height_));
        ASSIGN_OR_RETURN(const uint32_t pix_fmt, archive::ReadOneValue<uint32_t>(r));
        out_pix_fmt_ = static_cast<PixelFormat>(pix_fmt);

        ASSIGN_OR_RETURN(const bool has_context, archive::ReadOneValue<bool>(r));
        if (has_context) {
            InitContextInternal(width_, height_, output_width_, output_height_, out_pix_fmt_);
        }
        ASSIGN_OR_RETURN(const uint32_t saved_backend, archive::ReadOneValue<uint32_t>(r));
        VLOG(2) << "snapshot was taken with backend tag " << saved_backend;

        ASSIGN_OR_RETURN(const bool has_metadata, archive::ReadOneValue<bool>(r));
        if (has_metadata) {
            MetadataParam meta{};
            RETURN_IF_ERROR(
                    archive::ReadValue(r, meta.type, meta.primaries, meta.range, meta.transfer));
            metadata_ = meta;
        }

        const absl::Status status = LoadSnapshotAndReplay(r);
        if (status.ok()) {
            param_set_state_.RestoreFromSnapshot(SnapshotHelper());
        }
        VLOG(2) << "Done loading snapshot frames";
        return status;
    }

  private:
    void InitContextInternal(unsigned int width, unsigned int height, unsigned int out_width,
                             unsigned int out_height, PixelFormat out_pix_fmt) {
        VLOG(2) << "InitHevcContext(w=" << width << " h=" << height << " out_w=" << out_width
                << " out_h=" << out_height << " pixfmt=" << static_cast<int>(out_pix_fmt) << ")";
        width_ = width;
        height_ = height;
        output_width_ = out_width;
        output_height_ = out_height;
        out_pix_fmt_ = out_pix_fmt;

        param_set_state_.Reset();
        ResetSnapshotHelper(MediaSnapshotHelper::CodecType::HEVC);
        InitVideoHelper(parser_.version() < 200 ? 1 : 4);
        VLOG(2) << "Successfully created hevc decoder context " << this;
    }

    void DestroyContext() {
        VLOG(2) << "Destroy context " << this;
        param_set_state_.Reset();
        DestroyVideoContext();
    }

    void DecodeWithParameterSetOrdering(const uint8_t* data, size_t len, uint64_t pts,
                                        bool starts_new_gop) {
        MediaFfmpegDecoderBase::DecodeWithParameterSetOrdering(
                &param_set_state_, data, len, pts, starts_new_gop,
                [](const uint8_t* nalu, size_t nalu_len) {
                    const HevcNaluParser::HevcNaluType type =
                            HevcNaluParser::GetFrameNaluType(nalu, nalu_len);
                    if (type == HevcNaluParser::HevcNaluType::VPS) {
                        return ParamSetNaluKind::kVps;
                    }
                    if (type == HevcNaluParser::HevcNaluType::SPS) {
                        return ParamSetNaluKind::kSps;
                    }
                    if (type == HevcNaluParser::HevcNaluType::PPS) {
                        return ParamSetNaluKind::kPps;
                    }
                    return ParamSetNaluKind::kOther;
                });
    }

    HevcPingInfoParser parser_{100};
    unsigned int width_ = 0;
    unsigned int height_ = 0;
    unsigned int output_width_ = 0;
    unsigned int output_height_ = 0;
    PixelFormat out_pix_fmt_ = PixelFormat::YUV420P;
    std::optional<MetadataParam> metadata_;
    ParameterSetReorderState param_set_state_{.require_vps = true, .has_vps = false};
};

// Routes guest pings to the right HevcDecoderSession instance, keyed by the
// host-assigned id returned from InitContext. Not thread-safe: the owner
// serializes HandlePing / Save / Load (MediaCodecCore does).
class MediaHevcDecoderImpl final : public MediaHevcDecoder {
  public:
    MediaHevcDecoderImpl(MediaFrameSink* sink, MediaCodecOptions options)
            : sink_(sink), options_(std::move(options)) {}
    ~MediaHevcDecoderImpl() override = default;

    void HandlePing(MediaCodecType /*type*/, MediaOperation op, void* ptr,
                    size_t capacity) override {
        switch (op) {
        case MediaOperation::InitContext: {
            const HevcPingInfoParser parser{ptr};
            InitContextParam param{};
            parser.ParseInitContextParams(ptr, param);
            if (decoders_.size() >= kMaxDecoders) {
                LOG(ERROR) << "cannot init hevc decoder: maximum decoder count (" << kMaxDecoders
                           << ") reached";
                *param.host_decoder_id = 0;
                break;
            }
            VLOG(2) << "handle init decoder context request from guest version "
                    << parser.version();
            const uint64_t myid = ++id_;
            auto decoder = std::make_unique<HevcDecoderSession>(myid, parser, sink_, options_);
            decoder->InitContext(ptr);
            AddDecoder(myid, std::move(decoder));
            *param.host_decoder_id = myid;
            VLOG(2) << "done handling InitContext";
            break;
        }
        case MediaOperation::DestroyContext: {
            VLOG(2) << "handle destroy request from guest " << ptr;
            RemoveDecoder(ReadId(ptr));
            break;
        }
        case MediaOperation::DecodeImage: {
            VLOG(2) << "handle decodeimage request from guest " << ptr;
            if (HevcDecoderSession* decoder = GetDecoder(ReadId(ptr))) {
                decoder->DecodeFrame(ptr, capacity);
            }
            break;
        }
        case MediaOperation::Flush: {
            VLOG(2) << "handle flush request from guest " << ptr;
            if (HevcDecoderSession* decoder = GetDecoder(ReadId(ptr))) {
                decoder->Flush();
            }
            break;
        }
        case MediaOperation::GetImage: {
            VLOG(2) << "handle getimage request from guest " << ptr;
            if (HevcDecoderSession* decoder = GetDecoder(ReadId(ptr))) {
                decoder->GetImage(ptr, capacity);
            }
            break;
        }
        case MediaOperation::Reset: {
            VLOG(2) << "handle reset request from guest " << ptr;
            if (HevcDecoderSession* decoder = GetDecoder(ReadId(ptr))) {
                decoder->Reset(ptr);
            }
            break;
        }
        case MediaOperation::SendMetadata: {
            VLOG(2) << "handle SendMetadata request from guest " << ptr;
            if (HevcDecoderSession* decoder = GetDecoder(ReadId(ptr))) {
                decoder->SendMetadata(ptr);
            }
            break;
        }
        default:
            LOG(ERROR) << "Unknown hevc command " << static_cast<unsigned int>(op);
            break;
        }
    }

    void Save(archive::IWriter& w) const override {
        w << id_;
        w << decoders_.size();
        for (const auto& [id, decoder] : decoders_) {
            w << id;
            w << kSnapshotPluginTypeGeneric;
            decoder->Save(w);
        }
    }

    absl::Status Load(archive::IReader& r) override {
        uint64_t loaded_id = 0;
        RETURN_IF_ERROR(archive::ReadValue(r, loaded_id));
        ASSIGN_OR_RETURN(const size_t size, archive::ReadOneValue<size_t>(r));
        if (size > kMaxDecoders) {
            return absl::InvalidArgumentError(
                    absl::StrCat("Too many hevc decoders in snapshot: ", size));
        }
        std::unordered_map<uint64_t, std::unique_ptr<HevcDecoderSession>> loaded_decoders;
        for (size_t i = 0; i < size; ++i) {
            uint64_t id = 0;
            uint32_t type = 0;
            RETURN_IF_ERROR(archive::ReadValue(r, id, type));
            if (id == 0 || id > loaded_id || loaded_decoders.contains(id)) {
                return absl::InvalidArgumentError(
                        absl::StrCat("Invalid or duplicate hevc decoder id in snapshot: ", id));
            }
            if (type != kSnapshotPluginTypeGeneric) {
                return absl::UnimplementedError(
                        absl::StrCat("Unsupported hevc decoder plugin type in snapshot: ", type));
            }
            auto decoder = std::make_unique<HevcDecoderSession>(id, HevcPingInfoParser(100), sink_,
                                                                options_);
            RETURN_IF_ERROR(decoder->Load(r));
            loaded_decoders[id] = std::move(decoder);
        }
        id_ = loaded_id;
        decoders_ = std::move(loaded_decoders);
        return absl::OkStatus();
    }

  private:
    static uint64_t ReadId(const void* ptr) {
        return ptr == nullptr ? 0 : HevcPingInfoParser::ParseHostDecoderId(ptr);
    }

    HevcDecoderSession* GetDecoder(uint64_t key) {
        const auto iter = decoders_.find(key);
        if (iter != decoders_.end()) {
            return iter->second.get();
        }
        LOG(ERROR) << "cannot find hevc decoder with key " << key;
        return nullptr;
    }

    void AddDecoder(uint64_t key, std::unique_ptr<HevcDecoderSession> val) {
        if (decoders_.find(key) != decoders_.end()) {
            LOG(ERROR) << "cannot add hevc decoder with key " << key << ": already exists";
            return;
        }
        VLOG(2) << "added decoder key " << key << " val: " << val.get();
        decoders_[key] = std::move(val);
    }

    void RemoveDecoder(uint64_t key) {
        if (key == 0) {
            // Host-assigned IDs start at 1; legacy guests may send DestroyContext
            // with an uninitialized 0 handle when teardown runs before
            // InitContext succeeded.
            VLOG(2) << "ignoring destroy for uninitialized hevc decoder key 0";
            return;
        }
        const auto iter = decoders_.find(key);
        if (iter == decoders_.end()) {
            LOG(ERROR) << "cannot remove hevc decoder with key " << key << ": not in map";
            return;
        }
        VLOG(2) << "removed decoder key " << key << ", val: " << iter->second.get();
        decoders_.erase(iter);
    }

    MediaFrameSink* const sink_;
    const MediaCodecOptions options_;
    uint64_t id_ = 0;
    std::unordered_map<uint64_t, std::unique_ptr<HevcDecoderSession>> decoders_;
};

}  // namespace

// static
std::unique_ptr<MediaHevcDecoder> MediaHevcDecoder::Create(MediaFrameSink* sink,
                                                           MediaCodecOptions options) {
    return std::make_unique<MediaHevcDecoderImpl>(sink, std::move(options));
}

}  // namespace goldfish::media
