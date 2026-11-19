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

#include "goldfish/media/media_codec_core.h"

#include <utility>

#include "absl/base/no_destructor.h"
#include "absl/log/log.h"
#include "absl/strings/str_cat.h"
#include "absl/synchronization/mutex.h"

#include "android/status/status_macros.h"
#include "goldfish/media/MediaH264Decoder.h"
#include "goldfish/media/MediaHevcDecoder.h"
#include "goldfish/media/MediaVideoEncoder.h"
#include "goldfish/media/MediaVpxDecoder.h"

namespace goldfish::media {

namespace {

// Snapshot tags, one per codec family (same numbering as the legacy
// AddressSpaceHostMediaContext::DecoderType).
enum class CodecFamilyTag : uint32_t {
    Vpx = 0,
    H264 = 1,
    Hevc = 2,
    VideoEncoder = 3,
};

struct DefaultOptionsHolder {
    absl::Mutex mutex;
    MediaCodecOptions options ABSL_GUARDED_BY(mutex);
};

DefaultOptionsHolder& GetDefaultOptionsHolder() {
    static absl::NoDestructor<DefaultOptionsHolder> holder;
    return *holder;
}

}  // namespace

MediaCodecCore::MediaCodecCore(MediaFrameSink* sink, MediaCodecOptions options)
        : sink_(sink), options_(std::move(options)) {}

// static
void MediaCodecCore::SetDefaultOptions(const MediaCodecOptions& options) {
    DefaultOptionsHolder& holder = GetDefaultOptionsHolder();
    absl::MutexLock lock(&holder.mutex);
    holder.options = options;
}

// static
MediaCodecOptions MediaCodecCore::DefaultOptions() {
    DefaultOptionsHolder& holder = GetDefaultOptionsHolder();
    absl::MutexLock lock(&holder.mutex);
    return holder.options;
}

MediaCodecCore::~MediaCodecCore() = default;

// static
MediaCodecType MediaCodecCore::CodecTypeOf(uint64_t metadata) {
    // Metadata has the following structure:
    // - Upper 8 bits has the codec type (MediaCodecType)
    // - Lower 56 bits has metadata specifically for that codec
    const auto ret = static_cast<uint8_t>(metadata >> (64 - 8));
    return ret > static_cast<uint8_t>(MediaCodecType::Max) ? MediaCodecType::Max
                                                           : static_cast<MediaCodecType>(ret);
}

// static
MediaOperation MediaCodecCore::OperationOf(uint64_t metadata) {
    const auto ret = static_cast<uint8_t>(metadata & 0xFF);
    return ret > static_cast<uint8_t>(MediaOperation::Max) ? MediaOperation::Max
                                                           : static_cast<MediaOperation>(ret);
}

// static
uint32_t MediaCodecCore::SlotOf(uint64_t metadata) {
    return static_cast<uint32_t>((metadata >> 8) & 0xFFU);
}

MediaCodec* MediaCodecCore::CodecFor(MediaCodecType type) {
    switch (type) {
    case MediaCodecType::VP8Codec:
    case MediaCodecType::VP9Codec:
    case MediaCodecType::Av1Codec:
        if (vpx_decoder_ == nullptr) {
            vpx_decoder_ = MediaVpxDecoder::Create(sink_, options_);
        }
        return vpx_decoder_.get();
    case MediaCodecType::H264Codec:
        if (h264_decoder_ == nullptr) {
            h264_decoder_ = MediaH264Decoder::Create(sink_, options_);
        }
        return h264_decoder_.get();
    case MediaCodecType::HevcCodec:
        if (hevc_decoder_ == nullptr) {
            hevc_decoder_ = MediaHevcDecoder::Create(sink_, options_);
        }
        return hevc_decoder_.get();
    case MediaCodecType::VP8Encoder:
    case MediaCodecType::VP9Encoder:
    case MediaCodecType::H264Encoder:
    case MediaCodecType::HevcEncoder:
    case MediaCodecType::Av1Encoder:
        if (video_encoder_ == nullptr) {
            video_encoder_ = MediaVideoEncoder::Create(options_);
        }
        return video_encoder_.get();
    default:
        return nullptr;
    }
}

void MediaCodecCore::HandlePing(uint64_t metadata, uint8_t* region, size_t region_size) {
    const MediaCodecType codec_type = CodecTypeOf(metadata);
    const MediaOperation op = OperationOf(metadata);
    const uint32_t slot = SlotOf(metadata);

    VLOG(2) << "Got media request (type=" << static_cast<int>(codec_type)
            << ", op=" << static_cast<int>(op) << ", slot=" << slot << ")";

    if (region == nullptr) {
        LOG(ERROR) << "media request without a shared region";
        return;
    }
    if (slot >= kNumSlots) {
        LOG(ERROR) << "media request for out of range slot " << slot;
        return;
    }
    if (op >= MediaOperation::Max) {
        LOG(ERROR) << "media request with unknown operation " << static_cast<int>(op);
        return;
    }
    // Bytes addressable from the slot base: the slot itself must be entirely
    // inside the region; whatever follows it (further slots, a transport's
    // output area) may be addressed by the parameter block's offsets too.
    const size_t slot_offset = static_cast<size_t>(slot) * kSlotSize;
    if (region_size < slot_offset || region_size - slot_offset < kSlotSize) {
        LOG(ERROR) << "media request for slot " << slot << " outside the shared region of "
                   << region_size << " bytes";
        return;
    }
    const size_t capacity = region_size - slot_offset;

    absl::MutexLock lock(&mutex_);
    MediaCodec* codec = CodecFor(codec_type);
    if (codec == nullptr) {
        LOG(ERROR) << "codec type " << static_cast<int>(codec_type) << " not implemented";
        return;
    }
    codec->HandlePing(codec_type, op, region + slot_offset, capacity);
}

void MediaCodecCore::Save(archive::IWriter& w) const {
    absl::MutexLock lock(&mutex_);
    uint32_t num_active_codecs = 0;
    for (const auto* codec : {&vpx_decoder_, &h264_decoder_, &hevc_decoder_, &video_encoder_}) {
        if (*codec != nullptr) {
            ++num_active_codecs;
        }
    }
    w << num_active_codecs;
    if (vpx_decoder_ != nullptr) {
        VLOG(2) << "Saving VpxDecoder snapshot";
        w << static_cast<uint32_t>(CodecFamilyTag::Vpx);
        vpx_decoder_->Save(w);
    }
    if (h264_decoder_ != nullptr) {
        VLOG(2) << "Saving H264Decoder snapshot";
        w << static_cast<uint32_t>(CodecFamilyTag::H264);
        h264_decoder_->Save(w);
    }
    if (hevc_decoder_ != nullptr) {
        VLOG(2) << "Saving HevcDecoder snapshot";
        w << static_cast<uint32_t>(CodecFamilyTag::Hevc);
        hevc_decoder_->Save(w);
    }
    if (video_encoder_ != nullptr) {
        VLOG(2) << "Saving VideoEncoder snapshot";
        w << static_cast<uint32_t>(CodecFamilyTag::VideoEncoder);
        video_encoder_->Save(w);
    }
}

absl::Status MediaCodecCore::Load(archive::IReader& r) {
    absl::MutexLock lock(&mutex_);
    vpx_decoder_.reset();
    h264_decoder_.reset();
    hevc_decoder_.reset();
    video_encoder_.reset();

    ASSIGN_OR_RETURN(const uint32_t num_active_codecs, archive::ReadOneValue<uint32_t>(r));
    if (num_active_codecs > 4) {
        return absl::InvalidArgumentError(
                absl::StrCat("Invalid number of media codecs in snapshot: ", num_active_codecs));
    }
    for (uint32_t i = 0; i < num_active_codecs; ++i) {
        ASSIGN_OR_RETURN(const uint32_t type, archive::ReadOneValue<uint32_t>(r));
        switch (static_cast<CodecFamilyTag>(type)) {
        case CodecFamilyTag::Vpx:
            VLOG(2) << "Loading VpxDecoder snapshot";
            vpx_decoder_ = MediaVpxDecoder::Create(sink_, options_);
            RETURN_IF_ERROR(vpx_decoder_->Load(r));
            break;
        case CodecFamilyTag::H264:
            VLOG(2) << "Loading H264Decoder snapshot";
            h264_decoder_ = MediaH264Decoder::Create(sink_, options_);
            RETURN_IF_ERROR(h264_decoder_->Load(r));
            break;
        case CodecFamilyTag::Hevc:
            VLOG(2) << "Loading HevcDecoder snapshot";
            hevc_decoder_ = MediaHevcDecoder::Create(sink_, options_);
            RETURN_IF_ERROR(hevc_decoder_->Load(r));
            break;
        case CodecFamilyTag::VideoEncoder:
            VLOG(2) << "Loading VideoEncoder snapshot";
            video_encoder_ = MediaVideoEncoder::Create(options_);
            RETURN_IF_ERROR(video_encoder_->Load(r));
            break;
        default:
            return absl::InvalidArgumentError(
                    absl::StrCat("Unknown media codec type in snapshot: ", type));
        }
    }
    return absl::OkStatus();
}

}  // namespace goldfish::media
