// Copyright (C) 2019 The Android Open Source Project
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

#include "goldfish/media/MediaVpxDecoder.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <utility>

#include "absl/container/flat_hash_map.h"
#include "absl/log/log.h"
#include "absl/status/status.h"
#include "absl/strings/str_cat.h"

#include "MediaFfmpegDecoderBase.h"
#include "android/status/status_macros.h"
#include "goldfish/archive/reader.h"
#include "goldfish/archive/writer.h"
#include "goldfish/media/GoldfishMediaDefs.h"
#include "goldfish/media/MediaSnapshotHelper.h"
#include "goldfish/media/VpxPingInfoParser.h"

namespace goldfish::media {
namespace {

// Bounds the number of decoder instances restored from a snapshot.
constexpr size_t kMaxDecoders = 1024;
// Legacy snapshot plugin tag for the FFmpeg-backed decoder (PLUGIN_TYPE_GENERIC).
constexpr uint32_t kSnapshotPluginTypeGeneric = 4U;

int FfmpegTypeOf(MediaCodecType type) {
    return type == MediaCodecType::Av1Codec ? 1 : type == MediaCodecType::VP8Codec ? 8 : 9;
}

const char* CodecLabelOf(MediaCodecType type) {
    return type == MediaCodecType::Av1Codec   ? "av1"
           : type == MediaCodecType::VP8Codec ? "vp8"
                                              : "vp9";
}

MediaSnapshotHelper::CodecType SnapshotCodecTypeOf(MediaCodecType type) {
    return type == MediaCodecType::Av1Codec   ? MediaSnapshotHelper::CodecType::AV1
           : type == MediaCodecType::VP8Codec ? MediaSnapshotHelper::CodecType::VP8
                                              : MediaSnapshotHelper::CodecType::VP9;
}

class VpxDecoderSession final : public MediaFfmpegDecoderBase {
  public:
    VpxDecoderSession(uint64_t id, VpxPingInfoParser parser, MediaCodecType type,
                      MediaFrameSink* sink, MediaCodecOptions options)
            : MediaFfmpegDecoderBase(FfmpegTypeOf(type), SnapshotCodecTypeOf(type),
                                     absl::StrCat(CodecLabelOf(type), " decoder ", id), sink,
                                     std::move(options))
            , type_(type)
            , parser_(parser) {}

    ~VpxDecoderSession() override { DestroyVideoContext(); }

    void InitContext() {
        VLOG(2) << "calling init context";
        InitVideoHelper(parser_.version() < 200 ? 1 : 4);
        VLOG(2) << "vpx decoder initialize context successfully.";
    }

    void DecodeFrame(void* ptr, size_t capacity) {
        VLOG(2) << "calling decodeFrame";
        VpxPingInfoParser::DecodeFrameParam param{};
        parser_.ParseDecodeFrameParams(ptr, capacity, param);

        const uint8_t* data = param.data;
        const size_t len = param.size;

        // The guest chose both the offset and the size: never read past the
        // bytes addressable from the slot. (The vpx DecodeImage return block
        // carries no status; the packet is simply not decoded.)
        if (data == nullptr) {
            LOG_EVERY_N_SEC(ERROR, 5)
                    << LogTag() << ": DecodeFrame data (offset " << param.data_offset << ", size "
                    << len << ") lies outside the shared region (" << capacity
                    << " bytes from the slot), dropping it";
            return;
        }

        VLOG(2) << "decoding data " << static_cast<const void*>(data) << " datalen " << len
                << " userdata " << param.user_priv;

        // Decode before saving, like the H.264 / HEVC decoders: a software
        // fallback inside DecodePacketInternal() replays the saved packets and
        // then re-feeds this one, which must not be in the list yet.
        const bool starts_new_gop = SnapshotHelper().WillStartNewGop(data, len);
        DecodePacketInternal(data, len, param.user_priv, starts_new_gop);
        SnapshotHelper().SavePacket(data, len, param.user_priv);
        FetchAllFrames();
        ++num_frames_decoded_;
        VLOG(2) << "decoded " << num_frames_decoded_ << " frames";
    }

    void SendMetadata(void* ptr) {
        VLOG(2) << "vpx SendMetadata " << ptr;
        MetadataParam param{};
        parser_.ParseMetadataParams(ptr, param);

        if (!IsSupportedColorMetadata(param)) {
            VLOG(2) << "invalid values in SendMetadata, ignore: range " << param.range
                    << " primaries " << param.primaries << " transfer " << param.transfer;
            return;
        }
        metadata_ = param;
        VLOG(2) << "vpx range " << metadata_.range << " primaries " << metadata_.primaries
                << " transfer " << metadata_.transfer;
    }

    void GetImage(void* ptr, size_t capacity) {
        VLOG(2) << "calling getImage";
        VpxPingInfoParser::GetImageParam param{};
        parser_.ParseGetImageParams(ptr, capacity, param);

        MediaSnapshotState::FrameInfo* frame = SnapshotHelper().FrontFrame();
        if (frame == nullptr) {
            VLOG(2) << "there is no image";
            *param.error = 1;
            *param.color_primaries = 0;
            *param.color_range = 0;
            *param.color_space = 0;
            *param.color_transfer = 0;
            return;
        }

        const MediaSnapshotState::ColorAspects frame_color = frame->color;

        // update color aspects: ffmpeg's AVColorRange (1 = MPEG/limited,
        // 2 = JPEG/full) maps to Android's range (2 = limited, 1 = full).
        // VP8 bitstreams (RFC 6386) have no primaries/matrix or range signaling:
        // ffmpeg populates AVCOL_SPC_BT470BG and AVCOL_RANGE_MPEG/JPEG from the
        // header's reserved/clamping bits, which would overwrite the container
        // color aspects sent via SendMetadata().
        if (type_ != MediaCodecType::VP8Codec) {
            if (frame_color.range != 0 && frame_color.range <= 2) {
                metadata_.range = 3 - frame_color.range;
            }
            // The bitstream's matrix coefficients (VP9 color_space / AV1
            // color_config) pick the YUV -> RGB matrix; fall back to the primaries
            // when the matrix is unspecified. Both are in ffmpeg numbering and
            // translated to the Android ColorAspects primaries the sink expects.
            uint32_t primaries = AndroidPrimariesFromAvColorSpace(frame_color.space);
            if (primaries == 0) {
                primaries = AndroidPrimariesFromAvColorPrimaries(frame_color.primaries);
            }
            if (primaries != 0) {
                metadata_.primaries = primaries;
            }
        }

        const bool gpu_render = parser_.version() >= 200 && param.host_color_buffer_id >= 0;
        const bool prefer_16bit =
                !gpu_render &&
                (type_ == MediaCodecType::VP9Codec || type_ == MediaCodecType::Av1Codec) &&
                param.bpp >= 2;
        DeliveredFrameInfo delivered;
        if (!DeliverFrontFrame(gpu_render, param.host_color_buffer_id, param.dst_offset, param.dst,
                               capacity, &metadata_, &delivered, prefer_16bit)) {
            *param.error = 1;
            *param.color_primaries = 0;
            *param.color_range = 0;
            *param.color_space = 0;
            *param.color_transfer = 0;
            return;
        }

        *param.error = 0;
        *param.fmt = delivered.is_16bit ? kVpxImgFmtI42016 : kVpxImgFmtI420;
        *param.d_w = delivered.width;
        *param.d_h = delivered.height;
        *param.user_priv = delivered.pts;
        if (type_ != MediaCodecType::VP8Codec) {
            *param.color_primaries = frame_color.primaries;
            *param.color_range = frame_color.range;
            *param.color_space = frame_color.space;
            *param.color_transfer = frame_color.transfer;
        } else {
            *param.color_primaries = 0;
            *param.color_range = 0;
            *param.color_space = 0;
            *param.color_transfer = 0;
        }
        VLOG(2) << "completed getImage with colorid " << param.host_color_buffer_id;
    }

    void Flush() {
        VLOG(2) << "calling flush";
        FlushVideo();
        VLOG(2) << "flush done";
    }

    void Save(archive::IWriter& w) const {
        w << parser_.version();
        w << HasVideoContext();
        // Informative only; Load() re-selects the backend for the host it runs on.
        w << BackendTag();
        w << metadata_.type << metadata_.primaries << metadata_.range << metadata_.transfer;
        SnapshotHelper().Save(w);
    }

    absl::Status Load(archive::IReader& r) {
        VLOG(2) << "loading vpx decoder type " << VpxType();
        ASSIGN_OR_RETURN(const uint32_t version, archive::ReadOneValue<uint32_t>(r));
        parser_ = VpxPingInfoParser{version};

        ASSIGN_OR_RETURN(const bool has_context, archive::ReadOneValue<bool>(r));
        if (has_context) {
            InitContext();
        }
        ASSIGN_OR_RETURN(const uint32_t saved_backend, archive::ReadOneValue<uint32_t>(r));
        VLOG(2) << "snapshot was taken with backend tag " << saved_backend;
        RETURN_IF_ERROR(archive::ReadValue(r, metadata_.type, metadata_.primaries, metadata_.range,
                                           metadata_.transfer));

        const absl::Status status = LoadSnapshotAndReplay(r);
        VLOG(2) << "Done loading snapshot frames";
        return status;
    }

    uint32_t VpxType() const { return static_cast<uint32_t>(FfmpegTypeOf(type_)); }
    uint32_t Version() const { return parser_.version(); }

  private:
    const MediaCodecType type_;
    VpxPingInfoParser parser_;
    int num_frames_decoded_ = 0;
    // color aspects; default is 601, limited range, sRGB
    MetadataParam metadata_ = {1, 4, 2, 3};
};

// Routes guest pings to the right VpxDecoderSession instance, keyed by
// (codec type, guest-chosen id). Not thread-safe: the owner serializes
// HandlePing / Save / Load (MediaCodecCore does).
class MediaVpxDecoderImpl final : public MediaVpxDecoder {
  public:
    MediaVpxDecoderImpl(MediaFrameSink* sink, MediaCodecOptions options)
            : sink_(sink), options_(std::move(options)) {}
    ~MediaVpxDecoderImpl() override = default;

    void HandlePing(MediaCodecType type, MediaOperation op, void* ptr, size_t capacity) override {
        if (type != MediaCodecType::VP8Codec && type != MediaCodecType::VP9Codec &&
            type != MediaCodecType::Av1Codec) {
            LOG(ERROR) << "Unsupported vpx codec type " << static_cast<unsigned int>(type);
            return;
        }
        switch (op) {
        case MediaOperation::InitContext: {
            const VpxPingInfoParser parser{ptr};
            InitContextParam param{};
            parser.ParseInitContextParams(ptr, param);
            const uint64_t myid = ReadId(ptr);
            if (myid == 0) {
                LOG(ERROR) << "cannot init vpx decoder with invalid key 0";
                break;
            }
            const SessionKey key{type, myid};
            if (decoders_.size() >= kMaxDecoders && !decoders_.contains(key)) {
                LOG(ERROR) << "cannot init vpx decoder: maximum decoder count (" << kMaxDecoders
                           << ") reached";
                break;
            }
            VLOG(2) << "handle init decoder context request from guest version "
                    << parser.version();
            auto decoder = std::make_unique<VpxDecoderSession>(myid, parser, type, sink_, options_);
            decoder->InitContext();
            decoders_[key] = std::move(decoder);
            VLOG(2) << "done handling InitContext";
            break;
        }
        case MediaOperation::DestroyContext: {
            VLOG(2) << "handle destroy request from guest " << ptr;
            RemoveDecoder(SessionKey{type, ReadId(ptr)});
            break;
        }
        case MediaOperation::DecodeImage: {
            VLOG(2) << "handle decodeimage request from guest " << ptr;
            if (VpxDecoderSession* decoder = GetDecoder(SessionKey{type, ReadId(ptr)})) {
                decoder->DecodeFrame(ptr, capacity);
            }
            break;
        }
        case MediaOperation::Flush: {
            VLOG(2) << "handle flush request from guest " << ptr;
            if (VpxDecoderSession* decoder = GetDecoder(SessionKey{type, ReadId(ptr)})) {
                decoder->Flush();
            }
            break;
        }
        case MediaOperation::GetImage: {
            VLOG(2) << "handle getimage request from guest " << ptr;
            if (VpxDecoderSession* decoder = GetDecoder(SessionKey{type, ReadId(ptr)})) {
                decoder->GetImage(ptr, capacity);
            }
            break;
        }
        case MediaOperation::SendMetadata: {
            VLOG(2) << "handle SendMetadata request from guest " << ptr;
            if (VpxDecoderSession* decoder = GetDecoder(SessionKey{type, ReadId(ptr)})) {
                decoder->SendMetadata(ptr);
            }
            break;
        }
        case MediaOperation::Reset:
            LOG(WARNING) << "Reset is not supported by the vpx decoder";
            break;
        default:
            LOG(ERROR) << "Unknown vpx command " << static_cast<unsigned int>(op);
            break;
        }
    }

    void Save(archive::IWriter& w) const override {
        w << decoders_.size();
        for (const auto& [key, decoder] : decoders_) {
            w << key.second;
            w << kSnapshotPluginTypeGeneric;
            w << decoder->VpxType();
            w << decoder->Version();
            decoder->Save(w);
        }
    }

    absl::Status Load(archive::IReader& r) override {
        VLOG(2) << "loading ..";
        ASSIGN_OR_RETURN(const size_t size, archive::ReadOneValue<size_t>(r));
        if (size > kMaxDecoders) {
            return absl::InvalidArgumentError(
                    absl::StrCat("Too many vpx decoders in snapshot: ", size));
        }
        absl::flat_hash_map<SessionKey, std::unique_ptr<VpxDecoderSession>> loaded_decoders;
        for (size_t i = 0; i < size; ++i) {
            uint64_t id = 0;
            uint32_t type = 0;
            uint32_t vpx_type = 0;
            uint32_t version = 0;
            RETURN_IF_ERROR(archive::ReadValue(r, id, type, vpx_type, version));
            if (id == 0) {
                return absl::InvalidArgumentError("Invalid vpx decoder id 0 in snapshot");
            }
            if (type != kSnapshotPluginTypeGeneric) {
                return absl::UnimplementedError(
                        absl::StrCat("Unsupported vpx decoder plugin type in snapshot: ", type));
            }
            MediaCodecType codec_type;
            if (vpx_type == 8) {
                codec_type = MediaCodecType::VP8Codec;
            } else if (vpx_type == 9) {
                codec_type = MediaCodecType::VP9Codec;
            } else if (vpx_type == 1) {
                codec_type = MediaCodecType::Av1Codec;
            } else {
                return absl::InvalidArgumentError(
                        absl::StrCat("Unsupported vpx codec type in snapshot: ", vpx_type));
            }
            const SessionKey key{codec_type, id};
            if (loaded_decoders.contains(key)) {
                return absl::InvalidArgumentError(
                        absl::StrCat("Duplicate vpx decoder session in snapshot: ", id));
            }
            auto decoder = std::make_unique<VpxDecoderSession>(id, VpxPingInfoParser(version),
                                                               codec_type, sink_, options_);
            RETURN_IF_ERROR(decoder->Load(r));
            loaded_decoders[key] = std::move(decoder);
        }
        decoders_ = std::move(loaded_decoders);
        return absl::OkStatus();
    }

  private:
    using SessionKey = std::pair<MediaCodecType, uint64_t>;

    static uint64_t ReadId(const void* ptr) {
        return ptr == nullptr ? 0 : VpxPingInfoParser::ParseId(ptr);
    }

    VpxDecoderSession* GetDecoder(SessionKey key) {
        const auto iter = decoders_.find(key);
        if (iter != decoders_.end()) {
            return iter->second.get();
        }
        LOG(ERROR) << "cannot find " << CodecLabelOf(key.first) << " decoder with key "
                   << key.second;
        return nullptr;
    }

    void RemoveDecoder(SessionKey key) {
        if (key.second == 0) {
            VLOG(2) << "ignoring destroy for uninitialized vpx decoder key 0";
            return;
        }
        const auto iter = decoders_.find(key);
        if (iter == decoders_.end()) {
            LOG(ERROR) << "cannot remove " << CodecLabelOf(key.first) << " decoder with key "
                       << key.second << ": not in map";
            return;
        }
        VLOG(2) << "removed decoder key " << key.second << ", val: " << iter->second.get();
        decoders_.erase(iter);
    }

    MediaFrameSink* const sink_;
    const MediaCodecOptions options_;
    absl::flat_hash_map<SessionKey, std::unique_ptr<VpxDecoderSession>> decoders_;
};

}  // namespace

// static
std::unique_ptr<MediaVpxDecoder> MediaVpxDecoder::Create(MediaFrameSink* sink,
                                                         MediaCodecOptions options) {
    return std::make_unique<MediaVpxDecoderImpl>(sink, std::move(options));
}

}  // namespace goldfish::media
