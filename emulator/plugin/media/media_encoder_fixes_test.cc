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

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <vector>

#include "absl/status/status_matchers.h"
#include "absl/strings/str_cat.h"

#include "goldfish/archive/deque_archive.h"
#include "goldfish/media/GoldfishMediaDefs.h"
#include "goldfish/media/H264NaluParser.h"
#include "goldfish/media/MediaVideoEncoder.h"
#include "goldfish/media/media_codec_options.h"
#include "h264_pcm_encoder.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/frame.h>
#include <libavutil/pixfmt.h>
}

namespace goldfish::media {
namespace {

using ::absl_testing::IsOk;

constexpr size_t kReturnOffset = 256;
constexpr size_t kInputOffset = 4096;

template <typename T>
void WriteAt(uint8_t* base, size_t off, T val) {
    std::memcpy(base + off, &val, sizeof(T));
}

template <typename T>
T ReadAt(const uint8_t* base, size_t off) {
    T val{};
    std::memcpy(&val, base + off, sizeof(T));
    return val;
}

struct AvCodecContextDeleter {
    void operator()(AVCodecContext* ctx) const {
        if (ctx != nullptr) {
            avcodec_free_context(&ctx);
        }
    }
};

struct AvFrameDeleter {
    void operator()(AVFrame* frame) const {
        if (frame != nullptr) {
            av_frame_free(&frame);
        }
    }
};

struct AvPacketDeleter {
    void operator()(AVPacket* pkt) const {
        if (pkt != nullptr) {
            av_packet_free(&pkt);
        }
    }
};

using UniqueAvCodecContext = std::unique_ptr<AVCodecContext, AvCodecContextDeleter>;
using UniqueAvFrame = std::unique_ptr<AVFrame, AvFrameDeleter>;
using UniqueAvPacket = std::unique_ptr<AVPacket, AvPacketDeleter>;

UniqueAvCodecContext OpenFfmpegH264Decoder() {
    const AVCodec* dec = avcodec_find_decoder(AV_CODEC_ID_H264);
    if (dec == nullptr) {
        return nullptr;
    }
    UniqueAvCodecContext ctx(avcodec_alloc_context3(dec));
    if (ctx == nullptr) {
        return nullptr;
    }
    ctx->thread_count = 1;
    if (avcodec_open2(ctx.get(), dec, nullptr) < 0) {
        return nullptr;
    }
    return ctx;
}

UniqueAvFrame DecodeH264PacketSync(AVCodecContext* dec_ctx, const std::vector<uint8_t>& packet) {
    UniqueAvPacket pkt(av_packet_alloc());
    if (pkt == nullptr || av_new_packet(pkt.get(), static_cast<int>(packet.size())) < 0) {
        return nullptr;
    }
    std::memcpy(pkt->data, packet.data(), packet.size());
    if (avcodec_send_packet(dec_ctx, pkt.get()) < 0) {
        return nullptr;
    }
    UniqueAvFrame frame(av_frame_alloc());
    if (frame == nullptr) {
        return nullptr;
    }
    if (avcodec_receive_frame(dec_ctx, frame.get()) < 0) {
        return nullptr;
    }
    return frame;
}

std::vector<uint8_t> ExtractI420FromAvFrame(const AVFrame* frame) {
    const auto w = static_cast<uint32_t>(frame->width);
    const auto h = static_cast<uint32_t>(frame->height);
    const uint32_t uv_w = w / 2U;
    const uint32_t uv_h = h / 2U;
    const size_t y_bytes = static_cast<size_t>(w) * h;
    const size_t uv_bytes = static_cast<size_t>(uv_w) * uv_h;
    std::vector<uint8_t> out(y_bytes + 2U * uv_bytes);
    for (uint32_t y = 0; y < h; ++y) {
        std::memcpy(out.data() + static_cast<size_t>(y) * w,
                    frame->data[0] + static_cast<ptrdiff_t>(y) * frame->linesize[0], w);
    }
    uint8_t* dst_u = out.data() + y_bytes;
    uint8_t* dst_v = dst_u + uv_bytes;
    for (uint32_t y = 0; y < uv_h; ++y) {
        std::memcpy(dst_u + static_cast<size_t>(y) * uv_w,
                    frame->data[1] + static_cast<ptrdiff_t>(y) * frame->linesize[1], uv_w);
        std::memcpy(dst_v + static_cast<size_t>(y) * uv_w,
                    frame->data[2] + static_cast<ptrdiff_t>(y) * frame->linesize[2], uv_w);
    }
    return out;
}

const uint8_t* FindFirstSpsHeader(const std::vector<uint8_t>& annex_b) {
    const uint8_t* found = nullptr;
    H264NaluParser::ForEachAnnexBNalu(
            annex_b.data(), annex_b.size(), [&](const uint8_t* nalu, size_t nalu_len) {
                if (found != nullptr) {
                    return;
                }
                const size_t sc = (nalu_len >= 4U && nalu[2] == 0 && nalu[3] == 1) ? 4U : 3U;
                if (nalu_len >= sc + 4U && (nalu[sc] & 0x1FU) == 7U) {
                    found = nalu + sc;
                }
            });
    return found;
}

// Verifies direct EncodeH264PcmFrame across Baseline (66), Main (77), and High
// (100) profiles, non-multiple-of-16 cropping (100x68), sharp step edges across
// macroblock boundaries (proving disable_deblocking_filter_idc == 1), and
// synchronous multi-frame IDR + non-IDR I-slice decoding.
TEST(MediaEncoderFixesTest, H264Pcm8BitProfilesCroppingAndLosslessRoundTrip) {
    constexpr uint32_t kWidth = 100;
    constexpr uint32_t kHeight = 68;
    const size_t y_bytes = static_cast<size_t>(kWidth) * kHeight;
    const size_t uv_bytes = static_cast<size_t>(kWidth / 2U) * (kHeight / 2U);
    std::vector<uint8_t> src_i420(y_bytes + 2U * uv_bytes);

    // Populate sharp high-contrast steps right across 16x16 macroblock edges
    // plus zero-run sequences that exercise 0x000003 RBSP emulation prevention.
    for (uint32_t y = 0; y < kHeight; ++y) {
        for (uint32_t x = 0; x < kWidth; ++x) {
            uint8_t val = ((x / 16U + y / 16U) & 1U) != 0U ? 240U : 16U;
            if (y == 0U && x < 12U) {
                val = static_cast<uint8_t>(x % 4U == 3U ? (x / 4U)
                                                        : 0U);  // 00 00 00, 00 00 01, 00 00 02
            }
            src_i420[static_cast<size_t>(y) * kWidth + x] = val;
        }
    }
    uint8_t* src_u = src_i420.data() + y_bytes;
    uint8_t* src_v = src_u + uv_bytes;
    for (uint32_t y = 0; y < kHeight / 2U; ++y) {
        for (uint32_t x = 0; x < kWidth / 2U; ++x) {
            src_u[static_cast<size_t>(y) * (kWidth / 2U) + x] =
                    static_cast<uint8_t>((x * 7U + y * 13U) & 0xFFU);
            src_v[static_cast<size_t>(y) * (kWidth / 2U) + x] =
                    static_cast<uint8_t>((255U - ((x * 11U + y * 5U) & 0xFFU)));
        }
    }

    for (const uint32_t profile_idc : {66U, 77U, 100U}) {
        SCOPED_TRACE(absl::StrCat("profile_idc=", profile_idc));
        UniqueAvCodecContext dec = OpenFfmpegH264Decoder();
        ASSERT_NE(dec, nullptr);

        H264PcmFrameParams params{
            .width = kWidth,
            .height = kHeight,
            .coded_width = kWidth,
            .coded_height = kHeight,
            .profile_idc = profile_idc,
            .level_idc = 0,
            .bit_depth = 8,
            .is_idr = true,
            .include_headers = true,
            .frame_num = 0,
            .idr_pic_id = 0,
        };
        const std::vector<uint8_t> idr_pkt = EncodeH264PcmFrame(src_i420.data(), params);
        ASSERT_FALSE(idr_pkt.empty());
        const uint8_t* sps = FindFirstSpsHeader(idr_pkt);
        ASSERT_NE(sps, nullptr);
        EXPECT_EQ(sps[1], profile_idc);

        UniqueAvFrame f0 = DecodeH264PacketSync(dec.get(), idr_pkt);
        ASSERT_NE(f0, nullptr) << "Frame 0 must decode synchronously without reorder delay";
        EXPECT_EQ(f0->width, static_cast<int>(kWidth));
        EXPECT_EQ(f0->height, static_cast<int>(kHeight));
        EXPECT_EQ(ExtractI420FromAvFrame(f0.get()), src_i420);

        // Follow with two non-IDR I-slices (nal_unit_type = 1) and a second IDR.
        for (uint32_t step = 1; step <= 3U; ++step) {
            src_i420[0] = static_cast<uint8_t>(step * 33U);
            params.is_idr = (step == 3U);
            params.include_headers = params.is_idr;
            params.frame_num = params.is_idr ? 0U : step;
            params.idr_pic_id = params.is_idr ? 1U : 0U;
            const std::vector<uint8_t> pkt = EncodeH264PcmFrame(src_i420.data(), params);
            ASSERT_FALSE(pkt.empty());
            UniqueAvFrame fn = DecodeH264PacketSync(dec.get(), pkt);
            ASSERT_NE(fn, nullptr) << "step=" << step;
            EXPECT_EQ(ExtractI420FromAvFrame(fn.get()), src_i420);
        }
    }
}

// Verifies 10-bit High 10 Profile (profile_idc = 110) lossless round-trip.
TEST(MediaEncoderFixesTest, H264Pcm10BitHigh10LosslessRoundTrip) {
    constexpr uint32_t kWidth = 100;
    constexpr uint32_t kHeight = 68;
    const size_t y_elems = static_cast<size_t>(kWidth) * kHeight;
    const uint32_t uv_w = kWidth / 2U;
    const uint32_t uv_h = kHeight / 2U;
    const size_t uv_elems = static_cast<size_t>(uv_w) * uv_h;
    std::vector<uint16_t> src_10bit(y_elems + 2U * uv_elems);

    for (size_t i = 0; i < y_elems; ++i) {
        src_10bit[i] = static_cast<uint16_t>((i * 37U) & 0x3FFU);
    }
    for (size_t i = 0; i < uv_elems; ++i) {
        src_10bit[y_elems + i] = static_cast<uint16_t>((100U + i * 19U) & 0x3FFU);
        src_10bit[y_elems + uv_elems + i] = static_cast<uint16_t>((900U - (i * 11U)) & 0x3FFU);
    }

    const H264PcmFrameParams params{
        .width = kWidth,
        .height = kHeight,
        .coded_width = kWidth,
        .coded_height = kHeight,
        .profile_idc = 110,
        .level_idc = 40,
        .bit_depth = 10,
        .color_range = 1,      // FULL
        .color_primaries = 6,  // BT.2020
        .color_transfer = 6,   // ST2084 (PQ)
        .color_matrix = 5,     // BT.2020 NCL
    };
    const std::vector<uint8_t> pkt = EncodeH264PcmFrame10Bit(src_10bit.data(), params);
    ASSERT_FALSE(pkt.empty());

    const uint8_t* sps = FindFirstSpsHeader(pkt);
    ASSERT_NE(sps, nullptr);
    EXPECT_EQ(sps[1], 110U);
    EXPECT_EQ(sps[3], 40U);

    UniqueAvCodecContext dec = OpenFfmpegH264Decoder();
    ASSERT_NE(dec, nullptr);
    UniqueAvFrame frame = DecodeH264PacketSync(dec.get(), pkt);
    ASSERT_NE(frame, nullptr);
    ASSERT_EQ(frame->format, AV_PIX_FMT_YUV420P10LE);
    ASSERT_EQ(frame->width, static_cast<int>(kWidth));
    ASSERT_EQ(frame->height, static_cast<int>(kHeight));
    EXPECT_EQ(frame->color_range, AVCOL_RANGE_JPEG);
    EXPECT_EQ(frame->color_primaries, AVCOL_PRI_BT2020);
    EXPECT_EQ(frame->color_trc, AVCOL_TRC_SMPTE2084);
    EXPECT_EQ(frame->colorspace, AVCOL_SPC_BT2020_NCL);

    for (uint32_t y = 0; y < kHeight; ++y) {
        const auto* row = reinterpret_cast<const uint16_t*>(
                frame->data[0] + static_cast<ptrdiff_t>(y) * frame->linesize[0]);
        for (uint32_t x = 0; x < kWidth; ++x) {
            ASSERT_EQ(row[x], src_10bit[static_cast<size_t>(y) * kWidth + x])
                    << "Y mismatch at (" << x << "," << y << ")";
        }
    }
    const uint16_t* exp_u = src_10bit.data() + y_elems;
    const uint16_t* exp_v = exp_u + uv_elems;
    for (uint32_t y = 0; y < uv_h; ++y) {
        const auto* row_u = reinterpret_cast<const uint16_t*>(
                frame->data[1] + static_cast<ptrdiff_t>(y) * frame->linesize[1]);
        const auto* row_v = reinterpret_cast<const uint16_t*>(
                frame->data[2] + static_cast<ptrdiff_t>(y) * frame->linesize[2]);
        for (uint32_t x = 0; x < uv_w; ++x) {
            ASSERT_EQ(row_u[x], exp_u[static_cast<size_t>(y) * uv_w + x]);
            ASSERT_EQ(row_v[x], exp_v[static_cast<size_t>(y) * uv_w + x]);
        }
    }
}

// Verifies explicit level_idc signaling (including Level 1.2 = 12 and Level 1b
// = 9 across Baseline vs High profiles) and VUI BT.709 / BT.2020 full & limited
// color range metadata.
TEST(MediaEncoderFixesTest, H264PcmExplicitLevelsAndVuiColorMetadata) {
    constexpr uint32_t kW = 128;
    constexpr uint32_t kH = 96;
    const std::vector<uint8_t> i420(I420FrameSize(kW, kH), 128U);

    struct LevelCase {
        uint32_t profile_idc;
        uint32_t req_level;
        uint8_t expected_sps_level;
        bool expected_cs3;
    };
    constexpr LevelCase kLevelCases[] = {
        {66U, 12U, 12U, false},
        {66U, 9U, 11U, true},
        {77U, 9U, 11U, true},
        {100U, 9U, 9U, false},
    };
    for (const LevelCase& tc : kLevelCases) {
        SCOPED_TRACE(absl::StrCat("profile=", tc.profile_idc, " level=", tc.req_level));
        const H264PcmFrameParams params{
            .width = kW,
            .height = kH,
            .coded_width = kW,
            .coded_height = kH,
            .profile_idc = tc.profile_idc,
            .level_idc = tc.req_level,
        };
        const std::vector<uint8_t> pkt = EncodeH264PcmFrame(i420.data(), params);
        const uint8_t* sps = FindFirstSpsHeader(pkt);
        ASSERT_NE(sps, nullptr);
        EXPECT_EQ(sps[1], tc.profile_idc);
        EXPECT_EQ((sps[2] & 0x10U) != 0U, tc.expected_cs3);
        EXPECT_EQ(sps[3], tc.expected_sps_level);

        UniqueAvCodecContext dec = OpenFfmpegH264Decoder();
        ASSERT_NE(dec, nullptr);
        ASSERT_NE(DecodeH264PacketSync(dec.get(), pkt), nullptr);
    }

    struct ColorCase {
        uint32_t c2_range;
        uint32_t c2_primaries;
        uint32_t c2_transfer;
        uint32_t c2_matrix;
        AVColorRange exp_range;
        AVColorPrimaries exp_prim;
        AVColorTransferCharacteristic exp_trc;
        AVColorSpace exp_spc;
    };
    constexpr ColorCase kColorCases[] = {
        {1U, 1U, 3U, 1U, AVCOL_RANGE_JPEG, AVCOL_PRI_BT709, AVCOL_TRC_SMPTE170M, AVCOL_SPC_BT709},
        {2U, 1U, 3U, 1U, AVCOL_RANGE_MPEG, AVCOL_PRI_BT709, AVCOL_TRC_SMPTE170M, AVCOL_SPC_BT709},
        {1U, 6U, 7U, 5U, AVCOL_RANGE_JPEG, AVCOL_PRI_BT2020, AVCOL_TRC_ARIB_STD_B67,
         AVCOL_SPC_BT2020_NCL},
        {2U, 6U, 6U, 5U, AVCOL_RANGE_MPEG, AVCOL_PRI_BT2020, AVCOL_TRC_SMPTE2084,
         AVCOL_SPC_BT2020_NCL},
    };
    for (const ColorCase& cc : kColorCases) {
        const H264PcmFrameParams params{
            .width = kW,
            .height = kH,
            .coded_width = kW,
            .coded_height = kH,
            .profile_idc = 100,
            .level_idc = 31,
            .color_range = cc.c2_range,
            .color_primaries = cc.c2_primaries,
            .color_transfer = cc.c2_transfer,
            .color_matrix = cc.c2_matrix,
        };
        const std::vector<uint8_t> pkt = EncodeH264PcmFrame(i420.data(), params);
        UniqueAvCodecContext dec = OpenFfmpegH264Decoder();
        ASSERT_NE(dec, nullptr);
        UniqueAvFrame frame = DecodeH264PacketSync(dec.get(), pkt);
        ASSERT_NE(frame, nullptr);
        EXPECT_EQ(frame->color_range, cc.exp_range);
        EXPECT_EQ(frame->color_primaries, cc.exp_prim);
        EXPECT_EQ(frame->color_trc, cc.exp_trc);
        EXPECT_EQ(frame->colorspace, cc.exp_spc);
    }
}

// Verifies MediaVideoEncoder end-to-end with kH264Pcm forced:
// - Flush() before draining CSD re-emits CSD on the next frame ([P2-3])
// - Keyframe / non-keyframe GOP cadence and dynamic resolution reopen
// - 1920x1080 I_PCM snapshot Save() + Load() with > 3 MiB queued packet ([P1-2])
// - Replacing an existing session key when at the session cap ([P2-7])
TEST(MediaEncoderFixesTest, MediaVideoEncoderH264PcmSnapshotLargePacketAndFlushCsd) {
    std::unique_ptr<MediaVideoEncoder> enc =
            MediaVideoEncoder::Create(MediaCodecOptions{.allow_hw_decode = false});
    enc->SetForceH264PcmForTesting(true);

    // 8 MiB slot buffer so 1920x1080 raw input (~3.11 MiB) and I_PCM output fit.
    constexpr size_t kLargeSlotSize = 8ULL * 1024ULL * 1024ULL;
    constexpr size_t kLargeOutOffset = 4ULL * 1024ULL * 1024ULL;
    std::vector<uint8_t> slot(kLargeSlotSize, 0);
    uint8_t* ret = slot.data() + kReturnOffset;

    auto init_h264 = [&](MediaVideoEncoder* target, uint64_t id, uint32_t w, uint32_t h,
                         uint32_t gop = 3) -> int32_t {
        std::memset(slot.data(), 0, kReturnOffset + 64U);
        WriteAt(slot.data(), 0, id);
        WriteAt(slot.data(), 8, uint64_t{w});
        WriteAt(slot.data(), 16, uint64_t{h});
        WriteAt(slot.data(), 24, uint64_t{4000000});
        WriteAt(slot.data(), 32, uint64_t{30});
        WriteAt(slot.data(), 40, uint64_t{gop});
        WriteAt(slot.data(), 48, uint64_t{0});
        WriteAt(slot.data(), 88, uint64_t{100});  // High profile
        WriteAt(slot.data(), 96, uint64_t{40});   // Level 4.0
        WriteAt(slot.data(), 104, uint64_t{8});
        target->HandlePing(MediaCodecType::H264Encoder, MediaOperation::InitContext, slot.data(),
                           slot.size());
        return ReadAt<int32_t>(ret, 0);
    };

    struct OutPkt {
        std::vector<uint8_t> data;
        uint32_t flags = 0;
        uint64_t pts_us = 0;
    };
    auto pop_all = [&](MediaVideoEncoder* target, uint64_t id) {
        std::vector<OutPkt> pkts;
        for (;;) {
            std::memset(slot.data(), 0, kReturnOffset + 64U);
            WriteAt(slot.data(), 0, id);
            WriteAt(slot.data(), 56, uint64_t{kLargeOutOffset});
            target->HandlePing(MediaCodecType::H264Encoder, MediaOperation::GetImage, slot.data(),
                               slot.size());
            if (ReadAt<int32_t>(ret, 0) != 0) {
                break;
            }
            const auto sz = ReadAt<uint32_t>(ret, 8);
            const auto flags = ReadAt<uint32_t>(ret, 16);
            const auto pts = ReadAt<uint64_t>(ret, 24);
            pkts.push_back(OutPkt{
                std::vector<uint8_t>(slot.data() + kLargeOutOffset,
                                     slot.data() + kLargeOutOffset + sz),
                flags,
                pts,
            });
        }
        return pkts;
    };

    // 1. [P2-3]: Encode Frame 0 (queuing CSD + IDR) then Flush() BEFORE popping!
    //    Next frame after Flush() MUST re-emit CSD.
    ASSERT_EQ(init_h264(enc.get(), 1, 64, 64, /*gop=*/3), 0);
    const size_t sz64 = I420FrameSize(64, 64);
    std::memset(slot.data() + kInputOffset, 0x5A, sz64);
    WriteAt(slot.data(), 0, uint64_t{1});
    WriteAt(slot.data(), 8, uint64_t{kInputOffset});
    WriteAt(slot.data(), 16, uint64_t{sz64});
    WriteAt(slot.data(), 24, uint64_t{1000});
    WriteAt(slot.data(), 32, uint64_t{0});
    enc->HandlePing(MediaCodecType::H264Encoder, MediaOperation::DecodeImage, slot.data(),
                    slot.size());
    ASSERT_EQ(ReadAt<int32_t>(ret, 0), 0);
    EXPECT_EQ(ReadAt<uint32_t>(ret, 8), 2U);  // CSD + Frame 0 queued

    // Flush without draining CSD!
    std::memset(slot.data(), 0, kReturnOffset + 64U);
    WriteAt(slot.data(), 0, uint64_t{1});
    enc->HandlePing(MediaCodecType::H264Encoder, MediaOperation::Flush, slot.data(), slot.size());
    ASSERT_EQ(ReadAt<int32_t>(ret, 0), 0);

    // Encode 4 frames with gop=3: Frame 0 must emit CSD + keyframe, Frames 1 & 2
    // non-keyframes, Frame 3 keyframe.
    for (uint32_t f = 0; f < 4U; ++f) {
        std::memset(slot.data() + kInputOffset, static_cast<int>(0x20U + f * 20U), sz64);
        std::memset(slot.data(), 0, kReturnOffset + 64U);
        WriteAt(slot.data(), 0, uint64_t{1});
        WriteAt(slot.data(), 8, uint64_t{kInputOffset});
        WriteAt(slot.data(), 16, uint64_t{sz64});
        WriteAt(slot.data(), 24, uint64_t{2000ULL + f * 1000ULL});
        WriteAt(slot.data(), 32, uint64_t{0});
        enc->HandlePing(MediaCodecType::H264Encoder, MediaOperation::DecodeImage, slot.data(),
                        slot.size());
        ASSERT_EQ(ReadAt<int32_t>(ret, 0), 0);
    }
    const std::vector<OutPkt> gop_pkts = pop_all(enc.get(), 1);
    ASSERT_EQ(gop_pkts.size(), 5U);
    EXPECT_EQ(gop_pkts[0].flags, MediaVideoEncoder::kFlagCodecConfig);
    EXPECT_EQ(gop_pkts[1].flags, MediaVideoEncoder::kFlagKeyFrame);
    EXPECT_EQ(gop_pkts[2].flags, 0U);
    EXPECT_EQ(gop_pkts[3].flags, 0U);
    EXPECT_EQ(gop_pkts[4].flags, MediaVideoEncoder::kFlagKeyFrame);

    // Dynamic resolution change (64x64 -> 100x68) on kH264Pcm re-emits CSD + IDR.
    const size_t sz100x68 = I420FrameSize(100, 68);
    std::memset(slot.data() + kInputOffset, 0x77, sz100x68);
    std::memset(slot.data(), 0, kReturnOffset + 64U);
    WriteAt(slot.data(), 0, uint64_t{1});
    WriteAt(slot.data(), 8, uint64_t{kInputOffset});
    WriteAt(slot.data(), 16, uint64_t{sz100x68});
    WriteAt(slot.data(), 24, uint64_t{9000});
    WriteAt(slot.data(), 32, uint64_t{0});
    WriteAt(slot.data(), 48, uint64_t{100});
    WriteAt(slot.data(), 56, uint64_t{68});
    enc->HandlePing(MediaCodecType::H264Encoder, MediaOperation::DecodeImage, slot.data(),
                    slot.size());
    ASSERT_EQ(ReadAt<int32_t>(ret, 0), 0);
    const std::vector<OutPkt> resized_pkts = pop_all(enc.get(), 1);
    ASSERT_EQ(resized_pkts.size(), 2U);
    EXPECT_EQ(resized_pkts[0].flags, MediaVideoEncoder::kFlagCodecConfig);
    EXPECT_EQ(resized_pkts[1].flags, MediaVideoEncoder::kFlagKeyFrame);

    // 10-bit H264Encoder (P010 input -> High 10 profile_idc = 110 I_PCM).
    std::memset(slot.data(), 0, kReturnOffset + 64U);
    WriteAt(slot.data(), 0, uint64_t{2});
    WriteAt(slot.data(), 8, uint64_t{64});
    WriteAt(slot.data(), 16, uint64_t{64});
    WriteAt(slot.data(), 24, uint64_t{2000000});
    WriteAt(slot.data(), 32, uint64_t{30});
    WriteAt(slot.data(), 40, uint64_t{30});
    WriteAt(slot.data(), 88, uint64_t{110});
    WriteAt(slot.data(), 104, uint64_t{10});
    enc->HandlePing(MediaCodecType::H264Encoder, MediaOperation::InitContext, slot.data(),
                    slot.size());
    ASSERT_EQ(ReadAt<int32_t>(ret, 0), 0);
    const size_t p010_bytes = size_t{64} * 64U * 3U;
    std::memset(slot.data() + kInputOffset, 0x80, p010_bytes);
    std::memset(slot.data(), 0, kReturnOffset + 64U);
    WriteAt(slot.data(), 0, uint64_t{2});
    WriteAt(slot.data(), 8, uint64_t{kInputOffset});
    WriteAt(slot.data(), 16, static_cast<uint64_t>(p010_bytes));
    WriteAt(slot.data(), 24, uint64_t{5000});
    WriteAt(slot.data(), 32,
            uint64_t{MediaVideoEncoder::kInputFormatP010 << MediaVideoEncoder::kInputFormatShift});
    enc->HandlePing(MediaCodecType::H264Encoder, MediaOperation::DecodeImage, slot.data(),
                    slot.size());
    ASSERT_EQ(ReadAt<int32_t>(ret, 0), 0);
    const std::vector<OutPkt> p10_pkts = pop_all(enc.get(), 2);
    ASSERT_EQ(p10_pkts.size(), 2U);
    const uint8_t* sps10 = FindFirstSpsHeader(p10_pkts[0].data);
    ASSERT_NE(sps10, nullptr);
    EXPECT_EQ(sps10[1], 110U);

    // 2. [P1-2]: 1920x1080 H.264 I_PCM (> 3.1 MiB packet) snapshot Save() + Load()!
    constexpr uint32_t kHdW = 1920;
    constexpr uint32_t kHdH = 1080;
    const size_t hd_bytes = I420FrameSize(kHdW, kHdH);
    ASSERT_EQ(init_h264(enc.get(), 7, kHdW, kHdH, /*gop=*/30), 0);
    std::vector<uint8_t> hd_i420(hd_bytes);
    for (size_t i = 0; i < hd_bytes; ++i) {
        hd_i420[i] = static_cast<uint8_t>((i * 29U + 17U) & 0xFFU);
    }
    std::memcpy(slot.data() + kInputOffset, hd_i420.data(), hd_bytes);
    std::memset(slot.data(), 0, kReturnOffset + 64U);
    WriteAt(slot.data(), 0, uint64_t{7});
    WriteAt(slot.data(), 8, uint64_t{kInputOffset});
    WriteAt(slot.data(), 16, static_cast<uint64_t>(hd_bytes));
    WriteAt(slot.data(), 24, uint64_t{999000});
    WriteAt(slot.data(), 32, uint64_t{0});
    enc->HandlePing(MediaCodecType::H264Encoder, MediaOperation::DecodeImage, slot.data(),
                    slot.size());
    ASSERT_EQ(ReadAt<int32_t>(ret, 0), 0);
    ASSERT_EQ(ReadAt<uint32_t>(ret, 8), 2U);  // CSD + >3.1 MiB 1080p IDR queued

    archive::DequeArchive snap;
    enc->Save(snap);

    std::unique_ptr<MediaVideoEncoder> restored =
            MediaVideoEncoder::Create(MediaCodecOptions{.allow_hw_decode = false});
    restored->SetForceH264PcmForTesting(true);
    ASSERT_THAT(restored->Load(snap), IsOk());

    const std::vector<OutPkt> hd_pkts = pop_all(restored.get(), 7);
    ASSERT_EQ(hd_pkts.size(), 2U);
    EXPECT_EQ(hd_pkts[0].flags, MediaVideoEncoder::kFlagCodecConfig);
    EXPECT_EQ(hd_pkts[1].flags, MediaVideoEncoder::kFlagKeyFrame);
    EXPECT_GT(hd_pkts[1].data.size(), 3ULL * 1024ULL * 1024ULL);
    EXPECT_EQ(hd_pkts[1].pts_us, 999000ULL);

    UniqueAvCodecContext dec = OpenFfmpegH264Decoder();
    ASSERT_NE(dec, nullptr);
    UniqueAvFrame hd_frame = DecodeH264PacketSync(dec.get(), hd_pkts[1].data);
    ASSERT_NE(hd_frame, nullptr);
    EXPECT_EQ(hd_frame->width, static_cast<int>(kHdW));
    EXPECT_EQ(hd_frame->height, static_cast<int>(kHdH));
    EXPECT_EQ(ExtractI420FromAvFrame(hd_frame.get()), hd_i420);

    // Oversized (> 32 MiB) packet size in snapshot must be rejected cleanly.
    archive::DequeArchive oversize_snap;
    oversize_snap << uint32_t{1} << uint64_t{1}
                  << static_cast<uint32_t>(MediaCodecType::H264Encoder) << uint32_t{64}
                  << uint32_t{64} << uint32_t{500000} << uint32_t{30} << uint32_t{30} << uint32_t{0}
                  << uint32_t{0} << uint32_t{0} << uint32_t{0} << uint32_t{0} << uint32_t{66}
                  << uint32_t{0} << uint32_t{8} << uint64_t{1} << uint8_t{1} << uint32_t{1}
                  << uint64_t{1000} << uint32_t{1} << (33ULL * 1024ULL * 1024ULL);
    std::unique_ptr<MediaVideoEncoder> bad_enc = MediaVideoEncoder::Create();
    EXPECT_FALSE(bad_enc->Load(oversize_snap).ok());

    // 3. [P2-7]: Replacing an existing session key when at the 256-session cap succeeds.
    std::unique_ptr<MediaVideoEncoder> cap_enc =
            MediaVideoEncoder::Create(MediaCodecOptions{.allow_hw_decode = false});
    cap_enc->SetForceH264PcmForTesting(true);
    for (uint64_t i = 0; i < 256U; ++i) {
        ASSERT_EQ(init_h264(cap_enc.get(), i, 32, 32), 0);
    }
    EXPECT_EQ(init_h264(cap_enc.get(), 256U, 32, 32), -1);
    EXPECT_EQ(init_h264(cap_enc.get(), 0U, 64, 64), 0)
            << "Replacing existing key at session cap must succeed";
}

// Verifies AV1 VAAPI decimal guest level -> seq_level_idx mapping ([P1-3]).
// libx264 at 1280x720 (where the encoder used to switch to several threads, and
// with them to several slices per frame): every access unit must hold a single
// slice and decode back close to its input.
TEST(MediaEncoderFixesTest, MediaVideoEncoderH264At720pIsSingleSliceAndDecodesBack) {
    if (avcodec_find_encoder_by_name("libx264") == nullptr) {
        GTEST_SKIP() << "libx264 is not built in";
    }
    std::unique_ptr<MediaVideoEncoder> enc =
            MediaVideoEncoder::Create(MediaCodecOptions{.allow_hw_decode = false});
    constexpr uint32_t kW = 1280;
    constexpr uint32_t kH = 720;
    constexpr size_t kSlotSize = 8ULL * 1024ULL * 1024ULL;
    constexpr size_t kOutOffset = 4ULL * 1024ULL * 1024ULL;
    std::vector<uint8_t> slot(kSlotSize, 0);
    uint8_t* ret = slot.data() + kReturnOffset;

    WriteAt(slot.data(), 0, uint64_t{1});
    WriteAt(slot.data(), 8, uint64_t{kW});
    WriteAt(slot.data(), 16, uint64_t{kH});
    WriteAt(slot.data(), 24, uint64_t{3000000});
    WriteAt(slot.data(), 32, uint64_t{30});
    WriteAt(slot.data(), 40, uint64_t{30});
    WriteAt(slot.data(), 104, uint64_t{8});
    enc->HandlePing(MediaCodecType::H264Encoder, MediaOperation::InitContext, slot.data(),
                    slot.size());
    ASSERT_EQ(ReadAt<int32_t>(ret, 0), 0);

    UniqueAvCodecContext dec = OpenFfmpegH264Decoder();
    ASSERT_NE(dec, nullptr);
    const size_t frame_size = I420FrameSize(kW, kH);
    const size_t luma_size = static_cast<size_t>(kW) * kH;
    int decoded_frames = 0;
    for (uint32_t f = 0; f < 4U; ++f) {
        // A diagonal gradient that moves with the frame index.
        std::vector<uint8_t> input(frame_size, 128);
        for (uint32_t y = 0; y < kH; ++y) {
            for (uint32_t x = 0; x < kW; ++x) {
                input[static_cast<size_t>(y) * kW + x] =
                        static_cast<uint8_t>(32U + ((x + 2U * y + 16U * f) / 8U) % 160U);
            }
        }
        std::memcpy(slot.data() + kInputOffset, input.data(), frame_size);
        std::memset(slot.data(), 0, kReturnOffset + 64U);
        WriteAt(slot.data(), 0, uint64_t{1});
        WriteAt(slot.data(), 8, uint64_t{kInputOffset});
        WriteAt(slot.data(), 16, uint64_t{frame_size});
        WriteAt(slot.data(), 24, uint64_t{1000ULL * (f + 1U)});
        enc->HandlePing(MediaCodecType::H264Encoder, MediaOperation::DecodeImage, slot.data(),
                        slot.size());
        ASSERT_EQ(ReadAt<int32_t>(ret, 0), 0);

        for (;;) {
            std::memset(slot.data(), 0, kReturnOffset + 64U);
            WriteAt(slot.data(), 0, uint64_t{1});
            WriteAt(slot.data(), 56, uint64_t{kOutOffset});
            enc->HandlePing(MediaCodecType::H264Encoder, MediaOperation::GetImage, slot.data(),
                            slot.size());
            if (ReadAt<int32_t>(ret, 0) != 0) {
                break;
            }
            const auto size = ReadAt<uint32_t>(ret, 8);
            const auto flags = ReadAt<uint32_t>(ret, 16);
            const std::vector<uint8_t> packet(slot.data() + kOutOffset,
                                              slot.data() + kOutOffset + size);
            if ((flags & MediaVideoEncoder::kFlagCodecConfig) != 0U) {
                // Parameter sets only: no frame comes out.
                (void)DecodeH264PacketSync(dec.get(), packet);
                continue;
            }
            int slices = 0;
            H264NaluParser::ForEachAnnexBNalu(
                    packet.data(), packet.size(), [&](const uint8_t* nalu, size_t nalu_len) {
                        const size_t sc =
                                (nalu_len >= 4U && nalu[2] == 0 && nalu[3] == 1) ? 4U : 3U;
                        const uint8_t type = nalu_len > sc ? (nalu[sc] & 0x1FU) : 0U;
                        if (type == 1U || type == 5U) {
                            ++slices;
                        }
                    });
            EXPECT_EQ(slices, 1) << "frame " << f;
            UniqueAvFrame frame = DecodeH264PacketSync(dec.get(), packet);
            ASSERT_NE(frame, nullptr) << "frame " << f;
            ASSERT_EQ(frame->width, static_cast<int>(kW));
            ASSERT_EQ(frame->height, static_cast<int>(kH));
            const std::vector<uint8_t> output = ExtractI420FromAvFrame(frame.get());
            double sum_sq = 0.0;
            for (size_t i = 0; i < luma_size; ++i) {
                const double d = static_cast<double>(output[i]) - static_cast<double>(input[i]);
                sum_sq += d * d;
            }
            const double mse = sum_sq / static_cast<double>(luma_size);
            const double psnr = mse == 0.0 ? 99.0 : 10.0 * std::log10(255.0 * 255.0 / mse);
            EXPECT_GT(psnr, 30.0) << "frame " << f;
            ++decoded_frames;
        }
    }
    EXPECT_EQ(decoded_frames, 4);
}

TEST(MediaEncoderFixesTest, Av1SeqLevelIdxFromGuestLevelMapping) {
    EXPECT_EQ(MediaVideoEncoder::Av1SeqLevelIdxFromGuestLevel(20U), 0);
    EXPECT_EQ(MediaVideoEncoder::Av1SeqLevelIdxFromGuestLevel(21U), 1);
    EXPECT_EQ(MediaVideoEncoder::Av1SeqLevelIdxFromGuestLevel(30U), 4);
    EXPECT_EQ(MediaVideoEncoder::Av1SeqLevelIdxFromGuestLevel(31U), 5);
    EXPECT_EQ(MediaVideoEncoder::Av1SeqLevelIdxFromGuestLevel(40U), 8);
    EXPECT_EQ(MediaVideoEncoder::Av1SeqLevelIdxFromGuestLevel(41U), 9);
    EXPECT_EQ(MediaVideoEncoder::Av1SeqLevelIdxFromGuestLevel(50U), 12);
    EXPECT_EQ(MediaVideoEncoder::Av1SeqLevelIdxFromGuestLevel(51U), 13);
    EXPECT_EQ(MediaVideoEncoder::Av1SeqLevelIdxFromGuestLevel(52U), 14);
    EXPECT_EQ(MediaVideoEncoder::Av1SeqLevelIdxFromGuestLevel(53U), 15);
    EXPECT_EQ(MediaVideoEncoder::Av1SeqLevelIdxFromGuestLevel(60U), 16);
    EXPECT_EQ(MediaVideoEncoder::Av1SeqLevelIdxFromGuestLevel(63U), 19);
    EXPECT_EQ(MediaVideoEncoder::Av1SeqLevelIdxFromGuestLevel(70U), 20);
    EXPECT_EQ(MediaVideoEncoder::Av1SeqLevelIdxFromGuestLevel(73U), 23);

    for (const uint32_t invalid : {0U, 10U, 19U, 24U, 29U, 34U, 54U, 74U, 80U, 999U}) {
        EXPECT_EQ(MediaVideoEncoder::Av1SeqLevelIdxFromGuestLevel(invalid), -1)
                << "guest_level=" << invalid;
    }
}

}  // namespace
}  // namespace goldfish::media
