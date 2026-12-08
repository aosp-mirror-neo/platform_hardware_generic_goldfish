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

#include "goldfish/media/MediaFfmpegVideoHelper.h"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <unordered_set>
#include <utility>

#include "absl/base/no_destructor.h"
#include "absl/base/thread_annotations.h"
#include "absl/log/log.h"
#include "absl/strings/str_cat.h"
#include "absl/synchronization/mutex.h"

#include "MediaFfmpegUtils.h"
#include "goldfish/media/GoldfishMediaDefs.h"
#include "goldfish/media/MediaHwDevice.h"
#include "goldfish/media/frame_convert.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/error.h>
#include <libavutil/pixdesc.h>
#include <libavutil/pixfmt.h>
}

namespace goldfish::media {

using FrameInfo = MediaSnapshotState::FrameInfo;
using ColorAspects = MediaSnapshotState::ColorAspects;

namespace {

bool IsHwPixelFormat(AVPixelFormat format) {
    const AVPixFmtDescriptor* desc = av_pix_fmt_desc_get(format);
    return desc != nullptr && (desc->flags & AV_PIX_FMT_FLAG_HWACCEL) != 0;
}

std::string Av1HwCacheKey(AVHWDeviceType type, const std::string& device) {
    return absl::StrCat(static_cast<int>(type), ":", device);
}

struct Av1HwCache {
    absl::Mutex mutex;
    std::unordered_set<std::string> unsupported_devices ABSL_GUARDED_BY(mutex);
};

Av1HwCache& GetAv1HwCache() {
    static absl::NoDestructor<Av1HwCache> cache;
    return *cache;
}

bool IsAv1HwUnsupported(AVHWDeviceType type, const std::string& device) {
    Av1HwCache& cache = GetAv1HwCache();
    absl::MutexLock lock(&cache.mutex);
    return cache.unsupported_devices.contains(Av1HwCacheKey(type, device));
}

void MarkAv1HwUnsupported(AVHWDeviceType type, const std::string& device) {
    Av1HwCache& cache = GetAv1HwCache();
    absl::MutexLock lock(&cache.mutex);
    cache.unsupported_devices.insert(Av1HwCacheKey(type, device));
}

}  // namespace

MediaFfmpegVideoHelper::MediaFfmpegVideoHelper(int type, int threads)
        : MediaFfmpegVideoHelper(type, threads, HwOptions{}) {}

MediaFfmpegVideoHelper::MediaFfmpegVideoHelper(int type, int threads, HwOptions hw)
        : type_(type), thread_count_(threads), hw_(std::move(hw)) {
    if (hw_.log_tag.empty()) {
        hw_.log_tag = absl::StrCat("video decoder ", type_);
    }
}

MediaFfmpegVideoHelper::~MediaFfmpegVideoHelper() {
    DeInit();
}

bool MediaFfmpegVideoHelper::Init() {
    AVCodecID codec_id;
    switch (type_) {
    case 1:
        codec_id = AV_CODEC_ID_AV1;
        break;
    case 8:
        codec_id = AV_CODEC_ID_VP8;
        break;
    case 9:
        codec_id = AV_CODEC_ID_VP9;
        break;
    case 264:
        codec_id = AV_CODEC_ID_H264;
        break;
    case 265:
        codec_id = AV_CODEC_ID_HEVC;
        break;
    default:
        LOG(ERROR) << "invalid codec type " << type_;
        return false;
    }

    codec_ = avcodec_find_decoder(codec_id);
    if (codec_ == nullptr) {
        LOG(ERROR) << "cannot find ffmpeg decoder for codec type " << type_;
        return false;
    }

    // Hardware first when allowed; whatever goes wrong there ends in a plain
    // software decoder, which is what the guest got before. OpenCodec() logs
    // why hardware was not used.
    if (hw_.enabled && !hw_failed_ && OpenCodec(/*hw=*/true)) {
        LOG(INFO) << hw_.log_tag << ": hardware decoding via " << HwDeviceTypeName(hw_device_type_);
    } else if (!OpenCodec(/*hw=*/false)) {
        codec_ = nullptr;
        return false;
    }
    frame_ = av_frame_alloc();
    sw_frame_ = av_frame_alloc();
    packet_ = av_packet_alloc();
    if (frame_ == nullptr || sw_frame_ == nullptr || packet_ == nullptr) {
        LOG(ERROR) << "cannot allocate ffmpeg frame/packet for codec type " << type_;
        DeInit();
        return false;
    }
    packets_sent_ = 0;

    VLOG(2) << "successfully created ffmpeg video decoder for " << type_ << " (threads requested "
            << thread_count_ << ")";
    return true;
}

bool MediaFfmpegVideoHelper::OpenCodec(bool hw) {
    if (type_ == 1) {
        // FFmpeg splits AV1 across two decoders: "av1" (ff_av1_decoder) has the
        // hwaccel hooks only, while "libdav1d" (first AV_CODEC_ID_AV1 entry in
        // codec_list.c) is the software decoder.
        codec_ = hw ? avcodec_find_decoder_by_name("av1") : avcodec_find_decoder(AV_CODEC_ID_AV1);
        if (codec_ == nullptr) {
            LOG(ERROR) << "cannot find ffmpeg " << (hw ? "hardware" : "software") << " AV1 decoder";
            return false;
        }
    }
    codec_ctx_ = avcodec_alloc_context3(codec_);
    if (codec_ctx_ == nullptr) {
        LOG(ERROR) << "cannot allocate ffmpeg codec context for codec type " << type_;
        return false;
    }

    // b/191362585: multi-threaded decoding is kept off (regardless of
    // thread_count_), ffmpeg trades robustness over speed here and frame
    // threading would delay output frames the guest is waiting for.
    codec_ctx_->thread_count = 1;
    codec_ctx_->max_pixels = static_cast<int64_t>(kMaxFrameDimension) * kMaxFrameDimension;
    codec_ctx_->flags |= AV_CODEC_FLAG_COPY_OPAQUE;

    hw_device_type_ = AV_HWDEVICE_TYPE_NONE;
    hw_pix_fmt_ = AV_PIX_FMT_NONE;
    hw_format_selected_ = false;
    if (hw) {
        std::string why_not;
        if (!AttachHwDevice(&why_not)) {
            if (why_not.find("cached unsupported") != std::string::npos) {
                VLOG(1) << hw_.log_tag << ": software decoding (" << why_not << ")";
            } else {
                LOG(INFO) << hw_.log_tag << ": software decoding (" << why_not << ")";
            }
            avcodec_free_context(&codec_ctx_);
            return false;
        }
        codec_ctx_->opaque = this;
        codec_ctx_->get_format = &MediaFfmpegVideoHelper::GetFormat;
    }

    if (const int err = avcodec_open2(codec_ctx_, codec_, nullptr); err < 0) {
        if (hw) {
            LOG(INFO) << hw_.log_tag << ": software decoding (cannot open the "
                      << HwDeviceTypeName(hw_device_type_) << " decoder: " << AvErrorString(err)
                      << ")";
        } else {
            LOG(ERROR) << "cannot open ffmpeg decoder for codec type " << type_ << ": "
                       << AvErrorString(err);
        }
        avcodec_free_context(&codec_ctx_);
        hw_device_type_ = AV_HWDEVICE_TYPE_NONE;
        hw_pix_fmt_ = AV_PIX_FMT_NONE;
        return false;
    }
    return true;
}

bool MediaFfmpegVideoHelper::AttachHwDevice(std::string* why_not) {
    const std::vector<AVHWDeviceType> types =
            hw_.device_types.empty() ? HwDeviceTypePriority() : hw_.device_types;
    std::string reasons;
    for (const AVHWDeviceType type : types) {
        const char* name = HwDeviceTypeName(type);
        // The decoder must support this device through a device context
        // (the hwaccel path); that also tells us which pixel format its
        // hardware frames will carry.
        AVPixelFormat pix_fmt = AV_PIX_FMT_NONE;
        for (int i = 0;; ++i) {
            const AVCodecHWConfig* config = avcodec_get_hw_config(codec_, i);
            if (config == nullptr) {
                break;
            }
            if ((config->methods & AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX) != 0 &&
                config->device_type == type) {
                pix_fmt = config->pix_fmt;
                break;
            }
        }
        if (pix_fmt == AV_PIX_FMT_NONE) {
            absl::StrAppend(&reasons, reasons.empty() ? "" : "; ", name,
                            ": not supported by this decoder");
            continue;
        }
        if (type_ == 1 && !hw_.pretend_hw_format_unavailable &&
            IsAv1HwUnsupported(type, hw_.device)) {
            absl::StrAppend(&reasons, reasons.empty() ? "" : "; ", name,
                            ": AV1 hardware decode cached unsupported on this host");
            continue;
        }
        std::string error;
        AVBufferRef* device = HwDeviceRegistry::Get().Acquire(type, hw_.device, &error);
        if (device == nullptr) {
            absl::StrAppend(&reasons, reasons.empty() ? "" : "; ", name, " unavailable: ", error);
            continue;
        }
        codec_ctx_->hw_device_ctx = device;  // the context owns this reference
        hw_device_type_ = type;
        hw_pix_fmt_ = pix_fmt;
        return true;
    }
    *why_not = reasons.empty() ? "no hardware decoder on this host" : reasons;
    return false;
}

// static
AVPixelFormat MediaFfmpegVideoHelper::GetFormat(AVCodecContext* ctx, const AVPixelFormat* formats) {
    auto* self = static_cast<MediaFfmpegVideoHelper*>(ctx->opaque);
    AVPixelFormat first_sw = AV_PIX_FMT_NONE;
    for (const AVPixelFormat* p = formats; *p != AV_PIX_FMT_NONE; ++p) {
        if (self != nullptr && *p == self->hw_pix_fmt_ &&
            !self->hw_.pretend_hw_format_unavailable) {
            self->hw_format_selected_ = true;
            return *p;
        }
        if (first_sw == AV_PIX_FMT_NONE && !IsHwPixelFormat(*p)) {
            first_sw = *p;
        }
    }
    // Not offered (the stream's profile is beyond the hardware, or the
    // hwaccel setup failed and libavcodec asks again without it): decode in
    // software with this context; nothing needs to be replayed.
    if (self != nullptr && self->type_ == 1) {
        // FFmpeg's "av1" decoder has no in-context software path (software AV1
        // is "libdav1d"). Keep hw_format_selected_ true and fail get_format so
        // av1dec returns ENOSYS and FetchAllFrames() reopens "libdav1d".
        const bool is_standard_av1 = ctx->profile == AV_PROFILE_AV1_MAIN &&
                                     ctx->sw_pix_fmt == AV_PIX_FMT_YUV420P &&
                                     ctx->coded_width >= 128 && ctx->coded_width <= 4096 &&
                                     ctx->coded_height >= 128 && ctx->coded_height <= 4096;
        if (!self->hw_.pretend_hw_format_unavailable &&
            self->hw_device_type_ != AV_HWDEVICE_TYPE_NONE && is_standard_av1) {
            MarkAv1HwUnsupported(self->hw_device_type_, self->hw_.device);
        }
        self->hw_format_selected_ = true;
        return AV_PIX_FMT_NONE;
    }
    if (self != nullptr && self->hw_device_type_ != AV_HWDEVICE_TYPE_NONE) {
        LOG(WARNING) << self->hw_.log_tag << ": " << HwDeviceTypeName(self->hw_device_type_)
                     << " cannot decode this stream, using software decoding";
        self->hw_device_type_ = AV_HWDEVICE_TYPE_NONE;
        self->hw_pix_fmt_ = AV_PIX_FMT_NONE;
        self->hw_format_selected_ = false;
    }
    return first_sw != AV_PIX_FMT_NONE ? first_sw : formats[0];
}

void MediaFfmpegVideoHelper::FallbackToSoftware(const std::string& reason) {
    LOG(WARNING) << hw_.log_tag << ": hardware decoding via " << HwDeviceTypeName(hw_device_type_)
                 << " failed (" << reason << "), switching to software decoding";
    RollbackUncommittedGopAdvance();
    hw_failed_ = true;
    avcodec_free_context(&codec_ctx_);
    if (!OpenCodec(/*hw=*/false)) {
        LOG(ERROR) << hw_.log_tag << ": cannot reopen software decoder for codec type " << type_
                   << "; decoding disabled for this session";
        return;
    }
    packets_sent_ = 0;
    fallback_pending_ = true;
}

bool MediaFfmpegVideoHelper::TakeSoftwareFallbackRequest() {
    return std::exchange(fallback_pending_, false);
}

std::string MediaFfmpegVideoHelper::BackendName() const {
    return hw_device_type_ == AV_HWDEVICE_TYPE_NONE ? "software"
                                                    : HwDeviceTypeName(hw_device_type_);
}

uint32_t MediaFfmpegVideoHelper::BackendTag() const {
    return static_cast<uint32_t>(hw_device_type_);
}

void MediaFfmpegVideoHelper::DeInit() {
    VLOG(2) << "Destroy " << this;
    saved_decoded_frames_.clear();
    ResetDeliveryState();
    if (codec_ctx_ != nullptr) {
        avcodec_free_context(&codec_ctx_);
        codec_ = nullptr;
    }
    hw_device_type_ = AV_HWDEVICE_TYPE_NONE;
    hw_pix_fmt_ = AV_PIX_FMT_NONE;
    hw_format_selected_ = false;
    fallback_pending_ = false;
    if (frame_ != nullptr) {
        av_frame_free(&frame_);
    }
    if (sw_frame_ != nullptr) {
        av_frame_free(&sw_frame_);
    }
    if (packet_ != nullptr) {
        av_packet_free(&packet_);
    }
    if (sws_ctx_ != nullptr) {
        sws_freeContext(sws_ctx_);
        sws_ctx_ = nullptr;
    }
}

bool MediaFfmpegVideoHelper::CopyFrameWithSwscale(const AVFrame* src, int w, int h) {
    sws_ctx_ = sws_getCachedContext(sws_ctx_, w, h, static_cast<AVPixelFormat>(src->format), w, h,
                                    AV_PIX_FMT_YUV420P, SWS_BILINEAR, nullptr, nullptr, nullptr);
    if (sws_ctx_ == nullptr) {
        LOG(ERROR) << "cannot convert ffmpeg pixel format " << src->format << " to I420";
        return false;
    }
    // libswscale writes ceil(h / 2) chroma rows of ceil(w / 2) bytes, which
    // for odd dimensions is more than the floor-sized planes of the guest
    // layout: scale the chroma into a scratch buffer and copy the rows and
    // columns the guest reads. The luma plane is exactly w * h in both.
    const size_t y_size = static_cast<size_t>(w) * h;
    const int sws_uv_w = (w + 1) / 2;
    const int sws_uv_h = (h + 1) / 2;
    const size_t sws_uv_size = static_cast<size_t>(sws_uv_w) * sws_uv_h;
    // Append AV_INPUT_BUFFER_PADDING_SIZE tail bytes so libswscale SIMD stores
    // on unaligned widths cannot write past the scratch buffers.
    sws_chroma_.resize(2 * sws_uv_size + AV_INPUT_BUFFER_PADDING_SIZE);
    // sws_scale() reads AV_NUM_DATA_POINTERS entries of both arrays.
    uint8_t* dst[AV_NUM_DATA_POINTERS] = {decoded_frame_.data(), sws_chroma_.data(),
                                          sws_chroma_.data() + sws_uv_size};
    const int dst_stride[AV_NUM_DATA_POINTERS] = {w, sws_uv_w, sws_uv_w};
    sws_scale(sws_ctx_, src->data, src->linesize, 0, h, dst, dst_stride);

    const int uv_w = w / 2;
    const int uv_h = h / 2;
    const size_t uv_size = static_cast<size_t>(uv_w) * uv_h;
    uint8_t* dst_u = decoded_frame_.data() + y_size;
    uint8_t* dst_v = dst_u + uv_size;
    for (int j = 0; j < uv_h; ++j) {
        std::memcpy(dst_u + static_cast<size_t>(j) * uv_w,
                    dst[1] + static_cast<size_t>(j) * sws_uv_w, uv_w);
        std::memcpy(dst_v + static_cast<size_t>(j) * uv_w,
                    dst[2] + static_cast<size_t>(j) * sws_uv_w, uv_w);
    }
    return true;
}

bool MediaFfmpegVideoHelper::CopyFrame(const AVFrame* src) {
    const int w = src->width;
    const int h = src->height;
    if (w <= 0 || h <= 0 || w > static_cast<int>(kMaxFrameDimension) ||
        h > static_cast<int>(kMaxFrameDimension) || src->data[0] == nullptr) {
        LOG(WARNING) << "ignoring decoded frame with invalid size " << w << "x" << h;
        return false;
    }
    if ((src->format == AV_PIX_FMT_YUV420P || src->format == AV_PIX_FMT_YUVJ420P ||
         src->format == AV_PIX_FMT_YUV420P10LE) &&
        (src->data[1] == nullptr || src->data[2] == nullptr)) {
        LOG(WARNING) << "ignoring planar YUV420 frame with null chroma plane";
        return false;
    }
    if ((src->format == AV_PIX_FMT_NV12 || src->format == AV_PIX_FMT_P010LE) &&
        src->data[1] == nullptr) {
        LOG(WARNING) << "ignoring semi-planar NV12/P010 frame with null UV plane";
        return false;
    }
    VLOG(2) << "w " << w << " h " << h << " format " << src->format << " line sizes "
            << src->linesize[0] << " " << src->linesize[1] << " " << src->linesize[2];
    decoded_frame16_.clear();
    // The guest reads the I420 layout of I420FrameSize(): U at w*h, V right
    // behind the (w/2)*(h/2) bytes of U. 10-bit sources are downconverted.
    if (IsNativelyConvertibleFormat(src->format)) {
        if (!ConvertFrameToI420(src, &decoded_frame_)) {
            return false;
        }
    } else {
        const size_t payload_size = I420FrameSize(w, h);
        decoded_frame_.assign(payload_size + AV_INPUT_BUFFER_PADDING_SIZE, 0);
        if (!CopyFrameWithSwscale(src, w, h)) {
            decoded_frame_.clear();
            return false;
        }
        decoded_frame_.resize(payload_size);
    }
    // Retain native 10-bit planar samples for 10-bit streams (AV1/VP9/HEVC) so
    // guests requesting high-bit-depth bytebuffer output receive P010-fidelity data.
    if (src->format == AV_PIX_FMT_YUV420P10LE || src->format == AV_PIX_FMT_P010LE ||
        src->format == AV_PIX_FMT_GRAY10LE) {
        if (!ConvertFrameToI42016(src, &decoded_frame16_)) {
            decoded_frame16_.clear();
        }
    }
    VLOG(2) << "copied frame with presentation time " << src->pts;
    return true;
}

bool MediaFfmpegVideoHelper::ConvertFrame(AVFrame* frame, FrameInfo* out, bool* hw_error) {
    *hw_error = false;
    AVFrame* src = frame;
    const bool is_hw = IsHwPixelFormat(static_cast<AVPixelFormat>(frame->format));
    if (is_hw) {
        // Read the surface back into system memory. libavutil picks the
        // transfer format (NV12 / P010 for the decoders we use); the frame
        // comes back at the display size with the crop fields copied over.
        av_frame_unref(sw_frame_);
        if (const int err = av_hwframe_transfer_data(sw_frame_, frame, 0); err < 0) {
            LOG(WARNING) << hw_.log_tag
                         << ": av_hwframe_transfer_data failed: " << AvErrorString(err);
            *hw_error = true;
            return false;
        }
        // The transfer copies pixels only: pts, color aspects and the crop
        // fields come with the properties.
        av_frame_copy_props(sw_frame_, frame);
        src = sw_frame_;
    }
    // Hardware decoders return coded-size surfaces (16 / 64 aligned) and
    // describe the visible picture with crop_*; libavcodec already applied
    // them to software frames. Unaligned pointers are fine for our copies.
    if (src->crop_left != 0 || src->crop_top != 0 || src->crop_right != 0 ||
        src->crop_bottom != 0) {
        if (const int err = av_frame_apply_cropping(src, AV_FRAME_CROP_UNALIGNED); err < 0) {
            LOG(WARNING) << hw_.log_tag << ": cannot crop decoded frame: " << AvErrorString(err);
            return false;
        }
    }
    if (!CopyFrame(src)) {
        return false;
    }
    const uint64_t pts = src->pts == AV_NOPTS_VALUE ? 0 : static_cast<uint64_t>(src->pts);
    *out = FrameInfo{
        std::move(decoded_frame_),
        src->width,
        src->height,
        pts,
        ColorAspects{static_cast<uint32_t>(src->color_primaries),
                     static_cast<uint32_t>(src->color_range), static_cast<uint32_t>(src->color_trc),
                     static_cast<uint32_t>(src->colorspace)},
        std::move(decoded_frame16_)};
    decoded_frame_.clear();
    decoded_frame16_.clear();
    return true;
}

bool MediaFfmpegVideoHelper::ConvertFrameForTesting(AVFrame* frame, FrameInfo* out) {
    if (sw_frame_ == nullptr) {
        sw_frame_ = av_frame_alloc();
    }
    bool hw_error = false;
    return ConvertFrame(frame, out, &hw_error);
}

void MediaFfmpegVideoHelper::Flush() {
    VLOG(2) << "flushing";
    if (codec_ctx_ == nullptr) {
        return;
    }
    if (hw_.simulate_hw_failure_on_flush && !hw_failed_) {
        FallbackToSoftware("simulated flush failure (test hook)");
        return;
    }
    avcodec_send_packet(codec_ctx_, nullptr);
    FetchAllFrames();
    // Leave the draining state so the context accepts new packets; the
    // parsed parameter sets survive this.
    if (codec_ctx_ != nullptr) {
        avcodec_flush_buffers(codec_ctx_);
    }
    if (!fallback_pending_) {
        ResetDeliveryState();
    }
    VLOG(2) << "flushing done";
}

void MediaFfmpegVideoHelper::FetchAllFrames() {
    while (codec_ctx_ != nullptr) {
        const int ret = avcodec_receive_frame(codec_ctx_, frame_);
        if (ret != 0) {
            if (ret != AVERROR(EAGAIN) && ret != AVERROR_EOF) {
                LOG(WARNING) << "avcodec_receive_frame failed: " << AvErrorString(ret);
                if (hw_format_selected_) {
                    FallbackToSoftware(absl::StrCat("receive_frame: ", AvErrorString(ret)));
                }
            }
            return;
        }
        const auto frame_gop_id =
                static_cast<uint32_t>(reinterpret_cast<uintptr_t>(frame_->opaque));
        const bool in_current_gop = IsGopIdCurrent(frame_gop_id);
        if (ignore_decoder_output_) {
            RecordIgnoredFrame(in_current_gop);
        } else {
            FrameInfo info;
            bool hw_error = false;
            if (ConvertFrame(frame_, &info, &hw_error)) {
                VLOG(2) << "save frame";
                PushDecodedFrame(std::move(info), in_current_gop);
            } else if (hw_error) {
                av_frame_unref(frame_);
                FallbackToSoftware("frame readback failed");
                return;
            }
        }
        av_frame_unref(frame_);
    }
}

int MediaFfmpegVideoHelper::FrameReorderBufferSize() const {
    if (codec_ctx_ == nullptr) {
        return 0;
    }
    // has_b_frames: size of the frame reordering buffer in the decoder.
    return codec_ctx_->has_b_frames;
}

void MediaFfmpegVideoHelper::Decode(const uint8_t* data, size_t len, uint64_t pts) {
    VLOG(2) << "calling with size " << len;
    if (codec_ctx_ == nullptr || len == 0) {
        return;
    }
    if (len > static_cast<size_t>(INT32_MAX) - AV_INPUT_BUFFER_PADDING_SIZE) {
        LOG(ERROR) << "packet too large: " << len;
        return;
    }
    if (hw_.simulate_hw_failure_at_packet >= 0 && !hw_failed_ &&
        packets_sent_ == hw_.simulate_hw_failure_at_packet) {
        FallbackToSoftware("simulated failure (test hook)");
        return;  // the owner replays and re-feeds this packet
    }
    // libavcodec requires AV_INPUT_BUFFER_PADDING_SIZE readable bytes after
    // the payload, which guest memory does not guarantee: copy into a
    // properly padded packet.
    if (const int err = av_new_packet(packet_, static_cast<int>(len)); err < 0) {
        LOG(ERROR) << "cannot allocate packet of " << len << " bytes: " << AvErrorString(err);
        return;
    }
    std::memcpy(packet_->data, data, len);
    packet_->pts = static_cast<int64_t>(pts);
    packet_->opaque = reinterpret_cast<void*>(static_cast<uintptr_t>(PreparePacketGopId()));
    const int err = avcodec_send_packet(codec_ctx_, packet_);
    av_packet_unref(packet_);
    ++packets_sent_;
    if (err < 0 && err != AVERROR(EAGAIN)) {
        // AVERROR_INVALIDDATA is routine ("no frame!" for the parameter set
        // and SEI packets the guest sends on their own); only other errors
        // mean the hardware decoder gave up on the stream.
        LOG(WARNING) << "avcodec_send_packet failed: " << AvErrorString(err);
        if (hw_format_selected_ && err != AVERROR_INVALIDDATA) {
            FallbackToSoftware(absl::StrCat("send_packet: ", AvErrorString(err)));
            return;
        }
    }
    FetchAllFrames();
    VLOG(2) << "done with size " << len;
}

}  // namespace goldfish::media
