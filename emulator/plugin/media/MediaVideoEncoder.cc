// Copyright 2026 The Android Open Source Project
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

#include "goldfish/media/MediaVideoEncoder.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "absl/base/thread_annotations.h"
#include "absl/container/flat_hash_map.h"
#include "absl/log/log.h"
#include "absl/status/status.h"
#include "absl/strings/str_cat.h"
#include "absl/synchronization/mutex.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/avutil.h>
#include <libavutil/buffer.h>
#include <libavutil/frame.h>
#include <libavutil/hwcontext.h>
#include <libavutil/opt.h>
#include <libavutil/pixfmt.h>
}

#include "MediaFfmpegUtils.h"
#include "android/status/status_macros.h"
#include "encoder_frame_convert.h"
#include "goldfish/archive/reader.h"
#include "goldfish/archive/writer.h"
#include "goldfish/media/GoldfishMediaDefs.h"
#include "goldfish/media/H264NaluParser.h"
#include "goldfish/media/MediaHwDevice.h"
#include "goldfish/media/MediaSnapshotState.h"
#include "goldfish/media/VideoEncoderPingInfoParser.h"
#include "goldfish/media/VpxFrameParser.h"
#include "h264_pcm_encoder.h"
#include "hevc_pcm_encoder.h"
#include "x265_dynamic_encoder.h"

namespace goldfish::media {
namespace {

constexpr uint32_t kMaxDimension = 8192;
constexpr uint32_t kMaxFps = 1000000;
constexpr uint32_t kMaxIntParam = static_cast<uint32_t>(std::numeric_limits<int>::max());
constexpr size_t kMaxEncoderSessions = 256;
constexpr size_t kMaxQueuedPackets = 1024;
constexpr size_t kMaxEncodedPacketBytes = 32ULL * 1024ULL * 1024ULL;
constexpr size_t kMaxQueuedBytes = 64ULL * 1024ULL * 1024ULL;

struct EncodedPacket {
    std::vector<uint8_t> data;
    uint64_t pts_us = 0;
    uint32_t flags = 0;
};

// Scans an Annex-B bitstream and copies NAL units whose type matches `pred`.
template <class Pred>
std::vector<uint8_t> FilterAnnexBNals(const uint8_t* data, size_t size, bool is_hevc, Pred pred) {
    std::vector<uint8_t> out;
    H264NaluParser::ForEachAnnexBNalu(data, size, [&](const uint8_t* nalu, size_t nalu_len) {
        const size_t sc_len = (nalu_len >= 4 && nalu[2] == 0 && nalu[3] == 1) ? 4 : 3;
        if (nalu_len <= sc_len) {
            return;
        }
        const uint8_t hdr = nalu[sc_len];
        const uint8_t nal_type = is_hevc ? static_cast<uint8_t>((hdr >> 1) & 0x3F)
                                         : static_cast<uint8_t>(hdr & 0x1F);
        if (pred(nal_type)) {
            out.insert(out.end(), nalu, nalu + nalu_len);
        }
    });
    return out;
}

class Av1BitReader {
  public:
    Av1BitReader(const uint8_t* data, size_t size) : data_(data), bit_size_(size * 8U) {}

    uint32_t ReadBits(uint32_t n) {
        if (n == 0 || overflow_ || n > 32 || bit_pos_ + n > bit_size_) {
            if (n > 0) {
                overflow_ = true;
            }
            return 0;
        }
        uint32_t val = 0;
        for (uint32_t i = 0; i < n; ++i) {
            const uint8_t bit = (data_[bit_pos_ >> 3] >> (7U - (bit_pos_ & 7U))) & 1U;
            val = (val << 1) | bit;
            ++bit_pos_;
        }
        return val;
    }

    void SkipBits(uint32_t n) {
        if (overflow_ || bit_pos_ + n > bit_size_) {
            overflow_ = true;
            return;
        }
        bit_pos_ += n;
    }

    void SkipUvlc() {
        uint32_t leading_zeros = 0;
        while (!overflow_) {
            const uint32_t done = ReadBits(1);
            if (done != 0) {
                break;
            }
            ++leading_zeros;
            if (leading_zeros >= 32) {
                return;
            }
        }
        if (leading_zeros > 0) {
            SkipBits(leading_zeros);
        }
    }

    bool Ok() const { return !overflow_; }

  private:
    const uint8_t* data_;
    size_t bit_size_;
    size_t bit_pos_ = 0;
    bool overflow_ = false;
};

// Extracts AV1 Sequence Header OBU from an encoded AV1 keyframe and wraps it in
// the 4-byte AV1CodecConfigurationRecord (av1C) expected by Android Codec2.
std::vector<uint8_t> BuildAv1CodecConfig(const uint8_t* data, size_t size, uint32_t bit_depth) {
    std::vector<uint8_t> csd = {0x81, 0x00, static_cast<uint8_t>(bit_depth == 10U ? 0x4C : 0x0C),
                                0x00};
    size_t pos = 0;
    while (pos < size) {
        const size_t obu_start = pos;
        const uint8_t obu_hdr = data[pos++];
        if ((obu_hdr & 0x80U) != 0) {
            break;
        }
        const uint8_t obu_type = (obu_hdr >> 3) & 0x0F;
        const bool has_ext = (obu_hdr & 0x04) != 0;
        const bool has_size = (obu_hdr & 0x02) != 0;
        if (has_ext) {
            if (pos >= size) {
                break;
            }
            ++pos;
        }
        uint64_t payload_len = size - pos;
        if (has_size) {
            if (!ReadAv1Leb128(data, size, &pos, &payload_len) || payload_len > size - pos) {
                break;
            }
        }
        const size_t payload_offset = pos;
        const size_t obu_end = payload_offset + static_cast<size_t>(payload_len);
        if (obu_type == 1) {  // OBU_SEQUENCE_HEADER
            Av1BitReader br(data + payload_offset, static_cast<size_t>(payload_len));
            const uint32_t seq_profile = br.ReadBits(3);
            (void)br.ReadBits(1);  // still_picture
            const uint32_t reduced_still = br.ReadBits(1);
            uint32_t seq_level_idx_0 = 0;
            uint32_t seq_tier_0 = 0;
            if (reduced_still != 0) {
                seq_level_idx_0 = br.ReadBits(5);
            } else {
                const uint32_t timing_present = br.ReadBits(1);
                uint32_t dec_model_present = 0;
                uint32_t buf_delay_len_m1 = 0;
                if (timing_present != 0) {
                    br.SkipBits(32);  // num_units_in_display_tick
                    br.SkipBits(32);  // time_scale
                    if (br.ReadBits(1) != 0) {
                        br.SkipUvlc();  // num_ticks_per_picture_minus_1
                    }
                    dec_model_present = br.ReadBits(1);
                    if (dec_model_present != 0) {
                        buf_delay_len_m1 = br.ReadBits(5);
                        br.SkipBits(32);  // num_units_in_decoding_tick
                        br.SkipBits(5);   // buffer_removal_time_length_minus_1
                        br.SkipBits(5);   // frame_presentation_time_length_minus_1
                    }
                }
                const uint32_t initial_display_delay_present = br.ReadBits(1);
                const uint32_t op_cnt_m1 = br.ReadBits(5);
                for (uint32_t i = 0; i <= op_cnt_m1 && br.Ok(); ++i) {
                    br.SkipBits(12);  // operating_point_idc
                    const uint32_t lvl = br.ReadBits(5);
                    const uint32_t tier = (lvl > 7U) ? br.ReadBits(1) : 0U;
                    if (i == 0) {
                        seq_level_idx_0 = lvl;
                        seq_tier_0 = tier;
                    }
                    if (dec_model_present != 0 && br.ReadBits(1) != 0) {
                        br.SkipBits(2U * (buf_delay_len_m1 + 1U) + 1U);
                    }
                    if (initial_display_delay_present != 0 && br.ReadBits(1) != 0) {
                        br.SkipBits(4);
                    }
                }
            }
            const uint32_t width_bits_m1 = br.ReadBits(4);
            const uint32_t height_bits_m1 = br.ReadBits(4);
            br.SkipBits(width_bits_m1 + 1U);
            br.SkipBits(height_bits_m1 + 1U);
            if (reduced_still == 0 && br.ReadBits(1) != 0) {
                br.SkipBits(7);  // frame_id lengths
            }
            br.SkipBits(3);  // use_128x128_superblock, filter_intra, intra_edge_filter
            if (reduced_still == 0) {
                br.SkipBits(4);  // interintra, masked, warped, dual_filter
                const uint32_t enable_order_hint = br.ReadBits(1);
                if (enable_order_hint != 0) {
                    br.SkipBits(2);  // jnt_comp, ref_frame_mvs
                }
                const uint32_t choose_sct = br.ReadBits(1);
                const uint32_t force_sct = (choose_sct != 0) ? 2U : br.ReadBits(1);
                if (force_sct > 0 && br.ReadBits(1) == 0) {
                    br.SkipBits(1);  // seq_force_integer_mv
                }
                if (enable_order_hint != 0) {
                    br.SkipBits(3);  // order_hint_bits_minus_1
                }
            }
            br.SkipBits(3);  // superres, cdef, restoration
            // color_config()
            const uint32_t high_bitdepth = br.ReadBits(1);
            const uint32_t twelve_bit =
                    (seq_profile == 2U && high_bitdepth != 0) ? br.ReadBits(1) : 0U;
            const uint32_t mono_chrome = (seq_profile == 1U) ? 0U : br.ReadBits(1);
            uint32_t cp = 2U;
            uint32_t tc = 2U;
            uint32_t mc = 2U;
            if (br.ReadBits(1) != 0) {  // color_description_present_flag
                cp = br.ReadBits(8);
                tc = br.ReadBits(8);
                mc = br.ReadBits(8);
            }
            uint32_t subsampling_x = 1U;
            uint32_t subsampling_y = 1U;
            uint32_t chroma_sample_pos = 0U;
            if (mono_chrome != 0) {
                (void)br.ReadBits(1);  // color_range
            } else if (cp == 1U && tc == 13U && mc == 0U) {
                subsampling_x = 0U;
                subsampling_y = 0U;
            } else {
                (void)br.ReadBits(1);  // color_range
                if (seq_profile == 0U) {
                    subsampling_x = 1U;
                    subsampling_y = 1U;
                } else if (seq_profile == 1U) {
                    subsampling_x = 0U;
                    subsampling_y = 0U;
                } else if (twelve_bit != 0) {
                    subsampling_x = br.ReadBits(1);
                    subsampling_y = (subsampling_x != 0) ? br.ReadBits(1) : 0U;
                } else {
                    subsampling_x = 1U;
                    subsampling_y = 0U;
                }
                if (subsampling_x != 0 && subsampling_y != 0) {
                    chroma_sample_pos = br.ReadBits(2);
                }
            }
            if (br.Ok()) {
                csd[0] = 0x81;
                csd[1] = static_cast<uint8_t>(((seq_profile & 0x07U) << 5) |
                                              (seq_level_idx_0 & 0x1FU));
                csd[2] = static_cast<uint8_t>(
                        ((seq_tier_0 & 1U) << 7) | ((high_bitdepth & 1U) << 6) |
                        ((twelve_bit & 1U) << 5) | ((mono_chrome & 1U) << 4) |
                        ((subsampling_x & 1U) << 3) | ((subsampling_y & 1U) << 2) |
                        (chroma_sample_pos & 0x03U));
                csd[3] = 0x00;
            }
            csd.insert(csd.end(), data + obu_start, data + obu_end);
            return csd;
        }
        if (!has_size) {
            break;
        }
        pos = obu_end;
    }
    return csd;
}

std::vector<uint8_t> BuildVp9CodecConfig(uint32_t profile, uint32_t level, uint32_t bit_depth) {
    // 12-byte VP9 CodecPrivate (vpcC feature records: profile, level,
    // bit_depth, chroma_subsampling=0).
    const uint8_t vp9_profile = static_cast<uint8_t>(profile <= 3U ? profile : 0U);
    const uint8_t vp9_level = static_cast<uint8_t>((level >= 10U && level <= 62U) ? level : 10U);
    const uint8_t vp9_depth =
            static_cast<uint8_t>((bit_depth == 10U || bit_depth == 12U) ? bit_depth : 8U);
    return {0x01, 0x01, vp9_profile, 0x02, 0x01, vp9_level,
            0x03, 0x01, vp9_depth,   0x04, 0x01, 0x00};
}

uint32_t SanitizeProfile(MediaCodecType codec_type, uint32_t profile) {
    switch (codec_type) {
    case MediaCodecType::H264Encoder:
        return (profile == 66U || profile == 77U || profile == 100U || profile == 110U) ? profile
                                                                                        : 0U;
    case MediaCodecType::HevcEncoder:
        return (profile >= 1U && profile <= 3U) ? profile : 0U;
    case MediaCodecType::VP9Encoder:
        return (profile <= 3U) ? profile : 0U;
    case MediaCodecType::Av1Encoder:
        return (profile <= 2U) ? profile : 0U;
    default:
        return 0U;
    }
}

uint32_t SanitizeLevel(MediaCodecType codec_type, uint32_t level) {
    switch (codec_type) {
    case MediaCodecType::H264Encoder:
        switch (level) {
        case 9:
        case 10:
        case 11:
        case 12:
        case 13:
        case 20:
        case 21:
        case 22:
        case 30:
        case 31:
        case 32:
        case 40:
        case 41:
        case 42:
        case 50:
        case 51:
        case 52:
        case 60:
        case 61:
        case 62:
            return level;
        default:
            return 0U;
        }
    case MediaCodecType::HevcEncoder:
        switch (level) {
        case 30:
        case 60:
        case 63:
        case 90:
        case 93:
        case 120:
        case 123:
        case 150:
        case 153:
        case 156:
        case 180:
        case 183:
        case 186:
            return level;
        default:
            return 0U;
        }
    case MediaCodecType::VP9Encoder:
        switch (level) {
        case 10:
        case 11:
        case 20:
        case 21:
        case 30:
        case 31:
        case 40:
        case 41:
        case 50:
        case 51:
        case 52:
        case 60:
        case 61:
        case 62:
            return level;
        default:
            return 0U;
        }
    case MediaCodecType::Av1Encoder:
        if (level >= 20U && level <= 73U && (level % 10U) <= 3U) {
            return level;
        }
        return 0U;
    default:
        return 0U;
    }
}

uint32_t SanitizeBitDepth(MediaCodecType codec_type, uint32_t bit_depth) {
    if ((codec_type == MediaCodecType::Av1Encoder || codec_type == MediaCodecType::H264Encoder) &&
        bit_depth == 10U) {
        return 10U;
    }
    return 8U;
}

// ---------------------------------------------------------------------------
// Per-session encoder state
// ---------------------------------------------------------------------------
class EncoderSession {
  public:
    EncoderSession(MediaCodecType codec_type, MediaCodecOptions options,
                   bool force_h264_pcm = false)
            : codec_type_(codec_type)
            , options_(std::move(options))
            , force_h264_pcm_(force_h264_pcm) {}

    ~EncoderSession() { CloseBackend(); }

    void SetForceH264PcmForTesting(bool force) { force_h264_pcm_ = force; }

    EncoderSession(const EncoderSession&) = delete;
    EncoderSession& operator=(const EncoderSession&) = delete;

    bool Init(uint32_t width, uint32_t height, uint32_t bitrate_bps, uint32_t fps,
              uint32_t gop_size, uint32_t bitrate_mode, uint32_t color_range,
              uint32_t color_primaries, uint32_t color_transfer, uint32_t color_matrix,
              uint32_t profile, uint32_t level, uint32_t bit_depth) {
        if (width == 0 || height == 0 || width > kMaxDimension || height > kMaxDimension) {
            LOG(ERROR) << "MediaVideoEncoder: invalid dimensions " << width << "x" << height
                       << " (max " << kMaxDimension << ")";
            return false;
        }
        if (fps > kMaxFps || gop_size > kMaxIntParam) {
            LOG(ERROR) << "MediaVideoEncoder: invalid fps=" << fps << " (max " << kMaxFps
                       << ") gop_size=" << gop_size << " (max " << kMaxIntParam << ")";
            return false;
        }
        width_ = width;
        height_ = height;
        bitrate_bps_ = bitrate_bps > 0 ? bitrate_bps : 2000000U;
        fps_ = fps > 0 ? fps : 30U;
        gop_size_ = gop_size > 0 ? gop_size : 30U;
        bitrate_mode_ = bitrate_mode;
        color_range_ = color_range;
        color_primaries_ = color_primaries;
        color_transfer_ = color_transfer;
        color_matrix_ = color_matrix;
        profile_ = SanitizeProfile(codec_type_, profile);
        level_ = SanitizeLevel(codec_type_, level);
        bit_depth_ = SanitizeBitDepth(codec_type_, bit_depth);
        return OpenBackend();
    }

    bool EncodeFrame(const uint8_t* raw_data, size_t data_size, uint64_t pts_us, uint32_t flags,
                     uint32_t new_bitrate, uint32_t new_width, uint32_t new_height,
                     uint32_t buf_width, uint32_t buf_height) {
        const bool is_eos = (flags & MediaVideoEncoder::kFlagEndOfStream) != 0;
        if (is_eos && data_size == 0) {
            return DrainBackend();
        }

        const size_t min_headroom = sent_codec_config_ ? 1U : 2U;
        if (packets_.size() + min_headroom > kMaxQueuedPackets) {
            LOG(ERROR) << "MediaVideoEncoder: queued packet limit (" << kMaxQueuedPackets
                       << ") reached";
            return false;
        }

        const uint32_t old_width = width_;
        const uint32_t old_height = height_;
        const uint32_t old_bitrate = bitrate_bps_;
        bool resolution_changed = false;
        bool need_reopen = false;
        if (new_width > 0 && new_height > 0 && (new_width != width_ || new_height != height_)) {
            if (new_width > kMaxDimension || new_height > kMaxDimension) {
                LOG(ERROR) << "MediaVideoEncoder: invalid dynamic dimensions " << new_width << "x"
                           << new_height << " (max " << kMaxDimension << ")";
                return false;
            }
            width_ = new_width;
            height_ = new_height;
            resolution_changed = true;
            need_reopen = true;
        }
        if (new_bitrate > 0 && new_bitrate != bitrate_bps_) {
            bitrate_bps_ = new_bitrate;
            const bool supports_live_bitrate =
                    (codec_type_ == MediaCodecType::H264Encoder && backend_ == Backend::kFfmpegSw &&
                     avctx_ != nullptr && avctx_->codec != nullptr &&
                     std::string_view(avctx_->codec->name) == "libx264");
            if (supports_live_bitrate && !need_reopen) {
                ApplyRateControlParams(avctx_, /*is_hw=*/false);
            } else if (backend_ != Backend::kHevcPcm && backend_ != Backend::kH264Pcm) {
                // libvpxenc, libaomenc, libx265, h264_mf, and VAAPI encoders do
                // not apply live avctx->bit_rate updates after avcodec_open2().
                need_reopen = true;
            }
        }
        if (need_reopen) {
            if (!OpenBackend()) {
                width_ = old_width;
                height_ = old_height;
                bitrate_bps_ = old_bitrate;
                if (!OpenBackend()) {
                    LOG(ERROR) << "MediaVideoEncoder: failed to restore encoder backend after "
                                  "reopen failure";
                }
                return false;
            }
            if (resolution_changed) {
                sent_codec_config_ = false;
                frame_index_ = 0;
            }
        }
        if (backend_ == Backend::kNone && !OpenBackend()) {
            return false;
        }

        const uint32_t input_format = (flags >> MediaVideoEncoder::kInputFormatShift) &
                                      MediaVideoEncoder::kInputFormatMask;
        const uint32_t src_w = buf_width > 0 ? buf_width : width_;
        const uint32_t src_h = buf_height > 0 ? buf_height : height_;
        if (src_w < width_ || src_h < height_ || src_w > kMaxDimension || src_h > kMaxDimension) {
            LOG(ERROR) << "MediaVideoEncoder: invalid buffer dimensions " << src_w << "x" << src_h
                       << " for frame " << width_ << "x" << height_;
            return false;
        }

        const bool direct_vaapi_nv12 = (backend_ == Backend::kFfmpegVaapi && bit_depth_ == 8U &&
                                        input_format == MediaVideoEncoder::kInputFormatNv12);
        if (bit_depth_ == 10U) {
            if (!ConvertEncoderInputToPaddedYuv420p10(raw_data, data_size, input_format, src_w,
                                                      src_h, width_, height_, coded_width_,
                                                      coded_height_, color_range_, color_matrix_,
                                                      &padded_yuv420p10_)) {
                return false;
            }
        } else if (!direct_vaapi_nv12) {
            if (!ConvertEncoderInputToPaddedI420(raw_data, data_size, input_format, src_w, src_h,
                                                 width_, height_, coded_width_, coded_height_,
                                                 color_range_, color_matrix_, &padded_i420_)) {
                return false;
            }
        } else {
            const size_t min_nv12 =
                    static_cast<size_t>(src_w) * src_h + static_cast<size_t>(src_w) * (src_h / 2U);
            if ((src_h & 1U) != 0 || (src_w & 1U) != 0 || data_size < min_nv12) {
                LOG(ERROR) << "MediaVideoEncoder: invalid NV12 buffer size " << data_size;
                return false;
            }
        }

        const bool force_key = (flags & MediaVideoEncoder::kFlagKeyFrame) != 0 || frame_index_ == 0;
        ++frame_index_;

        bool ok = false;
        if (backend_ == Backend::kH264Pcm) {
            const bool is_idr = force_key || h264_pcm_idr_count_ == 0U ||
                                (gop_size_ > 0U && h264_pcm_frames_since_idr_ >= gop_size_);
            const uint32_t frame_num =
                    is_idr ? 0U : static_cast<uint32_t>(h264_pcm_frames_since_idr_ & 0x0FU);
            const uint32_t idr_pic_id = static_cast<uint32_t>(h264_pcm_idr_count_ & 1U);
            const H264PcmFrameParams pcm_params{
                .width = width_,
                .height = height_,
                .coded_width = coded_width_,
                .coded_height = coded_height_,
                .profile_idc = profile_,
                .level_idc = level_,
                .bit_depth = bit_depth_,
                .color_range = color_range_,
                .color_primaries = color_primaries_,
                .color_transfer = color_transfer_,
                .color_matrix = color_matrix_,
                .is_idr = is_idr,
                .include_headers = is_idr,
                .frame_num = frame_num,
                .idr_pic_id = idr_pic_id,
            };
            std::vector<uint8_t> pkt =
                    (bit_depth_ == 10U)
                            ? EncodeH264PcmFrame10Bit(padded_yuv420p10_.data(), pcm_params)
                            : EncodeH264PcmFrame(padded_i420_.data(), pcm_params);
            if (pkt.empty()) {
                return false;
            }
            if (is_idr) {
                ++h264_pcm_idr_count_;
                h264_pcm_frames_since_idr_ = 1U;
            } else {
                ++h264_pcm_frames_since_idr_;
            }
            MaybeEnqueueCodecConfig(pkt, pts_us);
            EnqueuePacket(EncodedPacket{std::move(pkt), pts_us,
                                        is_idr ? MediaVideoEncoder::kFlagKeyFrame : 0U});
            ok = true;
        } else if (backend_ == Backend::kHevcPcm) {
            std::vector<uint8_t> pkt = EncodeHevcPcmFrame(padded_i420_.data(), width_, height_,
                                                          coded_width_, coded_height_, level_);
            MaybeEnqueueCodecConfig(pkt, pts_us);
            EnqueuePacket(EncodedPacket{std::move(pkt), pts_us, MediaVideoEncoder::kFlagKeyFrame});
            ok = true;
        } else if (backend_ == Backend::kX265) {
            X265EncodedOutput out;
            if (!x265_encoder_.EncodeI420(padded_i420_.data(), pts_us, force_key, &out)) {
                return false;
            }
            if (!out.data.empty()) {
                MaybeEnqueueCodecConfig(out.data, out.pts_us);
                EnqueuePacket(EncodedPacket{std::move(out.data), out.pts_us,
                                            out.is_key ? MediaVideoEncoder::kFlagKeyFrame : 0U});
            }
            ok = true;
        } else {
            ok = EncodeWithFfmpeg(direct_vaapi_nv12 ? raw_data : nullptr, src_w, src_h, pts_us,
                                  force_key);
        }
        if (ok && is_eos) {
            ok = DrainBackend();
        }
        return ok;
    }

    size_t PeekPacketSize() const { return packets_.empty() ? 0 : packets_.front().data.size(); }

    bool PopPacket(EncodedPacket* out) {
        if (packets_.empty()) {
            return false;
        }
        *out = std::move(packets_.front());
        packets_.pop_front();
        queued_bytes_ -= std::min(queued_bytes_, out->data.size());
        return true;
    }

    uint32_t QueuedPackets() const { return static_cast<uint32_t>(packets_.size()); }

    bool Flush() {
        for (const EncodedPacket& pkt : packets_) {
            if ((pkt.flags & MediaVideoEncoder::kFlagCodecConfig) != 0) {
                sent_codec_config_ = false;
                break;
            }
        }
        packets_.clear();
        queued_bytes_ = 0;
        frame_index_ = 0;
        return OpenBackend();
    }

    bool Reset() {
        packets_.clear();
        queued_bytes_ = 0;
        frame_index_ = 0;
        sent_codec_config_ = false;
        return OpenBackend();
    }

    void Save(archive::IWriter& w) const {
        w << static_cast<uint32_t>(codec_type_) << width_ << height_ << bitrate_bps_ << fps_
          << gop_size_ << bitrate_mode_ << color_range_ << color_primaries_ << color_transfer_
          << color_matrix_ << profile_ << level_ << bit_depth_ << frame_index_
          << static_cast<uint8_t>(sent_codec_config_);
        w << static_cast<uint32_t>(packets_.size());
        for (const EncodedPacket& pkt : packets_) {
            w << pkt.pts_us << pkt.flags;
            WriteByteBuffer(w, pkt.data);
        }
    }

    absl::Status Load(archive::IReader& r) {
        ASSIGN_OR_RETURN(width_, archive::ReadOneValue<uint32_t>(r));
        ASSIGN_OR_RETURN(height_, archive::ReadOneValue<uint32_t>(r));
        ASSIGN_OR_RETURN(bitrate_bps_, archive::ReadOneValue<uint32_t>(r));
        ASSIGN_OR_RETURN(fps_, archive::ReadOneValue<uint32_t>(r));
        ASSIGN_OR_RETURN(gop_size_, archive::ReadOneValue<uint32_t>(r));
        ASSIGN_OR_RETURN(bitrate_mode_, archive::ReadOneValue<uint32_t>(r));
        ASSIGN_OR_RETURN(color_range_, archive::ReadOneValue<uint32_t>(r));
        ASSIGN_OR_RETURN(color_primaries_, archive::ReadOneValue<uint32_t>(r));
        ASSIGN_OR_RETURN(color_transfer_, archive::ReadOneValue<uint32_t>(r));
        ASSIGN_OR_RETURN(color_matrix_, archive::ReadOneValue<uint32_t>(r));
        ASSIGN_OR_RETURN(const uint32_t raw_profile, archive::ReadOneValue<uint32_t>(r));
        ASSIGN_OR_RETURN(const uint32_t raw_level, archive::ReadOneValue<uint32_t>(r));
        ASSIGN_OR_RETURN(const uint32_t raw_bit_depth, archive::ReadOneValue<uint32_t>(r));
        profile_ = SanitizeProfile(codec_type_, raw_profile);
        level_ = SanitizeLevel(codec_type_, raw_level);
        bit_depth_ = SanitizeBitDepth(codec_type_, raw_bit_depth);
        ASSIGN_OR_RETURN(frame_index_, archive::ReadOneValue<uint64_t>(r));
        ASSIGN_OR_RETURN(const uint8_t sent_cfg, archive::ReadOneValue<uint8_t>(r));
        sent_codec_config_ = sent_cfg != 0;
        if (width_ == 0 || height_ == 0 || width_ > kMaxDimension || height_ > kMaxDimension) {
            return absl::InvalidArgumentError("Invalid encoder dimensions in snapshot");
        }
        if (fps_ == 0 || fps_ > kMaxFps) {
            return absl::InvalidArgumentError("Invalid encoder fps in snapshot");
        }
        if (gop_size_ == 0 || gop_size_ > kMaxIntParam) {
            return absl::InvalidArgumentError("Invalid encoder gop_size in snapshot");
        }
        ASSIGN_OR_RETURN(const uint32_t num_pkts, archive::ReadOneValue<uint32_t>(r));
        if (num_pkts > kMaxQueuedPackets) {
            return absl::InvalidArgumentError("Too many queued encoder packets in snapshot");
        }
        packets_.clear();
        queued_bytes_ = 0;
        for (uint32_t i = 0; i < num_pkts; ++i) {
            EncodedPacket pkt;
            ASSIGN_OR_RETURN(pkt.pts_us, archive::ReadOneValue<uint64_t>(r));
            ASSIGN_OR_RETURN(pkt.flags, archive::ReadOneValue<uint32_t>(r));
            RETURN_IF_ERROR(ReadByteBuffer(r, &pkt.data, kMaxEncodedPacketBytes));
            if (pkt.data.size() > kMaxQueuedBytes - queued_bytes_) {
                return absl::InvalidArgumentError(
                        absl::StrCat("Archived encoded packets exceed queued byte limit (",
                                     kMaxQueuedBytes, ")"));
            }
            queued_bytes_ += pkt.data.size();
            packets_.push_back(std::move(pkt));
        }
        if (!OpenBackend()) {
            return absl::InternalError("Failed to reopen video encoder after snapshot load");
        }
        return absl::OkStatus();
    }

  private:
    enum class Backend {
        kNone,
        kFfmpegSw,
        kFfmpegVaapi,
        kFfmpegHwOther,
        kX265,
        kHevcPcm,
        kH264Pcm,
    };

    void EnqueuePacket(EncodedPacket pkt) {
        if (packets_.size() >= kMaxQueuedPackets) {
            LOG(ERROR) << "MediaVideoEncoder: dropping packet because queue reached "
                       << kMaxQueuedPackets;
            return;
        }
        if (pkt.data.size() > kMaxEncodedPacketBytes) {
            LOG(ERROR) << "MediaVideoEncoder: dropping oversized packet (" << pkt.data.size()
                       << " > " << kMaxEncodedPacketBytes << " bytes)";
            return;
        }
        if (pkt.data.size() > kMaxQueuedBytes - queued_bytes_) {
            LOG(ERROR) << "MediaVideoEncoder: dropping packet because queued bytes ("
                       << queued_bytes_ << " + " << pkt.data.size() << ") exceed limit ("
                       << kMaxQueuedBytes << ")";
            return;
        }
        queued_bytes_ += pkt.data.size();
        packets_.push_back(std::move(pkt));
    }

    void CloseBackend() {
        if (sw_frame_ != nullptr) {
            av_frame_free(&sw_frame_);
        }
        if (avctx_ != nullptr) {
            avcodec_free_context(&avctx_);
        }
        if (hw_frames_ref_ != nullptr) {
            av_buffer_unref(&hw_frames_ref_);
        }
        if (hw_device_ref_ != nullptr) {
            av_buffer_unref(&hw_device_ref_);
        }
        x265_encoder_.Close();
        h264_pcm_idr_count_ = 0;
        h264_pcm_frames_since_idr_ = 0;
        backend_ = Backend::kNone;
    }

    bool OpenBackend() {
        CloseBackend();
        // Encoders require even coded dimensions for 4:2:0 subsampling.
        coded_width_ = std::max<uint32_t>(2U, (width_ + 1U) & ~1U);
        coded_height_ = std::max<uint32_t>(2U, (height_ + 1U) & ~1U);

        const bool force_h264_pcm = force_h264_pcm_ && codec_type_ == MediaCodecType::H264Encoder;
        if (!force_h264_pcm && options_.allow_hw_decode && bit_depth_ == 8U &&
            TryOpenHardwareFfmpeg()) {
            return true;
        }

        if (codec_type_ == MediaCodecType::HevcEncoder) {
            const X265EncoderConfig config{
                .coded_width = coded_width_,
                .coded_height = coded_height_,
                .fps = fps_,
                .gop_size = gop_size_,
                .bitrate_bps = bitrate_bps_,
                .color_range = color_range_,
                .color_primaries = color_primaries_,
                .color_transfer = color_transfer_,
                .color_matrix = color_matrix_,
                .level_idc = level_,
            };
            if (x265_encoder_.Open(config)) {
                backend_ = Backend::kX265;
                VLOG(1) << "MediaVideoEncoder: opened libx265 encoder (" << width_ << "x" << height_
                        << ")";
                return true;
            }
            backend_ = Backend::kHevcPcm;
            VLOG(1) << "MediaVideoEncoder: using self-contained HEVC I_PCM encoder (" << width_
                    << "x" << height_ << ")";
            return true;
        }

        if (codec_type_ == MediaCodecType::H264Encoder) {
            if (!force_h264_pcm && bit_depth_ == 8U && TryOpenSoftwareFfmpeg()) {
                return true;
            }
            backend_ = Backend::kH264Pcm;
            VLOG(1) << "MediaVideoEncoder: using self-contained H.264 I_PCM encoder (" << width_
                    << "x" << height_ << ", " << bit_depth_ << "-bit)";
            return true;
        }

        return TryOpenSoftwareFfmpeg();
    }

    std::vector<const char*> HardwareEncoderCandidates() const {
        switch (codec_type_) {
        case MediaCodecType::H264Encoder:
            return {"h264_nvenc", "h264_vaapi", "h264_videotoolbox", "h264_mf"};
        case MediaCodecType::HevcEncoder:
            return {"hevc_nvenc", "hevc_vaapi", "hevc_videotoolbox", "hevc_mf"};
        case MediaCodecType::VP8Encoder:
            return {"vp8_vaapi"};
        case MediaCodecType::VP9Encoder:
            return {"vp9_vaapi"};
        case MediaCodecType::Av1Encoder:
            return {"av1_nvenc", "av1_vaapi", "av1_mf"};
        default:
            return {};
        }
    }

    const char* SoftwareEncoderName() const {
        switch (codec_type_) {
        case MediaCodecType::H264Encoder:
            return "libx264";
        case MediaCodecType::VP8Encoder:
            return "libvpx";
        case MediaCodecType::VP9Encoder:
            return "libvpx-vp9";
        case MediaCodecType::Av1Encoder:
            return "libaom-av1";
        default:
            return nullptr;
        }
    }

    void ApplyRateControlParams(AVCodecContext* ctx, bool is_hw) const {
        ctx->bit_rate = bitrate_bps_;
        if (bitrate_mode_ == 1U) {
            // CBR: libvpxenc/libaomenc only enable VPX_CBR/AOM_CBR when
            // rc_min_rate == rc_max_rate == bit_rate; libx264 uses VBV CBR
            // when rc_max_rate == bit_rate and rc_buffer_size > 0.
            ctx->rc_min_rate = bitrate_bps_;
            ctx->rc_max_rate = bitrate_bps_;
            ctx->rc_buffer_size = static_cast<int>(std::min<uint64_t>(bitrate_bps_, kMaxIntParam));
        } else if (is_hw) {
            ctx->rc_min_rate = 0;
            ctx->rc_max_rate = static_cast<int64_t>(
                    std::min<uint64_t>(uint64_t{bitrate_bps_} * 2U, kMaxIntParam));
            ctx->rc_buffer_size = static_cast<int>(ctx->rc_max_rate);
        } else {
            // VBR / CQ on software encoders: avoid setting rc_max_rate without
            // bufsize (causes libx264 warnings or level bumps) and let libvpx /
            // libaom run native VBR.
            ctx->rc_min_rate = 0;
            ctx->rc_max_rate = 0;
            ctx->rc_buffer_size = 0;
        }
    }

    void ApplyCommonContextParams(AVCodecContext* ctx, bool is_hw) const {
        ctx->width = static_cast<int>(coded_width_);
        ctx->height = static_cast<int>(coded_height_);
        ctx->time_base = AVRational{1, 1000000};
        ctx->framerate = AVRational{static_cast<int>(fps_), 1};
        ApplyRateControlParams(ctx, is_hw);
        ctx->gop_size = static_cast<int>(gop_size_);
        ctx->max_b_frames = 0;
        ctx->thread_count = 1;
        ctx->color_range = AvColorRangeFromC2(color_range_);
        ctx->color_primaries = AvColorPrimariesFromC2(color_primaries_);
        ctx->color_trc = AvColorTransferFromC2(color_transfer_);
        ctx->colorspace = AvColorSpaceFromC2(color_matrix_, color_primaries_);
    }

    void ApplyHardwareProfileLevel(AVCodecContext* ctx) const {
        if (codec_type_ == MediaCodecType::H264Encoder) {
            if (profile_ == 66U) {
                ctx->profile = AV_PROFILE_H264_CONSTRAINED_BASELINE;
            } else if (profile_ == 77U) {
                ctx->profile = AV_PROFILE_H264_MAIN;
            } else if (profile_ == 100U) {
                ctx->profile = AV_PROFILE_H264_HIGH;
            }
            if (level_ > 0U) {
                ctx->level = static_cast<int>(level_);
            }
        } else if (codec_type_ == MediaCodecType::HevcEncoder) {
            if (profile_ == 1U) {
                ctx->profile = AV_PROFILE_HEVC_MAIN;
            }
            if (level_ > 0U) {
                ctx->level = static_cast<int>(level_);
            }
        } else if (codec_type_ == MediaCodecType::VP9Encoder) {
            if (profile_ <= 3U) {
                ctx->profile = static_cast<int>(profile_);
            }
        } else if (codec_type_ == MediaCodecType::Av1Encoder) {
            if (profile_ <= 2U) {
                ctx->profile = static_cast<int>(profile_);
            }
            const int seq_level_idx = MediaVideoEncoder::Av1SeqLevelIdxFromGuestLevel(level_);
            if (seq_level_idx >= 0) {
                ctx->level = seq_level_idx;
            }
        }
    }

    bool IsMfEncoderEligible() const {
        return bit_depth_ == 8U && level_ == 0U && color_range_ == 0U && color_primaries_ == 0U &&
               color_transfer_ == 0U && color_matrix_ == 0U && coded_width_ >= 160U &&
               coded_height_ >= 128U && coded_width_ <= 3840U && coded_height_ <= 2160U &&
               bitrate_bps_ >= 64000U;
    }

    static bool IsVtSupportedH264ProfileLevel(uint32_t profile, uint32_t level) {
        if (level == 0U) {
            return true;
        }
        // videotoolboxenc ignores level when profile is unknown (0) or Constrained
        // Baseline (66), and only maps levels {30,31,32,40,41,42,50,51,52} for
        // Main (77) and High (100).
        if (profile != 77U && profile != 100U) {
            return false;
        }
        switch (level) {
        case 30U:
        case 31U:
        case 32U:
        case 40U:
        case 41U:
        case 42U:
        case 50U:
        case 51U:
        case 52U:
            return true;
        default:
            return false;
        }
    }

    bool IsVtLosslessH264ColorAspects() const {
        // MPEG limited range (2) and BT.709 primaries/matrix (1) are
        // h264_videotoolbox's native defaults; route full-range (1) or explicit
        // non-BT.709 / SMPTE-170M transfer VUI codepoints to libx264 so SPS VUI
        // bits are preserved verbatim.
        return (color_range_ == 0U || color_range_ == 2U) &&
               (color_primaries_ == 0U || color_primaries_ == 1U) && color_transfer_ == 0U &&
               (color_matrix_ == 0U || color_matrix_ == 1U);
    }

    bool TryOpenHardwareFfmpeg() {
        const bool has_x264 = (avcodec_find_encoder_by_name("libx264") != nullptr);
        for (const char* name : HardwareEncoderCandidates()) {
            const AVCodec* codec = avcodec_find_encoder_by_name(name);
            if (codec == nullptr) {
                continue;
            }
            const std::string_view sv(name);
            const bool is_vaapi = sv.find("_vaapi") != std::string_view::npos;
            const bool is_nvenc = sv.find("_nvenc") != std::string_view::npos;
            const bool is_videotoolbox = sv.find("_videotoolbox") != std::string_view::npos;
            const bool is_mf = sv.find("_mf") != std::string_view::npos;

            if (is_mf && !IsMfEncoderEligible()) {
                // FFmpeg's MediaFoundation wrapper (mfenc.c) does not forward
                // AVCodecContext::level or color VUI attributes, and Windows
                // async hardware MFTs drop initial frames at extreme dimensions
                // (e.g. 16x16, 16x4096, 4096x16) or near-zero bitrates; fall
                // back to software for those configurations.
                continue;
            }
            if (is_videotoolbox) {
                const bool vt_invalid_size_or_rate =
                        (coded_width_ < 160U || coded_height_ < 128U || coded_width_ > 4096U ||
                         coded_height_ > 4096U || bitrate_bps_ < 64000U);
                // Only defer H.264 to libx264 when libx264 is compiled in (never
                // fall through to uncompressed kH264Pcm) AND the session requests
                // a profile/level or VUI color attribute that h264_videotoolbox
                // alters or rejects. For HEVC, keep hevc_videotoolbox enabled for
                // 160x128..4096x4096 so macOS hosts without libx265 encode real
                // compressed HEVC instead of uncompressed 12-bpp I_PCM.
                const bool vt_h264_needs_x264 =
                        (codec_type_ == MediaCodecType::H264Encoder && has_x264 &&
                         (!IsVtSupportedH264ProfileLevel(profile_, level_) ||
                          !IsVtLosslessH264ColorAspects()));
                if (vt_invalid_size_or_rate || vt_h264_needs_x264) {
                    continue;
                }
            }

            if (is_nvenc) {
                std::string err;
                hw_device_ref_ = HwDeviceRegistry::Get().Acquire(AV_HWDEVICE_TYPE_CUDA, "", &err);
                if (hw_device_ref_ == nullptr) {
                    continue;
                }
            } else if (is_vaapi) {
                std::string err;
                hw_device_ref_ = HwDeviceRegistry::Get().Acquire(AV_HWDEVICE_TYPE_VAAPI,
                                                                 options_.hw_device, &err);
                if (hw_device_ref_ == nullptr) {
                    continue;
                }
                hw_frames_ref_ = av_hwframe_ctx_alloc(hw_device_ref_);
                if (hw_frames_ref_ == nullptr) {
                    av_buffer_unref(&hw_device_ref_);
                    continue;
                }
                auto* frames_ctx = reinterpret_cast<AVHWFramesContext*>(hw_frames_ref_->data);
                frames_ctx->format = AV_PIX_FMT_VAAPI;
                frames_ctx->sw_format = AV_PIX_FMT_NV12;
                frames_ctx->width = static_cast<int>(coded_width_);
                frames_ctx->height = static_cast<int>(coded_height_);
                frames_ctx->initial_pool_size = 8;
                if (av_hwframe_ctx_init(hw_frames_ref_) < 0) {
                    av_buffer_unref(&hw_frames_ref_);
                    av_buffer_unref(&hw_device_ref_);
                    continue;
                }
            }

            avctx_ = avcodec_alloc_context3(codec);
            if (avctx_ == nullptr) {
                CloseBackend();
                continue;
            }
            ApplyCommonContextParams(avctx_, /*is_hw=*/true);
            ApplyHardwareProfileLevel(avctx_);
            if (is_vaapi) {
                avctx_->pix_fmt = AV_PIX_FMT_VAAPI;
                avctx_->hw_frames_ctx = av_buffer_ref(hw_frames_ref_);
                if (avctx_->priv_data != nullptr) {
                    // FFmpeg's VAAPI encoder defaults async_depth to 2, holding
                    // Frame 0 in encode_fifo until Frame 1 or EOS arrives. Force
                    // async_depth=1 for synchronous 1-in-1-out frame delivery.
                    av_opt_set_int(avctx_->priv_data, "async_depth", 1, 0);
                }
            } else {
                avctx_->pix_fmt = AV_PIX_FMT_YUV420P;
                if (hw_device_ref_ != nullptr) {
                    avctx_->hw_device_ctx = av_buffer_ref(hw_device_ref_);
                }
            }
            if (is_nvenc && avctx_->priv_data != nullptr) {
                av_opt_set(avctx_->priv_data, "preset", "p1", 0);
                av_opt_set(avctx_->priv_data, "tune", "ull", 0);
                av_opt_set_int(avctx_->priv_data, "zerolatency", 1, 0);
                // FFmpeg's nvenc defaults "delay" (async_depth) to INT_MAX
                // (clamped to nb_surfaces - 1 = 3), holding early frames in its
                // FIFO until 4 frames are queued. Force delay=0 for synchronous
                // 1-in-1-out frame delivery required by Codec2 surface/muxer flows.
                av_opt_set_int(avctx_->priv_data, "delay", 0, 0);
                av_opt_set_int(avctx_->priv_data, "forced-idr", 1, 0);
                av_opt_set_int(avctx_->priv_data, "no-scenecut", 1, 0);
                av_opt_set(avctx_->priv_data, "rc", bitrate_mode_ == 1U ? "cbr" : "vbr", 0);
                if (level_ > 0U) {
                    // Keep maxBitRate and vbvBufferSize within the target level's
                    // MaxBR/MaxCPB when bitrate_bps_ is at the level boundary.
                    avctx_->rc_max_rate = bitrate_bps_;
                    avctx_->rc_buffer_size =
                            static_cast<int>(std::min<uint64_t>(bitrate_bps_, kMaxIntParam));
                }
                // FFmpeg's nvenc reads private "profile" and "level" AVOptions
                // rather than AVCodecContext::profile / level.
                if (codec_type_ == MediaCodecType::H264Encoder) {
                    if (profile_ == 66U) {
                        av_opt_set(avctx_->priv_data, "profile", "baseline", 0);
                    } else if (profile_ == 77U) {
                        av_opt_set(avctx_->priv_data, "profile", "main", 0);
                    } else if (profile_ == 100U) {
                        av_opt_set(avctx_->priv_data, "profile", "high", 0);
                    }
                    if (level_ > 0U) {
                        const std::string lvl =
                                (level_ == 9U) ? "1b"
                                               : absl::StrCat(level_ / 10U, ".", level_ % 10U);
                        av_opt_set(avctx_->priv_data, "level", lvl.c_str(), 0);
                    }
                } else if (codec_type_ == MediaCodecType::HevcEncoder) {
                    if (profile_ == 1U) {
                        av_opt_set(avctx_->priv_data, "profile", "main", 0);
                    }
                    av_opt_set(avctx_->priv_data, "tier", "main", 0);
                    if (level_ >= 30U && level_ <= 186U) {
                        const std::string lvl =
                                absl::StrCat(level_ / 30U, ".", (level_ % 30U) / 3U);
                        av_opt_set(avctx_->priv_data, "level", lvl.c_str(), 0);
                    }
                } else if (codec_type_ == MediaCodecType::Av1Encoder) {
                    if (level_ >= 20U && level_ <= 73U) {
                        const std::string lvl = absl::StrCat(level_ / 10U, ".", level_ % 10U);
                        av_opt_set(avctx_->priv_data, "level", lvl.c_str(), 0);
                    }
                }
            }
            if (is_videotoolbox) {
                if (avctx_->priv_data != nullptr) {
                    // Avoid AV_CODEC_FLAG_LOW_DELAY (EnableLowLatencyRateControl) and
                    // realtime=1: both allow Apple VideoToolbox to drop frames when a 4K
                    // keyframe exceeds bitrate/fps, breaking CTS exact frame-count checks.
                    // AllowFrameReordering=false (from max_b_frames=0) + synchronous
                    // VTCompressionSessionCompleteFrames gives lossless 1-in-1-out delivery.
                    av_opt_set_int(avctx_->priv_data, "allow_sw", 1, 0);
                    // VideoToolbox only supports kVTCompressionPropertyKey_ConstantBitRate
                    // on H.264; hevc_videotoolbox returns kVTPropertyNotSupportedErr and
                    // uses AverageBitRate + DataRateLimits (from rc_max_rate) instead.
                    if (bitrate_mode_ == 1U && codec_type_ == MediaCodecType::H264Encoder) {
                        av_opt_set_int(avctx_->priv_data, "constant_bit_rate", 1, 0);
                    }
                }
            }
            if (is_mf) {
                avctx_->flags |= AV_CODEC_FLAG_LOW_DELAY;
                if (avctx_->priv_data != nullptr) {
                    av_opt_set_int(avctx_->priv_data, "hw_encoding", 1, 0);
                    av_opt_set(avctx_->priv_data, "scenario", "camera_record", 0);
                }
            }
            if (avcodec_open2(avctx_, codec, nullptr) < 0) {
                CloseBackend();
                continue;
            }
            sw_frame_ = av_frame_alloc();
            if (sw_frame_ == nullptr) {
                CloseBackend();
                continue;
            }
            backend_ = is_vaapi ? Backend::kFfmpegVaapi : Backend::kFfmpegHwOther;
            VLOG(1) << "MediaVideoEncoder: opened hardware encoder " << name << " (" << width_
                    << "x" << height_ << ")";
            return true;
        }
        return false;
    }

    bool TryOpenSoftwareFfmpeg() {
        const char* name = SoftwareEncoderName();
        if (name == nullptr) {
            return false;
        }
        bool is_sw_mf = false;
        const AVCodec* codec = avcodec_find_encoder_by_name(name);
        if (codec == nullptr && codec_type_ == MediaCodecType::H264Encoder &&
            IsMfEncoderEligible()) {
            codec = avcodec_find_encoder_by_name("h264_mf");
            if (codec != nullptr) {
                name = "h264_mf";
                is_sw_mf = true;
            }
        }
        if (codec == nullptr) {
            if (codec_type_ != MediaCodecType::H264Encoder) {
                LOG(ERROR) << "MediaVideoEncoder: software encoder " << name << " not found";
            }
            return false;
        }
        avctx_ = avcodec_alloc_context3(codec);
        if (avctx_ == nullptr) {
            return false;
        }
        ApplyCommonContextParams(avctx_, /*is_hw=*/is_sw_mf);
        avctx_->pix_fmt = (codec_type_ == MediaCodecType::Av1Encoder && bit_depth_ == 10U)
                                  ? AV_PIX_FMT_YUV420P10LE
                                  : AV_PIX_FMT_YUV420P;

        if (is_sw_mf) {
            ApplyHardwareProfileLevel(avctx_);
            avctx_->flags |= AV_CODEC_FLAG_LOW_DELAY;
            if (avctx_->priv_data != nullptr) {
                av_opt_set_int(avctx_->priv_data, "hw_encoding", 0, 0);
                av_opt_set(avctx_->priv_data, "scenario", "camera_record", 0);
            }
        } else if (avctx_->priv_data != nullptr) {
            if (codec_type_ == MediaCodecType::H264Encoder) {
                // One thread: with tune=zerolatency more threads means sliced
                // threading, i.e. several slices per frame. 720p+ output encoded
                // that way failed the CTS VideoEncoderTest round trip (PSNR ~5 dB
                // on every frame) although the same packets decode fine with
                // libavcodec directly; single-slice output passes.
                av_opt_set(avctx_->priv_data, "preset", "veryfast", 0);
                // tune=zerolatency sets rc_lookahead=0, sync_lookahead=0, bframes=0,
                // vfr_input=0, and mbtree=0 so libx264 outputs each frame
                // synchronously while preserving veryfast CABAC/deblocking/AQ PSNR.
                av_opt_set(avctx_->priv_data, "tune", "zerolatency", 0);
                // Disable scene-cut IDR insertion so keyframes follow the
                // guest-requested sync-frame interval (e.g. CTS testSyncFrame).
                std::string x264_params = "repeat-headers=1:annexb=1:scenecut=0";
                if (level_ > 0U) {
                    avctx_->level = static_cast<int>(level_);
                    if (level_ == 9U) {
                        absl::StrAppend(&x264_params, ":level=1b");
                    } else {
                        absl::StrAppend(&x264_params, ":level=", level_ / 10U, ".", level_ % 10U);
                    }
                }
                av_opt_set(avctx_->priv_data, "x264-params", x264_params.c_str(), 0);
                if (profile_ == 66U) {
                    av_opt_set(avctx_->priv_data, "profile", "baseline", 0);
                } else if (profile_ == 77U) {
                    av_opt_set(avctx_->priv_data, "profile", "main", 0);
                } else if (profile_ == 100U) {
                    av_opt_set(avctx_->priv_data, "profile", "high", 0);
                }
            } else if (codec_type_ == MediaCodecType::VP8Encoder) {
                av_opt_set(avctx_->priv_data, "deadline", "realtime", 0);
                av_opt_set_int(avctx_->priv_data, "cpu-used", 8, 0);
                av_opt_set_int(avctx_->priv_data, "lag-in-frames", 0, 0);
                av_opt_set_int(avctx_->priv_data, "error-resilient", 1, 0);
                if (bitrate_mode_ == 1U) {
                    av_opt_set_int(avctx_->priv_data, "undershoot-pct", 25, 0);
                    av_opt_set_int(avctx_->priv_data, "overshoot-pct", 25, 0);
                }
            } else if (codec_type_ == MediaCodecType::VP9Encoder) {
                const unsigned int hw_threads = std::thread::hardware_concurrency();
                avctx_->thread_count =
                        std::clamp<int>(hw_threads > 0U ? static_cast<int>(hw_threads) : 4, 2, 8);
                av_opt_set(avctx_->priv_data, "deadline", "realtime", 0);
                av_opt_set_int(avctx_->priv_data, "cpu-used", 8, 0);
                av_opt_set_int(avctx_->priv_data, "lag-in-frames", 0, 0);
                av_opt_set_int(avctx_->priv_data, "row-mt", 1, 0);
                if (coded_width_ >= 1024U) {
                    av_opt_set_int(avctx_->priv_data, "tile-columns", 2, 0);
                } else if (coded_width_ >= 512U) {
                    av_opt_set_int(avctx_->priv_data, "tile-columns", 1, 0);
                }
                if (coded_height_ >= 1024U) {
                    av_opt_set_int(avctx_->priv_data, "tile-rows", 1, 0);
                }
                if (profile_ <= 3U) {
                    avctx_->profile = static_cast<int>(profile_);
                }
                if (level_ > 0U) {
                    av_opt_set_double(avctx_->priv_data, "level",
                                      static_cast<double>(level_) / 10.0, 0);
                }
                if (bitrate_mode_ == 1U) {
                    av_opt_set_int(avctx_->priv_data, "undershoot-pct", 25, 0);
                    av_opt_set_int(avctx_->priv_data, "overshoot-pct", 25, 0);
                }
            } else if (codec_type_ == MediaCodecType::Av1Encoder) {
                const uint64_t pixels = static_cast<uint64_t>(coded_width_) * coded_height_;
                const unsigned int hw_threads = std::thread::hardware_concurrency();
                avctx_->thread_count =
                        std::clamp<int>(hw_threads > 0U ? static_cast<int>(hw_threads) : 4, 2, 8);
                av_opt_set(avctx_->priv_data, "usage", "realtime", 0);
                // libaom realtime speed >= 7 enables non-RD pickmode, color-cost
                // discounting, and aggressive low-res temporal filtering
                // (use_rtc_tf=2), which can drift flat color regions at sub-QVGA
                // resolutions; use speed 6 below QVGA and faster speeds above.
                const int av1_cpu_used = (pixels >= 320ULL * 240ULL) ? 8 : 6;
                av_opt_set_int(avctx_->priv_data, "cpu-used", av1_cpu_used, 0);
                av_opt_set_int(avctx_->priv_data, "lag-in-frames", 0, 0);
                av_opt_set_int(avctx_->priv_data, "row-mt", 1, 0);
                if (coded_width_ >= 1024U) {
                    av_opt_set_int(avctx_->priv_data, "tile-columns", 2, 0);
                } else if (coded_width_ >= 512U) {
                    av_opt_set_int(avctx_->priv_data, "tile-columns", 1, 0);
                }
                if (coded_height_ >= 1024U) {
                    av_opt_set_int(avctx_->priv_data, "tile-rows", 1, 0);
                }
                if (profile_ <= 2U) {
                    avctx_->profile = static_cast<int>(profile_);
                }
                std::string aom_params;
                if (pixels > 1920ULL * 1080ULL) {
                    // FFmpeg's cpu-used option is capped at 8, while libaom realtime
                    // mode supports up to 10; pass via aom-params for >1080p frames
                    // so 4K ByteBuffer CTS tests stay well under the 1.5s/frame limit.
                    absl::StrAppend(&aom_params, "cpu-used=10");
                }
                const int seq_level_idx = MediaVideoEncoder::Av1SeqLevelIdxFromGuestLevel(level_);
                if (seq_level_idx >= 0 && seq_level_idx <= 23) {
                    // libaom's update_extra_cfg calls av1_change_config_seq (which
                    // reads level_params.target_seq_level_idx) BEFORE av1_change_config
                    // copies oxcf.target_seq_level_idx into level_params. Appending a
                    // second option (row-mt=1) triggers a second update_extra_cfg pass so
                    // seq_params.seq_level_idx picks up the requested target level.
                    if (!aom_params.empty()) {
                        absl::StrAppend(&aom_params, ":");
                    }
                    absl::StrAppend(&aom_params, "target-seq-level-idx=", seq_level_idx,
                                    ":row-mt=1");
                }
                if (!aom_params.empty()) {
                    av_opt_set(avctx_->priv_data, "aom-params", aom_params.c_str(), 0);
                }
                if (bitrate_mode_ == 1U) {
                    av_opt_set_int(avctx_->priv_data, "undershoot-pct", 25, 0);
                    av_opt_set_int(avctx_->priv_data, "overshoot-pct", 25, 0);
                }
            }
        }

        if (avcodec_open2(avctx_, codec, nullptr) < 0) {
            if (!is_sw_mf) {
                LOG(ERROR) << "MediaVideoEncoder: failed to open software encoder " << name;
            }
            CloseBackend();
            return false;
        }
        sw_frame_ = av_frame_alloc();
        if (sw_frame_ == nullptr) {
            CloseBackend();
            return false;
        }
        backend_ = Backend::kFfmpegSw;
        VLOG(1) << "MediaVideoEncoder: opened software encoder " << name << " (" << width_ << "x"
                << height_ << ")";
        return true;
    }

    bool EncodeWithFfmpeg(const uint8_t* direct_nv12, uint32_t src_w, uint32_t src_h,
                          uint64_t pts_us, bool force_key) {
        if (avctx_ == nullptr || sw_frame_ == nullptr) {
            return false;
        }
        int send_ret = 0;
        if (backend_ == Backend::kFfmpegVaapi) {
            if (!FillEncoderSoftwareFrame(sw_frame_, AV_PIX_FMT_NV12, direct_nv12, src_w, src_h,
                                          padded_i420_, width_, height_, coded_width_,
                                          coded_height_, pts_us, force_key, avctx_)) {
                return false;
            }
            AVFrame* hw_frame = av_frame_alloc();
            if (hw_frame == nullptr) {
                LOG(ERROR) << "MediaVideoEncoder: av_frame_alloc failed for VAAPI upload";
                return false;
            }
            if (const int buf_ret = av_hwframe_get_buffer(avctx_->hw_frames_ctx, hw_frame, 0);
                buf_ret < 0) {
                LOG(ERROR) << "MediaVideoEncoder: av_hwframe_get_buffer failed: "
                           << AvErrorString(buf_ret);
                av_frame_free(&hw_frame);
                return false;
            }
            if (const int xfer_ret = av_hwframe_transfer_data(hw_frame, sw_frame_, 0);
                xfer_ret < 0) {
                LOG(ERROR) << "MediaVideoEncoder: av_hwframe_transfer_data failed: "
                           << AvErrorString(xfer_ret);
                av_frame_free(&hw_frame);
                return false;
            }
            hw_frame->pts = sw_frame_->pts;
            hw_frame->pict_type = sw_frame_->pict_type;
            hw_frame->flags = sw_frame_->flags;
            hw_frame->color_range = sw_frame_->color_range;
            hw_frame->color_primaries = sw_frame_->color_primaries;
            hw_frame->color_trc = sw_frame_->color_trc;
            hw_frame->colorspace = sw_frame_->colorspace;
            send_ret = avcodec_send_frame(avctx_, hw_frame);
            av_frame_free(&hw_frame);
        } else if (bit_depth_ == 10U) {
            if (!FillEncoderSoftwareFrame10Bit(sw_frame_, padded_yuv420p10_, coded_width_,
                                               coded_height_, pts_us, force_key, avctx_)) {
                return false;
            }
            send_ret = avcodec_send_frame(avctx_, sw_frame_);
        } else {
            if (!FillEncoderSoftwareFrame(sw_frame_, AV_PIX_FMT_YUV420P, nullptr, src_w, src_h,
                                          padded_i420_, width_, height_, coded_width_,
                                          coded_height_, pts_us, force_key, avctx_)) {
                return false;
            }
            send_ret = avcodec_send_frame(avctx_, sw_frame_);
        }
        if (send_ret < 0) {
            LOG(ERROR) << "MediaVideoEncoder: avcodec_send_frame failed: "
                       << AvErrorString(send_ret);
            return false;
        }

        return ReceiveFfmpegPackets(pts_us);
    }

    bool ReceiveFfmpegPackets(uint64_t fallback_pts_us) {
        AVPacket* pkt = av_packet_alloc();
        if (pkt == nullptr) {
            return false;
        }
        while (avcodec_receive_packet(avctx_, pkt) == 0) {
            std::vector<uint8_t> data(pkt->data, pkt->data + pkt->size);
            const uint64_t pkt_pts = (pkt->pts != AV_NOPTS_VALUE) ? static_cast<uint64_t>(pkt->pts)
                                                                  : fallback_pts_us;
            const bool is_key = (pkt->flags & AV_PKT_FLAG_KEY) != 0;
            MaybeEnqueueCodecConfig(data, pkt_pts);
            EnqueuePacket(EncodedPacket{std::move(data), pkt_pts,
                                        is_key ? MediaVideoEncoder::kFlagKeyFrame : 0U});
            av_packet_unref(pkt);
        }
        av_packet_free(&pkt);
        return true;
    }

    bool DrainBackend() {
        if (backend_ == Backend::kX265) {
            std::vector<X265EncodedOutput> drained;
            if (!x265_encoder_.Flush(&drained)) {
                return false;
            }
            for (X265EncodedOutput& out : drained) {
                if (!out.data.empty()) {
                    MaybeEnqueueCodecConfig(out.data, out.pts_us);
                    EnqueuePacket(
                            EncodedPacket{std::move(out.data), out.pts_us,
                                          out.is_key ? MediaVideoEncoder::kFlagKeyFrame : 0U});
                }
            }
            return true;
        }
        if (avctx_ == nullptr) {
            return true;
        }
        const int send_ret = avcodec_send_frame(avctx_, nullptr);
        if (send_ret < 0 && send_ret != AVERROR_EOF) {
            LOG(ERROR) << "MediaVideoEncoder: DrainBackend avcodec_send_frame(EOF) failed: "
                       << AvErrorString(send_ret);
            return false;
        }
        const bool ok = ReceiveFfmpegPackets(/*fallback_pts_us=*/0);
        avcodec_flush_buffers(avctx_);
        return ok;
    }

    void MaybeEnqueueCodecConfig(const std::vector<uint8_t>& first_pkt, uint64_t pts_us) {
        if (sent_codec_config_) {
            return;
        }
        std::vector<uint8_t> csd;
        if (codec_type_ == MediaCodecType::H264Encoder) {
            csd = FilterAnnexBNals(first_pkt.data(), first_pkt.size(), /*is_hevc=*/false,
                                   [](uint8_t t) { return t == 7 || t == 8; });
            if (csd.empty() && avctx_ != nullptr && avctx_->extradata != nullptr &&
                avctx_->extradata_size > 0) {
                csd = FilterAnnexBNals(
                        avctx_->extradata, static_cast<size_t>(avctx_->extradata_size),
                        /*is_hevc=*/false, [](uint8_t t) { return t == 7 || t == 8; });
            }
        } else if (codec_type_ == MediaCodecType::HevcEncoder) {
            csd = FilterAnnexBNals(first_pkt.data(), first_pkt.size(), /*is_hevc=*/true,
                                   [](uint8_t t) { return t >= 32 && t <= 34; });
            if (csd.empty() && avctx_ != nullptr && avctx_->extradata != nullptr &&
                avctx_->extradata_size > 0) {
                csd = FilterAnnexBNals(
                        avctx_->extradata, static_cast<size_t>(avctx_->extradata_size),
                        /*is_hevc=*/true, [](uint8_t t) { return t >= 32 && t <= 34; });
            }
        } else if (codec_type_ == MediaCodecType::VP9Encoder) {
            csd = BuildVp9CodecConfig(profile_, level_, bit_depth_);
        } else if (codec_type_ == MediaCodecType::Av1Encoder) {
            csd = BuildAv1CodecConfig(first_pkt.data(), first_pkt.size(), bit_depth_);
        }
        sent_codec_config_ = true;
        if (!csd.empty()) {
            EnqueuePacket(
                    EncodedPacket{std::move(csd), pts_us, MediaVideoEncoder::kFlagCodecConfig});
        }
    }

    const MediaCodecType codec_type_;
    const MediaCodecOptions options_;
    bool force_h264_pcm_ = false;
    uint32_t width_ = 0;
    uint32_t height_ = 0;
    uint32_t coded_width_ = 0;
    uint32_t coded_height_ = 0;
    uint32_t bitrate_bps_ = 2000000;
    uint32_t fps_ = 30;
    uint32_t gop_size_ = 30;
    uint32_t bitrate_mode_ = 0;
    uint32_t color_range_ = 0;
    uint32_t color_primaries_ = 0;
    uint32_t color_transfer_ = 0;
    uint32_t color_matrix_ = 0;
    uint32_t profile_ = 0;
    uint32_t level_ = 0;
    uint32_t bit_depth_ = 8;
    uint64_t frame_index_ = 0;
    uint64_t h264_pcm_idr_count_ = 0;
    uint32_t h264_pcm_frames_since_idr_ = 0;
    bool sent_codec_config_ = false;

    Backend backend_ = Backend::kNone;
    AVCodecContext* avctx_ = nullptr;
    AVFrame* sw_frame_ = nullptr;
    AVBufferRef* hw_device_ref_ = nullptr;
    AVBufferRef* hw_frames_ref_ = nullptr;
    std::vector<uint8_t> padded_i420_;
    std::vector<uint16_t> padded_yuv420p10_;
    X265DynamicEncoder x265_encoder_;

    std::deque<EncodedPacket> packets_;
    size_t queued_bytes_ = 0;
};

// ---------------------------------------------------------------------------
// MediaVideoEncoder implementation
// ---------------------------------------------------------------------------
class MediaVideoEncoderImpl final : public MediaVideoEncoder {
  public:
    explicit MediaVideoEncoderImpl(MediaCodecOptions options) : options_(std::move(options)) {}

    void SetForceH264PcmForTesting(bool force) override ABSL_LOCKS_EXCLUDED(mutex_) {
        absl::MutexLock lock(&mutex_);
        force_h264_pcm_for_testing_ = force;
        for (auto& [key, session] : sessions_) {
            (void)key;
            session->SetForceH264PcmForTesting(force);
        }
    }

    void HandlePing(MediaCodecType type, MediaOperation op, void* ptr, size_t capacity) override
            ABSL_LOCKS_EXCLUDED(mutex_) {
        if (ptr == nullptr || capacity < VideoEncoderPingInfoParser::kMinSlotBytes ||
            !IsEncoder(type)) {
            return;
        }
        auto* slot = static_cast<uint8_t*>(ptr);

        absl::MutexLock lock(&mutex_);
        switch (op) {
        case MediaOperation::InitContext: {
            const VideoEncoderPingInfoParser::InitParams p =
                    VideoEncoderPingInfoParser::ParseInitParams(slot);
            const SessionKey key{type, p.session_id};
            if (sessions_.size() >= kMaxEncoderSessions && !sessions_.contains(key)) {
                LOG(ERROR) << "MediaVideoEncoder: maximum session count (" << kMaxEncoderSessions
                           << ") reached";
                VideoEncoderPingInfoParser::WriteStatus(slot, -1);
                return;
            }
            if (p.width_raw > kMaxDimension || p.height_raw > kMaxDimension ||
                p.fps_raw > kMaxFps || p.gop_raw > kMaxIntParam ||
                p.bitrate_raw > std::numeric_limits<uint32_t>::max()) {
                VideoEncoderPingInfoParser::WriteStatus(slot, -1);
                return;
            }

            auto session =
                    std::make_unique<EncoderSession>(type, options_, force_h264_pcm_for_testing_);
            if (!session->Init(static_cast<uint32_t>(p.width_raw),
                               static_cast<uint32_t>(p.height_raw),
                               static_cast<uint32_t>(p.bitrate_raw),
                               static_cast<uint32_t>(p.fps_raw), static_cast<uint32_t>(p.gop_raw),
                               p.bitrate_mode, p.color_range, p.color_primaries, p.color_transfer,
                               p.color_matrix, p.profile, p.level, p.bit_depth)) {
                VideoEncoderPingInfoParser::WriteStatus(slot, -1);
                return;
            }
            sessions_[key] = std::move(session);
            VideoEncoderPingInfoParser::WriteStatus(slot, 0);
            break;
        }
        case MediaOperation::DestroyContext: {
            const uint64_t id = VideoEncoderPingInfoParser::ParseSessionId(slot);
            sessions_.erase(SessionKey{type, id});
            VideoEncoderPingInfoParser::WriteStatus(slot, 0);
            break;
        }
        case MediaOperation::DecodeImage: {
            const VideoEncoderPingInfoParser::EncodeParams p =
                    VideoEncoderPingInfoParser::ParseEncodeParams(slot);
            auto it = sessions_.find(SessionKey{type, p.session_id});
            if (it == sessions_.end()) {
                VideoEncoderPingInfoParser::WriteStatus(slot, -1);
                return;
            }
            if ((p.flags & MediaVideoEncoder::kFlagUseHostColorBuffer) != 0 && p.data_size == 0) {
                VideoEncoderPingInfoParser::WriteStatus(
                        slot, MediaVideoEncoder::kStatusColorBufferReadFailed);
                return;
            }
            if (p.width_raw > kMaxDimension || p.height_raw > kMaxDimension) {
                VideoEncoderPingInfoParser::WriteStatus(slot, -1);
                return;
            }
            if (p.data_offset > capacity || p.data_size > capacity - p.data_offset) {
                LOG(ERROR) << "MediaVideoEncoder: DecodeImage offset/size out of bounds";
                VideoEncoderPingInfoParser::WriteStatus(slot, -1);
                return;
            }
            if (!it->second->EncodeFrame(slot + p.data_offset, static_cast<size_t>(p.data_size),
                                         p.pts_us, p.flags, p.bitrate_bps,
                                         static_cast<uint32_t>(p.width_raw),
                                         static_cast<uint32_t>(p.height_raw),
                                         p.color_buffer.buf_width, p.color_buffer.buf_height)) {
                VideoEncoderPingInfoParser::WriteStatus(slot, -1);
                return;
            }
            uint32_t ack_flags = 0;
            uint32_t inline_size = 0;
            uint32_t inline_flags = 0;
            uint64_t inline_pts_us = 0;
            if ((p.flags & MediaVideoEncoder::kFlagInlineOutput) != 0) {
                ack_flags = MediaVideoEncoder::kFlagInlineOutput;
                if (p.inline_output_offset <= capacity) {
                    const size_t avail = capacity - static_cast<size_t>(p.inline_output_offset);
                    const size_t next_size = it->second->PeekPacketSize();
                    if (next_size > 0 && next_size <= avail) {
                        EncodedPacket pkt;
                        if (it->second->PopPacket(&pkt)) {
                            std::memcpy(slot + p.inline_output_offset, pkt.data.data(),
                                        pkt.data.size());
                            inline_size = static_cast<uint32_t>(pkt.data.size());
                            inline_flags = pkt.flags;
                            inline_pts_us = pkt.pts_us;
                        }
                    }
                }
            }
            VideoEncoderPingInfoParser::WriteEncodeReturn(slot, /*status=*/0, ack_flags,
                                                          it->second->QueuedPackets(), inline_size,
                                                          inline_flags, inline_pts_us);
            break;
        }
        case MediaOperation::GetImage: {
            const VideoEncoderPingInfoParser::GetPacketParams p =
                    VideoEncoderPingInfoParser::ParseGetPacketParams(slot);
            auto it = sessions_.find(SessionKey{type, p.session_id});
            if (it == sessions_.end()) {
                VideoEncoderPingInfoParser::WriteStatus(slot, 1);
                return;
            }
            if (p.dst_offset > capacity) {
                LOG(ERROR) << "MediaVideoEncoder: GetImage dst_offset out of bounds";
                VideoEncoderPingInfoParser::WriteStatus(slot, -1);
                return;
            }
            if (it->second->QueuedPackets() == 0) {
                VideoEncoderPingInfoParser::WriteStatus(slot, 1);
                return;
            }
            const size_t avail = capacity - static_cast<size_t>(p.dst_offset);
            const size_t next_size = it->second->PeekPacketSize();
            if (next_size > avail) {
                LOG(ERROR) << "MediaVideoEncoder: encoded packet of " << next_size
                           << " bytes exceeds available output area of " << avail << " bytes";
                VideoEncoderPingInfoParser::WriteStatus(slot, -1);
                return;
            }
            EncodedPacket pkt;
            if (!it->second->PopPacket(&pkt)) {
                VideoEncoderPingInfoParser::WriteStatus(slot, 1);
                return;
            }
            std::memcpy(slot + p.dst_offset, pkt.data.data(), pkt.data.size());
            VideoEncoderPingInfoParser::WriteGetPacketReturn(slot, /*status=*/0,
                                                             static_cast<uint32_t>(pkt.data.size()),
                                                             pkt.flags, pkt.pts_us);
            break;
        }
        case MediaOperation::Flush: {
            const uint64_t id = VideoEncoderPingInfoParser::ParseSessionId(slot);
            auto it = sessions_.find(SessionKey{type, id});
            const bool ok = (it == sessions_.end()) || it->second->Flush();
            VideoEncoderPingInfoParser::WriteStatus(slot, ok ? 0 : -1);
            break;
        }
        case MediaOperation::Reset: {
            const uint64_t id = VideoEncoderPingInfoParser::ParseSessionId(slot);
            auto it = sessions_.find(SessionKey{type, id});
            const bool ok = (it == sessions_.end()) || it->second->Reset();
            VideoEncoderPingInfoParser::WriteStatus(slot, ok ? 0 : -1);
            break;
        }
        default:
            break;
        }
    }

    void Save(archive::IWriter& w) const override ABSL_LOCKS_EXCLUDED(mutex_) {
        absl::MutexLock lock(&mutex_);
        w << static_cast<uint32_t>(sessions_.size());
        for (const auto& [key, session] : sessions_) {
            w << key.second;
            session->Save(w);
        }
    }

    absl::Status Load(archive::IReader& r) override ABSL_LOCKS_EXCLUDED(mutex_) {
        absl::MutexLock lock(&mutex_);
        sessions_.clear();
        ASSIGN_OR_RETURN(const uint32_t count, archive::ReadOneValue<uint32_t>(r));
        if (count > kMaxEncoderSessions) {
            return absl::InvalidArgumentError("Too many video encoder sessions in snapshot");
        }
        for (uint32_t i = 0; i < count; ++i) {
            ASSIGN_OR_RETURN(const uint64_t id, archive::ReadOneValue<uint64_t>(r));
            ASSIGN_OR_RETURN(const uint32_t type_raw, archive::ReadOneValue<uint32_t>(r));
            if (type_raw >= static_cast<uint32_t>(MediaCodecType::Max)) {
                return absl::InvalidArgumentError("Invalid encoder codec type in snapshot");
            }
            const auto type = static_cast<MediaCodecType>(type_raw);
            if (!IsEncoder(type)) {
                return absl::InvalidArgumentError("Invalid encoder codec type in snapshot");
            }
            auto session =
                    std::make_unique<EncoderSession>(type, options_, force_h264_pcm_for_testing_);
            RETURN_IF_ERROR(session->Load(r));
            sessions_[SessionKey{type, id}] = std::move(session);
        }
        return absl::OkStatus();
    }

  private:
    using SessionKey = std::pair<MediaCodecType, uint64_t>;

    const MediaCodecOptions options_;
    mutable absl::Mutex mutex_;
    bool force_h264_pcm_for_testing_ ABSL_GUARDED_BY(mutex_) = false;
    absl::flat_hash_map<SessionKey, std::unique_ptr<EncoderSession>> sessions_
            ABSL_GUARDED_BY(mutex_);
};

}  // namespace

// static
std::unique_ptr<MediaVideoEncoder> MediaVideoEncoder::Create(MediaCodecOptions options) {
    return std::make_unique<MediaVideoEncoderImpl>(std::move(options));
}

}  // namespace goldfish::media
