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

#if !defined(_WIN32)
#include <fcntl.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "absl/status/status.h"
#include "absl/status/status_matchers.h"
#include "absl/strings/str_cat.h"

#include "android/base/bazel_info.h"
#include "goldfish/archive/deque_archive.h"
#include "goldfish/media/GoldfishMediaDefs.h"
#include "goldfish/media/H264NaluParser.h"
#include "goldfish/media/HevcNaluParser.h"
#include "goldfish/media/MediaH264Decoder.h"
#include "goldfish/media/MediaHevcDecoder.h"
#include "goldfish/media/MediaHwDevice.h"
#include "goldfish/media/MediaSnapshotHelper.h"
#include "goldfish/media/MediaSnapshotState.h"
#include "goldfish/media/MediaVideoEncoder.h"
#include "goldfish/media/MediaVpxDecoder.h"
#include "goldfish/media/VpxFrameParser.h"
#include "goldfish/media/frame_convert.h"
#include "goldfish/media/media_codec_core.h"
#include "goldfish/media/media_codec_options.h"
#include "goldfish/media/media_frame_sink.h"
#include "goldfish/media/media_test_helpers.h"

extern "C" {
#include <libavutil/buffer.h>
#include <libavutil/frame.h>
#include <libavutil/hwcontext.h>
#include <libavutil/pixfmt.h>
}

namespace goldfish::media {
namespace {

using ::absl_testing::IsOk;
using ::testing::Contains;
using ::testing::SizeIs;

// Verify 32-bit width/height widening before +1 in I42016ChromaPlaneSize ([P3-4]).
static_assert(I42016ChromaPlaneSize(std::numeric_limits<uint32_t>::max(), 2U) ==
              ((static_cast<size_t>(std::numeric_limits<uint32_t>::max()) + 1U) / 2U) *
                      sizeof(uint16_t));

constexpr uint32_t kSmallW = 64;
constexpr uint32_t kSmallH = 64;
constexpr size_t kClipNumFrames = 4;
constexpr uint32_t kGuestVersion200 = 200;
constexpr size_t kReturnOff = 256;
constexpr size_t kInputOff = 4096;
constexpr size_t kOutputOff = size_t{4096} + size_t{512} * 1024U;
constexpr int32_t kGuestCpuOutput = -1;
constexpr int32_t kHostColorBuffer = 11;

uint64_t HashBytes(const uint8_t* data, size_t size) {
    uint64_t hash = 0xcbf29ce484222325ULL;
    for (size_t i = 0; i < size; ++i) {
        hash ^= data[i];
        hash *= 0x100000001b3ULL;
    }
    return hash;
}

template <typename T>
void WriteAt(uint8_t* base, size_t off, T val) {
    std::memcpy(base + off, &val, sizeof(val));
}

template <typename T>
T ReadAt(const uint8_t* base, size_t off) {
    T val{};
    std::memcpy(&val, base + off, sizeof(T));
    return val;
}

uint64_t MakePingMeta(MediaCodecType type, uint32_t slot_idx, MediaOperation op) {
    return (static_cast<uint64_t>(type) << 56U) | (static_cast<uint64_t>(slot_idx) << 8U) |
           static_cast<uint64_t>(op);
}

std::vector<uint8_t> LoadTestDataFile(const std::string& name) {
    return goldfish::media::testing::LoadTestDataFile(name);
}

std::vector<std::vector<uint8_t>> SplitAnnexBNalus(const std::vector<uint8_t>& stream) {
    return goldfish::media::testing::SplitAnnexBNalus(stream);
}

std::vector<std::vector<uint8_t>> SplitIvfPackets(const std::vector<uint8_t>& file) {
    return goldfish::media::testing::SplitIvfPackets(file);
}

struct TestClip {
    const char* name;
    MediaCodecType codec;
    std::vector<std::vector<uint8_t>> packets;
    uint32_t width = kSmallW;
    uint32_t height = kSmallH;
};

TestClip LoadTestClip(const char* name, MediaCodecType codec, uint32_t width = kSmallW,
                      uint32_t height = kSmallH) {
    const std::vector<uint8_t> raw = LoadTestDataFile(name);
    const bool is_ivf = codec == MediaCodecType::VP8Codec || codec == MediaCodecType::VP9Codec ||
                        codec == MediaCodecType::Av1Codec;
    return TestClip{name, codec, is_ivf ? SplitIvfPackets(raw) : SplitAnnexBNalus(raw), width,
                    height};
}

struct CapturedUpload {
    uint32_t handle = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint64_t checksum = 0;
    MediaColorMetadata meta;
};

class RecordingSink : public MediaFrameSink {
  public:
    absl::Status UploadI420(uint32_t handle, uint32_t width, uint32_t height, const uint8_t* i420,
                            size_t size, const MediaColorMetadata& meta) override {
        EXPECT_EQ(size, I420FrameSize(width, height));
        uploads.push_back(CapturedUpload{handle, width, height, HashBytes(i420, size), meta});
        return absl::OkStatus();
    }

    std::vector<CapturedUpload> uploads;
};

struct OutFrame {
    uint32_t width = 0;
    uint32_t height = 0;
    uint64_t pts = 0;
    uint64_t checksum = 0;
    uint32_t vpx_fmt = 0;
    std::vector<uint8_t> bytes;
};

class TestDecoderClient {
  public:
    TestDecoderClient(MediaCodecCore* core, MediaCodecType codec, uint32_t width = kSmallW,
                      uint32_t height = kSmallH, uint8_t h26x_pix_fmt = 0,
                      uint64_t vpx_session_id = 0x5a5a0001ULL,
                      size_t region_size = MediaCodecCore::kRegionSize,
                      size_t output_offset = kOutputOff)
            : core_(core)
            , codec_(codec)
            , width_(width)
            , height_(height)
            , h26x_pix_fmt_(h26x_pix_fmt)
            , id_(vpx_session_id)
            , output_offset_(output_offset)
            , region_(region_size, 0) {}

    bool IsVpx() const {
        return codec_ == MediaCodecType::VP8Codec || codec_ == MediaCodecType::VP9Codec ||
               codec_ == MediaCodecType::Av1Codec;
    }

    void SetCore(MediaCodecCore* core) { core_ = core; }
    uint64_t Id() const { return id_; }

    void InitContext() {
        ClearSlotHeader();
        if (IsVpx()) {
            WriteAt(Slot(), 0, id_);
            WriteAt(Slot(), 8, kGuestVersion200);
            Ping(MediaOperation::InitContext);
        } else {
            WriteAt(Slot(), 0, kGuestVersion200);
            WriteAt(Slot(), 8, width_);
            WriteAt(Slot(), 16, height_);
            WriteAt(Slot(), 24, width_);
            WriteAt(Slot(), 32, height_);
            WriteAt(Slot(), 40, h26x_pix_fmt_);
            Ping(MediaOperation::InitContext);
            id_ = ReadAt<uint64_t>(Ret(), 0);
            ASSERT_NE(id_, 0U);
        }
    }

    void DecodePacket(const std::vector<uint8_t>& pkt, uint64_t pts) {
        ASSERT_LE(kInputOff + pkt.size(), output_offset_);
        std::memcpy(Slot() + kInputOff, pkt.data(), pkt.size());
        ClearSlotHeader();
        WriteAt(Slot(), 0, id_);
        WriteAt(Slot(), 8, static_cast<uint64_t>(kInputOff));
        WriteAt(Slot(), 16, static_cast<uint64_t>(pkt.size()));
        WriteAt(Slot(), 24, pts);
        Ping(MediaOperation::DecodeImage);
        if (!IsVpx()) {
            EXPECT_EQ(ReadAt<uint64_t>(Ret(), 0), pkt.size());
            EXPECT_EQ(ReadAt<int32_t>(Ret(), 8), 0);
        }
    }

    bool GetImage(int32_t color_buffer, OutFrame* out, uint64_t vpx_bpp = 1) {
        ClearSlotHeader();
        WriteAt(Slot(), 0, id_);
        size_t expected_bytes = 0;
        if (IsVpx()) {
            WriteAt(Slot(), 8, static_cast<uint64_t>(width_));
            WriteAt(Slot(), 16, static_cast<uint64_t>(height_));
            WriteAt(Slot(), 24, static_cast<uint64_t>(width_));
            WriteAt(Slot(), 32, static_cast<uint64_t>(height_));
            WriteAt(Slot(), 40, vpx_bpp);
            WriteAt(Slot(), 48, color_buffer);
            WriteAt(Slot(), 56, static_cast<uint64_t>(output_offset_));
            Ping(MediaOperation::GetImage);
            if (ReadAt<int32_t>(Ret(), 0) != 0) {
                return false;
            }
            out->vpx_fmt = ReadAt<uint32_t>(Ret(), 8);
            out->width = ReadAt<uint32_t>(Ret(), 16);
            out->height = ReadAt<uint32_t>(Ret(), 24);
            out->pts = ReadAt<uint64_t>(Ret(), 32);
            expected_bytes = out->vpx_fmt == kVpxImgFmtI42016
                                     ? I42016FrameSize(out->width, out->height)
                                     : I420FrameSize(out->width, out->height);
        } else {
            WriteAt(Slot(), 8, static_cast<uint64_t>(output_offset_));
            WriteAt(Slot(), 16, color_buffer);
            Ping(MediaOperation::GetImage);
            const int32_t err = ReadAt<int32_t>(Ret(), 0);
            if (err < 0) {
                return false;
            }
            out->width = ReadAt<uint32_t>(Ret(), 8);
            out->height = ReadAt<uint32_t>(Ret(), 16);
            out->pts = ReadAt<uint64_t>(Ret(), 24);
            expected_bytes = static_cast<size_t>(err);
        }
        if (color_buffer < 0) {
            EXPECT_LE(output_offset_ + expected_bytes, region_.size());
            out->bytes.assign(Slot() + output_offset_, Slot() + output_offset_ + expected_bytes);
            out->checksum = HashBytes(out->bytes.data(), out->bytes.size());
        } else {
            out->bytes.clear();
            out->checksum = 0;
        }
        return true;
    }

    std::vector<OutFrame> DrainAll(int32_t color_buffer = kGuestCpuOutput, uint64_t vpx_bpp = 1) {
        std::vector<OutFrame> frames;
        OutFrame f;
        while (GetImage(color_buffer, &f, vpx_bpp)) {
            frames.push_back(std::move(f));
            f = OutFrame{};
        }
        return frames;
    }

    void Flush() {
        ClearSlotHeader();
        WriteAt(Slot(), 0, id_);
        Ping(MediaOperation::Flush);
    }

    void SendMetadata(uint64_t primaries, uint64_t range, uint64_t transfer) {
        ClearSlotHeader();
        WriteAt(Slot(), 0, id_);
        WriteAt(Slot(), 8, uint64_t{1});
        WriteAt(Slot(), 16, primaries);
        WriteAt(Slot(), 24, range);
        WriteAt(Slot(), 32, transfer);
        Ping(MediaOperation::SendMetadata);
    }

    void DestroyContext() {
        ClearSlotHeader();
        WriteAt(Slot(), 0, id_);
        Ping(MediaOperation::DestroyContext);
    }

  private:
    uint8_t* Slot() { return region_.data(); }
    const uint8_t* Ret() const { return region_.data() + kReturnOff; }
    void ClearSlotHeader() { std::memset(Slot(), 0, kInputOff); }

    void Ping(MediaOperation op) {
        core_->HandlePing(MakePingMeta(codec_, 0, op), region_.data(), region_.size());
    }

    MediaCodecCore* core_;
    MediaCodecType codec_;
    uint32_t width_;
    uint32_t height_;
    uint8_t h26x_pix_fmt_;
    uint64_t id_;
    size_t output_offset_;
    std::vector<uint8_t> region_;
};

std::vector<OutFrame> DecodeReferenceClip(const TestClip& clip,
                                          const std::vector<uint64_t>& custom_pts = {}) {
    MediaCodecCore core(nullptr, MediaCodecOptions{.allow_hw_decode = false});
    TestDecoderClient client(&core, clip.codec, clip.width, clip.height);
    client.InitContext();
    std::vector<OutFrame> out;
    for (size_t i = 0; i < clip.packets.size(); ++i) {
        const uint64_t pts = i < custom_pts.size() ? custom_pts[i] : 1000ULL * (i + 1U);
        client.DecodePacket(clip.packets[i], pts);
        for (OutFrame& f : client.DrainAll()) {
            out.push_back(std::move(f));
        }
    }
    client.Flush();
    for (OutFrame& f : client.DrainAll()) {
        out.push_back(std::move(f));
    }
    client.DestroyContext();
    return out;
}

void ExpectMatchingFrames(const std::vector<OutFrame>& actual,
                          const std::vector<OutFrame>& expected) {
    ASSERT_EQ(actual.size(), expected.size());
    for (size_t i = 0; i < expected.size(); ++i) {
        EXPECT_EQ(actual[i].width, expected[i].width) << "frame " << i;
        EXPECT_EQ(actual[i].height, expected[i].height) << "frame " << i;
        EXPECT_EQ(actual[i].pts, expected[i].pts) << "frame " << i;
        EXPECT_EQ(actual[i].checksum, expected[i].checksum) << "frame " << i;
    }
}

// ---------------------------------------------------------------------------
// 1. [P1-2] + [P3-4]: 1080p (> 1 MiB) snapshot Save/Load round-trip & frame cap
// ---------------------------------------------------------------------------
TEST(MediaDecoderFixesTest, SnapshotRoundTrip1080pFrameAndLargePacketExceeding1MiB) {
    constexpr uint32_t kHdWidth = 1920;
    constexpr uint32_t kHdHeight = 1080;
    const size_t hd_frame_bytes = I420FrameSize(kHdWidth, kHdHeight);
    ASSERT_EQ(hd_frame_bytes, 3110400ULL);  // 2.97 MiB (~3.11 MB) > 1 MiB kMaxArchiveElements
    ASSERT_GT(hd_frame_bytes, 2ULL * 1024ULL * 1024ULL);

    // Encode a 1920x1080 H.264 frame through MediaCodecCore.
    const size_t region_bytes = 12ULL * 1024ULL * 1024ULL;
    const size_t hd_output_off = 5ULL * 1024ULL * 1024ULL;
    std::vector<uint8_t> src_i420(hd_frame_bytes);
    for (size_t i = 0; i < hd_frame_bytes; ++i) {
        src_i420[i] = static_cast<uint8_t>((i * 13ULL + 41ULL) & 0xFFU);
    }

    std::vector<std::vector<uint8_t>> encoded_packets;
    {
        MediaCodecCore enc_core(nullptr, MediaCodecOptions{.allow_hw_decode = false});
        std::vector<uint8_t> region(region_bytes, 0);
        uint8_t* slot = region.data();
        uint8_t* ret = slot + kReturnOff;

        WriteAt(slot, 0, uint64_t{701});
        WriteAt(slot, 8, static_cast<uint64_t>(kHdWidth));
        WriteAt(slot, 16, static_cast<uint64_t>(kHdHeight));
        WriteAt(slot, 24, uint64_t{4000000});
        WriteAt(slot, 32, uint64_t{30});
        WriteAt(slot, 40, uint64_t{30});
        WriteAt(slot, 48, uint64_t{0});
        enc_core.HandlePing(
                MakePingMeta(MediaCodecType::H264Encoder, 0, MediaOperation::InitContext),
                region.data(), region.size());
        ASSERT_EQ(ReadAt<int32_t>(ret, 0), 0);

        std::memcpy(slot + kInputOff, src_i420.data(), src_i420.size());
        std::memset(slot, 0, kReturnOff + 64);
        WriteAt(slot, 0, uint64_t{701});
        WriteAt(slot, 8, static_cast<uint64_t>(kInputOff));
        WriteAt(slot, 16, static_cast<uint64_t>(src_i420.size()));
        WriteAt(slot, 24, uint64_t{77777});
        WriteAt(slot, 32,
                static_cast<uint64_t>(MediaVideoEncoder::kFlagKeyFrame |
                                      MediaVideoEncoder::kFlagEndOfStream));
        enc_core.HandlePing(
                MakePingMeta(MediaCodecType::H264Encoder, 0, MediaOperation::DecodeImage),
                region.data(), region.size());
        ASSERT_EQ(ReadAt<int32_t>(ret, 0), 0);

        for (;;) {
            WriteAt(slot, 0, uint64_t{701});
            WriteAt(slot, 56, static_cast<uint64_t>(hd_output_off));
            enc_core.HandlePing(
                    MakePingMeta(MediaCodecType::H264Encoder, 0, MediaOperation::GetImage),
                    region.data(), region.size());
            if (ReadAt<int32_t>(ret, 0) != 0) {
                break;
            }
            const uint32_t sz = ReadAt<uint32_t>(ret, 8);
            ASSERT_GT(sz, 0U);
            encoded_packets.emplace_back(slot + hd_output_off, slot + hd_output_off + sz);
        }
    }
    ASSERT_FALSE(encoded_packets.empty());

    // Reference decode without snapshot.
    MediaCodecCore ref_core(nullptr, MediaCodecOptions{.allow_hw_decode = false});
    TestDecoderClient ref_client(&ref_core, MediaCodecType::H264Codec, kHdWidth, kHdHeight, 0, 1,
                                 region_bytes, hd_output_off);
    ref_client.InitContext();
    for (const std::vector<uint8_t>& pkt : encoded_packets) {
        ref_client.DecodePacket(pkt, 77777ULL);
    }
    ref_client.Flush();
    const std::vector<OutFrame> ref_frames = ref_client.DrainAll();
    ASSERT_THAT(ref_frames, SizeIs(1));
    ASSERT_EQ(ref_frames[0].bytes.size(), hd_frame_bytes);

    // Decode into live session WITHOUT draining so the 3.11 MiB 1080p frame sits
    // in saved_frames_ during Save() and Load().
    MediaCodecCore live_core(nullptr, MediaCodecOptions{.allow_hw_decode = false});
    TestDecoderClient client(&live_core, MediaCodecType::H264Codec, kHdWidth, kHdHeight, 0, 1,
                             region_bytes, hd_output_off);
    client.InitContext();
    for (const std::vector<uint8_t>& pkt : encoded_packets) {
        client.DecodePacket(pkt, 77777ULL);
    }
    client.Flush();

    archive::DequeArchive snap;
    live_core.Save(snap);

    MediaCodecCore restored_core(nullptr, MediaCodecOptions{.allow_hw_decode = false});
    ASSERT_THAT(restored_core.Load(snap), IsOk());
    client.SetCore(&restored_core);
    const std::vector<OutFrame> restored_frames = client.DrainAll();
    ExpectMatchingFrames(restored_frames, ref_frames);
    client.DestroyContext();

    // Verify > 1 MiB compressed packet & parameter sets round-trip in MediaSnapshotState,
    // and verify SaveDecodedFrame caps saved_frames_ at kMaxSavedFrames (1024).
    {
        MediaSnapshotState state;
        std::vector<uint8_t> big_packet(2ULL * 1024ULL * 1024ULL, 0xAB);
        ASSERT_TRUE(state.SavePacket(big_packet, 4242ULL));

        for (size_t i = 0; i < MediaSnapshotState::kMaxSavedFrames + 10U; ++i) {
            MediaSnapshotState::FrameInfo f;
            f.width = 4;
            f.height = 4;
            f.pts = i;
            f.data.assign(I420FrameSize(4, 4), static_cast<uint8_t>(i & 0xFFU));
            state.SaveDecodedFrame(std::move(f));
        }
        EXPECT_EQ(state.SavedFramesCount(), MediaSnapshotState::kMaxSavedFrames);
        ASSERT_NE(state.FrontFrame(), nullptr);
        EXPECT_EQ(state.FrontFrame()->pts, 10U);  // oldest 10 frames were dropped

        archive::DequeArchive state_snap;
        state.Save(state_snap);
        MediaSnapshotState loaded;
        ASSERT_THAT(loaded.Load(state_snap), IsOk());
        EXPECT_EQ(loaded.SavedPacketsCount(), 1U);
        EXPECT_EQ(loaded.SavedFramesCount(), MediaSnapshotState::kMaxSavedFrames);
        ASSERT_NE(loaded.FrontFrame(), nullptr);
        EXPECT_EQ(loaded.FrontFrame()->pts, 10U);
    }
}

// ---------------------------------------------------------------------------
// 2. [P2-1]: 10-bit HEVC / AV1 / VP9 snapshot Save + Load preserving data16
// ---------------------------------------------------------------------------
TEST(MediaDecoderFixesTest, TenBitSnapshotRoundTripPreservesI42016Data) {
    // 1. 10-bit HEVC with PixelFormat::YUV420P16 (3).
    {
        const TestClip hevc10 = LoadTestClip("test_64x64_4f_10bit.h265", MediaCodecType::HevcCodec);
        constexpr uint8_t kHevcPixFmtYuv420p16 =
                static_cast<uint8_t>(MediaHevcDecoder::PixelFormat::YUV420P16);

        MediaCodecCore ref_core(nullptr, MediaCodecOptions{.allow_hw_decode = false});
        TestDecoderClient ref_client(&ref_core, MediaCodecType::HevcCodec, kSmallW, kSmallH,
                                     kHevcPixFmtYuv420p16);
        ref_client.InitContext();
        for (size_t i = 0; i < hevc10.packets.size(); ++i) {
            ref_client.DecodePacket(hevc10.packets[i], 1000ULL * (i + 1U));
        }
        ref_client.Flush();
        const std::vector<OutFrame> ref_frames = ref_client.DrainAll();
        ASSERT_THAT(ref_frames, SizeIs(kClipNumFrames));
        for (const OutFrame& f : ref_frames) {
            ASSERT_EQ(f.bytes.size(), I42016FrameSize(kSmallW, kSmallH));
        }

        MediaCodecCore live_core(nullptr, MediaCodecOptions{.allow_hw_decode = false});
        TestDecoderClient client(&live_core, MediaCodecType::HevcCodec, kSmallW, kSmallH,
                                 kHevcPixFmtYuv420p16);
        client.InitContext();
        for (size_t i = 0; i < hevc10.packets.size(); ++i) {
            client.DecodePacket(hevc10.packets[i], 1000ULL * (i + 1U));
        }
        client.Flush();

        archive::DequeArchive snap;
        live_core.Save(snap);

        MediaCodecCore restored_core(nullptr, MediaCodecOptions{.allow_hw_decode = false});
        ASSERT_THAT(restored_core.Load(snap), IsOk());
        client.SetCore(&restored_core);
        const std::vector<OutFrame> restored_frames = client.DrainAll();
        ASSERT_THAT(restored_frames, SizeIs(kClipNumFrames));
        for (size_t i = 0; i < kClipNumFrames; ++i) {
            EXPECT_EQ(restored_frames[i].bytes.size(), I42016FrameSize(kSmallW, kSmallH));
            EXPECT_EQ(restored_frames[i].bytes, ref_frames[i].bytes) << "frame " << i;
        }
        client.DestroyContext();
    }

    // 2. 10-bit AV1 encoded via Av1Encoder, queued in decoder, Save() + Load(),
    //    then fetched with bpp=2 (kVpxImgFmtI42016).
    {
        MediaCodecCore enc_core(nullptr, MediaCodecOptions{.allow_hw_decode = false});
        std::vector<uint8_t> region(MediaCodecCore::kRegionSize, 0);
        uint8_t* slot = region.data();
        uint8_t* ret = slot + kReturnOff;

        WriteAt(slot, 0, uint64_t{801});
        WriteAt(slot, 8, static_cast<uint64_t>(kSmallW));
        WriteAt(slot, 16, static_cast<uint64_t>(kSmallH));
        WriteAt(slot, 24, uint64_t{1000000});
        WriteAt(slot, 32, uint64_t{30});
        WriteAt(slot, 40, uint64_t{30});
        WriteAt(slot, 48, uint64_t{0});
        WriteAt(slot, 104, uint64_t{10});  // 10-bit
        enc_core.HandlePing(
                MakePingMeta(MediaCodecType::Av1Encoder, 0, MediaOperation::InitContext),
                region.data(), region.size());
        ASSERT_EQ(ReadAt<int32_t>(ret, 0), 0);

        const size_t y_bytes = static_cast<size_t>(kSmallW) * kSmallH * 2U;
        const size_t uv_bytes = static_cast<size_t>(kSmallW) * (kSmallH / 2U) * 2U;
        std::vector<uint8_t> p010(y_bytes + uv_bytes, 0);
        for (size_t i = 0; i < static_cast<size_t>(kSmallW) * kSmallH; ++i) {
            const auto y10 = static_cast<uint16_t>(643U << 6U);
            std::memcpy(p010.data() + i * 2U, &y10, sizeof(y10));
        }
        for (size_t i = 0; i < static_cast<size_t>(kSmallW / 2U) * (kSmallH / 2U); ++i) {
            const auto u10 = static_cast<uint16_t>(385U << 6U);
            const auto v10 = static_cast<uint16_t>(701U << 6U);
            std::memcpy(p010.data() + y_bytes + i * 4U, &u10, sizeof(u10));
            std::memcpy(p010.data() + y_bytes + i * 4U + 2U, &v10, sizeof(v10));
        }

        std::memcpy(slot + kInputOff, p010.data(), p010.size());
        std::memset(slot, 0, kReturnOff + 64);
        WriteAt(slot, 0, uint64_t{801});
        WriteAt(slot, 8, static_cast<uint64_t>(kInputOff));
        WriteAt(slot, 16, static_cast<uint64_t>(p010.size()));
        WriteAt(slot, 24, uint64_t{9000});
        WriteAt(slot, 32,
                static_cast<uint64_t>(MediaVideoEncoder::kFlagKeyFrame |
                                      MediaVideoEncoder::kFlagEndOfStream |
                                      (MediaVideoEncoder::kInputFormatP010
                                       << MediaVideoEncoder::kInputFormatShift)));
        enc_core.HandlePing(
                MakePingMeta(MediaCodecType::Av1Encoder, 0, MediaOperation::DecodeImage),
                region.data(), region.size());
        ASSERT_EQ(ReadAt<int32_t>(ret, 0), 0);

        std::vector<uint8_t> av1_frame;
        for (;;) {
            WriteAt(slot, 0, uint64_t{801});
            WriteAt(slot, 56, static_cast<uint64_t>(kOutputOff));
            enc_core.HandlePing(
                    MakePingMeta(MediaCodecType::Av1Encoder, 0, MediaOperation::GetImage),
                    region.data(), region.size());
            if (ReadAt<int32_t>(ret, 0) != 0) {
                break;
            }
            const uint32_t sz = ReadAt<uint32_t>(ret, 8);
            const uint32_t flags = ReadAt<uint32_t>(ret, 16);
            if ((flags & MediaVideoEncoder::kFlagCodecConfig) == 0 && sz > 0) {
                av1_frame.assign(slot + kOutputOff, slot + kOutputOff + sz);
            }
        }
        ASSERT_FALSE(av1_frame.empty());

        MediaCodecCore dec_core(nullptr, MediaCodecOptions{.allow_hw_decode = false});
        TestDecoderClient dec_client(&dec_core, MediaCodecType::Av1Codec, kSmallW, kSmallH);
        dec_client.InitContext();
        dec_client.DecodePacket(av1_frame, 9000ULL);
        dec_client.Flush();

        archive::DequeArchive snap;
        dec_core.Save(snap);

        MediaCodecCore restored_core(nullptr, MediaCodecOptions{.allow_hw_decode = false});
        ASSERT_THAT(restored_core.Load(snap), IsOk());
        dec_client.SetCore(&restored_core);

        OutFrame out16;
        ASSERT_TRUE(dec_client.GetImage(kGuestCpuOutput, &out16, /*vpx_bpp=*/2));
        EXPECT_EQ(out16.vpx_fmt, kVpxImgFmtI42016);
        ASSERT_EQ(out16.bytes.size(), I42016FrameSize(kSmallW, kSmallH));
        uint16_t center_y = 0;
        const size_t center_idx = static_cast<size_t>(kSmallH / 2U) * kSmallW + (kSmallW / 2U);
        std::memcpy(&center_y, out16.bytes.data() + center_idx * sizeof(uint16_t),
                    sizeof(center_y));
        EXPECT_NEAR(center_y, 643, 20);
        dec_client.DestroyContext();
    }

    // 3. Odd-dimension 10-bit data16 and rejection of corrupted data16 sizes
    //    in MediaSnapshotState::Load.
    {
        constexpr int kOddW = 65;
        constexpr int kOddH = 33;
        AVFrame* src10 = av_frame_alloc();
        ASSERT_NE(src10, nullptr);
        src10->format = AV_PIX_FMT_YUV420P10LE;
        src10->width = kOddW;
        src10->height = kOddH;
        ASSERT_EQ(av_frame_get_buffer(src10, 0), 0);
        for (int y = 0; y < kOddH; ++y) {
            auto* row = reinterpret_cast<uint16_t*>(src10->data[0] +
                                                    static_cast<ptrdiff_t>(y) * src10->linesize[0]);
            for (int x = 0; x < kOddW; ++x) {
                row[x] = static_cast<uint16_t>(513 + ((x + y) & 0xFF));
            }
        }
        const int uv_w = (kOddW + 1) / 2;
        const int uv_h = (kOddH + 1) / 2;
        for (int y = 0; y < uv_h; ++y) {
            auto* urow = reinterpret_cast<uint16_t*>(src10->data[1] + static_cast<ptrdiff_t>(y) *
                                                                              src10->linesize[1]);
            auto* vrow = reinterpret_cast<uint16_t*>(src10->data[2] + static_cast<ptrdiff_t>(y) *
                                                                              src10->linesize[2]);
            for (int x = 0; x < uv_w; ++x) {
                urow[x] = 401U;
                vrow[x] = 601U;
            }
        }
        std::vector<uint8_t> expected_16;
        ASSERT_TRUE(ConvertFrameToI42016(src10, &expected_16));
        av_frame_free(&src10);

        // VP9 MediaSnapshotHelper round-trip preserving 10-bit data16.
        MediaSnapshotHelper vp9_helper(MediaSnapshotHelper::CodecType::VP9);
        MediaSnapshotState::FrameInfo vp9_frame;
        vp9_frame.width = kOddW;
        vp9_frame.height = kOddH;
        vp9_frame.pts = 4321;
        vp9_frame.data.assign(I420FrameSize(kOddW, kOddH), 0x7F);
        vp9_frame.data16 = expected_16;
        vp9_helper.SaveDecodedFrame(std::move(vp9_frame));
        archive::DequeArchive vp9_snap;
        vp9_helper.Save(vp9_snap);
        MediaSnapshotHelper vp9_loaded(MediaSnapshotHelper::CodecType::VP9);
        ASSERT_THAT(vp9_loaded.Load(vp9_snap, [](const uint8_t*, size_t, uint64_t) {}), IsOk());
        ASSERT_NE(vp9_loaded.FrontFrame(), nullptr);
        EXPECT_EQ(vp9_loaded.FrontFrame()->data16, expected_16);

        // Corrupted non-empty data16 size != I42016FrameSize must fail Load().
        for (const size_t bad_len :
             {size_t{1}, I42016FrameSize(kOddW, kOddH) - 2U, I42016FrameSize(kOddW, kOddH) + 2U}) {
            MediaSnapshotState bad_state;
            MediaSnapshotState::FrameInfo bad_frame;
            bad_frame.width = kOddW;
            bad_frame.height = kOddH;
            bad_frame.data.assign(I420FrameSize(kOddW, kOddH), 0x80);
            bad_frame.data16.assign(bad_len, 0x11);
            bad_state.SaveDecodedFrame(std::move(bad_frame));
            archive::DequeArchive bad_snap;
            bad_state.Save(bad_snap);
            MediaSnapshotState bad_loaded;
            EXPECT_FALSE(bad_loaded.Load(bad_snap).ok()) << "bad_len=" << bad_len;
        }
    }
}

// ---------------------------------------------------------------------------
// 3. [P1-5] + [P2-8]: Post-snapshot Load() HW -> SW fallback on post-load
//    packet (zero duplicates!) + negative PTS (-1000) & duplicate PTS (0)
// ---------------------------------------------------------------------------
TEST(MediaDecoderFixesTest, MidStreamFailureAfterSnapshotLoadAtPostLoadPacket) {
    struct Case {
        const char* file;
        MediaCodecType codec;
        size_t split_packet;
    };
    constexpr Case kCases[] = {
        {"test_64x64_4f.h264", MediaCodecType::H264Codec, 5},
        {"test_64x64_4f.h265", MediaCodecType::HevcCodec, 6},
        {"test_64x64_4f.vp8.ivf", MediaCodecType::VP8Codec, 1},
        {"test_64x64_4f.vp9.ivf", MediaCodecType::VP9Codec, 2},
        {"test_64x64_4f.av1.ivf", MediaCodecType::Av1Codec, 2},
    };

    for (const Case& tc : kCases) {
        SCOPED_TRACE(tc.file);
        const TestClip clip = LoadTestClip(tc.file, tc.codec);
        const std::vector<OutFrame> reference = DecodeReferenceClip(clip);
        ASSERT_THAT(reference, SizeIs(kClipNumFrames));

        // Sweep every failure packet index across BOTH LoadSnapshotAndReplay AND
        // post-Load() packets (specifically hitting the first post-Load packet!),
        // both when all pre-snapshot frames were drained and when 1 frame was left
        // queued in saved_frames_ across the snapshot.
        for (const bool leave_queued_frame : {false, true}) {
            for (int fail_at = 0; fail_at <= static_cast<int>(clip.packets.size() + 3U);
                 ++fail_at) {
                SCOPED_TRACE(absl::StrCat("queued=", leave_queued_frame, " fail_at=", fail_at));
                MediaCodecCore pre_core(nullptr);
                TestDecoderClient client(&pre_core, clip.codec);
                client.InitContext();

                std::vector<OutFrame> collected;
                for (size_t i = 0; i < tc.split_packet; ++i) {
                    client.DecodePacket(clip.packets[i], 1000ULL * (i + 1U));
                    if (!leave_queued_frame || i == 0) {
                        OutFrame f;
                        if (client.GetImage(kGuestCpuOutput, &f)) {
                            collected.push_back(std::move(f));
                        }
                    }
                }

                archive::DequeArchive snap;
                pre_core.Save(snap);

                MediaCodecCore post_core(
                        nullptr, MediaCodecOptions{.simulate_hw_failure_at_packet = fail_at});
                ASSERT_THAT(post_core.Load(snap), IsOk());
                client.SetCore(&post_core);

                for (size_t i = tc.split_packet; i < clip.packets.size(); ++i) {
                    client.DecodePacket(clip.packets[i], 1000ULL * (i + 1U));
                    for (OutFrame& f : client.DrainAll()) {
                        collected.push_back(std::move(f));
                    }
                }
                client.Flush();
                for (OutFrame& f : client.DrainAll()) {
                    collected.push_back(std::move(f));
                }
                client.DestroyContext();
                ExpectMatchingFrames(collected, reference);
            }
        }
    }
}

TEST(MediaDecoderFixesTest, SoftwareFallbackWithNegativeAndDuplicateZeroPts) {
    constexpr std::pair<const char*, MediaCodecType> kClips[] = {
        {"test_64x64_4f.h264", MediaCodecType::H264Codec},
        {"test_64x64_4f.h265", MediaCodecType::HevcCodec},
        {"test_64x64_4f.vp8.ivf", MediaCodecType::VP8Codec},
        {"test_64x64_4f.vp9.ivf", MediaCodecType::VP9Codec},
        {"test_64x64_4f.av1.ivf", MediaCodecType::Av1Codec},
    };

    for (const auto& [file, codec] : kClips) {
        const TestClip clip = LoadTestClip(file, codec);
        std::vector<uint64_t> negative_pts(clip.packets.size());
        for (size_t i = 0; i < clip.packets.size(); ++i) {
            negative_pts[i] = static_cast<uint64_t>(int64_t{-1000} - static_cast<int64_t>(i) * 250);
        }
        const std::vector<uint64_t> zero_pts(clip.packets.size(), 0ULL);

        for (const std::vector<uint64_t>& pts_schedule : {negative_pts, zero_pts}) {
            SCOPED_TRACE(absl::StrCat(file, " first_pts=", pts_schedule[0]));
            const std::vector<OutFrame> reference = DecodeReferenceClip(clip, pts_schedule);
            ASSERT_THAT(reference, SizeIs(kClipNumFrames));

            for (size_t k = 0; k < clip.packets.size(); ++k) {
                SCOPED_TRACE(absl::StrCat("fail_at=", k));
                MediaCodecCore core(nullptr, MediaCodecOptions{.simulate_hw_failure_at_packet =
                                                                       static_cast<int>(k)});
                TestDecoderClient client(&core, codec);
                client.InitContext();
                std::vector<OutFrame> actual;
                for (size_t i = 0; i < clip.packets.size(); ++i) {
                    client.DecodePacket(clip.packets[i], pts_schedule[i]);
                    for (OutFrame& f : client.DrainAll()) {
                        actual.push_back(std::move(f));
                    }
                }
                client.Flush();
                for (OutFrame& f : client.DrainAll()) {
                    actual.push_back(std::move(f));
                }
                client.DestroyContext();
                ExpectMatchingFrames(actual, reference);
            }
        }
    }
}

// ---------------------------------------------------------------------------
// 4. [P2-6]: Mid-GOP repeated H.264 SPS/PPS, HEVC VPS/SPS/PPS, and standalone
//    AV1 OBU_SEQUENCE_HEADER do NOT wipe saved_packets_ across snapshot restore
// ---------------------------------------------------------------------------
TEST(MediaDecoderFixesTest, MidGopParameterSetRepetitionPreservesSavedPackets) {
    // 1. H.264: [SPS, PPS, SEI, IDR] -> repeated standalone SPS, PPS, and
    //    SPS+PPS prepended to P-slice -> snapshot before/after P-slice.
    {
        const TestClip h264 = LoadTestClip("test_64x64_4f.h264", MediaCodecType::H264Codec);
        const std::vector<OutFrame> reference = DecodeReferenceClip(h264);
        ASSERT_THAT(reference, SizeIs(kClipNumFrames));

        // Verify directly on MediaSnapshotHelper first.
        MediaSnapshotHelper helper(MediaSnapshotHelper::CodecType::H264);
        int gop_resets = 0;
        helper.SetGopResetCallback([&gop_resets]() { ++gop_resets; });
        helper.SavePacket(h264.packets[0].data(), h264.packets[0].size(), 0);     // SPS
        helper.SavePacket(h264.packets[1].data(), h264.packets[1].size(), 0);     // PPS
        helper.SavePacket(h264.packets[3].data(), h264.packets[3].size(), 1000);  // IDR
        EXPECT_EQ(gop_resets, 1);
        EXPECT_EQ(helper.SavedPacketsCount(), 1U);

        // Mid-GOP standalone repeated SPS and PPS must NOT clear saved_packets_ or fire GOP reset.
        helper.SavePacket(h264.packets[0].data(), h264.packets[0].size(), 0);
        helper.SavePacket(h264.packets[1].data(), h264.packets[1].size(), 0);
        EXPECT_EQ(gop_resets, 1);
        EXPECT_EQ(helper.SavedPacketsCount(), 1U);

        // SPS+PPS prepended to a non-IDR P-slice must also keep IDR in saved_packets_.
        std::vector<uint8_t> sps_pps_pslice = h264.packets[0];
        sps_pps_pslice.insert(sps_pps_pslice.end(), h264.packets[1].begin(), h264.packets[1].end());
        sps_pps_pslice.insert(sps_pps_pslice.end(), h264.packets[4].begin(), h264.packets[4].end());
        helper.SavePacket(sps_pps_pslice.data(), sps_pps_pslice.size(), 2000);
        EXPECT_EQ(gop_resets, 1);
        EXPECT_EQ(helper.SavedPacketsCount(), 2U);

        // End-to-end snapshot across mid-GOP repeated SPS/PPS before P-slice.
        MediaCodecCore core(nullptr);
        TestDecoderClient client(&core, MediaCodecType::H264Codec);
        client.InitContext();
        std::vector<OutFrame> frames;
        for (size_t i = 0; i <= 3; ++i) {
            client.DecodePacket(h264.packets[i], 1000ULL * (i + 1U));
            for (OutFrame& f : client.DrainAll()) {
                frames.push_back(std::move(f));
            }
        }
        // Inject mid-GOP standalone repeated SPS and PPS right before snapshot!
        client.DecodePacket(h264.packets[0], 0);
        client.DecodePacket(h264.packets[1], 0);

        archive::DequeArchive snap;
        core.Save(snap);

        MediaCodecCore restored(nullptr);
        ASSERT_THAT(restored.Load(snap), IsOk());
        client.SetCore(&restored);
        for (size_t i = 4; i < h264.packets.size(); ++i) {
            client.DecodePacket(h264.packets[i], 1000ULL * (i + 1U));
            for (OutFrame& f : client.DrainAll()) {
                frames.push_back(std::move(f));
            }
        }
        client.Flush();
        for (OutFrame& f : client.DrainAll()) {
            frames.push_back(std::move(f));
        }
        client.DestroyContext();
        ExpectMatchingFrames(frames, reference);
    }

    // 2. HEVC: mid-GOP repeated VPS, SPS, PPS before TRAIL_R.
    {
        const TestClip hevc = LoadTestClip("test_64x64_4f.h265", MediaCodecType::HevcCodec);
        const std::vector<OutFrame> reference = DecodeReferenceClip(hevc);
        ASSERT_THAT(reference, SizeIs(kClipNumFrames));

        MediaSnapshotHelper helper(MediaSnapshotHelper::CodecType::HEVC);
        int gop_resets = 0;
        helper.SetGopResetCallback([&gop_resets]() { ++gop_resets; });
        helper.SavePacket(hevc.packets[0].data(), hevc.packets[0].size(), 0);     // VPS
        helper.SavePacket(hevc.packets[1].data(), hevc.packets[1].size(), 0);     // SPS
        helper.SavePacket(hevc.packets[2].data(), hevc.packets[2].size(), 0);     // PPS
        helper.SavePacket(hevc.packets[4].data(), hevc.packets[4].size(), 1000);  // IDR
        EXPECT_EQ(gop_resets, 1);
        EXPECT_EQ(helper.SavedPacketsCount(), 1U);

        helper.SavePacket(hevc.packets[0].data(), hevc.packets[0].size(), 0);
        helper.SavePacket(hevc.packets[1].data(), hevc.packets[1].size(), 0);
        helper.SavePacket(hevc.packets[2].data(), hevc.packets[2].size(), 0);
        EXPECT_EQ(gop_resets, 1);
        EXPECT_EQ(helper.SavedPacketsCount(), 1U);

        MediaCodecCore core(nullptr);
        TestDecoderClient client(&core, MediaCodecType::HevcCodec);
        client.InitContext();
        std::vector<OutFrame> frames;
        for (size_t i = 0; i <= 4; ++i) {
            client.DecodePacket(hevc.packets[i], 1000ULL * (i + 1U));
            for (OutFrame& f : client.DrainAll()) {
                frames.push_back(std::move(f));
            }
        }
        client.DecodePacket(hevc.packets[0], 0);
        client.DecodePacket(hevc.packets[1], 0);
        client.DecodePacket(hevc.packets[2], 0);

        archive::DequeArchive snap;
        core.Save(snap);

        MediaCodecCore restored(nullptr);
        ASSERT_THAT(restored.Load(snap), IsOk());
        client.SetCore(&restored);
        for (size_t i = 5; i < hevc.packets.size(); ++i) {
            client.DecodePacket(hevc.packets[i], 1000ULL * (i + 1U));
            for (OutFrame& f : client.DrainAll()) {
                frames.push_back(std::move(f));
            }
        }
        client.Flush();
        for (OutFrame& f : client.DrainAll()) {
            frames.push_back(std::move(f));
        }
        client.DestroyContext();
        ExpectMatchingFrames(frames, reference);
    }

    // 3. AV1: standalone OBU_SEQUENCE_HEADER is NOT a keyframe and does NOT
    //    wipe saved_packets_ mid-GOP.
    {
        const TestClip av1 = LoadTestClip("test_64x64_4f.av1.ivf", MediaCodecType::Av1Codec);
        const std::vector<OutFrame> reference = DecodeReferenceClip(av1);
        ASSERT_THAT(reference, SizeIs(kClipNumFrames));

        // Extract the OBU_SEQUENCE_HEADER OBU from packet 0.
        std::vector<uint8_t> seq_hdr_obu;
        const std::vector<uint8_t>& pkt0 = av1.packets[0];
        size_t off = 0;
        while (off < pkt0.size()) {
            const size_t start = off;
            const uint8_t hdr = pkt0[off++];
            const uint8_t obu_type = (hdr >> 3U) & 0x0FU;
            if ((hdr & 0x04U) != 0) {
                ++off;
            }
            size_t sz = 0;
            for (unsigned int b = 0; b < 8 && off < pkt0.size(); ++b) {
                const uint8_t byte = pkt0[off++];
                sz |= static_cast<size_t>(byte & 0x7FU) << (b * 7U);
                if ((byte & 0x80U) == 0) {
                    break;
                }
            }
            if (obu_type == 1U) {
                seq_hdr_obu.assign(pkt0.begin() + static_cast<ptrdiff_t>(start),
                                   pkt0.begin() + static_cast<ptrdiff_t>(off + sz));
                break;
            }
            off += sz;
        }
        ASSERT_FALSE(seq_hdr_obu.empty());
        EXPECT_FALSE(VpxFrameParser(1, seq_hdr_obu.data(), seq_hdr_obu.size()).IsKeyFrame());
        EXPECT_TRUE(VpxFrameParser(1, pkt0.data(), pkt0.size()).IsKeyFrame());

        MediaCodecCore core(nullptr);
        TestDecoderClient client(&core, MediaCodecType::Av1Codec);
        client.InitContext();
        std::vector<OutFrame> frames;
        client.DecodePacket(av1.packets[0], 1000ULL);
        for (OutFrame& f : client.DrainAll()) {
            frames.push_back(std::move(f));
        }
        // Inject standalone OBU_SEQUENCE_HEADER mid-GOP before snapshot!
        client.DecodePacket(seq_hdr_obu, 0ULL);

        archive::DequeArchive snap;
        core.Save(snap);

        MediaCodecCore restored(nullptr);
        ASSERT_THAT(restored.Load(snap), IsOk());
        client.SetCore(&restored);
        for (size_t i = 1; i < av1.packets.size(); ++i) {
            client.DecodePacket(av1.packets[i], 1000ULL * (i + 1U));
            for (OutFrame& f : client.DrainAll()) {
                frames.push_back(std::move(f));
            }
        }
        client.Flush();
        for (OutFrame& f : client.DrainAll()) {
            frames.push_back(std::move(f));
        }
        client.DestroyContext();
        ExpectMatchingFrames(frames, reference);
    }
}

// ---------------------------------------------------------------------------
// 5. [P2-7]: MediaVpxDecoder concurrent VP8 + VP9 + AV1 with identical session
//    IDs without collision, plus snapshot ID validation
// ---------------------------------------------------------------------------
TEST(MediaDecoderFixesTest, ConcurrentVp8Vp9Av1SameSessionIdAndSnapshotValidation) {
    const TestClip vp8 = LoadTestClip("test_64x64_4f.vp8.ivf", MediaCodecType::VP8Codec);
    const TestClip vp9 = LoadTestClip("test_64x64_4f.vp9.ivf", MediaCodecType::VP9Codec);
    const TestClip av1 = LoadTestClip("test_64x64_4f.av1.ivf", MediaCodecType::Av1Codec);

    const std::vector<OutFrame> ref_vp8 = DecodeReferenceClip(vp8);
    const std::vector<OutFrame> ref_vp9 = DecodeReferenceClip(vp9);
    const std::vector<OutFrame> ref_av1 = DecodeReferenceClip(av1);

    constexpr uint64_t kSharedId = 0x7777ULL;
    MediaCodecCore core(nullptr);
    TestDecoderClient c_vp8(&core, MediaCodecType::VP8Codec, kSmallW, kSmallH, 0, kSharedId);
    TestDecoderClient c_vp9(&core, MediaCodecType::VP9Codec, kSmallW, kSmallH, 0, kSharedId);
    TestDecoderClient c_av1(&core, MediaCodecType::Av1Codec, kSmallW, kSmallH, 0, kSharedId);

    c_vp8.InitContext();
    c_vp9.InitContext();
    c_av1.InitContext();

    std::vector<OutFrame> out_vp8;
    std::vector<OutFrame> out_vp9;
    std::vector<OutFrame> out_av1;

    for (size_t i = 0; i < 2; ++i) {
        c_vp8.DecodePacket(vp8.packets[i], 1000ULL * (i + 1U));
        c_vp9.DecodePacket(vp9.packets[i], 2000ULL * (i + 1U));
        c_av1.DecodePacket(av1.packets[i], 3000ULL * (i + 1U));
        for (OutFrame& f : c_vp8.DrainAll()) {
            out_vp8.push_back(std::move(f));
        }
        for (OutFrame& f : c_vp9.DrainAll()) {
            out_vp9.push_back(std::move(f));
        }
        for (OutFrame& f : c_av1.DrainAll()) {
            out_av1.push_back(std::move(f));
        }
    }

    // Round-trip all 3 same-ID sessions through a snapshot!
    archive::DequeArchive snap;
    core.Save(snap);
    MediaCodecCore restored(nullptr);
    ASSERT_THAT(restored.Load(snap), IsOk());
    c_vp8.SetCore(&restored);
    c_vp9.SetCore(&restored);
    c_av1.SetCore(&restored);

    // Finish VP8 and destroy VP8(kSharedId): VP9(kSharedId) and AV1(kSharedId) must survive!
    for (size_t i = 2; i < vp8.packets.size(); ++i) {
        c_vp8.DecodePacket(vp8.packets[i], 1000ULL * (i + 1U));
        for (OutFrame& f : c_vp8.DrainAll()) {
            out_vp8.push_back(std::move(f));
        }
    }
    c_vp8.Flush();
    for (OutFrame& f : c_vp8.DrainAll()) {
        out_vp8.push_back(std::move(f));
    }
    c_vp8.DestroyContext();

    for (size_t i = 2; i < vp9.packets.size(); ++i) {
        c_vp9.DecodePacket(vp9.packets[i], 2000ULL * (i + 1U));
        c_av1.DecodePacket(av1.packets[i], 3000ULL * (i + 1U));
        for (OutFrame& f : c_vp9.DrainAll()) {
            out_vp9.push_back(std::move(f));
        }
        for (OutFrame& f : c_av1.DrainAll()) {
            out_av1.push_back(std::move(f));
        }
    }
    c_vp9.Flush();
    c_av1.Flush();
    for (OutFrame& f : c_vp9.DrainAll()) {
        out_vp9.push_back(std::move(f));
    }
    for (OutFrame& f : c_av1.DrainAll()) {
        out_av1.push_back(std::move(f));
    }
    c_vp9.DestroyContext();
    c_av1.DestroyContext();

    ASSERT_EQ(out_vp8.size(), ref_vp8.size());
    ASSERT_EQ(out_vp9.size(), ref_vp9.size());
    ASSERT_EQ(out_av1.size(), ref_av1.size());
    for (size_t i = 0; i < kClipNumFrames; ++i) {
        EXPECT_EQ(out_vp8[i].checksum, ref_vp8[i].checksum);
        EXPECT_EQ(out_vp9[i].checksum, ref_vp9[i].checksum);
        EXPECT_EQ(out_av1[i].checksum, ref_av1[i].checksum);
    }

    // Snapshot Load() rejects id == 0 and id > id_ in H264 / HEVC / VPX decoders.
    {
        archive::DequeArchive bad_h264;
        bad_h264 << uint64_t{1} << size_t{1} << uint64_t{2} << uint32_t{5};
        EXPECT_FALSE(MediaH264Decoder::Create(nullptr)->Load(bad_h264).ok());

        archive::DequeArchive zero_hevc;
        zero_hevc << uint64_t{1} << size_t{1} << uint64_t{0} << uint32_t{5};
        EXPECT_FALSE(MediaHevcDecoder::Create(nullptr)->Load(zero_hevc).ok());

        archive::DequeArchive zero_vpx;
        zero_vpx << size_t{1} << uint64_t{0} << uint32_t{4} << uint32_t{8} << uint32_t{200};
        EXPECT_FALSE(MediaVpxDecoder::Create(nullptr)->Load(zero_vpx).ok());
    }
}

// ---------------------------------------------------------------------------
// 6. [P2-9]: H.264 / HEVC bitstream VUI BT.709 & BT.2020 full-range color
//    metadata reaches MediaFrameSink when SendMetadata was NOT called
// ---------------------------------------------------------------------------
class SimpleBitWriter {
  public:
    void PutBit(uint32_t b) {
        cur_ = static_cast<uint8_t>((cur_ << 1U) | (b & 1U));
        if (++bits_ == 8) {
            bytes_.push_back(cur_);
            cur_ = 0;
            bits_ = 0;
        }
    }

    void PutBits(uint32_t val, int n) {
        for (int i = n - 1; i >= 0; --i) {
            PutBit((val >> static_cast<unsigned int>(i)) & 1U);
        }
    }

    void PutUe(uint32_t val) {
        const uint32_t code = val + 1U;
        int len = 0;
        for (uint32_t tmp = code; tmp > 0; tmp >>= 1U) {
            ++len;
        }
        for (int i = 0; i < len - 1; ++i) {
            PutBit(0);
        }
        PutBits(code, len);
    }

    void RbspTrailingBits() {
        PutBit(1);
        while (bits_ != 0) {
            PutBit(0);
        }
    }

    const std::vector<uint8_t>& Bytes() const { return bytes_; }

  private:
    std::vector<uint8_t> bytes_;
    uint8_t cur_ = 0;
    int bits_ = 0;
};

std::vector<uint8_t> BuildHevcPcmSpsWithVui(uint32_t width, uint32_t height, bool full_range,
                                            uint8_t av_primaries, uint8_t av_trc,
                                            uint8_t av_matrix) {
    SimpleBitWriter bw;
    bw.PutBits(0, 4);  // sps_video_parameter_set_id = 0
    bw.PutBits(0, 3);  // sps_max_sub_layers_minus1 = 0
    bw.PutBit(1);      // sps_temporal_id_nesting_flag = 1
    // profile_tier_level(1, 0)
    bw.PutBits(0, 2);
    bw.PutBit(0);
    bw.PutBits(1, 5);
    for (int i = 0; i < 32; ++i) {
        bw.PutBit(i == 1 ? 1U : 0U);
    }
    bw.PutBit(1);
    bw.PutBit(0);
    bw.PutBit(0);
    bw.PutBit(1);
    for (int i = 0; i < 44; ++i) {
        bw.PutBit(0);
    }
    bw.PutBits(120, 8);
    bw.PutUe(0);  // sps_seq_parameter_set_id = 0
    bw.PutUe(1);  // chroma_format_idc = 1
    bw.PutUe(width);
    bw.PutUe(height);
    bw.PutBit(0);      // conformance_window_flag = 0
    bw.PutUe(0);       // bit_depth_luma_minus8 = 0
    bw.PutUe(0);       // bit_depth_chroma_minus8 = 0
    bw.PutUe(4);       // log2_max_pic_order_cnt_lsb_minus4 = 4
    bw.PutBit(0);      // sps_sub_layer_ordering_info_present_flag = 0
    bw.PutUe(1);       // sps_max_dec_pic_buffering_minus1[0] = 1
    bw.PutUe(0);       // sps_max_num_reorder_pics[0] = 0
    bw.PutUe(0);       // sps_max_latency_increase_plus1[0] = 0
    bw.PutUe(0);       // log2_min_luma_coding_block_size_minus3 = 0
    bw.PutUe(1);       // log2_diff_max_min_luma_coding_block_size = 1
    bw.PutUe(0);       // log2_min_luma_transform_block_size_minus2 = 0
    bw.PutUe(2);       // log2_diff_max_min_luma_transform_block_size = 2
    bw.PutUe(0);       // max_transform_hierarchy_depth_inter = 0
    bw.PutUe(0);       // max_transform_hierarchy_depth_intra = 0
    bw.PutBit(0);      // scaling_list_enabled_flag = 0
    bw.PutBit(0);      // amp_enabled_flag = 0
    bw.PutBit(0);      // sample_adaptive_offset_enabled_flag = 0
    bw.PutBit(1);      // pcm_enabled_flag = 1
    bw.PutBits(7, 4);  // pcm_sample_bit_depth_luma_minus1 = 7
    bw.PutBits(7, 4);  // pcm_sample_bit_depth_chroma_minus1 = 7
    bw.PutUe(1);       // log2_min_pcm_luma_coding_block_size_minus3 = 1
    bw.PutUe(0);       // log2_diff_max_min_pcm_luma_coding_block_size = 0
    bw.PutBit(1);      // pcm_loop_filter_disabled_flag = 1
    bw.PutUe(0);       // num_short_term_ref_pic_sets = 0
    bw.PutBit(0);      // long_term_ref_pics_present_flag = 0
    bw.PutBit(0);      // sps_temporal_mvp_enabled_flag = 0
    bw.PutBit(0);      // strong_intra_smoothing_enabled_flag = 0
    bw.PutBit(1);      // vui_parameters_present_flag = 1
    // vui_parameters()
    bw.PutBit(0);                     // aspect_ratio_info_present_flag
    bw.PutBit(0);                     // overscan_info_present_flag
    bw.PutBit(1);                     // video_signal_type_present_flag
    bw.PutBits(5, 3);                 // video_format = 5
    bw.PutBit(full_range ? 1U : 0U);  // video_full_range_flag
    bw.PutBit(1);                     // colour_description_present_flag
    bw.PutBits(av_primaries, 8);      // colour_primaries
    bw.PutBits(av_trc, 8);            // transfer_characteristics
    bw.PutBits(av_matrix, 8);         // matrix_coeffs
    bw.PutBit(0);                     // chroma_loc_info_present_flag
    bw.PutBit(0);                     // neutral_chroma_indication_flag
    bw.PutBit(0);                     // field_seq_flag
    bw.PutBit(0);                     // frame_field_info_present_flag
    bw.PutBit(0);                     // default_display_window_flag
    bw.PutBit(0);                     // vui_timing_info_present_flag
    bw.PutBit(0);                     // bitstream_restriction_flag
    bw.PutBit(0);                     // sps_extension_present_flag = 0
    bw.RbspTrailingBits();

    std::vector<uint8_t> nal = {0x00, 0x00, 0x00, 0x01, static_cast<uint8_t>((33U << 1U) & 0x7EU),
                                0x01};
    int zeros = 0;
    for (const uint8_t b : bw.Bytes()) {
        if (zeros == 2 && b <= 0x03U) {
            nal.push_back(0x03);
            zeros = 0;
        }
        nal.push_back(b);
        zeros = (b == 0x00U) ? (zeros + 1) : 0;
    }
    return nal;
}

TEST(MediaDecoderFixesTest, H264AndHevcBitstreamVuiRangeReachesSinkWithoutSendMetadata) {
    struct VuiCase {
        const char* label;
        uint32_t c2_range;
        uint32_t c2_primaries;
        uint32_t c2_transfer;
        uint32_t c2_matrix;
        uint8_t av_primaries;
        uint8_t av_trc;
        uint8_t av_matrix;
        uint32_t expected_sink_primaries;
        uint32_t expected_sink_range;
        uint32_t expected_sink_transfer;
    };
    constexpr VuiCase kVuiCases[] = {
        {"bt709_full", 1, 1, 3, 1, 1, 1, 1, 1, 1, 3},
        {"bt2020_pq_full", 1, 6, 6, 5, 9, 16, 9, 6, 1, 6},
    };

    // 1. H.264 encoded with VUI color aspects, decoded WITHOUT calling SendMetadata.
    for (const VuiCase& tc : kVuiCases) {
        SCOPED_TRACE(absl::StrCat("h264_", tc.label));
        MediaCodecCore enc_core(nullptr, MediaCodecOptions{.allow_hw_decode = false});
        std::vector<uint8_t> region(MediaCodecCore::kRegionSize, 0);
        uint8_t* slot = region.data();
        uint8_t* ret = slot + kReturnOff;

        WriteAt(slot, 0, uint64_t{901});
        WriteAt(slot, 8, static_cast<uint64_t>(kSmallW));
        WriteAt(slot, 16, static_cast<uint64_t>(kSmallH));
        WriteAt(slot, 24, uint64_t{500000});
        WriteAt(slot, 32, uint64_t{30});
        WriteAt(slot, 40, uint64_t{30});
        WriteAt(slot, 48, uint64_t{0});
        WriteAt(slot, 56, static_cast<uint64_t>(tc.c2_range));
        WriteAt(slot, 64, static_cast<uint64_t>(tc.c2_primaries));
        WriteAt(slot, 72, static_cast<uint64_t>(tc.c2_transfer));
        WriteAt(slot, 80, static_cast<uint64_t>(tc.c2_matrix));
        enc_core.HandlePing(
                MakePingMeta(MediaCodecType::H264Encoder, 0, MediaOperation::InitContext),
                region.data(), region.size());
        ASSERT_EQ(ReadAt<int32_t>(ret, 0), 0);

        const size_t i420_sz = I420FrameSize(kSmallW, kSmallH);
        std::memset(slot + kInputOff, 0x80, i420_sz);
        std::memset(slot, 0, kReturnOff + 64);
        WriteAt(slot, 0, uint64_t{901});
        WriteAt(slot, 8, static_cast<uint64_t>(kInputOff));
        WriteAt(slot, 16, static_cast<uint64_t>(i420_sz));
        WriteAt(slot, 24, uint64_t{1000});
        WriteAt(slot, 32,
                static_cast<uint64_t>(MediaVideoEncoder::kFlagKeyFrame |
                                      MediaVideoEncoder::kFlagEndOfStream));
        enc_core.HandlePing(
                MakePingMeta(MediaCodecType::H264Encoder, 0, MediaOperation::DecodeImage),
                region.data(), region.size());
        ASSERT_EQ(ReadAt<int32_t>(ret, 0), 0);

        std::vector<std::vector<uint8_t>> pkts;
        for (;;) {
            WriteAt(slot, 0, uint64_t{901});
            WriteAt(slot, 56, static_cast<uint64_t>(kOutputOff));
            enc_core.HandlePing(
                    MakePingMeta(MediaCodecType::H264Encoder, 0, MediaOperation::GetImage),
                    region.data(), region.size());
            if (ReadAt<int32_t>(ret, 0) != 0) {
                break;
            }
            const uint32_t sz = ReadAt<uint32_t>(ret, 8);
            pkts.emplace_back(slot + kOutputOff, slot + kOutputOff + sz);
        }
        ASSERT_FALSE(pkts.empty());

        RecordingSink sink;
        MediaCodecCore dec_core(&sink, MediaCodecOptions{.allow_hw_decode = false});
        TestDecoderClient dec(&dec_core, MediaCodecType::H264Codec);
        dec.InitContext();
        // Intentionally do NOT call dec.SendMetadata(...)!
        for (const std::vector<uint8_t>& p : pkts) {
            dec.DecodePacket(p, 1000ULL);
        }
        dec.Flush();
        ASSERT_THAT(dec.DrainAll(kHostColorBuffer), SizeIs(1));
        ASSERT_THAT(sink.uploads, SizeIs(1));
        EXPECT_EQ(sink.uploads[0].meta.primaries, 4U);  // guest sent none: BT.601
        EXPECT_EQ(sink.uploads[0].meta.range, tc.expected_sink_range);
        EXPECT_EQ(sink.uploads[0].meta.transfer, 3U);
        dec.DestroyContext();
    }

    // 2. HEVC (32x32 I_PCM with VUI SPS) decoded WITHOUT calling SendMetadata,
    //    plus verifying which fields a conflicting SendMetadata overrides.
    for (const VuiCase& tc : kVuiCases) {
        SCOPED_TRACE(absl::StrCat("hevc_", tc.label));
        constexpr uint32_t kPcmDim = 32;
        MediaCodecCore enc_core(nullptr, MediaCodecOptions{.allow_hw_decode = false});
        std::vector<uint8_t> region(MediaCodecCore::kRegionSize, 0);
        uint8_t* slot = region.data();
        uint8_t* ret = slot + kReturnOff;

        WriteAt(slot, 0, uint64_t{902});
        WriteAt(slot, 8, static_cast<uint64_t>(kPcmDim));
        WriteAt(slot, 16, static_cast<uint64_t>(kPcmDim));
        WriteAt(slot, 24, uint64_t{500000});
        WriteAt(slot, 32, uint64_t{30});
        WriteAt(slot, 40, uint64_t{30});
        WriteAt(slot, 48, uint64_t{0});
        enc_core.HandlePing(
                MakePingMeta(MediaCodecType::HevcEncoder, 0, MediaOperation::InitContext),
                region.data(), region.size());
        ASSERT_EQ(ReadAt<int32_t>(ret, 0), 0);

        const size_t i420_sz = I420FrameSize(kPcmDim, kPcmDim);
        std::memset(slot + kInputOff, 0x80, i420_sz);
        std::memset(slot, 0, kReturnOff + 64);
        WriteAt(slot, 0, uint64_t{902});
        WriteAt(slot, 8, static_cast<uint64_t>(kInputOff));
        WriteAt(slot, 16, static_cast<uint64_t>(i420_sz));
        WriteAt(slot, 24, uint64_t{2000});
        WriteAt(slot, 32,
                static_cast<uint64_t>(MediaVideoEncoder::kFlagKeyFrame |
                                      MediaVideoEncoder::kFlagEndOfStream));
        enc_core.HandlePing(
                MakePingMeta(MediaCodecType::HevcEncoder, 0, MediaOperation::DecodeImage),
                region.data(), region.size());
        ASSERT_EQ(ReadAt<int32_t>(ret, 0), 0);

        std::vector<uint8_t> raw_hevc;
        for (;;) {
            WriteAt(slot, 0, uint64_t{902});
            WriteAt(slot, 56, static_cast<uint64_t>(kOutputOff));
            enc_core.HandlePing(
                    MakePingMeta(MediaCodecType::HevcEncoder, 0, MediaOperation::GetImage),
                    region.data(), region.size());
            if (ReadAt<int32_t>(ret, 0) != 0) {
                break;
            }
            const uint32_t sz = ReadAt<uint32_t>(ret, 8);
            const uint32_t flags = ReadAt<uint32_t>(ret, 16);
            if ((flags & MediaVideoEncoder::kFlagCodecConfig) == 0 && sz > 0) {
                raw_hevc.assign(slot + kOutputOff, slot + kOutputOff + sz);
            }
        }
        ASSERT_FALSE(raw_hevc.empty());

        // Replace SPS (NAL 33) with VUI-tagged SPS.
        std::vector<std::vector<uint8_t>> nalus = SplitAnnexBNalus(raw_hevc);
        const std::vector<uint8_t> vui_sps = BuildHevcPcmSpsWithVui(
                kPcmDim, kPcmDim, tc.c2_range == 1U, tc.av_primaries, tc.av_trc, tc.av_matrix);
        for (std::vector<uint8_t>& nalu : nalus) {
            if (HevcNaluParser::GetFrameNaluType(nalu.data(), nalu.size()) ==
                HevcNaluParser::HevcNaluType::SPS) {
                nalu = vui_sps;
            }
        }

        RecordingSink sink;
        MediaCodecCore dec_core(&sink, MediaCodecOptions{.allow_hw_decode = false});
        TestDecoderClient dec(&dec_core, MediaCodecType::HevcCodec, kPcmDim, kPcmDim);
        dec.InitContext();
        for (const std::vector<uint8_t>& n : nalus) {
            dec.DecodePacket(n, 2000ULL);
        }
        dec.Flush();
        ASSERT_THAT(dec.DrainAll(kHostColorBuffer), SizeIs(1));
        ASSERT_THAT(sink.uploads, SizeIs(1));
        EXPECT_EQ(sink.uploads[0].meta.primaries, 4U);  // guest sent none: BT.601
        EXPECT_EQ(sink.uploads[0].meta.range, tc.expected_sink_range);
        EXPECT_EQ(sink.uploads[0].meta.transfer, 3U);

        // The guest sends its default range before it has seen the first frame: the
        // range the bitstream signals wins; explicit primaries and transfer are kept.
        sink.uploads.clear();
        dec.SendMetadata(/*primaries=*/4, /*range=*/2, /*transfer=*/7);
        for (const std::vector<uint8_t>& n : nalus) {
            dec.DecodePacket(n, 3000ULL);
        }
        dec.Flush();
        ASSERT_THAT(dec.DrainAll(kHostColorBuffer), SizeIs(1));
        ASSERT_THAT(sink.uploads, SizeIs(1));
        EXPECT_EQ(sink.uploads[0].meta.primaries, 4U);
        EXPECT_EQ(sink.uploads[0].meta.range, tc.expected_sink_range);
        EXPECT_EQ(sink.uploads[0].meta.transfer, 7U);
        dec.DestroyContext();
    }
}

TEST(MediaCodecCoreMetadataTest, SlotOfMasksUpperMetadataBits) {
    // Codec type in bits 56..63, arbitrary upper codec-specific bits in 16..55,
    // slot index 3 in bits 8..15, operation in bits 0..7.
    const uint64_t metadata = (uint64_t{2} << 56) | (uint64_t{0xABCDEF1234ULL} << 16) |
                              (uint64_t{3} << 8) | uint64_t{2};
    EXPECT_EQ(MediaCodecCore::SlotOf(metadata), 3U);
}

TEST(HwDeviceRegistryKeyTest, DistinctDevicePathsCreateDistinctEntries) {
    int create_calls = 0;
    HwDeviceRegistry registry([&](AVBufferRef** out, AVHWDeviceType /*type*/, const char* device,
                                  AVDictionary* /*opts*/, int /*flags*/) -> int {
        ++create_calls;
        *out = av_buffer_alloc(16);
        EXPECT_NE(device, nullptr);
        return *out != nullptr ? 0 : AVERROR(ENOMEM);
    });
    std::string err;
    AVBufferRef* dev1 = registry.Acquire(AV_HWDEVICE_TYPE_VAAPI, "/dev/dri/renderD128", &err);
    ASSERT_NE(dev1, nullptr);
    AVBufferRef* dev2 = registry.Acquire(AV_HWDEVICE_TYPE_VAAPI, "/dev/dri/renderD129", &err);
    ASSERT_NE(dev2, nullptr);
    AVBufferRef* dev1_again = registry.Acquire(AV_HWDEVICE_TYPE_VAAPI, "/dev/dri/renderD128", &err);
    ASSERT_NE(dev1_again, nullptr);
    EXPECT_EQ(create_calls, 2);
    EXPECT_EQ(registry.SizeForTesting(), 2U);
    EXPECT_EQ(dev1->data, dev1_again->data);
    EXPECT_NE(dev1->data, dev2->data);
    av_buffer_unref(&dev1);
    av_buffer_unref(&dev2);
    av_buffer_unref(&dev1_again);
}

}  // namespace
}  // namespace goldfish::media
