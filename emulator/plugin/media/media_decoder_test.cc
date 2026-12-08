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

// Drives MediaCodecCore through the real guest ABI (the ping metadata and
// the slot parameter blocks the guest's C2 decoders write) with small
// checked-in clips, against a fake MediaFrameSink.

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#if !defined(_WIN32)
#include <fcntl.h>
#endif

#include <algorithm>
#include <cstdint>
#include <cstdlib>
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
#include "goldfish/media/MediaFfmpegVideoHelper.h"
#include "goldfish/media/MediaHwDevice.h"
#include "goldfish/media/MediaSnapshotHelper.h"
#include "goldfish/media/MediaSnapshotState.h"
#include "goldfish/media/MediaVideoEncoder.h"
#include "goldfish/media/VpxFrameParser.h"
#include "goldfish/media/frame_convert.h"
#include "goldfish/media/media_codec_core.h"
#include "goldfish/media/media_codec_options.h"
#include "goldfish/media/media_frame_sink.h"
#include "goldfish/media/media_test_helpers.h"

extern "C" {
#include <libavutil/buffer.h>
#include <libavutil/error.h>
#include <libavutil/frame.h>
#include <libavutil/hwcontext.h>
#include <libavutil/pixfmt.h>
}

namespace goldfish::media {
namespace {

using ::absl_testing::IsOk;
using ::testing::ElementsAre;
using ::testing::SizeIs;

constexpr uint32_t kWidth = 64;
constexpr uint32_t kHeight = 64;
constexpr int kNumFrames = 4;
constexpr size_t kFrameSize = kWidth * kHeight * 3 / 2;

// The odd-dimension clips: chroma planes are floored to 32x16.
constexpr uint32_t kOddWidth = 65;
constexpr uint32_t kOddHeight = 33;
constexpr size_t kOddFrameSize = kOddWidth * kOddHeight + 2 * 32 * 16;
static_assert(I420FrameSize(kOddWidth, kOddHeight) == kOddFrameSize);
static_assert(I420FrameSize(kWidth, kHeight) == kFrameSize);

// Guest protocol version used by the C2 decoders (hostColorBufferId support).
constexpr uint32_t kVersion200 = 200;
constexpr uint32_t kVersion100 = 100;

// Slot layout, see MediaCodecCore.
constexpr uint32_t kSlot = 3;
constexpr size_t kReturnOffset = 256;
constexpr size_t kInputOffset = 4096;
constexpr size_t kOutputOffset = 4096 + 512 * 1024;

constexpr int32_t kNoColorBuffer = -1;
constexpr uint32_t kColorBufferHandle = 7;

constexpr uint32_t kVpxImgFmtI420 = 0x102;

uint64_t Fnv1a64(const uint8_t* data, size_t size) {
    uint64_t hash = 0xcbf29ce484222325ULL;
    for (size_t i = 0; i < size; ++i) {
        hash ^= data[i];
        hash *= 0x100000001b3ULL;
    }
    return hash;
}

std::vector<uint8_t> ReadFile(const std::string& name) {
    return goldfish::media::testing::LoadTestDataFile(name);
}

std::vector<std::vector<uint8_t>> SplitAnnexB(const std::vector<uint8_t>& stream) {
    return goldfish::media::testing::SplitAnnexBNalus(stream);
}

std::vector<std::vector<uint8_t>> SplitIvf(const std::vector<uint8_t>& file) {
    return goldfish::media::testing::SplitIvfPackets(file);
}

struct Upload {
    uint32_t handle;
    uint32_t width;
    uint32_t height;
    uint64_t checksum;
    MediaColorMetadata meta;
};

class FakeMediaFrameSink : public MediaFrameSink {
  public:
    absl::Status UploadI420(uint32_t handle, uint32_t width, uint32_t height, const uint8_t* i420,
                            size_t size, const MediaColorMetadata& meta) override {
        EXPECT_EQ(size, I420FrameSize(width, height));
        uploads.push_back(Upload{handle, width, height, Fnv1a64(i420, size), meta});
        return absl::OkStatus();
    }

    std::vector<Upload> uploads;
};

struct DecodedFrame {
    uint32_t width;
    uint32_t height;
    uint64_t pts;
    uint64_t checksum;
    std::vector<uint8_t> i420;
};

struct Clip {
    const char* name;
    MediaCodecType codec;
    std::vector<std::vector<uint8_t>> packets;
    uint32_t width = kWidth;
    uint32_t height = kHeight;
};

Clip LoadClip(const char* name, MediaCodecType codec, uint32_t width = kWidth,
              uint32_t height = kHeight) {
    const std::vector<uint8_t> file = ReadFile(name);
    const bool ivf = codec == MediaCodecType::VP8Codec || codec == MediaCodecType::VP9Codec ||
                     codec == MediaCodecType::Av1Codec;
    return Clip{name, codec, ivf ? SplitIvf(file) : SplitAnnexB(file), width, height};
}

int FfmpegHelperType(MediaCodecType codec) {
    switch (codec) {
    case MediaCodecType::H264Codec:
        return 264;
    case MediaCodecType::HevcCodec:
        return 265;
    case MediaCodecType::VP8Codec:
        return 8;
    case MediaCodecType::VP9Codec:
        return 9;
    case MediaCodecType::Av1Codec:
        return 1;
    default:
        return 0;
    }
}

// Writes parameter blocks the way the guest's goldfish_media_utils does and
// pings the core.
class GuestDriver {
  public:
    GuestDriver(MediaCodecCore* core, MediaCodecType codec, uint32_t version, uint32_t slot = kSlot,
                size_t region_size = 0, uint32_t width = kWidth, uint32_t height = kHeight)
            : core_(core)
            , codec_(codec)
            , version_(version)
            , slot_(slot)
            , width_(width)
            , height_(height)
            , region_(region_size != 0
                              ? region_size
                              : (static_cast<size_t>(slot) + 1U) * MediaCodecCore::kSlotSize) {}

    GuestDriver(MediaCodecCore* core, const Clip& clip, uint32_t version)
            : GuestDriver(core, clip.codec, version, kSlot, 0, clip.width, clip.height) {}

    // Bytes addressable from the slot base, the bound the host applies to
    // the guest's offsets.
    size_t Capacity() const {
        return region_.size() - static_cast<size_t>(slot_) * MediaCodecCore::kSlotSize;
    }

    bool IsVpx() const {
        return codec_ == MediaCodecType::VP8Codec || codec_ == MediaCodecType::VP9Codec ||
               codec_ == MediaCodecType::Av1Codec;
    }

    void InitContext() {
        WriteInitContextParams();
        Ping(MediaOperation::InitContext);
        if (!IsVpx()) {
            id_ = ReadReturn<uint64_t>(0);
            ASSERT_NE(id_, 0U);
        }
    }

    // InitContext telling the core the region is only `region_size` bytes
    // (at most the real allocation). Returns the host decoder id from the
    // return block, 0 when the ping was dropped (H.264 / HEVC only).
    uint64_t InitContextWithRegionSize(size_t region_size) {
        EXPECT_LE(region_size, region_.size());
        WriteInitContextParams();
        const uint64_t metadata = (static_cast<uint64_t>(codec_) << 56) |
                                  (static_cast<uint64_t>(slot_) << 8) |
                                  static_cast<uint64_t>(MediaOperation::InitContext);
        core_->HandlePing(metadata, region_.data(), region_size);
        return ReadReturn<uint64_t>(0);
    }

    void DecodeImage(const std::vector<uint8_t>& packet, uint64_t pts) {
        ASSERT_LE(packet.size(), kOutputOffset - kInputOffset);
        std::memcpy(Slot() + kInputOffset, packet.data(), packet.size());
        DecodeImageAt(kInputOffset, packet.size(), pts);
        if (!IsVpx()) {
            EXPECT_EQ(ReadReturn<uint64_t>(0), packet.size());
            EXPECT_EQ(ReadReturn<int32_t>(8), 0);
        }
    }

    // Copies `bytes` into the slot at `offset` (inside the region).
    void WriteData(uint64_t offset, const std::vector<uint8_t>& bytes) {
        ASSERT_LE(offset, Capacity());
        ASSERT_LE(bytes.size(), Capacity() - offset);
        std::memcpy(Slot() + offset, bytes.data(), bytes.size());
    }

    // DecodeImage with a raw (possibly hostile) data offset and size; the
    // caller inspects the return block.
    void DecodeImageAt(uint64_t data_offset, uint64_t size, uint64_t pts) {
        ClearParams();
        WriteParam<uint64_t>(0, id_);
        WriteParam<uint64_t>(8, data_offset);
        WriteParam<uint64_t>(16, size);
        WriteParam<uint64_t>(24, pts);
        Ping(MediaOperation::DecodeImage);
    }

    // The H.264 / HEVC DecodeImage return block: consumed bytes and error code.
    std::pair<uint64_t, int32_t> DecodeImageResult() {
        return {ReadReturn<uint64_t>(0), ReadReturn<int32_t>(8)};
    }

    // Returns false when the host has no frame; otherwise the frame data was
    // either copied to the output area (color_buffer < 0 or no sink) or
    // uploaded to the sink.
    bool GetImage(int32_t color_buffer, DecodedFrame* frame) {
        std::memset(Slot() + kOutputOffset, 0, I420FrameSize(width_, height_));
        return GetImageAt(kOutputOffset, color_buffer, frame);
    }

    // GetImage with a raw (possibly hostile) output offset.
    bool GetImageAt(uint64_t output_offset, int32_t color_buffer, DecodedFrame* frame) {
        ClearParams();
        WriteParam<uint64_t>(0, id_);
        if (IsVpx()) {
            WriteParam<uint64_t>(8, width_);    // outputBufferWidth
            WriteParam<uint64_t>(16, height_);  // outputBufferHeight
            WriteParam<uint64_t>(24, width_);
            WriteParam<uint64_t>(32, height_);
            WriteParam<uint64_t>(40, 1);  // bpp
            WriteParam<int32_t>(48, color_buffer);
            WriteParam<uint64_t>(56, output_offset);
            Ping(MediaOperation::GetImage);
            const int32_t err = ReadReturn<int32_t>(0);
            if (err != 0) {
                EXPECT_EQ(err, 1);
                return false;
            }
            EXPECT_EQ(ReadReturn<uint32_t>(8), kVpxImgFmtI420);
            frame->width = ReadReturn<uint32_t>(16);
            frame->height = ReadReturn<uint32_t>(24);
            frame->pts = ReadReturn<uint64_t>(32);
        } else {
            WriteParam<uint64_t>(8, output_offset);
            WriteParam<int32_t>(16, color_buffer);
            Ping(MediaOperation::GetImage);
            const int32_t err = ReadReturn<int32_t>(0);
            if (err < 0) {
                EXPECT_EQ(err, -1);  // Err::NoDecodedFrame
                return false;
            }
            frame->width = ReadReturn<uint32_t>(8);
            frame->height = ReadReturn<uint32_t>(16);
            frame->pts = ReadReturn<uint64_t>(24);
            EXPECT_EQ(static_cast<size_t>(err), I420FrameSize(frame->width, frame->height));
        }
        const size_t size = I420FrameSize(frame->width, frame->height);
        if (output_offset <= Capacity() && size <= Capacity() - output_offset) {
            frame->i420.assign(Slot() + output_offset, Slot() + output_offset + size);
        } else {
            frame->i420.clear();  // GPU path; nothing was written to the slot.
        }
        frame->checksum = Fnv1a64(frame->i420.data(), frame->i420.size());
        return true;
    }

    std::vector<DecodedFrame> DrainFrames(int32_t color_buffer) {
        std::vector<DecodedFrame> frames;
        DecodedFrame frame;
        while (GetImage(color_buffer, &frame)) {
            frames.push_back(std::move(frame));
            frame = DecodedFrame{};
        }
        return frames;
    }

    void Flush() {
        ClearParams();
        WriteParam<uint64_t>(0, id_);
        Ping(MediaOperation::Flush);
    }

    void SendMetadata(uint64_t primaries, uint64_t range, uint64_t transfer) {
        ClearParams();
        WriteParam<uint64_t>(0, id_);
        WriteParam<uint64_t>(8, 1);  // type
        WriteParam<uint64_t>(16, primaries);
        WriteParam<uint64_t>(24, range);
        WriteParam<uint64_t>(32, transfer);
        Ping(MediaOperation::SendMetadata);
    }

    void DestroyContext() {
        ClearParams();
        WriteParam<uint64_t>(0, id_);
        Ping(MediaOperation::DestroyContext);
    }

    // Feeds packets [begin, end) one by one, collecting whatever frames the
    // host makes available after each.
    void Feed(const Clip& clip, size_t begin, size_t end, int32_t color_buffer,
              std::vector<DecodedFrame>* frames) {
        for (size_t i = begin; i < end; ++i) {
            DecodeImage(clip.packets[i], 1000 * (i + 1));
            for (DecodedFrame& f : DrainFrames(color_buffer)) {
                frames->push_back(std::move(f));
            }
        }
    }

    void SetCore(MediaCodecCore* core) { core_ = core; }

  private:
    uint8_t* Slot() { return region_.data() + (static_cast<size_t>(slot_) << 20); }

    void WriteInitContextParams() {
        ClearParams();
        if (IsVpx()) {
            id_ = 0x5a5a1234;  // chosen by the guest
            WriteParam<uint64_t>(0, id_);
            WriteParam<uint32_t>(8, version_);
        } else {
            WriteParam<uint32_t>(0, version_);
            WriteParam<uint32_t>(8, width_);
            WriteParam<uint32_t>(16, height_);
            WriteParam<uint32_t>(24, width_);
            WriteParam<uint32_t>(32, height_);
            WriteParam<uint8_t>(40, 0);  // YUV420P
        }
    }

    void ClearParams() { std::memset(Slot(), 0, kInputOffset); }

    template <class T>
    void WriteParam(size_t offset, T value) {
        std::memcpy(Slot() + offset, &value, sizeof(value));
    }

    template <class T>
    T ReadReturn(size_t offset) {
        T value;
        std::memcpy(&value, Slot() + kReturnOffset + offset, sizeof(value));
        return value;
    }

    void Ping(MediaOperation op) {
        const uint64_t metadata = (static_cast<uint64_t>(codec_) << 56) |
                                  (static_cast<uint64_t>(slot_) << 8) | static_cast<uint64_t>(op);
        core_->HandlePing(metadata, region_.data(), region_.size());
    }

    MediaCodecCore* core_;
    const MediaCodecType codec_;
    const uint32_t version_;
    const uint32_t slot_;
    const uint32_t width_;
    const uint32_t height_;
    uint64_t id_ = 0;
    std::vector<uint8_t> region_;
};

void ExpectSaneFrame(const DecodedFrame& frame, uint32_t width = kWidth,
                     uint32_t height = kHeight) {
    EXPECT_EQ(frame.width, width);
    EXPECT_EQ(frame.height, height);
    ASSERT_EQ(frame.i420.size(), I420FrameSize(width, height));
    bool y_nonzero = false;
    bool y_varies = false;
    for (size_t i = 0; i < static_cast<size_t>(width) * height; ++i) {
        y_nonzero |= frame.i420[i] != 0;
        y_varies |= frame.i420[i] != frame.i420[0];
    }
    EXPECT_TRUE(y_nonzero) << "Y plane is all zero";
    EXPECT_TRUE(y_varies) << "Y plane is flat";
}

// Decodes a whole clip and returns the frames; `color_buffer` selects guest
// CPU rendering (< 0) or host GPU rendering through the sink (>= 0).
std::vector<DecodedFrame> DecodeClip(const Clip& clip, MediaFrameSink* sink, uint32_t version,
                                     int32_t color_buffer) {
    MediaCodecCore core(sink);
    GuestDriver guest(&core, clip, version);
    guest.InitContext();
    std::vector<DecodedFrame> frames;
    guest.Feed(clip, 0, clip.packets.size(), color_buffer, &frames);
    guest.Flush();
    for (DecodedFrame& f : guest.DrainFrames(color_buffer)) {
        frames.push_back(std::move(f));
    }
    guest.DestroyContext();
    return frames;
}

class MediaDecoderClipTest
        : public ::testing::TestWithParam<std::pair<const char*, MediaCodecType>> {
  protected:
    Clip clip_ = LoadClip(GetParam().first, GetParam().second);
};

TEST_P(MediaDecoderClipTest, GuestCpuRendering) {
    const std::vector<DecodedFrame> frames =
            DecodeClip(clip_, nullptr, kVersion200, kNoColorBuffer);
    ASSERT_THAT(frames, SizeIs(kNumFrames));
    for (int i = 0; i < kNumFrames; ++i) {
        ExpectSaneFrame(frames[i]);
        printf("[checksum] %s frame %d pts %llu fnv1a64 %016llx\n", clip_.name, i,
               static_cast<unsigned long long>(frames[i].pts),
               static_cast<unsigned long long>(frames[i].checksum));
    }
    // Frames of these clips differ from each other.
    EXPECT_NE(frames[0].checksum, frames[1].checksum);
}

TEST_P(MediaDecoderClipTest, LegacyVersion100AlwaysCopiesToGuest) {
    FakeMediaFrameSink sink;
    const std::vector<DecodedFrame> frames = DecodeClip(clip_, &sink, kVersion100, kNoColorBuffer);
    ASSERT_THAT(frames, SizeIs(kNumFrames));
    EXPECT_THAT(sink.uploads, SizeIs(0));
    for (const DecodedFrame& frame : frames) {
        ExpectSaneFrame(frame);
    }
}

TEST_P(MediaDecoderClipTest, HostGpuRenderingUploadsToSink) {
    const std::vector<DecodedFrame> cpu_frames =
            DecodeClip(clip_, nullptr, kVersion200, kNoColorBuffer);
    ASSERT_THAT(cpu_frames, SizeIs(kNumFrames));

    FakeMediaFrameSink sink;
    const std::vector<DecodedFrame> gpu_frames =
            DecodeClip(clip_, &sink, kVersion200, kColorBufferHandle);
    ASSERT_THAT(gpu_frames, SizeIs(kNumFrames));
    ASSERT_THAT(sink.uploads, SizeIs(kNumFrames));
    for (int i = 0; i < kNumFrames; ++i) {
        EXPECT_EQ(sink.uploads[i].handle, kColorBufferHandle);
        EXPECT_EQ(sink.uploads[i].width, kWidth);
        EXPECT_EQ(sink.uploads[i].height, kHeight);
        // The sink saw the same pixels the CPU path copies to the guest.
        EXPECT_EQ(sink.uploads[i].checksum, cpu_frames[i].checksum) << "frame " << i;
        EXPECT_EQ(gpu_frames[i].pts, cpu_frames[i].pts);
        // Nothing was written to the slot's output area.
        EXPECT_NE(gpu_frames[i].checksum, cpu_frames[i].checksum) << "frame " << i;
    }
}

// When the guest asked for host GPU rendering and no sink can take the frame
// (-gpu off), the host reports "no frame" rather than ret > 0 with nothing
// rendered: the guest never reads the output area in that mode and would
// display whatever the color buffer held. The decoder stays usable.
TEST_P(MediaDecoderClipTest, HostGpuRenderingWithoutSinkDropsFrames) {
    const std::vector<DecodedFrame> cpu_frames =
            DecodeClip(clip_, nullptr, kVersion200, kNoColorBuffer);
    ASSERT_THAT(cpu_frames, SizeIs(kNumFrames));

    MediaCodecCore core(nullptr);
    GuestDriver guest(&core, clip_, kVersion200);
    guest.InitContext();
    std::vector<DecodedFrame> frames;
    guest.Feed(clip_, 0, clip_.packets.size(), kColorBufferHandle, &frames);
    guest.Flush();
    for (DecodedFrame& f : guest.DrainFrames(kColorBufferHandle)) {
        frames.push_back(std::move(f));
    }
    EXPECT_THAT(frames, SizeIs(0));

    // Guest CPU rendering afterwards delivers the frames again.
    guest.Feed(clip_, 0, clip_.packets.size(), kNoColorBuffer, &frames);
    guest.Flush();
    for (DecodedFrame& f : guest.DrainFrames(kNoColorBuffer)) {
        frames.push_back(std::move(f));
    }
    ASSERT_THAT(frames, SizeIs(kNumFrames));
    for (int i = 0; i < kNumFrames; ++i) {
        EXPECT_EQ(frames[i].checksum, cpu_frames[i].checksum) << "frame " << i;
    }
    guest.DestroyContext();
}

// A sink that rejects the upload has the same effect as no sink.
TEST_P(MediaDecoderClipTest, FailingSinkUploadDropsFrame) {
    class RejectingSink : public MediaFrameSink {
      public:
        absl::Status UploadI420(uint32_t, uint32_t, uint32_t, const uint8_t*, size_t,
                                const MediaColorMetadata&) override {
            ++calls;
            return absl::InternalError("upload failed");
        }
        int calls = 0;
    } sink;
    const std::vector<DecodedFrame> frames =
            DecodeClip(clip_, &sink, kVersion200, kColorBufferHandle);
    EXPECT_THAT(frames, SizeIs(0));
    EXPECT_EQ(sink.calls, kNumFrames);
}

TEST_P(MediaDecoderClipTest, SnapshotRoundTrip) {
    const std::vector<DecodedFrame> reference =
            DecodeClip(clip_, nullptr, kVersion200, kNoColorBuffer);
    ASSERT_THAT(reference, SizeIs(kNumFrames));

    FakeMediaFrameSink sink;
    auto core = std::make_unique<MediaCodecCore>(&sink);
    GuestDriver guest(core.get(), clip_.codec, kVersion200);
    guest.InitContext();

    // Decode until two frames came out.
    std::vector<DecodedFrame> frames;
    size_t next_packet = 0;
    while (frames.size() < 2 && next_packet < clip_.packets.size()) {
        guest.Feed(clip_, next_packet, next_packet + 1, kNoColorBuffer, &frames);
        ++next_packet;
    }
    ASSERT_THAT(frames, SizeIs(2));

    archive::DequeArchive archive;
    core->Save(archive);
    core.reset();

    auto restored = std::make_unique<MediaCodecCore>(&sink);
    ASSERT_THAT(restored->Load(archive), IsOk());
    EXPECT_TRUE(archive.Empty()) << archive.Size() << " trailing bytes";
    guest.SetCore(restored.get());

    // The remaining packets decode against the restored decoder state.
    guest.Feed(clip_, next_packet, clip_.packets.size(), kNoColorBuffer, &frames);
    guest.Flush();
    for (DecodedFrame& f : guest.DrainFrames(kNoColorBuffer)) {
        frames.push_back(std::move(f));
    }
    guest.DestroyContext();

    ASSERT_THAT(frames, SizeIs(kNumFrames));
    for (int i = 0; i < kNumFrames; ++i) {
        EXPECT_EQ(frames[i].checksum, reference[i].checksum) << "frame " << i;
        EXPECT_EQ(frames[i].pts, reference[i].pts) << "frame " << i;
    }
}

TEST_P(MediaDecoderClipTest, SnapshotKeepsUnfetchedFrames) {
    FakeMediaFrameSink sink;
    auto core = std::make_unique<MediaCodecCore>(&sink);
    GuestDriver guest(core.get(), clip_.codec, kVersion200);
    guest.InitContext();
    // Decode everything but fetch nothing before the snapshot.
    for (size_t i = 0; i < clip_.packets.size(); ++i) {
        guest.DecodeImage(clip_.packets[i], 1000 * (i + 1));
    }
    guest.Flush();

    archive::DequeArchive archive;
    core->Save(archive);
    core.reset();

    auto restored = std::make_unique<MediaCodecCore>(&sink);
    ASSERT_THAT(restored->Load(archive), IsOk());
    guest.SetCore(restored.get());

    const std::vector<DecodedFrame> frames = guest.DrainFrames(kColorBufferHandle);
    ASSERT_THAT(frames, SizeIs(kNumFrames));
    EXPECT_THAT(sink.uploads, SizeIs(kNumFrames));
    guest.DestroyContext();
}

// A hostile DecodeImage offset / size never makes the host read outside the
// shared region (ASAN guards the region's end): the packet is rejected and
// the decoder keeps working.
TEST_P(MediaDecoderClipTest, DecodeImageOutsideRegionIsRejected) {
    MediaCodecCore core(nullptr);
    GuestDriver guest(&core, clip_.codec, kVersion200);
    guest.InitContext();
    const uint64_t capacity = guest.Capacity();
    const std::vector<uint8_t>& packet = clip_.packets[0];

    struct Case {
        const char* name;
        uint64_t offset;
        uint64_t size;
    };
    const Case cases[] = {
        {"offset past the region", capacity + 1, packet.size()},
        {"offset at the region end, size 1", capacity, 1},
        {"size past the region", kInputOffset, capacity - kInputOffset + 1},
        {"size larger than the region", kInputOffset, capacity + 1},
        {"offset + size wraps around", std::numeric_limits<uint64_t>::max() - 16, 64},
        {"size wraps around", 16, std::numeric_limits<uint64_t>::max()},
    };
    for (const Case& c : cases) {
        SCOPED_TRACE(c.name);
        guest.DecodeImageAt(c.offset, c.size, /*pts=*/1);
        if (!guest.IsVpx()) {
            const auto [consumed, error] = guest.DecodeImageResult();
            EXPECT_EQ(consumed, 0U);
            EXPECT_EQ(error, -4);  // Err::NALUIgnored
        }
        DecodedFrame frame;
        EXPECT_FALSE(guest.GetImage(kNoColorBuffer, &frame));
    }

    // Data ending exactly at the region's end is fine.
    guest.WriteData(capacity - packet.size(), packet);
    guest.DecodeImageAt(capacity - packet.size(), packet.size(), /*pts=*/1);
    if (!guest.IsVpx()) {
        EXPECT_EQ(guest.DecodeImageResult().first, packet.size());
    }
    guest.DrainFrames(kNoColorBuffer);  // a VPX key frame already yields one

    // The decoder is still usable afterwards.
    std::vector<DecodedFrame> frames;
    guest.Feed(clip_, 0, clip_.packets.size(), kNoColorBuffer, &frames);
    guest.Flush();
    for (DecodedFrame& f : guest.DrainFrames(kNoColorBuffer)) {
        frames.push_back(std::move(f));
    }
    ASSERT_THAT(frames, SizeIs(kNumFrames));
    ExpectSaneFrame(frames[0]);
    guest.DestroyContext();
}

// A GetImage output offset the frame does not fit behind is reported as "no
// frame" and the frame is dropped, so the guest does not spin on a frame it
// can never fetch; a frame ending exactly at the region's end is delivered.
TEST_P(MediaDecoderClipTest, GetImageOutsideRegionDiscardsFrame) {
    const std::vector<DecodedFrame> reference =
            DecodeClip(clip_, nullptr, kVersion200, kNoColorBuffer);
    ASSERT_THAT(reference, SizeIs(kNumFrames));

    MediaCodecCore core(nullptr);
    GuestDriver guest(&core, clip_.codec, kVersion200);
    guest.InitContext();
    for (size_t i = 0; i < clip_.packets.size(); ++i) {
        guest.DecodeImage(clip_.packets[i], 1000 * (i + 1));
    }
    guest.Flush();
    const uint64_t capacity = guest.Capacity();

    // Each rejected GetImage costs one frame.
    const uint64_t bad_offsets[] = {capacity - kFrameSize + 1, capacity,
                                    std::numeric_limits<uint64_t>::max() - kFrameSize + 1,
                                    std::numeric_limits<uint64_t>::max()};
    int dropped = 0;
    for (const uint64_t offset : bad_offsets) {
        SCOPED_TRACE(absl::StrCat("offset ", offset));
        DecodedFrame frame;
        EXPECT_FALSE(guest.GetImageAt(offset, kNoColorBuffer, &frame));
        ++dropped;
        if (dropped == kNumFrames - 1) {
            break;
        }
    }

    // The last frame ends exactly at the region's end.
    DecodedFrame frame;
    ASSERT_TRUE(guest.GetImageAt(capacity - kFrameSize, kNoColorBuffer, &frame));
    EXPECT_EQ(frame.pts, reference[dropped].pts);
    EXPECT_EQ(frame.checksum, reference[dropped].checksum);
    EXPECT_FALSE(guest.GetImage(kNoColorBuffer, &frame));

    // Decoding continues.
    std::vector<DecodedFrame> frames;
    guest.Feed(clip_, 0, clip_.packets.size(), kNoColorBuffer, &frames);
    guest.Flush();
    for (DecodedFrame& f : guest.DrainFrames(kNoColorBuffer)) {
        frames.push_back(std::move(f));
    }
    ASSERT_THAT(frames, SizeIs(kNumFrames));
    EXPECT_EQ(frames[0].checksum, reference[0].checksum);
    guest.DestroyContext();
}

// The host GPU path does not touch the output area, so an unusable output
// offset does not matter there.
TEST_P(MediaDecoderClipTest, GetImageToGpuIgnoresOutputOffset) {
    FakeMediaFrameSink sink;
    MediaCodecCore core(&sink);
    GuestDriver guest(&core, clip_.codec, kVersion200);
    guest.InitContext();
    for (size_t i = 0; i < clip_.packets.size(); ++i) {
        guest.DecodeImage(clip_.packets[i], 1000 * (i + 1));
    }
    guest.Flush();
    DecodedFrame frame;
    int frames = 0;
    while (guest.GetImageAt(std::numeric_limits<uint64_t>::max(), kColorBufferHandle, &frame)) {
        ++frames;
    }
    EXPECT_EQ(frames, kNumFrames);
    EXPECT_THAT(sink.uploads, SizeIs(kNumFrames));
    guest.DestroyContext();
}

INSTANTIATE_TEST_SUITE_P(
        AllCodecs, MediaDecoderClipTest,
        ::testing::Values(std::make_pair("test_64x64_4f.h264", MediaCodecType::H264Codec),
                          std::make_pair("test_64x64_4f.h265", MediaCodecType::HevcCodec),
                          std::make_pair("test_64x64_4f_10bit.h265", MediaCodecType::HevcCodec),
                          std::make_pair("test_64x64_4f.vp8.ivf", MediaCodecType::VP8Codec),
                          std::make_pair("test_64x64_4f.vp9.ivf", MediaCodecType::VP9Codec),
                          std::make_pair("test_64x64_4f.av1.ivf", MediaCodecType::Av1Codec)),
        [](const ::testing::TestParamInfo<MediaDecoderClipTest::ParamType>& info) {
            std::string name = info.param.first;
            for (char& c : name) {
                if (c == '.') {
                    c = '_';
                }
            }
            return name;
        });

TEST(MediaCodecCoreTest, MetadataDecoding) {
    const uint64_t metadata = (static_cast<uint64_t>(MediaCodecType::HevcCodec) << 56) |
                              (static_cast<uint64_t>(17) << 8) |
                              static_cast<uint64_t>(MediaOperation::GetImage);
    EXPECT_EQ(MediaCodecCore::CodecTypeOf(metadata), MediaCodecType::HevcCodec);
    EXPECT_EQ(MediaCodecCore::OperationOf(metadata), MediaOperation::GetImage);
    EXPECT_EQ(MediaCodecCore::SlotOf(metadata), 17U);
    EXPECT_EQ(MediaCodecCore::CodecTypeOf(0xFFULL << 56), MediaCodecType::Max);
    EXPECT_EQ(MediaCodecCore::OperationOf(0xFF), MediaOperation::Max);
}

TEST(MediaCodecCoreTest, RejectsBadPings) {
    MediaCodecCore core(nullptr);
    std::vector<uint8_t> region(MediaCodecCore::kRegionSize);
    // Unknown codec, out of range slot and unknown op are ignored.
    core.HandlePing(static_cast<uint64_t>(MediaCodecType::Max) << 56, region.data(), region.size());
    core.HandlePing((static_cast<uint64_t>(MediaCodecType::H264Codec) << 56) | (32ULL << 8),
                    region.data(), region.size());
    core.HandlePing((static_cast<uint64_t>(MediaCodecType::H264Codec) << 56) |
                            static_cast<uint64_t>(MediaOperation::Max),
                    region.data(), region.size());
    core.HandlePing(static_cast<uint64_t>(MediaCodecType::H264Codec) << 56, nullptr, region.size());
    // Operations on decoder ids that do not exist are ignored too.
    for (const MediaCodecType codec :
         {MediaCodecType::H264Codec, MediaCodecType::HevcCodec, MediaCodecType::VP8Codec}) {
        for (uint8_t op = 1; op < static_cast<uint8_t>(MediaOperation::Max); ++op) {
            core.HandlePing((static_cast<uint64_t>(codec) << 56) | op, region.data(),
                            region.size());
        }
    }
}

// A slot whose 1 MiB does not lie entirely inside the shared region is
// never touched, even for its parameter block.
TEST(MediaCodecCoreTest, RejectsSlotOutsideRegion) {
    constexpr uint32_t kLastSlot = MediaCodecCore::kNumSlots - 1;
    MediaCodecCore core(nullptr);
    {
        // A region of exactly 32 slots (no trailing page) still fits slot 31.
        GuestDriver guest(&core, MediaCodecType::H264Codec, kVersion200, kLastSlot,
                          MediaCodecCore::kNumSlots * MediaCodecCore::kSlotSize);
        EXPECT_EQ(guest.Capacity(), MediaCodecCore::kSlotSize);
        guest.InitContext();  // asserts a decoder id came back
        guest.DestroyContext();
    }
    for (const size_t region_size :
         {MediaCodecCore::kNumSlots * MediaCodecCore::kSlotSize - 1,
          kLastSlot * MediaCodecCore::kSlotSize, MediaCodecCore::kSlotSize, size_t{0}}) {
        SCOPED_TRACE(absl::StrCat("region of ", region_size, " bytes"));
        // The slot is (partly) outside the region: the ping is dropped and the
        // return block stays untouched. ASAN guards the region's end.
        GuestDriver guest(&core, MediaCodecType::H264Codec, kVersion200, kLastSlot,
                          MediaCodecCore::kNumSlots * MediaCodecCore::kSlotSize);
        EXPECT_EQ(guest.InitContextWithRegionSize(region_size), 0U);
    }
}

TEST(MediaCodecCoreTest, SendMetadataReachesSink) {
    const Clip clip = LoadClip("test_64x64_4f.h264", MediaCodecType::H264Codec);
    FakeMediaFrameSink sink;
    MediaCodecCore core(&sink);
    GuestDriver guest(&core, clip.codec, kVersion200);
    guest.InitContext();
    guest.SendMetadata(/*primaries=*/1, /*range=*/2, /*transfer=*/3);
    std::vector<DecodedFrame> frames;
    guest.Feed(clip, 0, clip.packets.size(), kColorBufferHandle, &frames);
    guest.Flush();
    for (DecodedFrame& f : guest.DrainFrames(kColorBufferHandle)) {
        frames.push_back(std::move(f));
    }
    ASSERT_THAT(sink.uploads, SizeIs(kNumFrames));
    EXPECT_EQ(sink.uploads[0].meta.primaries, 1U);
    EXPECT_EQ(sink.uploads[0].meta.transfer, 3U);
    guest.DestroyContext();
}

// BT.2020 (primaries 6), full-range BT.709 and the HDR transfers (PQ 6,
// HLG 7: the matrix only depends on primaries and range) are forwarded to
// the sink as sent; unsupported primaries / ranges are ignored and the
// previous aspects stay.
TEST(MediaCodecCoreTest, Bt2020AndFullRange709MetadataReachSinkUnchanged) {
    struct Case {
        MediaCodecType codec;
        const char* clip;
        uint64_t primaries;
        uint64_t range;
        uint64_t transfer;
    };
    const Case cases[] = {
        {MediaCodecType::HevcCodec, "test_64x64_4f.h265", 6, 2, 3},
        {MediaCodecType::HevcCodec, "test_64x64_4f.h265", 6, 1, 3},
        {MediaCodecType::HevcCodec, "test_64x64_4f.h265", 6, 2, 6},  // BT.2020 PQ
        {MediaCodecType::HevcCodec, "test_64x64_4f.h265", 6, 2, 7},  // BT.2020 HLG
        {MediaCodecType::H264Codec, "test_64x64_4f.h264", 6, 2, 3},
        {MediaCodecType::H264Codec, "test_64x64_4f.h264", 1, 1, 3},
        {MediaCodecType::VP9Codec, "test_64x64_4f.vp9.ivf", 6, 2, 3},
        {MediaCodecType::VP9Codec, "test_64x64_4f.vp9.ivf", 6, 2, 6},
    };
    for (const Case& c : cases) {
        SCOPED_TRACE(absl::StrCat(c.clip, " primaries ", c.primaries, " range ", c.range,
                                  " transfer ", c.transfer));
        const Clip clip = LoadClip(c.clip, c.codec);
        FakeMediaFrameSink sink;
        MediaCodecCore core(&sink);
        GuestDriver guest(&core, clip.codec, kVersion200);
        guest.InitContext();
        guest.SendMetadata(c.primaries, c.range, c.transfer);
        // Unsupported primaries or ranges must not replace it.
        guest.SendMetadata(/*primaries=*/9, /*range=*/2, /*transfer=*/3);
        guest.SendMetadata(/*primaries=*/4, /*range=*/0, /*transfer=*/3);
        guest.SendMetadata(/*primaries=*/4, /*range=*/3, /*transfer=*/1);
        std::vector<DecodedFrame> frames;
        guest.Feed(clip, 0, clip.packets.size(), kColorBufferHandle, &frames);
        guest.Flush();
        for (DecodedFrame& f : guest.DrainFrames(kColorBufferHandle)) {
            frames.push_back(std::move(f));
        }
        ASSERT_THAT(sink.uploads, SizeIs(kNumFrames));
        for (const Upload& u : sink.uploads) {
            EXPECT_EQ(u.meta.primaries, c.primaries);
            EXPECT_EQ(u.meta.transfer, c.transfer);
            // The range follows the bitstream's VUI once a frame is decoded
            // (these clips are flagged limited), so only check it is sane.
            EXPECT_TRUE(u.meta.range == 1U || u.meta.range == 2U);
        }
        guest.DestroyContext();
    }
}

// The 10-bit clip is the same content as the 8-bit one; after the host's
// YUV420P10LE -> I420 downconversion both decode to (nearly) the same pixels.
// This guards the stride handling of the 10-bit path.
TEST(MediaCodecCoreTest, TenBitHevcDownconvertsToI420) {
    const Clip clip8 = LoadClip("test_64x64_4f.h265", MediaCodecType::HevcCodec);
    const Clip clip10 = LoadClip("test_64x64_4f_10bit.h265", MediaCodecType::HevcCodec);
    const std::vector<DecodedFrame> frames8 =
            DecodeClip(clip8, nullptr, kVersion200, kNoColorBuffer);
    const std::vector<DecodedFrame> frames10 =
            DecodeClip(clip10, nullptr, kVersion200, kNoColorBuffer);
    ASSERT_THAT(frames8, SizeIs(kNumFrames));
    ASSERT_THAT(frames10, SizeIs(kNumFrames));
    for (int i = 0; i < kNumFrames; ++i) {
        ASSERT_EQ(frames10[i].i420.size(), kFrameSize);
        uint64_t total_diff = 0;
        int max_diff = 0;
        for (size_t p = 0; p < kFrameSize; ++p) {
            const int diff = std::abs(static_cast<int>(frames8[i].i420[p]) -
                                      static_cast<int>(frames10[i].i420[p]));
            total_diff += diff;
            max_diff = std::max(max_diff, diff);
        }
        const double mean_diff = static_cast<double>(total_diff) / kFrameSize;
        printf("[10bit] frame %d mean abs diff %.3f max %d\n", i, mean_diff, max_diff);
        EXPECT_LT(mean_diff, 4.0) << "frame " << i;
    }
}

// Mean absolute difference between two planes of the same size.
double MeanAbsDiff(const uint8_t* a, const uint8_t* b, size_t n) {
    uint64_t total = 0;
    for (size_t i = 0; i < n; ++i) {
        total += static_cast<uint64_t>(std::abs(static_cast<int>(a[i]) - static_cast<int>(b[i])));
    }
    return n == 0 ? 0.0 : static_cast<double>(total) / static_cast<double>(n);
}

// The I420 frame the odd-dimension clips were encoded from (see the
// generation command in testdata): a wrapping gradient per plane, in the
// host's floor-chroma layout.
std::vector<uint8_t> OddSourceFrame(int f) {
    std::vector<uint8_t> i420(kOddFrameSize);
    size_t k = 0;
    for (uint32_t y = 0; y < kOddHeight; ++y) {
        for (uint32_t x = 0; x < kOddWidth; ++x) {
            i420[k++] = static_cast<uint8_t>(x * 3 + y * 5 + f * 40);
        }
    }
    for (uint32_t y = 0; y < kOddHeight / 2; ++y) {
        for (uint32_t x = 0; x < kOddWidth / 2; ++x) {
            i420[k++] = static_cast<uint8_t>(128 + x * 4 - f * 20);
        }
    }
    for (uint32_t y = 0; y < kOddHeight / 2; ++y) {
        for (uint32_t x = 0; x < kOddWidth / 2; ++x) {
            i420[k++] = static_cast<uint8_t>(128 - y * 6 + f * 10);
        }
    }
    return i420;
}

// Compares a decoded odd-dimension frame plane by plane with the source it
// was encoded from. The gradients wrap, so lossy coding smears the edges:
// only the mean difference is bounded.
void ExpectCloseToOddSource(const DecodedFrame& frame, int f, double max_mean_diff) {
    ASSERT_EQ(frame.width, kOddWidth);
    ASSERT_EQ(frame.height, kOddHeight);
    ASSERT_EQ(frame.i420.size(), kOddFrameSize);
    const std::vector<uint8_t> src = OddSourceFrame(f);
    constexpr size_t kY = static_cast<size_t>(kOddWidth) * kOddHeight;
    constexpr size_t kC = I420ChromaPlaneSize(kOddWidth, kOddHeight);
    const double y = MeanAbsDiff(frame.i420.data(), src.data(), kY);
    const double u = MeanAbsDiff(frame.i420.data() + kY, src.data() + kY, kC);
    const double v = MeanAbsDiff(frame.i420.data() + kY + kC, src.data() + kY + kC, kC);
    printf("[odd] frame %d mean abs diff y %.2f u %.2f v %.2f\n", f, y, u, v);
    EXPECT_LT(y, max_mean_diff);
    EXPECT_LT(u, max_mean_diff);
    EXPECT_LT(v, max_mean_diff);
}

// A 65x33 4:2:0 clip: the host hands out the floor-chroma I420 layout the
// guest reads (Y 65x33, U and V 32x16), both to the guest and to the sink.
TEST(MediaCodecCoreTest, OddDimensionClipUsesFloorChromaLayout) {
    const Clip clip =
            LoadClip("test_65x33_4f.vp9.ivf", MediaCodecType::VP9Codec, kOddWidth, kOddHeight);
    const std::vector<DecodedFrame> cpu_frames =
            DecodeClip(clip, nullptr, kVersion200, kNoColorBuffer);
    ASSERT_THAT(cpu_frames, SizeIs(kNumFrames));
    for (int i = 0; i < kNumFrames; ++i) {
        ExpectSaneFrame(cpu_frames[i], kOddWidth, kOddHeight);
        ExpectCloseToOddSource(cpu_frames[i], i, /*max_mean_diff=*/6.0);
    }

    FakeMediaFrameSink sink;
    const std::vector<DecodedFrame> gpu_frames =
            DecodeClip(clip, &sink, kVersion200, kColorBufferHandle);
    ASSERT_THAT(gpu_frames, SizeIs(kNumFrames));
    ASSERT_THAT(sink.uploads, SizeIs(kNumFrames));
    for (int i = 0; i < kNumFrames; ++i) {
        EXPECT_EQ(sink.uploads[i].width, kOddWidth);
        EXPECT_EQ(sink.uploads[i].height, kOddHeight);
        EXPECT_EQ(sink.uploads[i].checksum, cpu_frames[i].checksum) << "frame " << i;
    }
}

// A 4:4:4 (odd-dimension) H.264 clip takes the libswscale fallback, which
// must produce the same floor-chroma layout without writing past the frame
// (ASAN guards the vector). Same source as the 4:2:0 clip.
TEST(MediaCodecCoreTest, NonYuv420ClipIsConvertedWithSwscale) {
    const Clip clip =
            LoadClip("test_65x33_4f_444.h264", MediaCodecType::H264Codec, kOddWidth, kOddHeight);
    const std::vector<DecodedFrame> frames = DecodeClip(clip, nullptr, kVersion200, kNoColorBuffer);
    ASSERT_THAT(frames, SizeIs(kNumFrames));
    for (int i = 0; i < kNumFrames; ++i) {
        ExpectSaneFrame(frames[i], kOddWidth, kOddHeight);
        ExpectCloseToOddSource(frames[i], i, /*max_mean_diff=*/6.0);
    }
    FakeMediaFrameSink sink;
    const std::vector<DecodedFrame> gpu_frames =
            DecodeClip(clip, &sink, kVersion200, kColorBufferHandle);
    ASSERT_THAT(gpu_frames, SizeIs(kNumFrames));
    ASSERT_THAT(sink.uploads, SizeIs(kNumFrames));
    for (int i = 0; i < kNumFrames; ++i) {
        EXPECT_EQ(sink.uploads[i].checksum, frames[i].checksum) << "frame " << i;
    }
}

// ffmpeg's matrix / primaries numbering is translated to Android's before it
// reaches the sink.
TEST(MediaCodecCoreTest, AvColorNumberingMapsToAndroidPrimaries) {
    // AVCOL_SPC_BT709, BT470BG, SMPTE170M, BT2020_NCL, BT2020_CL.
    EXPECT_EQ(AndroidPrimariesFromAvColorSpace(1), 1U);
    EXPECT_EQ(AndroidPrimariesFromAvColorSpace(5), 4U);
    EXPECT_EQ(AndroidPrimariesFromAvColorSpace(6), 4U);
    EXPECT_EQ(AndroidPrimariesFromAvColorSpace(9), 6U);
    EXPECT_EQ(AndroidPrimariesFromAvColorSpace(10), 6U);
    // Unspecified, RGB, FCC, SMPTE240M, YCGCO: no matrix to pick.
    for (const uint32_t other : {0U, 2U, 4U, 7U, 8U, 11U, 255U}) {
        EXPECT_EQ(AndroidPrimariesFromAvColorSpace(other), 0U) << other;
    }
    // AVCOL_PRI_BT709, BT470BG, SMPTE170M, BT2020.
    EXPECT_EQ(AndroidPrimariesFromAvColorPrimaries(1), 1U);
    EXPECT_EQ(AndroidPrimariesFromAvColorPrimaries(5), 4U);
    EXPECT_EQ(AndroidPrimariesFromAvColorPrimaries(6), 4U);
    EXPECT_EQ(AndroidPrimariesFromAvColorPrimaries(9), 6U);
    for (const uint32_t other : {0U, 2U, 4U, 7U, 8U, 10U, 255U}) {
        EXPECT_EQ(AndroidPrimariesFromAvColorPrimaries(other), 0U) << other;
    }
}

// A VP9 stream tagged BT.709 in its uncompressed header (ffmpeg colorspace
// AVCOL_SPC_BT709 = 1) selects Android primaries 1 at the sink; an untagged
// one keeps the default BT.601 (4). The old code passed the ffmpeg number
// through, which after the gfxstream matrix table change would have made a
// SMPTE 170M stream (6) render as BT.2020.
TEST(MediaCodecCoreTest, Vp9ColorSpaceSelectsAndroidPrimaries) {
    struct Case {
        const char* clip;
        uint32_t primaries;
    };
    for (const Case& c :
         {Case{"test_64x64_4f_bt709.vp9.ivf", 1}, Case{"test_64x64_4f.vp9.ivf", 4}}) {
        SCOPED_TRACE(c.clip);
        const Clip clip = LoadClip(c.clip, MediaCodecType::VP9Codec);
        FakeMediaFrameSink sink;
        const std::vector<DecodedFrame> frames =
                DecodeClip(clip, &sink, kVersion200, kColorBufferHandle);
        ASSERT_THAT(frames, SizeIs(kNumFrames));
        ASSERT_THAT(sink.uploads, SizeIs(kNumFrames));
        for (const Upload& u : sink.uploads) {
            EXPECT_EQ(u.meta.primaries, c.primaries);
            EXPECT_EQ(u.meta.range, 2U);
        }
    }
}

// VP8 bitstreams (RFC 6386) have no primaries/matrix or range signaling;
// ffmpeg's vp8 decoder fills in BT.470BG and MPEG limited range from the
// header's reserved/clamping bits. Container color aspects sent via
// SendMetadata() must not be overwritten by those defaults.
TEST(MediaCodecCoreTest, Vp8PreservesContainerColorMetadata) {
    const Clip clip = LoadClip("test_64x64_4f.vp8.ivf", MediaCodecType::VP8Codec);
    struct Case {
        uint64_t primaries;
        uint64_t range;
        uint64_t transfer;
    };
    const Case cases[] = {
        {4, 1, 3},  // BT.601 full range (e.g. WebM full-range VP8)
        {1, 2, 3},  // BT.709 limited range
        {1, 1, 3},  // BT.709 full range
    };
    for (const Case& c : cases) {
        SCOPED_TRACE(absl::StrCat("primaries ", c.primaries, " range ", c.range, " transfer ",
                                  c.transfer));
        FakeMediaFrameSink sink;
        MediaCodecCore core(&sink);
        GuestDriver guest(&core, clip.codec, kVersion200);
        guest.InitContext();
        guest.SendMetadata(c.primaries, c.range, c.transfer);
        std::vector<DecodedFrame> frames;
        guest.Feed(clip, 0, clip.packets.size(), kColorBufferHandle, &frames);
        guest.Flush();
        for (DecodedFrame& f : guest.DrainFrames(kColorBufferHandle)) {
            frames.push_back(std::move(f));
        }
        ASSERT_THAT(sink.uploads, SizeIs(kNumFrames));
        for (const Upload& u : sink.uploads) {
            EXPECT_EQ(u.meta.primaries, c.primaries);
            EXPECT_EQ(u.meta.range, c.range);
            EXPECT_EQ(u.meta.transfer, c.transfer);
        }
        guest.DestroyContext();
    }
}

// The HEVC packet list kept for snapshots restarts at every IRAP picture
// (the VPS / SPS / PPS are kept apart), so feeding the same GOP again and
// again does not grow the snapshot.
TEST(MediaCodecCoreTest, HevcSnapshotPacketListRestartsAtIrap) {
    const Clip clip = LoadClip("test_64x64_4f.h265", MediaCodecType::HevcCodec);
    const std::vector<DecodedFrame> reference =
            DecodeClip(clip, nullptr, kVersion200, kNoColorBuffer);
    ASSERT_THAT(reference, SizeIs(kNumFrames));

    // Parameter sets first (VPS, SPS, PPS; NAL unit types 32..34), then the
    // pictures.
    size_t first_picture = 0;
    while (first_picture < clip.packets.size()) {
        const std::vector<uint8_t>& nalu = clip.packets[first_picture];
        const size_t start = nalu[2] == 1 ? 3 : 4;
        const uint8_t type = (nalu[start] >> 1) & 0x3f;
        if (type < 32) {
            break;
        }
        ++first_picture;
    }
    ASSERT_GT(first_picture, 0U);
    ASSERT_LT(first_picture, clip.packets.size());

    auto snapshot_size_after_rounds = [&](int rounds) {
        MediaCodecCore core(nullptr);
        GuestDriver guest(&core, clip, kVersion200);
        guest.InitContext();
        std::vector<DecodedFrame> frames;
        guest.Feed(clip, 0, clip.packets.size(), kNoColorBuffer, &frames);
        for (int r = 1; r < rounds; ++r) {
            guest.Feed(clip, first_picture, clip.packets.size(), kNoColorBuffer, &frames);
        }
        guest.Flush();
        for (DecodedFrame& f : guest.DrainFrames(kNoColorBuffer)) {
            frames.push_back(std::move(f));
        }
        EXPECT_THAT(frames, SizeIs(static_cast<size_t>(kNumFrames) * rounds));
        archive::DequeArchive archive;
        core.Save(archive);
        return archive.Size();
    };
    const size_t one = snapshot_size_after_rounds(1);
    EXPECT_EQ(snapshot_size_after_rounds(5), one);

    // The restored decoder still has the parameter sets and decodes.
    MediaCodecCore core(nullptr);
    GuestDriver guest(&core, clip, kVersion200);
    guest.InitContext();
    std::vector<DecodedFrame> frames;
    guest.Feed(clip, 0, clip.packets.size(), kNoColorBuffer, &frames);
    guest.Feed(clip, first_picture, clip.packets.size(), kNoColorBuffer, &frames);
    archive::DequeArchive archive;
    core.Save(archive);
    MediaCodecCore restored(nullptr);
    ASSERT_THAT(restored.Load(archive), IsOk());
    guest.SetCore(&restored);
    guest.DrainFrames(kNoColorBuffer);  // frames the guest had not fetched
    frames.clear();
    guest.Feed(clip, first_picture, clip.packets.size(), kNoColorBuffer, &frames);
    guest.Flush();
    for (DecodedFrame& f : guest.DrainFrames(kNoColorBuffer)) {
        frames.push_back(std::move(f));
    }
    ASSERT_THAT(frames, SizeIs(kNumFrames));
    for (int i = 0; i < kNumFrames; ++i) {
        EXPECT_EQ(frames[i].checksum, reference[i].checksum) << "frame " << i;
    }
    guest.DestroyContext();
}

TEST(MediaCodecCoreTest, EmptySnapshotRoundTrip) {
    archive::DequeArchive archive;
    {
        MediaCodecCore core(nullptr);
        core.Save(archive);
    }
    MediaCodecCore core(nullptr);
    EXPECT_THAT(core.Load(archive), IsOk());
    EXPECT_TRUE(archive.Empty());
}

TEST(MediaCodecCoreTest, LoadRejectsGarbage) {
    archive::DequeArchive archive;
    archive.storage = {0x7f, 0x7f, 0x7f};
    MediaCodecCore core(nullptr);
    EXPECT_FALSE(core.Load(archive).ok());
}

// --- Hardware decoding ------------------------------------------------------

const std::vector<std::pair<const char*, MediaCodecType>>& AllClips() {
    static const auto* const kClips = new std::vector<std::pair<const char*, MediaCodecType>>{
        {"test_64x64_4f.h264", MediaCodecType::H264Codec},
        {"test_64x64_4f.h265", MediaCodecType::HevcCodec},
        {"test_64x64_4f.vp8.ivf", MediaCodecType::VP8Codec},
        {"test_64x64_4f.vp9.ivf", MediaCodecType::VP9Codec},
        {"test_64x64_4f.av1.ivf", MediaCodecType::Av1Codec},
    };
    return *kClips;
}

std::vector<DecodedFrame> DecodeClipWithOptions(const Clip& clip,
                                                const MediaCodecOptions& options) {
    MediaCodecCore core(nullptr, options);
    GuestDriver guest(&core, clip, kVersion200);
    guest.InitContext();
    std::vector<DecodedFrame> frames;
    guest.Feed(clip, 0, clip.packets.size(), kNoColorBuffer, &frames);
    guest.Flush();
    for (DecodedFrame& f : guest.DrainFrames(kNoColorBuffer)) {
        frames.push_back(std::move(f));
    }
    guest.DestroyContext();
    return frames;
}

void ExpectSameFrames(const std::vector<DecodedFrame>& actual,
                      const std::vector<DecodedFrame>& expected) {
    ASSERT_EQ(actual.size(), expected.size());
    for (size_t i = 0; i < expected.size(); ++i) {
        EXPECT_EQ(actual[i].pts, expected[i].pts) << "frame " << i;
        EXPECT_EQ(actual[i].width, expected[i].width) << "frame " << i;
        EXPECT_EQ(actual[i].height, expected[i].height) << "frame " << i;
        EXPECT_EQ(actual[i].checksum, expected[i].checksum) << "frame " << i;
    }
}

// Feeds a clip straight into a helper (no core, no guest ABI).
std::vector<MediaSnapshotState::FrameInfo> DecodeWithHelper(const Clip& clip,
                                                            MediaFfmpegVideoHelper* helper) {
    std::vector<MediaSnapshotState::FrameInfo> frames;
    auto drain = [&] {
        MediaSnapshotState::FrameInfo frame;
        while (helper->ReceiveFrame(&frame)) {
            frames.push_back(std::move(frame));
            frame = MediaSnapshotState::FrameInfo{};
        }
    };
    // Plays the owner's part of the fallback contract (see MediaVideoHelper):
    // re-feed the packets so far, then the one that hit the failure.
    auto recover = [&](size_t up_to) {
        helper->BeginFallbackReplay();
        for (size_t j = 0; j < up_to; ++j) {
            helper->Decode(clip.packets[j].data(), clip.packets[j].size(), 1000 * (j + 1));
            drain();
        }
        helper->EndFallbackReplay();
    };
    for (size_t i = 0; i < clip.packets.size(); ++i) {
        helper->Decode(clip.packets[i].data(), clip.packets[i].size(), 1000 * (i + 1));
        if (helper->TakeSoftwareFallbackRequest()) {
            recover(i);
            helper->Decode(clip.packets[i].data(), clip.packets[i].size(), 1000 * (i + 1));
        }
        drain();
    }
    helper->Flush();
    if (helper->TakeSoftwareFallbackRequest()) {
        recover(clip.packets.size());
        helper->Flush();
    }
    drain();
    return frames;
}

// The real thing: ask for hardware decoding on this host. Depending on the
// machine (and on which hwaccels our FFmpeg has) the helper either decodes
// on the GPU, whose output must be close to the software decoder's, or falls
// back to software, whose output must be identical. Both are a pass; the
// test prints which one happened.
TEST(MediaHwDecodeTest, HardwareOnThisHostOrSoftwareFallback) {
    for (const auto& [name, codec] : AllClips()) {
        SCOPED_TRACE(name);
        const Clip clip = LoadClip(name, codec);
        const int type = FfmpegHelperType(codec);
        MediaFfmpegVideoHelper software(type, 1);
        ASSERT_TRUE(software.Init());
        const std::vector<MediaSnapshotState::FrameInfo> reference =
                DecodeWithHelper(clip, &software);
        ASSERT_THAT(reference, SizeIs(kNumFrames));

        MediaFfmpegVideoHelper::HwOptions hw;
        hw.enabled = true;
        hw.log_tag = absl::StrCat("test ", name);
        MediaFfmpegVideoHelper helper(type, 1, hw);
        ASSERT_TRUE(helper.Init());
        const bool attached = helper.IsHardwareDecoding();
        const std::vector<MediaSnapshotState::FrameInfo> frames = DecodeWithHelper(clip, &helper);
        // get_format may still have sent the stream to software.
        const bool hardware = attached && helper.IsHardwareDecoding();
        printf("[hwdecode] %s: %s decoding (%s)\n", name, hardware ? "HARDWARE" : "SOFTWARE",
               helper.BackendName().c_str());
        EXPECT_EQ(helper.BackendTag() != 0, hardware);

        ASSERT_THAT(frames, SizeIs(kNumFrames));
        for (int i = 0; i < kNumFrames; ++i) {
            EXPECT_EQ(frames[i].pts, reference[i].pts);
            EXPECT_EQ(frames[i].width, reference[i].width);
            EXPECT_EQ(frames[i].height, reference[i].height);
            ASSERT_EQ(frames[i].data.size(), reference[i].data.size());
            if (hardware) {
                // Same tolerance as the 10-bit test: different decoders,
                // same picture.
                const double diff = MeanAbsDiff(frames[i].data.data(), reference[i].data.data(),
                                                reference[i].data.size());
                printf("[hwdecode] %s frame %d mean abs diff %.3f\n", name, i, diff);
                EXPECT_LT(diff, 4.0) << "frame " << i;
            } else {
                EXPECT_EQ(frames[i].data, reference[i].data) << "frame " << i;
            }
        }
    }
}

// Through the core, with hardware allowed: the guest gets the right number
// of frames of the right size whatever backend ends up decoding.
TEST(MediaHwDecodeTest, CoreWithHardwareAllowedDeliversFrames) {
    for (const auto& [name, codec] : AllClips()) {
        SCOPED_TRACE(name);
        const Clip clip = LoadClip(name, codec);
        const std::vector<DecodedFrame> reference = DecodeClipWithOptions(clip, {});
        const std::vector<DecodedFrame> frames =
                DecodeClipWithOptions(clip, MediaCodecOptions{.allow_hw_decode = true});
        ASSERT_THAT(frames, SizeIs(kNumFrames));
        for (int i = 0; i < kNumFrames; ++i) {
            ExpectSaneFrame(frames[i]);
            EXPECT_EQ(frames[i].pts, reference[i].pts);
            const double diff =
                    MeanAbsDiff(frames[i].i420.data(), reference[i].i420.data(), kFrameSize);
            EXPECT_LT(diff, 4.0) << "frame " << i;
        }
    }
}

// Forced failures of the device selection: a device type no decoder is
// built for, and one that is not a device type at all. Both end in software
// decoding with output identical to the plain software helper.
TEST(MediaHwDecodeTest, UnusableDeviceTypeFallsBackToSoftware) {
    const Clip clip = LoadClip("test_64x64_4f.h264", MediaCodecType::H264Codec);
    MediaFfmpegVideoHelper software(264, 1);
    ASSERT_TRUE(software.Init());
    const std::vector<MediaSnapshotState::FrameInfo> reference = DecodeWithHelper(clip, &software);
    ASSERT_THAT(reference, SizeIs(kNumFrames));

    for (const AVHWDeviceType bad : {AV_HWDEVICE_TYPE_MEDIACODEC, AV_HWDEVICE_TYPE_NONE,
                                     static_cast<AVHWDeviceType>(0x7fff)}) {
        SCOPED_TRACE(static_cast<int>(bad));
        MediaFfmpegVideoHelper::HwOptions hw;
        hw.enabled = true;
        hw.device_types = {bad};
        MediaFfmpegVideoHelper helper(264, 1, hw);
        ASSERT_TRUE(helper.Init());
        EXPECT_FALSE(helper.IsHardwareDecoding());
        EXPECT_EQ(helper.BackendName(), "software");
        EXPECT_EQ(helper.BackendTag(), 0U);
        const std::vector<MediaSnapshotState::FrameInfo> frames = DecodeWithHelper(clip, &helper);
        ASSERT_THAT(frames, SizeIs(kNumFrames));
        for (int i = 0; i < kNumFrames; ++i) {
            EXPECT_EQ(frames[i].data, reference[i].data) << "frame " << i;
        }
    }
}

// A device that attaches but a decoder that never offers its pixel format
// (profile beyond the hardware): get_format picks software and the output
// is identical to the software helper's. Without a usable device on this
// host the same path is taken one step earlier.
TEST(MediaHwDecodeTest, HardwareFormatNotOfferedFallsBackToSoftware) {
    for (const auto& [name, codec] : AllClips()) {
        SCOPED_TRACE(name);
        const Clip clip = LoadClip(name, codec);
        const int type = FfmpegHelperType(codec);
        MediaFfmpegVideoHelper software(type, 1);
        ASSERT_TRUE(software.Init());
        const std::vector<MediaSnapshotState::FrameInfo> reference =
                DecodeWithHelper(clip, &software);

        MediaFfmpegVideoHelper::HwOptions hw;
        hw.enabled = true;
        hw.pretend_hw_format_unavailable = true;
        MediaFfmpegVideoHelper helper(type, 1, hw);
        ASSERT_TRUE(helper.Init());
        const std::vector<MediaSnapshotState::FrameInfo> frames = DecodeWithHelper(clip, &helper);
        EXPECT_FALSE(helper.IsHardwareDecoding());
        EXPECT_FALSE(helper.TakeSoftwareFallbackRequest());  // no replay needed
        ASSERT_THAT(frames, SizeIs(kNumFrames));
        for (int i = 0; i < kNumFrames; ++i) {
            EXPECT_EQ(frames[i].pts, reference[i].pts);
            EXPECT_EQ(frames[i].data, reference[i].data) << "frame " << i;
        }
    }
}

// A hardware decoder failing mid-stream: the helper reopens in software and
// the decoder re-feeds the packets since the last key frame. Whichever
// packet hits the failure, the guest receives exactly the frames the
// software decoder produces, without gaps or duplicates.
TEST(MediaHwDecodeTest, MidStreamFailureReplaysInSoftware) {
    for (const auto& [name, codec] : AllClips()) {
        SCOPED_TRACE(name);
        const Clip clip = LoadClip(name, codec);
        const std::vector<DecodedFrame> reference = DecodeClipWithOptions(clip, {});
        ASSERT_THAT(reference, SizeIs(kNumFrames));
        for (size_t k = 0; k < clip.packets.size(); ++k) {
            SCOPED_TRACE(absl::StrCat("failure at packet ", k));
            const std::vector<DecodedFrame> frames = DecodeClipWithOptions(
                    clip, MediaCodecOptions{.simulate_hw_failure_at_packet = static_cast<int>(k)});
            ExpectSameFrames(frames, reference);
        }
    }
}

// Same, through a snapshot: a decoder restored from a snapshot still falls
// back and continues correctly.
TEST(MediaHwDecodeTest, MidStreamFailureAfterSnapshotLoad) {
    const Clip clip = LoadClip("test_64x64_4f.h264", MediaCodecType::H264Codec);
    const std::vector<DecodedFrame> reference = DecodeClipWithOptions(clip, {});
    ASSERT_THAT(reference, SizeIs(kNumFrames));

    const size_t split = clip.packets.size() / 2;
    MediaCodecCore core(nullptr);
    GuestDriver guest(&core, clip, kVersion200);
    guest.InitContext();
    std::vector<DecodedFrame> frames;
    guest.Feed(clip, 0, split, kNoColorBuffer, &frames);
    archive::DequeArchive archive;
    core.Save(archive);

    // Restored with a decoder that fails on its first packet after the load.
    MediaCodecCore restored(nullptr, MediaCodecOptions{.simulate_hw_failure_at_packet = 0});
    ASSERT_THAT(restored.Load(archive), IsOk());
    guest.SetCore(&restored);
    guest.Feed(clip, split, clip.packets.size(), kNoColorBuffer, &frames);
    guest.Flush();
    for (DecodedFrame& f : guest.DrainFrames(kNoColorBuffer)) {
        frames.push_back(std::move(f));
    }
    ExpectSameFrames(frames, reference);
}

// Hardware frames come back at the coded size with crop_* describing the
// visible picture; the readback path crops before converting, so the guest
// gets the display size in the floor-chroma layout. Software frames arrive
// cropped already, so this is checked with synthetic frames.
TEST(MediaHwDecodeTest, ReadbackAppliesCropping) {
    constexpr int kCodedWidth = 80;
    constexpr int kCodedHeight = 48;
    constexpr int kCropLeft = 4;
    constexpr int kCropTop = 2;
    static_assert(kCodedWidth - kCropLeft - 11 == static_cast<int>(kOddWidth));
    static_assert(kCodedHeight - kCropTop - 13 == static_cast<int>(kOddHeight));
    const std::vector<uint8_t> source = OddSourceFrame(2);
    const uint8_t* src_y = source.data();
    const uint8_t* src_u = src_y + static_cast<size_t>(kOddWidth) * kOddHeight;
    const uint8_t* src_v = src_u + I420ChromaPlaneSize(kOddWidth, kOddHeight);

    for (const AVPixelFormat format : {AV_PIX_FMT_YUV420P, AV_PIX_FMT_NV12, AV_PIX_FMT_P010LE}) {
        SCOPED_TRACE(format);
        AVFrame* frame = av_frame_alloc();
        ASSERT_NE(frame, nullptr);
        frame->format = format;
        frame->width = kCodedWidth;
        frame->height = kCodedHeight;
        ASSERT_EQ(av_frame_get_buffer(frame, 0), 0);
        // Fill with garbage, then write the picture at the crop offset.
        for (int p = 0; p < 3 && frame->data[p] != nullptr; ++p) {
            const int plane_height = p == 0 ? kCodedHeight : kCodedHeight / 2;
            std::memset(frame->data[p], 0xee,
                        static_cast<size_t>(frame->linesize[p]) * plane_height);
        }
        auto put = [&](int plane, int x, int y, uint8_t value) {
            uint8_t* row = frame->data[plane] + static_cast<ptrdiff_t>(y) * frame->linesize[plane];
            if (format == AV_PIX_FMT_P010LE) {
                const uint16_t v16 = static_cast<uint16_t>(value) << 8;
                std::memcpy(row + static_cast<ptrdiff_t>(x) * 2, &v16, sizeof(v16));
            } else {
                row[x] = value;
            }
        };
        for (uint32_t y = 0; y < kOddHeight; ++y) {
            for (uint32_t x = 0; x < kOddWidth; ++x) {
                put(0, kCropLeft + x, kCropTop + y, src_y[x + y * kOddWidth]);
            }
        }
        for (uint32_t y = 0; y < kOddHeight / 2; ++y) {
            for (uint32_t x = 0; x < kOddWidth / 2; ++x) {
                const uint8_t u = src_u[x + y * (kOddWidth / 2)];
                const uint8_t v = src_v[x + y * (kOddWidth / 2)];
                if (format == AV_PIX_FMT_YUV420P) {
                    put(1, kCropLeft / 2 + x, kCropTop / 2 + y, u);
                    put(2, kCropLeft / 2 + x, kCropTop / 2 + y, v);
                } else {
                    put(1, 2 * (kCropLeft / 2 + x), kCropTop / 2 + y, u);
                    put(1, 2 * (kCropLeft / 2 + x) + 1, kCropTop / 2 + y, v);
                }
            }
        }
        frame->crop_left = kCropLeft;
        frame->crop_top = kCropTop;
        frame->crop_right = kCodedWidth - kCropLeft - kOddWidth;
        frame->crop_bottom = kCodedHeight - kCropTop - kOddHeight;
        frame->pts = 42;

        MediaFfmpegVideoHelper helper(264, 1);
        MediaSnapshotState::FrameInfo out;
        ASSERT_TRUE(helper.ConvertFrameForTesting(frame, &out));
        EXPECT_EQ(out.width, static_cast<int>(kOddWidth));
        EXPECT_EQ(out.height, static_cast<int>(kOddHeight));
        EXPECT_EQ(out.pts, 42U);
        EXPECT_EQ(out.data, source);
        av_frame_free(&frame);
    }
}

// The shared device registry: two helpers get the same device context, the
// reference count follows the references handed out and the registry's own
// one is released with it (ASAN would report a leak otherwise). A failure
// is remembered and reported to every later caller.
TEST(MediaHwDecodeTest, DeviceRegistrySharesOneContextPerType) {
    int creates = 0;
    HwDeviceRegistry registry([&creates](AVBufferRef** out, AVHWDeviceType type, const char* device,
                                         AVDictionary*, int) {
        ++creates;
        if (type == AV_HWDEVICE_TYPE_VDPAU) {
            return AVERROR(ENOSYS);
        }
        if (type == AV_HWDEVICE_TYPE_VAAPI) {
            EXPECT_STREQ(device, "/dev/dri/renderD129");
        } else {
            EXPECT_EQ(device, nullptr);
        }
        *out = av_buffer_alloc(64);
        return 0;
    });

    std::string error;
    AVBufferRef* a = registry.Acquire(AV_HWDEVICE_TYPE_VAAPI, "/dev/dri/renderD129", &error);
    ASSERT_NE(a, nullptr) << error;
    AVBufferRef* b = registry.Acquire(AV_HWDEVICE_TYPE_VAAPI, "/dev/dri/renderD129", &error);
    ASSERT_NE(b, nullptr) << error;
    EXPECT_EQ(creates, 1);
    EXPECT_EQ(a->data, b->data);
    EXPECT_NE(a, b);                           // distinct references to one buffer
    EXPECT_EQ(av_buffer_get_ref_count(a), 3);  // registry + a + b
    av_buffer_unref(&b);
    EXPECT_EQ(av_buffer_get_ref_count(a), 2);

    AVBufferRef* c = registry.Acquire(AV_HWDEVICE_TYPE_CUDA, "", &error);
    ASSERT_NE(c, nullptr) << error;
    EXPECT_EQ(creates, 2);
    EXPECT_NE(c->data, a->data);
    EXPECT_EQ(registry.SizeForTesting(), 2U);

    EXPECT_EQ(registry.Acquire(AV_HWDEVICE_TYPE_VDPAU, "", &error), nullptr);
    EXPECT_FALSE(error.empty());
    error.clear();
    EXPECT_EQ(registry.Acquire(AV_HWDEVICE_TYPE_VDPAU, "", &error), nullptr);
    EXPECT_FALSE(error.empty());
    EXPECT_EQ(creates, 3);  // the failure was cached
    EXPECT_EQ(registry.SizeForTesting(), 3U);

    av_buffer_unref(&a);
    av_buffer_unref(&c);
}

// Two decoders on one device: the process-wide registry answers both with
// the same context whatever the backend is (or reports it unavailable to
// both).
TEST(MediaHwDecodeTest, ProcessRegistryIsConsistent) {
    for (const AVHWDeviceType type : HwDeviceTypePriority()) {
        std::string error_a;
        std::string error_b;
        AVBufferRef* a = HwDeviceRegistry::Get().Acquire(type, "", &error_a);
        AVBufferRef* b = HwDeviceRegistry::Get().Acquire(type, "", &error_b);
        printf("[hwdecode] %s: %s\n", av_hwdevice_get_type_name(type),
               a != nullptr ? "available" : error_a.c_str());
        EXPECT_EQ(a == nullptr, b == nullptr);
        if (a != nullptr) {
            EXPECT_EQ(a->data, b->data);
            EXPECT_GE(av_buffer_get_ref_count(a), 3);
        } else {
            EXPECT_EQ(error_a, error_b);
        }
        av_buffer_unref(&a);
        av_buffer_unref(&b);
    }
}

// The platform priority list is the documented one.
TEST(MediaHwDecodeTest, DeviceTypePriorityMatchesPlatform) {
    const std::vector<AVHWDeviceType> types = HwDeviceTypePriority();
#if defined(__APPLE__)
    EXPECT_THAT(types, ElementsAre(AV_HWDEVICE_TYPE_VIDEOTOOLBOX));
#elif defined(_WIN32)
    EXPECT_THAT(types, ElementsAre(AV_HWDEVICE_TYPE_D3D11VA, AV_HWDEVICE_TYPE_CUDA));
#else
    EXPECT_THAT(types, ElementsAre(AV_HWDEVICE_TYPE_CUDA, AV_HWDEVICE_TYPE_VAAPI));
#endif
}

// Snapshots record the backend after the context flag; the loader ignores
// it and re-selects for the host, so a snapshot written with hardware
// allowed loads into a software-only core and the other way round.
TEST(MediaHwDecodeTest, SnapshotLoadsAcrossBackendSettings) {
    const Clip clip = LoadClip("test_64x64_4f.vp9.ivf", MediaCodecType::VP9Codec);
    const std::vector<DecodedFrame> reference = DecodeClipWithOptions(clip, {});
    for (const bool save_hw : {false, true}) {
        SCOPED_TRACE(save_hw);
        MediaCodecCore core(nullptr, MediaCodecOptions{.allow_hw_decode = save_hw});
        GuestDriver guest(&core, clip, kVersion200);
        guest.InitContext();
        std::vector<DecodedFrame> frames;
        guest.Feed(clip, 0, 2, kNoColorBuffer, &frames);
        archive::DequeArchive archive;
        core.Save(archive);

        MediaCodecCore restored(nullptr, MediaCodecOptions{.allow_hw_decode = !save_hw});
        ASSERT_THAT(restored.Load(archive), IsOk());
        EXPECT_TRUE(archive.Empty());
        guest.SetCore(&restored);
        guest.Feed(clip, 2, clip.packets.size(), kNoColorBuffer, &frames);
        guest.Flush();
        for (DecodedFrame& f : guest.DrainFrames(kNoColorBuffer)) {
            frames.push_back(std::move(f));
        }
        ASSERT_THAT(frames, SizeIs(kNumFrames));
        for (int i = 0; i < kNumFrames; ++i) {
            EXPECT_EQ(frames[i].pts, reference[i].pts) << "frame " << i;
            const double diff =
                    MeanAbsDiff(frames[i].i420.data(), reference[i].i420.data(), kFrameSize);
            EXPECT_LT(diff, 4.0) << "frame " << i;
        }
    }
}

TEST(MediaHwDecodeTest, DefaultOptionsAreProcessWide) {
    const MediaCodecOptions before = MediaCodecCore::DefaultOptions();
    EXPECT_FALSE(before.allow_hw_decode);
    MediaCodecCore::SetDefaultOptions(
            MediaCodecOptions{.allow_hw_decode = true, .hw_device = "/dev/dri/renderD129"});
    {
        MediaCodecCore core(nullptr);
        EXPECT_TRUE(core.options().allow_hw_decode);
        EXPECT_EQ(core.options().hw_device, "/dev/dri/renderD129");
        MediaCodecCore explicit_core(nullptr, MediaCodecOptions{});
        EXPECT_FALSE(explicit_core.options().allow_hw_decode);
    }
    MediaCodecCore::SetDefaultOptions(before);
    EXPECT_FALSE(MediaCodecCore(nullptr).options().allow_hw_decode);
}

// Encodes synthetic I420 frames with each of the 5 host encoders
// (VP8Encoder, VP9Encoder, H264Encoder, HevcEncoder, Av1Encoder) through
// MediaCodecCore, verifies codec-config (CSD) and keyframe packets, and
// round-trips the encoded bitstream back through the corresponding host
// decoder.
TEST(MediaVideoEncoderTest, AllFiveEncodersRoundTripThroughDecoders) {
    auto write_at = [](uint8_t* base, size_t off, auto val) {
        std::memcpy(base + off, &val, sizeof(val));
    };
    auto read_at = []<typename T>(const uint8_t* base, size_t off) {
        T val{};
        std::memcpy(&val, base + off, sizeof(T));
        return val;
    };
    auto make_meta = [](MediaCodecType type, uint32_t slot_idx, MediaOperation op) -> uint64_t {
        return (static_cast<uint64_t>(type) << 56) | (static_cast<uint64_t>(slot_idx) << 8) |
               static_cast<uint64_t>(op);
    };

    struct EncoderCase {
        const char* name;
        MediaCodecType enc_type;
        MediaCodecType dec_type;
        uint32_t width;
        uint32_t height;
        bool expects_csd;
        bool feed_csd_to_decoder;
    };
    constexpr EncoderCase kCases[] = {
        {"vp8", MediaCodecType::VP8Encoder, MediaCodecType::VP8Codec, 64, 64, false, false},
        {"vp9", MediaCodecType::VP9Encoder, MediaCodecType::VP9Codec, 64, 64, true, false},
        {"h264", MediaCodecType::H264Encoder, MediaCodecType::H264Codec, 64, 64, true, true},
        {"hevc_64x64", MediaCodecType::HevcEncoder, MediaCodecType::HevcCodec, 64, 64, true, true},
        {"hevc_ipcm_32x32", MediaCodecType::HevcEncoder, MediaCodecType::HevcCodec, 32, 32, true,
         true},
        {"av1", MediaCodecType::Av1Encoder, MediaCodecType::Av1Codec, 64, 64, true, false},
    };

    for (const EncoderCase& tc : kCases) {
        SCOPED_TRACE(tc.name);
        MediaCodecCore core(nullptr, MediaCodecOptions{.allow_hw_decode = true});
        std::vector<uint8_t> region(MediaCodecCore::kRegionSize, 0);
        uint8_t* slot = region.data();
        uint8_t* ret = slot + kReturnOffset;

        constexpr uint64_t kEncSessionId = 42;
        write_at(slot, 0, kEncSessionId);
        write_at(slot, 8, static_cast<uint64_t>(tc.width));
        write_at(slot, 16, static_cast<uint64_t>(tc.height));
        write_at(slot, 24, uint64_t{500000});  // 500 kbps
        write_at(slot, 32, uint64_t{30});      // 30 fps
        write_at(slot, 40, uint64_t{30});      // GOP = 30
        write_at(slot, 48, uint64_t{1});       // CBR
        core.HandlePing(make_meta(tc.enc_type, 0, MediaOperation::InitContext), region.data(),
                        region.size());
        ASSERT_EQ(read_at.template operator()<int32_t>(ret, 0), 0);

        const size_t frame_bytes = I420FrameSize(tc.width, tc.height);
        std::vector<uint8_t> src_i420(frame_bytes);
        for (size_t i = 0; i < frame_bytes; ++i) {
            src_i420[i] = static_cast<uint8_t>(64 + (i % 128));
        }

        std::vector<std::vector<uint8_t>> decoder_packets;
        size_t encoded_frame_packets = 0;
        bool saw_csd = false;
        bool saw_keyframe = false;

        for (int f = 0; f < 2; ++f) {
            const uint64_t pts_us = static_cast<uint64_t>(f + 1) * 33333ULL;
            std::memcpy(slot + kInputOffset, src_i420.data(), frame_bytes);
            write_at(slot, 0, kEncSessionId);
            write_at(slot, 8, static_cast<uint64_t>(kInputOffset));
            write_at(slot, 16, static_cast<uint64_t>(frame_bytes));
            write_at(slot, 24, pts_us);
            write_at(slot, 32, f == 0 ? 1ULL : 0ULL);  // force keyframe on frame 0
            write_at(slot, 40, uint64_t{0});
            write_at(slot, 48, uint64_t{0});
            write_at(slot, 56, uint64_t{0});
            core.HandlePing(make_meta(tc.enc_type, 0, MediaOperation::DecodeImage), region.data(),
                            region.size());
            ASSERT_EQ(read_at.template operator()<int32_t>(ret, 0), 0);

            for (;;) {
                write_at(slot, 0, kEncSessionId);
                write_at(slot, 56, static_cast<uint64_t>(kOutputOffset));
                write_at(ret, 0, int32_t{1});
                core.HandlePing(make_meta(tc.enc_type, 0, MediaOperation::GetImage), region.data(),
                                region.size());
                if (read_at.template operator()<int32_t>(ret, 0) != 0) {
                    break;
                }
                const uint32_t pkt_size = read_at.template operator()<uint32_t>(ret, 8);
                const uint32_t pkt_flags = read_at.template operator()<uint32_t>(ret, 16);
                const uint64_t pkt_pts = read_at.template operator()<uint64_t>(ret, 24);
                ASSERT_GT(pkt_size, 0U);
                EXPECT_EQ(pkt_pts, pts_us);
                std::vector<uint8_t> pkt_bytes(slot + kOutputOffset,
                                               slot + kOutputOffset + pkt_size);
                if ((pkt_flags & 2U) != 0) {
                    saw_csd = true;
                    if (tc.feed_csd_to_decoder) {
                        decoder_packets.push_back(std::move(pkt_bytes));
                    }
                } else {
                    if ((pkt_flags & 1U) != 0) {
                        saw_keyframe = true;
                    }
                    ++encoded_frame_packets;
                    decoder_packets.push_back(std::move(pkt_bytes));
                }
            }
        }

        EXPECT_EQ(saw_csd, tc.expects_csd);
        EXPECT_TRUE(saw_keyframe);
        ASSERT_EQ(encoded_frame_packets, 2U);

        // Verify snapshot save/load preserves encoder session.
        archive::DequeArchive archive;
        core.Save(archive);
        MediaCodecCore restored(nullptr);
        ASSERT_THAT(restored.Load(archive), IsOk());

        // Destroy encoder session.
        write_at(slot, 0, kEncSessionId);
        restored.HandlePing(make_meta(tc.enc_type, 0, MediaOperation::DestroyContext),
                            region.data(), region.size());

        // Round-trip the encoded packets through the corresponding host decoder!
        Clip encoded_clip{tc.name, tc.dec_type, std::move(decoder_packets), tc.width, tc.height};
        MediaCodecCore dec_core(nullptr);
        GuestDriver guest(&dec_core, encoded_clip, kVersion200);
        guest.InitContext();
        std::vector<DecodedFrame> decoded_frames;
        guest.Feed(encoded_clip, 0, encoded_clip.packets.size(), kNoColorBuffer, &decoded_frames);
        guest.Flush();
        for (DecodedFrame& df : guest.DrainFrames(kNoColorBuffer)) {
            decoded_frames.push_back(std::move(df));
        }
        guest.DestroyContext();

        ASSERT_THAT(decoded_frames, SizeIs(2));
        for (const DecodedFrame& df : decoded_frames) {
            EXPECT_EQ(df.width, tc.width);
            EXPECT_EQ(df.height, tc.height);
            EXPECT_EQ(df.i420.size(), frame_bytes);
        }
        if (std::string_view(tc.name) == "hevc_ipcm_32x32") {
            // I_PCM is completely lossless!
            EXPECT_EQ(decoded_frames[0].i420, src_i420);
        }
    }
}

TEST(MediaVideoEncoderTest, HostColorBufferInputFormatsAndInlineOutput) {
    auto write_at = [](uint8_t* base, size_t off, auto val) {
        std::memcpy(base + off, &val, sizeof(val));
    };
    auto read_at = []<typename T>(const uint8_t* base, size_t off) {
        T val{};
        std::memcpy(&val, base + off, sizeof(T));
        return val;
    };
    auto make_meta = [](MediaCodecType type, uint32_t slot_idx, MediaOperation op) -> uint64_t {
        return (static_cast<uint64_t>(type) << 56) | (static_cast<uint64_t>(slot_idx) << 8) |
               static_cast<uint64_t>(op);
    };

    MediaCodecCore core(nullptr);
    std::vector<uint8_t> region(MediaCodecCore::kRegionSize, 0);
    uint8_t* slot = region.data();
    uint8_t* ret = slot + kReturnOffset;

    constexpr uint64_t kEncSessionId = 99;
    constexpr uint32_t kW = 64;
    constexpr uint32_t kH = 64;
    write_at(slot, 0, kEncSessionId);
    write_at(slot, 8, static_cast<uint64_t>(kW));
    write_at(slot, 16, static_cast<uint64_t>(kH));
    write_at(slot, 24, uint64_t{500000});
    write_at(slot, 32, uint64_t{30});
    write_at(slot, 40, uint64_t{30});
    write_at(slot, 48, uint64_t{1});
    core.HandlePing(make_meta(MediaCodecType::VP8Encoder, 0, MediaOperation::InitContext),
                    region.data(), region.size());
    ASSERT_EQ(read_at.template operator()<int32_t>(ret, 0), 0);

    // 1. kFlagUseHostColorBuffer with data_size == 0 must return kStatusColorBufferReadFailed (-2).
    write_at(slot, 0, kEncSessionId);
    write_at(slot, 8, static_cast<uint64_t>(kInputOffset));
    write_at(slot, 16, uint64_t{0});
    write_at(slot, 24, uint64_t{1000});
    write_at(slot, 32, static_cast<uint64_t>(MediaVideoEncoder::kFlagUseHostColorBuffer));
    core.HandlePing(make_meta(MediaCodecType::VP8Encoder, 0, MediaOperation::DecodeImage),
                    region.data(), region.size());
    EXPECT_EQ(read_at.template operator()<int32_t>(ret, 0),
              MediaVideoEncoder::kStatusColorBufferReadFailed);

    // 2. Encode each host ColorBuffer input format with kFlagInlineOutput and verify
    //    the encoded packet is returned inline in DecodeImage with 0 remaining queued packets.
    struct FormatCase {
        uint32_t format;
        size_t byte_size;
    };
    constexpr size_t kFramePixels = static_cast<size_t>(kW) * kH;
    constexpr FormatCase kFormats[] = {
        {MediaVideoEncoder::kInputFormatNv12, kFramePixels * 3 / 2},
        {MediaVideoEncoder::kInputFormatYv12, kFramePixels * 3 / 2},
        {MediaVideoEncoder::kInputFormatRgba, kFramePixels * 4},
        {MediaVideoEncoder::kInputFormatBgra, kFramePixels * 4},
        {MediaVideoEncoder::kInputFormatP010, kFramePixels * 3},
    };
    uint64_t pts = 10000;
    for (const FormatCase& fc : kFormats) {
        SCOPED_TRACE(fc.format);
        std::memset(slot + kInputOffset, 0x80, fc.byte_size);
        std::memset(slot + kOutputOffset, 0, 1024);
        const uint32_t flags = MediaVideoEncoder::kFlagUseHostColorBuffer |
                               MediaVideoEncoder::kFlagInlineOutput |
                               (fc.format << MediaVideoEncoder::kInputFormatShift);
        write_at(slot, 0, kEncSessionId);
        write_at(slot, 8, static_cast<uint64_t>(kInputOffset));
        write_at(slot, 16, static_cast<uint64_t>(fc.byte_size));
        write_at(slot, 24, pts);
        write_at(slot, 32, static_cast<uint64_t>(flags));
        write_at(slot, 40, uint64_t{0});
        write_at(slot, 48, static_cast<uint64_t>(kW));
        write_at(slot, 56, static_cast<uint64_t>(kH));
        write_at(slot, 64, (static_cast<uint64_t>(kW) << 32) | 7ULL);
        write_at(slot, 72, (static_cast<uint64_t>(fc.byte_size) << 32) | kH);
        write_at(slot, 88, static_cast<uint64_t>(kOutputOffset));

        core.HandlePing(make_meta(MediaCodecType::VP8Encoder, 0, MediaOperation::DecodeImage),
                        region.data(), region.size());
        ASSERT_EQ(read_at.template operator()<int32_t>(ret, 0), 0);
        EXPECT_EQ(read_at.template operator()<uint32_t>(ret, 4),
                  MediaVideoEncoder::kFlagInlineOutput);
        EXPECT_EQ(read_at.template operator()<uint32_t>(ret, 8), 0U);
        const uint32_t inline_size = read_at.template operator()<uint32_t>(ret, 16);
        EXPECT_GT(inline_size, 0U);
        EXPECT_EQ(read_at.template operator()<uint64_t>(ret, 32), pts);
        pts += 33333;
    }
}

// Odd-dimension (65x33) snapshot round-trip exercises MediaSnapshotState's
// I420FrameSize check on pending frames and verifies invalid/truncated
// snapshot frames are rejected (P1-8).
TEST(MediaDecoderTest, OddDimensionSnapshotRoundTrip) {
    const Clip clip =
            LoadClip("test_65x33_4f.vp9.ivf", MediaCodecType::VP9Codec, kOddWidth, kOddHeight);
    const std::vector<DecodedFrame> reference =
            DecodeClip(clip, nullptr, kVersion200, kNoColorBuffer);
    ASSERT_THAT(reference, SizeIs(kNumFrames));

    MediaCodecCore core(nullptr);
    GuestDriver guest(&core, clip, kVersion200);
    guest.InitContext();

    // Decode two packets and drain only one frame so an odd-dimension 65x33
    // decoded frame remains in saved_frames_ when Save() runs.
    guest.DecodeImage(clip.packets[0], 1000);
    guest.DecodeImage(clip.packets[1], 2000);
    std::vector<DecodedFrame> frames;
    DecodedFrame first;
    ASSERT_TRUE(guest.GetImage(kNoColorBuffer, &first));
    frames.push_back(std::move(first));

    archive::DequeArchive archive;
    core.Save(archive);

    MediaCodecCore restored(nullptr);
    ASSERT_THAT(restored.Load(archive), IsOk());
    guest.SetCore(&restored);
    for (DecodedFrame& f : guest.DrainFrames(kNoColorBuffer)) {
        frames.push_back(std::move(f));
    }
    ASSERT_THAT(frames, SizeIs(2));
    guest.Feed(clip, 2, clip.packets.size(), kNoColorBuffer, &frames);
    guest.Flush();
    for (DecodedFrame& f : guest.DrainFrames(kNoColorBuffer)) {
        frames.push_back(std::move(f));
    }
    ExpectSameFrames(frames, reference);

    // MediaSnapshotState::Load must reject 0x0, negative, and truncated frames.
    struct BadFrameCase {
        int width;
        int height;
        size_t bytes;
    };
    constexpr BadFrameCase kBadCases[] = {
        {0, 0, 0},
        {0, 64, 0},
        {-4, 64, 1024},
        {static_cast<int>(kOddWidth), static_cast<int>(kOddHeight), kOddFrameSize - 1},
    };
    for (const BadFrameCase& tc : kBadCases) {
        MediaSnapshotState state;
        MediaSnapshotState::FrameInfo frame;
        frame.width = tc.width;
        frame.height = tc.height;
        frame.data.assign(tc.bytes, 0x55);
        frame.pts = 1000;
        state.SaveDecodedFrame(std::move(frame));

        archive::DequeArchive bad_archive;
        state.Save(bad_archive);
        MediaSnapshotState loaded;
        EXPECT_FALSE(loaded.Load(bad_archive).ok())
                << "width=" << tc.width << " height=" << tc.height << " bytes=" << tc.bytes;
    }
}

// VpxFrameParser keyframe detection for VP8/VP9/AV1 including empty/truncated
// packets, VP9 show_existing_frame, and VP8 snapshot retention across P-frames
// (P1-7).
TEST(MediaDecoderTest, VpxFrameParserAndVp8SnapshotMidStream) {
    const Clip vp8 = LoadClip("test_64x64_4f.vp8.ivf", MediaCodecType::VP8Codec);
    ASSERT_THAT(vp8.packets, SizeIs(kNumFrames));

    // RFC 6386 §9.1: LSB bit 0 of byte 0 is 0 for keyframes, 1 for interframes.
    EXPECT_TRUE(VpxFrameParser(8, vp8.packets[0].data(), vp8.packets[0].size()).IsKeyFrame());
    EXPECT_FALSE(VpxFrameParser(8, vp8.packets[1].data(), vp8.packets[1].size()).IsKeyFrame());
    EXPECT_TRUE(VpxFrameParser(8, vp8.packets[2].data(), vp8.packets[2].size()).IsKeyFrame());
    EXPECT_FALSE(VpxFrameParser(8, vp8.packets[3].data(), vp8.packets[3].size()).IsKeyFrame());

    // Empty, null, and truncated buffers must never report a keyframe.
    for (const int codec_tag : {8, 9, 1}) {
        EXPECT_FALSE(VpxFrameParser(codec_tag, nullptr, 0).IsKeyFrame()) << codec_tag;
        constexpr uint8_t kEmpty = 0;
        EXPECT_FALSE(VpxFrameParser(codec_tag, &kEmpty, 0).IsKeyFrame()) << codec_tag;
    }

    // VP9 bit-header edge cases:
    //   0x82 = 10_0_0_0_0_1_0 (marker=2, profile=0, show_existing=0, frame_type=0 KEY)
    //   0x86 = 10_0_0_0_1_1_0 (marker=2, profile=0, show_existing=0, frame_type=1 INTER)
    //   0x88 = 10_0_0_1_0_0_0 (marker=2, profile=0, show_existing=1 -> NOT a keyframe!)
    //   0x00 = 00_...         (invalid frame_marker != 2)
    constexpr uint8_t kVp9Key = 0x82;
    constexpr uint8_t kVp9Inter = 0x86;
    constexpr uint8_t kVp9ShowExisting = 0x88;
    constexpr uint8_t kVp9BadMarker = 0x00;
    EXPECT_TRUE(VpxFrameParser(9, &kVp9Key, 1).IsKeyFrame());
    EXPECT_FALSE(VpxFrameParser(9, &kVp9Inter, 1).IsKeyFrame());
    EXPECT_FALSE(VpxFrameParser(9, &kVp9ShowExisting, 1).IsKeyFrame());
    EXPECT_FALSE(VpxFrameParser(9, &kVp9BadMarker, 1).IsKeyFrame());

    // Saving VP8 frame 0 (keyframe) followed by frame 1 (P-frame) must keep
    // BOTH packets in MediaSnapshotHelper for replay (previously byte0 bit 7 == 0
    // on frame 1 misclassified it as a keyframe and wiped frame 0).
    MediaSnapshotHelper helper(MediaSnapshotHelper::CodecType::VP8);
    helper.SavePacket(vp8.packets[0].data(), vp8.packets[0].size(), 1000);
    helper.SavePacket(vp8.packets[1].data(), vp8.packets[1].size(), 2000);
    std::vector<uint64_t> replayed_pts;
    helper.Replay(
            [&replayed_pts](const uint8_t*, size_t, uint64_t pts) { replayed_pts.push_back(pts); });
    EXPECT_THAT(replayed_pts, ElementsAre(1000U, 2000U));

    // End-to-end VP8 snapshot split strictly after frame 1 (before frame 2).
    const std::vector<DecodedFrame> reference =
            DecodeClip(vp8, nullptr, kVersion200, kNoColorBuffer);
    ASSERT_THAT(reference, SizeIs(kNumFrames));

    MediaCodecCore core(nullptr);
    GuestDriver guest(&core, vp8, kVersion200);
    guest.InitContext();
    std::vector<DecodedFrame> frames;
    guest.Feed(vp8, 0, 2, kNoColorBuffer, &frames);
    archive::DequeArchive archive;
    core.Save(archive);

    MediaCodecCore restored(nullptr);
    ASSERT_THAT(restored.Load(archive), IsOk());
    guest.SetCore(&restored);
    guest.Feed(vp8, 2, vp8.packets.size(), kNoColorBuffer, &frames);
    guest.Flush();
    for (DecodedFrame& f : guest.DrainFrames(kNoColorBuffer)) {
        frames.push_back(std::move(f));
    }
    ExpectSameFrames(frames, reference);
}

// Combined SPS+PPS / SPS+PPS+IDR packets, VPS+SPS+PPS+IDR HEVC packets,
// same-PTS multi-NALU packets, and Replay() without separate PPS (P2-14).
TEST(MediaDecoderTest, CombinedParameterSetsAndSamePtsSnapshot) {
    auto concat_range = [](const std::vector<std::vector<uint8_t>>& pkts, size_t begin,
                           size_t end) {
        std::vector<uint8_t> out;
        for (size_t i = begin; i < end; ++i) {
            out.insert(out.end(), pkts[i].begin(), pkts[i].end());
        }
        return out;
    };

    // 1. H.264: pack [SPS+PPS+SEI+IDR] into packet 0, P-slice in packet 1,
    //    [SPS+PPS+IDR] into packet 2, P-slice in packet 3. Split snapshot right
    //    after packet 0 so decoding packet 1 (P-slice) depends on replaying the
    //    SPS, PPS, and IDR extracted from packet 0.
    {
        const Clip raw = LoadClip("test_64x64_4f.h264", MediaCodecType::H264Codec);
        ASSERT_EQ(raw.packets.size(), 9U);
        Clip combined{
            "h264_combined",
            MediaCodecType::H264Codec,
            {
                concat_range(raw.packets, 0, 4),
                raw.packets[4],
                concat_range(raw.packets, 5, 8),
                raw.packets[8],
            },
        };
        const std::vector<DecodedFrame> reference =
                DecodeClip(combined, nullptr, kVersion200, kNoColorBuffer);
        ASSERT_THAT(reference, SizeIs(kNumFrames));

        MediaCodecCore core(nullptr);
        GuestDriver guest(&core, combined, kVersion200);
        guest.InitContext();
        std::vector<DecodedFrame> frames;
        guest.Feed(combined, 0, 1, kNoColorBuffer, &frames);
        archive::DequeArchive archive;
        core.Save(archive);

        MediaCodecCore restored(nullptr);
        ASSERT_THAT(restored.Load(archive), IsOk());
        guest.SetCore(&restored);
        guest.Feed(combined, 1, combined.packets.size(), kNoColorBuffer, &frames);
        guest.Flush();
        for (DecodedFrame& f : guest.DrainFrames(kNoColorBuffer)) {
            frames.push_back(std::move(f));
        }
        ExpectSameFrames(frames, reference);
    }

    // 2. HEVC: pack [VPS+SPS+PPS+SEI+IDR] into packet 0, TRAIL_R in packet 1,
    //    [VPS+SPS+PPS+SEI+CRA] into packet 2, TRAIL_R in packet 3.
    {
        const Clip raw = LoadClip("test_64x64_4f.h265", MediaCodecType::HevcCodec);
        ASSERT_EQ(raw.packets.size(), 12U);
        Clip combined{
            "hevc_combined",
            MediaCodecType::HevcCodec,
            {
                concat_range(raw.packets, 0, 5),
                raw.packets[5],
                concat_range(raw.packets, 6, 11),
                raw.packets[11],
            },
        };
        const std::vector<DecodedFrame> reference =
                DecodeClip(combined, nullptr, kVersion200, kNoColorBuffer);
        ASSERT_THAT(reference, SizeIs(kNumFrames));

        MediaCodecCore core(nullptr);
        GuestDriver guest(&core, combined, kVersion200);
        guest.InitContext();
        std::vector<DecodedFrame> frames;
        guest.Feed(combined, 0, 1, kNoColorBuffer, &frames);
        archive::DequeArchive archive;
        core.Save(archive);

        MediaCodecCore restored(nullptr);
        ASSERT_THAT(restored.Load(archive), IsOk());
        guest.SetCore(&restored);
        guest.Feed(combined, 1, combined.packets.size(), kNoColorBuffer, &frames);
        guest.Flush();
        for (DecodedFrame& f : guest.DrainFrames(kNoColorBuffer)) {
            frames.push_back(std::move(f));
        }
        ExpectSameFrames(frames, reference);
    }

    // 3. Multi-NALU packets sharing identical PTS are all retained, and
    //    Replay() still replays packets when PPS was never stored separately.
    {
        MediaSnapshotHelper helper(MediaSnapshotHelper::CodecType::H264);
        const std::vector<uint8_t> sps = {0x00, 0x00, 0x00, 0x01, 0x67, 0x42, 0x00, 0x1E};
        const std::vector<uint8_t> slice1 = {0x00, 0x00, 0x00, 0x01, 0x65, 0x11};
        const std::vector<uint8_t> slice2 = {0x00, 0x00, 0x00, 0x01, 0x41, 0x22};
        helper.SavePacket(sps.data(), sps.size(), 0);
        helper.SavePacket(slice1.data(), slice1.size(), 5000);
        helper.SavePacket(slice2.data(), slice2.size(), 5000);

        std::vector<std::pair<size_t, uint64_t>> replayed;
        helper.Replay([&replayed](const uint8_t*, size_t len, uint64_t pts) {
            replayed.emplace_back(len, pts);
        });
        ASSERT_THAT(replayed, SizeIs(3));
        EXPECT_EQ(replayed[0], std::make_pair(sps.size(), uint64_t{0}));
        EXPECT_EQ(replayed[1], std::make_pair(slice1.size(), uint64_t{5000}));
        EXPECT_EQ(replayed[2], std::make_pair(slice2.size(), uint64_t{5000}));
    }
}

// Guest C2 flush races can replay PPS before SPS (H.264) or PPS/SPS before VPS
// (HEVC). The host decoders must buffer and reorder initial parameter sets so
// FFmpeg does not drop the PPS/SPS and stall subsequent slices, and snapshots
// taken right after out-of-order parameter sets must keep them intact.
TEST(MediaDecoderTest, OutOfOrderParameterSetsDecodeAndSnapshot) {
    // 1. H.264: PPS sent before SPS (separate packets, then snapshot before slices).
    {
        const Clip raw = LoadClip("test_64x64_4f.h264", MediaCodecType::H264Codec);
        ASSERT_GE(raw.packets.size(), 4U);
        ASSERT_EQ(H264NaluParser::GetFrameNaluType(raw.packets[0].data(), raw.packets[0].size()),
                  H264NaluParser::H264NaluType::SPS);
        ASSERT_EQ(H264NaluParser::GetFrameNaluType(raw.packets[1].data(), raw.packets[1].size()),
                  H264NaluParser::H264NaluType::PPS);

        const std::vector<DecodedFrame> reference =
                DecodeClip(raw, nullptr, kVersion200, kNoColorBuffer);
        ASSERT_THAT(reference, SizeIs(kNumFrames));

        Clip swapped = raw;
        std::swap(swapped.packets[0], swapped.packets[1]);  // PPS, SPS, ...
        const std::vector<DecodedFrame> decoded =
                DecodeClip(swapped, nullptr, kVersion200, kNoColorBuffer);
        ExpectSameFrames(decoded, reference);

        // Snapshot taken immediately after [PPS, SPS] must retain PPS too.
        MediaCodecCore core(nullptr);
        GuestDriver guest(&core, swapped, kVersion200);
        guest.InitContext();
        std::vector<DecodedFrame> frames;
        guest.Feed(swapped, 0, 2, kNoColorBuffer, &frames);
        archive::DequeArchive archive;
        core.Save(archive);

        MediaCodecCore restored(nullptr);
        ASSERT_THAT(restored.Load(archive), IsOk());
        guest.SetCore(&restored);
        guest.Feed(swapped, 2, swapped.packets.size(), kNoColorBuffer, &frames);
        guest.Flush();
        for (DecodedFrame& f : guest.DrainFrames(kNoColorBuffer)) {
            frames.push_back(std::move(f));
        }
        ExpectSameFrames(frames, reference);

        // Snapshot taken mid-CSD (after PPS only, before SPS arrives) must
        // preserve pending_pps_ across save/load so decoding succeeds once SPS arrives.
        {
            MediaCodecCore mid_core(nullptr);
            GuestDriver mid_guest(&mid_core, swapped, kVersion200);
            mid_guest.InitContext();
            std::vector<DecodedFrame> mid_frames;
            mid_guest.Feed(swapped, 0, 1, kNoColorBuffer, &mid_frames);  // PPS only
            archive::DequeArchive mid_archive;
            mid_core.Save(mid_archive);

            MediaCodecCore mid_restored(nullptr);
            ASSERT_THAT(mid_restored.Load(mid_archive), IsOk());
            mid_guest.SetCore(&mid_restored);
            mid_guest.Feed(swapped, 1, swapped.packets.size(), kNoColorBuffer, &mid_frames);
            mid_guest.Flush();
            for (DecodedFrame& f : mid_guest.DrainFrames(kNoColorBuffer)) {
                mid_frames.push_back(std::move(f));
            }
            ExpectSameFrames(mid_frames, reference);
        }

        // Combined single packet [PPS + SPS + SEI + IDR] vs canonical [SPS + PPS + SEI + IDR].
        auto make_combined = [&](std::initializer_list<size_t> head_order) {
            std::vector<uint8_t> head;
            for (size_t idx : head_order) {
                head.insert(head.end(), raw.packets[idx].begin(), raw.packets[idx].end());
            }
            Clip clip = raw;
            clip.packets.erase(clip.packets.begin(), clip.packets.begin() + head_order.size());
            clip.packets.insert(clip.packets.begin(), std::move(head));
            return clip;
        };
        const std::vector<DecodedFrame> combined_reference =
                DecodeClip(make_combined({0, 1, 2, 3}), nullptr, kVersion200, kNoColorBuffer);
        ExpectSameFrames(
                DecodeClip(make_combined({1, 0, 2, 3}), nullptr, kVersion200, kNoColorBuffer),
                combined_reference);
    }

    // 2. HEVC: PPS, SPS, VPS (reverse order), snapshot after out-of-order CSD,
    //    and combined single packet [PPS + SPS + VPS + frame0].
    {
        const Clip raw = LoadClip("test_64x64_4f.h265", MediaCodecType::HevcCodec);
        ASSERT_GE(raw.packets.size(), 5U);
        ASSERT_EQ(HevcNaluParser::GetFrameNaluType(raw.packets[0].data(), raw.packets[0].size()),
                  HevcNaluParser::HevcNaluType::VPS);
        ASSERT_EQ(HevcNaluParser::GetFrameNaluType(raw.packets[1].data(), raw.packets[1].size()),
                  HevcNaluParser::HevcNaluType::SPS);
        ASSERT_EQ(HevcNaluParser::GetFrameNaluType(raw.packets[2].data(), raw.packets[2].size()),
                  HevcNaluParser::HevcNaluType::PPS);

        const std::vector<DecodedFrame> reference =
                DecodeClip(raw, nullptr, kVersion200, kNoColorBuffer);
        ASSERT_THAT(reference, SizeIs(kNumFrames));

        Clip reversed = raw;
        std::swap(reversed.packets[0], reversed.packets[2]);  // PPS, SPS, VPS, ...
        const std::vector<DecodedFrame> decoded =
                DecodeClip(reversed, nullptr, kVersion200, kNoColorBuffer);
        ExpectSameFrames(decoded, reference);

        MediaCodecCore core(nullptr);
        GuestDriver guest(&core, reversed, kVersion200);
        guest.InitContext();
        std::vector<DecodedFrame> frames;
        guest.Feed(reversed, 0, 3, kNoColorBuffer, &frames);
        archive::DequeArchive archive;
        core.Save(archive);

        MediaCodecCore restored(nullptr);
        ASSERT_THAT(restored.Load(archive), IsOk());
        guest.SetCore(&restored);
        guest.Feed(reversed, 3, reversed.packets.size(), kNoColorBuffer, &frames);
        guest.Flush();
        for (DecodedFrame& f : guest.DrainFrames(kNoColorBuffer)) {
            frames.push_back(std::move(f));
        }
        ExpectSameFrames(frames, reference);

        auto make_combined = [&](std::initializer_list<size_t> head_order) {
            std::vector<uint8_t> head;
            for (size_t idx : head_order) {
                head.insert(head.end(), raw.packets[idx].begin(), raw.packets[idx].end());
            }
            Clip clip = raw;
            clip.packets.erase(clip.packets.begin(), clip.packets.begin() + head_order.size());
            clip.packets.insert(clip.packets.begin(), std::move(head));
            return clip;
        };
        const std::vector<DecodedFrame> combined_reference =
                DecodeClip(make_combined({0, 1, 2, 3}), nullptr, kVersion200, kNoColorBuffer);
        ExpectSameFrames(
                DecodeClip(make_combined({2, 1, 0, 3}), nullptr, kVersion200, kNoColorBuffer),
                combined_reference);
    }
}

// Hardware-to-software fallback triggered inside Flush() must re-flush the
// software decoder so buffered EOS frames are not lost, and fallback triggered
// mid-replay during snapshot Load() must cleanly restart replay once without
// double-feeding packets (P2-13).
TEST(MediaHwDecodeTest, FallbackDuringFlushAndSnapshotLoadReplay) {
    // 1. Fallback during Flush() across all 5 decoder codecs.
    for (const auto& [name, codec] : AllClips()) {
        SCOPED_TRACE(absl::StrCat("flush_fallback_", name));
        const Clip clip = LoadClip(name, codec);
        const std::vector<DecodedFrame> reference = DecodeClipWithOptions(clip, {});
        ASSERT_THAT(reference, SizeIs(kNumFrames));

        const std::vector<DecodedFrame> frames = DecodeClipWithOptions(
                clip, MediaCodecOptions{.simulate_hw_failure_on_flush = true});
        ExpectSameFrames(frames, reference);
    }

    // 2. Fallback triggered mid-replay inside snapshot Load().
    struct ReplayCase {
        const char* file;
        MediaCodecType codec;
        uint32_t width;
        uint32_t height;
        size_t split_packet;
        int fail_at_replay_packet;
    };
    constexpr ReplayCase kReplayCases[] = {
        {"test_64x64_4f.h264", MediaCodecType::H264Codec, kWidth, kHeight, 4, 2},
        {"test_64x64_4f.h265", MediaCodecType::HevcCodec, kWidth, kHeight, 5, 3},
        {"test_65x33_4f.vp9.ivf", MediaCodecType::VP9Codec, kOddWidth, kOddHeight, 2, 1},
    };
    for (const ReplayCase& tc : kReplayCases) {
        SCOPED_TRACE(absl::StrCat("load_replay_fallback_", tc.file));
        const Clip clip = LoadClip(tc.file, tc.codec, tc.width, tc.height);
        const std::vector<DecodedFrame> reference = DecodeClipWithOptions(clip, {});
        ASSERT_THAT(reference, SizeIs(kNumFrames));

        MediaCodecCore core(nullptr);
        GuestDriver guest(&core, clip, kVersion200);
        guest.InitContext();
        std::vector<DecodedFrame> frames;
        guest.Feed(clip, 0, tc.split_packet, kNoColorBuffer, &frames);
        archive::DequeArchive archive;
        core.Save(archive);

        MediaCodecCore restored(nullptr, MediaCodecOptions{.simulate_hw_failure_at_packet =
                                                                   tc.fail_at_replay_packet});
        ASSERT_THAT(restored.Load(archive), IsOk());
        guest.SetCore(&restored);
        guest.Feed(clip, tc.split_packet, clip.packets.size(), kNoColorBuffer, &frames);
        guest.Flush();
        for (DecodedFrame& f : guest.DrainFrames(kNoColorBuffer)) {
            frames.push_back(std::move(f));
        }
        ExpectSameFrames(frames, reference);
    }
}

// Flushing must clear last_delivered_pts_ so a backward seek followed by a
// HW->SW fallback before the first post-seek frame does not drop post-seek
// frames whose PTS is lower than the pre-seek PTS (P2-18).
TEST(MediaHwDecodeTest, FlushResetsLastDeliveredPtsAcrossBackwardSeek) {
    const Clip clip = LoadClip("test_64x64_4f.vp9.ivf", MediaCodecType::VP9Codec);
    const std::vector<DecodedFrame> reference = DecodeClipWithOptions(clip, {});
    ASSERT_THAT(reference, SizeIs(kNumFrames));

    // Trigger simulated HW failure on packet index 4 (the very first packet
    // after Flush() + backward seek, before any post-seek frame is delivered).
    MediaCodecCore core(nullptr, MediaCodecOptions{.simulate_hw_failure_at_packet = 4});
    GuestDriver guest(&core, clip, kVersion200);
    guest.InitContext();

    // Pre-seek playback at high PTS values (10000..40000).
    std::vector<DecodedFrame> pre_seek;
    for (size_t i = 0; i < clip.packets.size(); ++i) {
        guest.DecodeImage(clip.packets[i], 10000ULL * (i + 1));
        for (DecodedFrame& f : guest.DrainFrames(kNoColorBuffer)) {
            pre_seek.push_back(std::move(f));
        }
    }
    guest.Flush();
    for (DecodedFrame& f : guest.DrainFrames(kNoColorBuffer)) {
        pre_seek.push_back(std::move(f));
    }
    ASSERT_THAT(pre_seek, SizeIs(kNumFrames));

    // Backward seek to lower PTS values (1000..4000).
    std::vector<DecodedFrame> post_seek;
    guest.Feed(clip, 0, clip.packets.size(), kNoColorBuffer, &post_seek);
    guest.Flush();
    for (DecodedFrame& f : guest.DrainFrames(kNoColorBuffer)) {
        post_seek.push_back(std::move(f));
    }
    ExpectSameFrames(post_seek, reference);
}

// 16-bit conversion helpers in frame_convert.cc must handle negative linesize
// (bottom-up frames) and unaligned (odd-address) backing buffers without UB
// or OOB reads (P2-16).
TEST(FrameConvertTest, SixteenBitNegativeLinesizeAndUnalignedBuffer) {
    constexpr int kTestW = 4;
    constexpr int kTestH = 4;

    // 1. YUV420P10LE (10-bit in low 10 bits of uint16_t -> >> 2).
    {
        const size_t y_row_bytes = static_cast<size_t>(kTestW) * 2U;
        const size_t uv_row_bytes = static_cast<size_t>(kTestW / 2) * 2U;
        std::vector<uint8_t> raw(1 + y_row_bytes * kTestH + 2U * uv_row_bytes * (kTestH / 2), 0);
        // Intentionally start at odd address (+1) to verify unaligned reads.
        uint8_t* y_base = raw.data() + 1;
        uint8_t* u_base = y_base + y_row_bytes * kTestH;
        uint8_t* v_base = u_base + uv_row_bytes * (kTestH / 2);

        // Store rows upside-down in memory so negative linesize reads row 0..3 top-down.
        for (int row = 0; row < kTestH; ++row) {
            uint8_t* mem_row = y_base + static_cast<size_t>(kTestH - 1 - row) * y_row_bytes;
            for (int x = 0; x < kTestW; ++x) {
                const uint8_t expected = static_cast<uint8_t>(20 + row * 10 + x);
                const auto sample = static_cast<uint16_t>(static_cast<uint32_t>(expected) << 2);
                std::memcpy(mem_row + static_cast<size_t>(x) * 2U, &sample, sizeof(sample));
            }
        }
        for (int row = 0; row < kTestH / 2; ++row) {
            uint8_t* u_mem = u_base + static_cast<size_t>(kTestH / 2 - 1 - row) * uv_row_bytes;
            uint8_t* v_mem = v_base + static_cast<size_t>(kTestH / 2 - 1 - row) * uv_row_bytes;
            for (int x = 0; x < kTestW / 2; ++x) {
                const auto u16 =
                        static_cast<uint16_t>(static_cast<uint32_t>(100 + row * 10 + x) << 2);
                const auto v16 =
                        static_cast<uint16_t>(static_cast<uint32_t>(150 + row * 10 + x) << 2);
                std::memcpy(u_mem + static_cast<size_t>(x) * 2U, &u16, sizeof(u16));
                std::memcpy(v_mem + static_cast<size_t>(x) * 2U, &v16, sizeof(v16));
            }
        }

        AVFrame* frame = av_frame_alloc();
        ASSERT_NE(frame, nullptr);
        frame->format = AV_PIX_FMT_YUV420P10LE;
        frame->width = kTestW;
        frame->height = kTestH;
        frame->data[0] = y_base + static_cast<size_t>(kTestH - 1) * y_row_bytes;
        frame->data[1] = u_base + static_cast<size_t>(kTestH / 2 - 1) * uv_row_bytes;
        frame->data[2] = v_base + static_cast<size_t>(kTestH / 2 - 1) * uv_row_bytes;
        frame->linesize[0] = -static_cast<int>(y_row_bytes);
        frame->linesize[1] = -static_cast<int>(uv_row_bytes);
        frame->linesize[2] = -static_cast<int>(uv_row_bytes);

        std::vector<uint8_t> i420;
        ASSERT_TRUE(ConvertFrameToI420(frame, &i420));
        ASSERT_EQ(i420.size(), I420FrameSize(kTestW, kTestH));
        for (int row = 0; row < kTestH; ++row) {
            for (int x = 0; x < kTestW; ++x) {
                EXPECT_EQ(i420[static_cast<size_t>(row) * kTestW + x],
                          static_cast<uint8_t>(20 + row * 10 + x));
            }
        }
        const size_t y_bytes = static_cast<size_t>(kTestW) * kTestH;
        const size_t uv_bytes = I420ChromaPlaneSize(kTestW, kTestH);
        for (int row = 0; row < kTestH / 2; ++row) {
            for (int x = 0; x < kTestW / 2; ++x) {
                const size_t idx = static_cast<size_t>(row) * (kTestW / 2) + x;
                EXPECT_EQ(i420[y_bytes + idx], static_cast<uint8_t>(100 + row * 10 + x));
                EXPECT_EQ(i420[y_bytes + uv_bytes + idx], static_cast<uint8_t>(150 + row * 10 + x));
            }
        }
        av_frame_free(&frame);
    }

    // 2. P010LE (10-bit MSB-aligned in uint16_t -> >> 8).
    {
        const size_t row_bytes = static_cast<size_t>(kTestW) * 2U;
        std::vector<uint8_t> raw(1 + row_bytes * kTestH + row_bytes * (kTestH / 2), 0);
        uint8_t* y_base = raw.data() + 1;
        uint8_t* uv_base = y_base + row_bytes * kTestH;

        for (int row = 0; row < kTestH; ++row) {
            uint8_t* mem_row = y_base + static_cast<size_t>(kTestH - 1 - row) * row_bytes;
            for (int x = 0; x < kTestW; ++x) {
                const auto sample =
                        static_cast<uint16_t>(static_cast<uint32_t>(40 + row * 10 + x) << 8);
                std::memcpy(mem_row + static_cast<size_t>(x) * 2U, &sample, sizeof(sample));
            }
        }
        for (int row = 0; row < kTestH / 2; ++row) {
            uint8_t* uv_mem = uv_base + static_cast<size_t>(kTestH / 2 - 1 - row) * row_bytes;
            for (int x = 0; x < kTestW / 2; ++x) {
                const auto u16 =
                        static_cast<uint16_t>(static_cast<uint32_t>(90 + row * 10 + x) << 8);
                const auto v16 =
                        static_cast<uint16_t>(static_cast<uint32_t>(180 + row * 10 + x) << 8);
                std::memcpy(uv_mem + static_cast<size_t>(x) * 4U, &u16, sizeof(u16));
                std::memcpy(uv_mem + static_cast<size_t>(x) * 4U + 2U, &v16, sizeof(v16));
            }
        }

        AVFrame* frame = av_frame_alloc();
        ASSERT_NE(frame, nullptr);
        frame->format = AV_PIX_FMT_P010LE;
        frame->width = kTestW;
        frame->height = kTestH;
        frame->data[0] = y_base + static_cast<size_t>(kTestH - 1) * row_bytes;
        frame->data[1] = uv_base + static_cast<size_t>(kTestH / 2 - 1) * row_bytes;
        frame->linesize[0] = -static_cast<int>(row_bytes);
        frame->linesize[1] = -static_cast<int>(row_bytes);

        std::vector<uint8_t> i420;
        ASSERT_TRUE(ConvertFrameToI420(frame, &i420));
        const size_t y_bytes = static_cast<size_t>(kTestW) * kTestH;
        const size_t uv_bytes = I420ChromaPlaneSize(kTestW, kTestH);
        for (int row = 0; row < kTestH; ++row) {
            for (int x = 0; x < kTestW; ++x) {
                EXPECT_EQ(i420[static_cast<size_t>(row) * kTestW + x],
                          static_cast<uint8_t>(40 + row * 10 + x));
            }
        }
        for (int row = 0; row < kTestH / 2; ++row) {
            for (int x = 0; x < kTestW / 2; ++x) {
                const size_t idx = static_cast<size_t>(row) * (kTestW / 2) + x;
                EXPECT_EQ(i420[y_bytes + idx], static_cast<uint8_t>(90 + row * 10 + x));
                EXPECT_EQ(i420[y_bytes + uv_bytes + idx], static_cast<uint8_t>(180 + row * 10 + x));
            }
        }
        av_frame_free(&frame);
    }
}

// NALU parser edge cases: 3-byte start code at offset 0 when size > 3 and
// HEVC forbidden_zero_bit enforcement on 3-byte start codes (P3-4).
TEST(NaluParserTest, ThreeByteStartCodeAtOffsetZeroAndHevcForbiddenZeroBit) {
    constexpr uint8_t kH264ThreeByte[] = {0x00, 0x00, 0x01, 0x67, 0x42};
    EXPECT_EQ(H264NaluParser::GetNextStartCodeHeader(kH264ThreeByte, sizeof(kH264ThreeByte)),
              kH264ThreeByte);
    EXPECT_EQ(HevcNaluParser::GetNextStartCodeHeader(kH264ThreeByte, sizeof(kH264ThreeByte)),
              kH264ThreeByte);

    constexpr uint8_t kHevcValidThreeByte[] = {0x00, 0x00, 0x01, 0x26, 0x01};
    EXPECT_EQ(HevcNaluParser::GetFrameNaluType(kHevcValidThreeByte, sizeof(kHevcValidThreeByte)),
              HevcNaluParser::HevcNaluType::IDR_W_RADL);

    constexpr uint8_t kHevcForbiddenBitSet[] = {0x00, 0x00, 0x01, 0xA6, 0x01};
    EXPECT_EQ(HevcNaluParser::GetFrameNaluType(kHevcForbiddenBitSet, sizeof(kHevcForbiddenBitSet)),
              HevcNaluParser::HevcNaluType::Undefined);
}

// Hostile guest offsets (UINT64_MAX) in DecodeImage / GetImage must be
// rejected cleanly without forming out-of-bounds pointers (P2-17).
TEST(MediaDecoderTest, HostileOffsetsDoNotTriggerPointerOverflow) {
    for (const auto& [name, codec] : AllClips()) {
        SCOPED_TRACE(name);
        const Clip clip = LoadClip(name, codec);
        MediaCodecCore core(nullptr);
        GuestDriver guest(&core, clip, kVersion200);
        guest.InitContext();

        guest.DecodeImageAt(std::numeric_limits<uint64_t>::max(), 16, 1000);
        if (!guest.IsVpx()) {
            EXPECT_EQ(guest.DecodeImageResult().first, 0U);
        }

        // Decode packets without draining so decoded frames are queued when
        // GetImage is invoked with UINT64_MAX.
        for (size_t i = 0; i < clip.packets.size(); ++i) {
            guest.DecodeImage(clip.packets[i], 1000ULL * (i + 1));
        }
        guest.Flush();
        DecodedFrame dummy;
        EXPECT_FALSE(
                guest.GetImageAt(std::numeric_limits<uint64_t>::max(), kNoColorBuffer, &dummy));
        guest.DestroyContext();
    }
}

// Encoder hardening tests covering dynamic resolution change + failed reopen
// recovery, PTS preservation, GetImage non-destructive small-buffer rejection,
// Flush/Reset backend resets, unaligned P010, I420 buffer stride, (codec, id)
// session isolation, runtime session/packet caps, and snapshot validation
// (P2-15 & P3-4).
TEST(MediaVideoEncoderTest, HardeningDynamicResolutionFlushAndCaps) {
    auto write_at = [](uint8_t* base, size_t off, auto val) {
        std::memcpy(base + off, &val, sizeof(val));
    };
    auto read_at = []<typename T>(const uint8_t* base, size_t off) {
        T val{};
        std::memcpy(&val, base + off, sizeof(T));
        return val;
    };
    auto make_meta = [](MediaCodecType type, uint32_t slot_idx, MediaOperation op) -> uint64_t {
        return (static_cast<uint64_t>(type) << 56) | (static_cast<uint64_t>(slot_idx) << 8) |
               static_cast<uint64_t>(op);
    };

    MediaCodecCore core(nullptr);
    std::vector<uint8_t> region(MediaCodecCore::kRegionSize, 0);
    uint8_t* slot = region.data();
    uint8_t* ret = slot + kReturnOffset;

    auto init_session = [&](MediaCodecType type, uint64_t id, uint32_t w, uint32_t h,
                            uint32_t fps = 30, uint32_t gop = 30) -> int32_t {
        std::memset(slot, 0, kReturnOffset + 64);
        write_at(slot, 0, id);
        write_at(slot, 8, static_cast<uint64_t>(w));
        write_at(slot, 16, static_cast<uint64_t>(h));
        write_at(slot, 24, uint64_t{500000});
        write_at(slot, 32, static_cast<uint64_t>(fps));
        write_at(slot, 40, static_cast<uint64_t>(gop));
        write_at(slot, 48, uint64_t{1});
        core.HandlePing(make_meta(type, 0, MediaOperation::InitContext), region.data(),
                        region.size());
        return read_at.template operator()<int32_t>(ret, 0);
    };

    auto encode_frame = [&](MediaCodecType type, uint64_t id, size_t data_offset, size_t data_size,
                            uint64_t pts_us, uint32_t flags = 0, uint32_t new_w = 0,
                            uint32_t new_h = 0, uint32_t buf_w = 0, uint32_t buf_h = 0) -> int32_t {
        std::memset(slot, 0, kReturnOffset + 64);
        write_at(slot, 0, id);
        write_at(slot, 8, static_cast<uint64_t>(data_offset));
        write_at(slot, 16, static_cast<uint64_t>(data_size));
        write_at(slot, 24, pts_us);
        write_at(slot, 32, static_cast<uint64_t>(flags));
        write_at(slot, 40, uint64_t{0});
        write_at(slot, 48, static_cast<uint64_t>(new_w));
        write_at(slot, 56, static_cast<uint64_t>(new_h));
        write_at(slot, 64, static_cast<uint64_t>(buf_w) << 32);
        write_at(slot, 72, static_cast<uint64_t>(buf_h));
        core.HandlePing(make_meta(type, 0, MediaOperation::DecodeImage), region.data(),
                        region.size());
        return read_at.template operator()<int32_t>(ret, 0);
    };

    struct PoppedPacket {
        std::vector<uint8_t> bytes;
        uint32_t flags = 0;
        uint64_t pts = 0;
    };
    auto pop_all = [&](MediaCodecType type, uint64_t id) {
        std::vector<PoppedPacket> out;
        for (;;) {
            std::memset(slot, 0, kReturnOffset + 64);
            write_at(slot, 0, id);
            write_at(slot, 56, static_cast<uint64_t>(kOutputOffset));
            write_at(ret, 0, int32_t{1});
            core.HandlePing(make_meta(type, 0, MediaOperation::GetImage), region.data(),
                            region.size());
            if (read_at.template operator()<int32_t>(ret, 0) != 0) {
                break;
            }
            const uint32_t pkt_size = read_at.template operator()<uint32_t>(ret, 8);
            const uint32_t pkt_flags = read_at.template operator()<uint32_t>(ret, 16);
            const uint64_t pkt_pts = read_at.template operator()<uint64_t>(ret, 24);
            out.push_back(PoppedPacket{
                std::vector<uint8_t>(slot + kOutputOffset, slot + kOutputOffset + pkt_size),
                pkt_flags,
                pkt_pts,
            });
        }
        return out;
    };

    // 1. Invalid Init parameters rejected (fps > kMaxFps, gop > INT_MAX).
    EXPECT_EQ(init_session(MediaCodecType::H264Encoder, 1, 64, 64, 2000000U, 30), -1);
    EXPECT_EQ(init_session(MediaCodecType::H264Encoder, 1, 64, 64, 30, 0x80000000U), -1);

    // 2. Dynamic resolution change (64x64 -> 96x64) emits fresh CSD + keyframe,
    //    preserves actual PTS, and invalid resolution change keeps session usable.
    ASSERT_EQ(init_session(MediaCodecType::H264Encoder, 1, 64, 64), 0);
    {
        const size_t sz64 = I420FrameSize(64, 64);
        std::memset(slot + kInputOffset, 0x60, sz64);
        ASSERT_EQ(encode_frame(MediaCodecType::H264Encoder, 1, kInputOffset, sz64, 123456ULL), 0);
        const std::vector<PoppedPacket> p0 = pop_all(MediaCodecType::H264Encoder, 1);
        ASSERT_GE(p0.size(), 2U);
        EXPECT_NE(p0[0].flags & MediaVideoEncoder::kFlagCodecConfig, 0U);
        EXPECT_EQ(p0[0].pts, 123456ULL);
        EXPECT_NE(p0[1].flags & MediaVideoEncoder::kFlagKeyFrame, 0U);
        EXPECT_EQ(p0[1].pts, 123456ULL);

        // Dynamic resize to 96x64 -> must re-emit CSD and keyframe with new PTS.
        const size_t sz96 = I420FrameSize(96, 64);
        std::memset(slot + kInputOffset, 0x70, sz96);
        ASSERT_EQ(encode_frame(MediaCodecType::H264Encoder, 1, kInputOffset, sz96, 234567ULL, 0, 96,
                               64),
                  0);
        const std::vector<PoppedPacket> p1 = pop_all(MediaCodecType::H264Encoder, 1);
        ASSERT_GE(p1.size(), 2U);
        EXPECT_NE(p1[0].flags & MediaVideoEncoder::kFlagCodecConfig, 0U);
        EXPECT_EQ(p1[0].pts, 234567ULL);
        EXPECT_NE(p1[1].flags & MediaVideoEncoder::kFlagKeyFrame, 0U);
        EXPECT_EQ(p1[1].pts, 234567ULL);

        // Invalid dynamic resize (99999x64) fails without breaking 96x64 session.
        EXPECT_EQ(encode_frame(MediaCodecType::H264Encoder, 1, kInputOffset, sz96, 300000ULL, 0,
                               99999, 64),
                  -1);

        // Next valid 96x64 frame still encodes cleanly.
        ASSERT_EQ(encode_frame(MediaCodecType::H264Encoder, 1, kInputOffset, sz96, 345678ULL), 0);

        // 3. GetImage with too-small output space returns -1 and keeps the packet.
        std::memset(slot, 0, kReturnOffset + 64);
        write_at(slot, 0, uint64_t{1});
        write_at(slot, 56, static_cast<uint64_t>(region.size() - 4));
        core.HandlePing(make_meta(MediaCodecType::H264Encoder, 0, MediaOperation::GetImage),
                        region.data(), region.size());
        EXPECT_EQ(read_at.template operator()<int32_t>(ret, 0), -1);

        const std::vector<PoppedPacket> p2 = pop_all(MediaCodecType::H264Encoder, 1);
        ASSERT_EQ(p2.size(), 1U);
        EXPECT_EQ(p2[0].pts, 345678ULL);

        // 4. Flush clears queued packets & resets backend (next frame is keyframe).
        ASSERT_EQ(encode_frame(MediaCodecType::H264Encoder, 1, kInputOffset, sz96, 400000ULL), 0);
        std::memset(slot, 0, kReturnOffset + 64);
        write_at(slot, 0, uint64_t{1});
        core.HandlePing(make_meta(MediaCodecType::H264Encoder, 0, MediaOperation::Flush),
                        region.data(), region.size());
        EXPECT_EQ(read_at.template operator()<int32_t>(ret, 0), 0);
        EXPECT_TRUE(pop_all(MediaCodecType::H264Encoder, 1).empty());

        ASSERT_EQ(encode_frame(MediaCodecType::H264Encoder, 1, kInputOffset, sz96, 500000ULL), 0);
        const std::vector<PoppedPacket> p_after_flush = pop_all(MediaCodecType::H264Encoder, 1);
        ASSERT_EQ(p_after_flush.size(), 1U);
        EXPECT_NE(p_after_flush[0].flags & MediaVideoEncoder::kFlagKeyFrame, 0U);
        EXPECT_EQ(p_after_flush[0].pts, 500000ULL);

        // 5. Reset clears packets & re-emits CSD on next frame.
        std::memset(slot, 0, kReturnOffset + 64);
        write_at(slot, 0, uint64_t{1});
        core.HandlePing(make_meta(MediaCodecType::H264Encoder, 0, MediaOperation::Reset),
                        region.data(), region.size());
        EXPECT_EQ(read_at.template operator()<int32_t>(ret, 0), 0);

        ASSERT_EQ(encode_frame(MediaCodecType::H264Encoder, 1, kInputOffset, sz96, 600000ULL), 0);
        const std::vector<PoppedPacket> p_after_reset = pop_all(MediaCodecType::H264Encoder, 1);
        ASSERT_GE(p_after_reset.size(), 2U);
        EXPECT_NE(p_after_reset[0].flags & MediaVideoEncoder::kFlagCodecConfig, 0U);
        EXPECT_NE(p_after_reset[1].flags & MediaVideoEncoder::kFlagKeyFrame, 0U);
    }

    // 6. Unaligned P010 input (odd buffer offset) and strided I420 (buf_w > w),
    //    plus (codec_type, id) isolation with same numeric id=1 as H264Encoder.
    ASSERT_EQ(init_session(MediaCodecType::VP8Encoder, 1, 64, 64), 0);
    {
        const size_t p010_bytes = size_t{64} * 64U * 3U;
        const size_t odd_offset = kInputOffset + 1;
        std::memset(slot + odd_offset, 0x80, p010_bytes);
        ASSERT_EQ(encode_frame(MediaCodecType::VP8Encoder, 1, odd_offset, p010_bytes, 10000ULL,
                               MediaVideoEncoder::kInputFormatP010
                                       << MediaVideoEncoder::kInputFormatShift),
                  0);
        EXPECT_FALSE(pop_all(MediaCodecType::VP8Encoder, 1).empty());

        // Strided I420: buf_width = 96, buf_height = 80 for 64x64 frame.
        const size_t strided_i420 = I420FrameSize(96, 80);
        std::memset(slot + kInputOffset, 0x70, strided_i420);
        ASSERT_EQ(encode_frame(MediaCodecType::VP8Encoder, 1, kInputOffset, strided_i420, 43333ULL,
                               0, 0, 0, 96, 80),
                  0);
        EXPECT_FALSE(pop_all(MediaCodecType::VP8Encoder, 1).empty());

        // Destroying VP8Encoder id=1 must NOT affect H264Encoder id=1.
        std::memset(slot, 0, kReturnOffset + 64);
        write_at(slot, 0, uint64_t{1});
        core.HandlePing(make_meta(MediaCodecType::VP8Encoder, 0, MediaOperation::DestroyContext),
                        region.data(), region.size());
        const size_t sz96 = I420FrameSize(96, 64);
        EXPECT_EQ(encode_frame(MediaCodecType::H264Encoder, 1, kInputOffset, sz96, 700000ULL), 0);
        EXPECT_FALSE(pop_all(MediaCodecType::H264Encoder, 1).empty());
    }

    // 7. Runtime session cap (256) and queued packet cap (1024) using fast
    //    32x32 HEVC I_PCM sessions.
    {
        MediaCodecCore cap_core(nullptr);
        auto cap_init = [&](uint64_t id) -> int32_t {
            std::memset(slot, 0, kReturnOffset + 64);
            write_at(slot, 0, id);
            write_at(slot, 8, uint64_t{32});
            write_at(slot, 16, uint64_t{32});
            write_at(slot, 24, uint64_t{500000});
            write_at(slot, 32, uint64_t{30});
            write_at(slot, 40, uint64_t{30});
            cap_core.HandlePing(
                    make_meta(MediaCodecType::HevcEncoder, 0, MediaOperation::InitContext),
                    region.data(), region.size());
            return read_at.template operator()<int32_t>(ret, 0);
        };
        for (uint64_t i = 0; i < 256; ++i) {
            ASSERT_EQ(cap_init(i), 0) << "session " << i;
        }
        EXPECT_EQ(cap_init(256), -1) << "257th distinct session must be rejected";

        // Queue up to 1024 packets on session 0 (frame 0 adds CSD+IDR = 2,
        // frames 1..1022 add 1 each = 1024 total; frame 1023 must fail).
        const size_t sz32 = I420FrameSize(32, 32);
        std::memset(slot + kInputOffset, 0x40, sz32);
        for (uint64_t f = 0; f < 1023; ++f) {
            std::memset(slot, 0, kReturnOffset + 64);
            write_at(slot, 0, uint64_t{0});
            write_at(slot, 8, static_cast<uint64_t>(kInputOffset));
            write_at(slot, 16, static_cast<uint64_t>(sz32));
            write_at(slot, 24, f * 33333ULL);
            cap_core.HandlePing(
                    make_meta(MediaCodecType::HevcEncoder, 0, MediaOperation::DecodeImage),
                    region.data(), region.size());
            ASSERT_EQ(read_at.template operator()<int32_t>(ret, 0), 0) << "frame " << f;
        }
        std::memset(slot, 0, kReturnOffset + 64);
        write_at(slot, 0, uint64_t{0});
        write_at(slot, 8, static_cast<uint64_t>(kInputOffset));
        write_at(slot, 16, static_cast<uint64_t>(sz32));
        write_at(slot, 24, 1023ULL * 33333ULL);
        cap_core.HandlePing(make_meta(MediaCodecType::HevcEncoder, 0, MediaOperation::DecodeImage),
                            region.data(), region.size());
        EXPECT_EQ(read_at.template operator()<int32_t>(ret, 0), -1)
                << "packet queue beyond 1024 must be rejected";
    }

    // 8. Snapshot Load() rejects invalid codec_type, dimensions, fps, and gop.
    struct BadSnapshotCase {
        const char* name;
        uint32_t type_raw;
        uint32_t width;
        uint32_t height;
        uint32_t fps;
        uint32_t gop;
    };
    constexpr uint32_t kH264Enc = static_cast<uint32_t>(MediaCodecType::H264Encoder);
    constexpr BadSnapshotCase kBadSnapshots[] = {
        {"truncated_type_overflow", 0x105U, 64, 64, 30, 30},
        {"decoder_type", static_cast<uint32_t>(MediaCodecType::H264Codec), 64, 64, 30, 30},
        {"zero_width", kH264Enc, 0, 64, 30, 30},
        {"huge_height", kH264Enc, 64, 99999, 30, 30},
        {"zero_fps", kH264Enc, 64, 64, 0, 30},
        {"huge_fps", kH264Enc, 64, 64, 2000000U, 30},
        {"zero_gop", kH264Enc, 64, 64, 30, 0},
        {"huge_gop", kH264Enc, 64, 64, 30, 0x80000000U},
    };
    for (const BadSnapshotCase& tc : kBadSnapshots) {
        SCOPED_TRACE(tc.name);
        archive::DequeArchive bad_archive;
        bad_archive << uint32_t{1} << uint64_t{1} << tc.type_raw << tc.width << tc.height
                    << uint32_t{500000} << tc.fps << tc.gop << uint32_t{1} << uint32_t{0}
                    << uint32_t{0} << uint32_t{0} << uint32_t{0} << uint32_t{0} << uint32_t{0}
                    << uint32_t{8} << uint64_t{0} << uint8_t{0} << uint32_t{0};
        std::unique_ptr<MediaVideoEncoder> enc = MediaVideoEncoder::Create();
        EXPECT_FALSE(enc->Load(bad_archive).ok());
    }
}

TEST(MediaVideoEncoderTest, ProfileLevelCsdAnd10BitAv1RoundTrip) {
    auto write_at = [](uint8_t* base, size_t off, auto val) {
        std::memcpy(base + off, &val, sizeof(val));
    };
    auto read_at = []<typename T>(const uint8_t* base, size_t off) {
        T val{};
        std::memcpy(&val, base + off, sizeof(T));
        return val;
    };
    auto make_meta = [](MediaCodecType type, uint32_t slot_idx, MediaOperation op) -> uint64_t {
        return (static_cast<uint64_t>(type) << 56) | (static_cast<uint64_t>(slot_idx) << 8) |
               static_cast<uint64_t>(op);
    };

    auto encode_one_and_get_csd =
            [&](MediaCodecType enc_type, uint32_t w, uint32_t h, uint32_t profile, uint32_t level,
                uint32_t bit_depth, uint32_t input_fmt, const std::vector<uint8_t>& frame_data,
                std::vector<uint8_t>* out_csd, std::vector<uint8_t>* out_frame) {
                MediaCodecCore core(nullptr, MediaCodecOptions{.allow_hw_decode = false});
                std::vector<uint8_t> region(MediaCodecCore::kRegionSize, 0);
                uint8_t* slot = region.data();
                uint8_t* ret = slot + kReturnOffset;

                write_at(slot, 0, uint64_t{101});
                write_at(slot, 8, static_cast<uint64_t>(w));
                write_at(slot, 16, static_cast<uint64_t>(h));
                write_at(slot, 24, uint64_t{500000});
                write_at(slot, 32, uint64_t{30});
                write_at(slot, 40, uint64_t{30});
                write_at(slot, 48, uint64_t{0});
                write_at(slot, 56, uint64_t{2});  // limited range
                write_at(slot, 64, uint64_t{1});  // BT709 primaries
                write_at(slot, 72, uint64_t{3});  // SMPTE170M transfer
                write_at(slot, 80, uint64_t{1});  // BT709 matrix
                write_at(slot, 88, static_cast<uint64_t>(profile));
                write_at(slot, 96, static_cast<uint64_t>(level));
                write_at(slot, 104, static_cast<uint64_t>(bit_depth));
                core.HandlePing(make_meta(enc_type, 0, MediaOperation::InitContext), region.data(),
                                region.size());
                ASSERT_EQ(read_at.template operator()<int32_t>(ret, 0), 0);

                std::memcpy(slot + kInputOffset, frame_data.data(), frame_data.size());
                const uint64_t flags =
                        MediaVideoEncoder::kFlagKeyFrame | MediaVideoEncoder::kFlagEndOfStream |
                        (static_cast<uint64_t>(input_fmt) << MediaVideoEncoder::kInputFormatShift);
                std::memset(slot, 0, kReturnOffset + 64);
                write_at(slot, 0, uint64_t{101});
                write_at(slot, 8, static_cast<uint64_t>(kInputOffset));
                write_at(slot, 16, static_cast<uint64_t>(frame_data.size()));
                write_at(slot, 24, uint64_t{33333});
                write_at(slot, 32, flags);
                write_at(slot, 40, uint64_t{0});
                write_at(slot, 48, uint64_t{0});
                write_at(slot, 56, uint64_t{0});
                core.HandlePing(make_meta(enc_type, 0, MediaOperation::DecodeImage), region.data(),
                                region.size());
                ASSERT_EQ(read_at.template operator()<int32_t>(ret, 0), 0);

                for (;;) {
                    write_at(slot, 0, uint64_t{101});
                    write_at(slot, 56, static_cast<uint64_t>(kOutputOffset));
                    core.HandlePing(make_meta(enc_type, 0, MediaOperation::GetImage), region.data(),
                                    region.size());
                    if (read_at.template operator()<int32_t>(ret, 0) != 0) {
                        break;
                    }
                    const uint32_t sz = read_at.template operator()<uint32_t>(ret, 8);
                    const uint32_t pkt_flags = read_at.template operator()<uint32_t>(ret, 16);
                    std::vector<uint8_t> pkt(slot + kOutputOffset, slot + kOutputOffset + sz);
                    if ((pkt_flags & MediaVideoEncoder::kFlagCodecConfig) != 0) {
                        *out_csd = std::move(pkt);
                    } else {
                        *out_frame = std::move(pkt);
                    }
                }
            };

    const std::vector<uint8_t> i420_64(I420FrameSize(64, 64), 0x80);

    // 1. H.264 Main Profile Level 3.1: SPS profile_idc=77, level_idc=31.
    {
        std::vector<uint8_t> csd, frame;
        encode_one_and_get_csd(MediaCodecType::H264Encoder, 64, 64, 77, 31, 8,
                               MediaVideoEncoder::kInputFormatI420, i420_64, &csd, &frame);
        ASSERT_GE(csd.size(), 8U);
        ASSERT_EQ(csd[0], 0);
        ASSERT_EQ(csd[1], 0);
        ASSERT_EQ(csd[2], 0);
        ASSERT_EQ(csd[3], 1);
        ASSERT_EQ(csd[4] & 0x1F, 7);  // SPS
        EXPECT_EQ(csd[5], 77U);       // Main profile_idc
        EXPECT_EQ(csd[7], 31U);       // Level 3.1
    }

    // 2. H.264 Baseline Profile Level 2.0: SPS profile_idc=66, level_idc=20.
    {
        std::vector<uint8_t> csd, frame;
        encode_one_and_get_csd(MediaCodecType::H264Encoder, 64, 64, 66, 20, 8,
                               MediaVideoEncoder::kInputFormatI420, i420_64, &csd, &frame);
        ASSERT_GE(csd.size(), 8U);
        EXPECT_EQ(csd[5], 66U);  // Baseline profile_idc
        EXPECT_EQ(csd[7], 20U);  // Level 2.0
    }

    // 3. HEVC I_PCM (32x32) Level 3.1 (general_level_idc=93).
    {
        const std::vector<uint8_t> i420_32(I420FrameSize(32, 32), 0x80);
        std::vector<uint8_t> csd, frame;
        encode_one_and_get_csd(MediaCodecType::HevcEncoder, 32, 32, 1, 93, 8,
                               MediaVideoEncoder::kInputFormatI420, i420_32, &csd, &frame);
        ASSERT_GE(csd.size(), 25U);
        EXPECT_EQ((csd[4] >> 1) & 0x3F, 32U);
        // Strip Annex-B emulation prevention bytes (00 00 03 -> 00 00) from the VPS NAL
        // (stopping at the next start code) and check general_level_idc at RBSP offset 17
        // (2-byte NAL header + 4-byte VPS header + 11 bytes of profile_tier_level).
        std::vector<uint8_t> vps_rbsp;
        for (size_t i = 4; i < csd.size(); ++i) {
            if (i + 3 < csd.size() && csd[i] == 0 && csd[i + 1] == 0 && csd[i + 2] == 0 &&
                csd[i + 3] == 1) {
                break;
            }
            if (vps_rbsp.size() >= 2 && vps_rbsp[vps_rbsp.size() - 2] == 0 &&
                vps_rbsp[vps_rbsp.size() - 1] == 0 && csd[i] == 3) {
                continue;
            }
            vps_rbsp.push_back(csd[i]);
        }
        ASSERT_GE(vps_rbsp.size(), 18U);
        EXPECT_EQ(vps_rbsp[17], 93U);
    }

    // 4. VP9 Profile 0 Level 3.0 -> vpcC byte[5] == 30.
    {
        std::vector<uint8_t> csd, frame;
        encode_one_and_get_csd(MediaCodecType::VP9Encoder, 64, 64, 0, 30, 8,
                               MediaVideoEncoder::kInputFormatI420, i420_64, &csd, &frame);
        ASSERT_EQ(csd.size(), 12U);
        EXPECT_EQ(csd[2], 0U);
        EXPECT_EQ(csd[5], 30U);
        EXPECT_EQ(csd[8], 8U);
    }

    // 5. AV1 8-bit Level 3.1 (seq_level_idx = 5) -> av1C byte[1] == 5, byte[2] == 0x0C.
    {
        std::vector<uint8_t> csd, frame;
        encode_one_and_get_csd(MediaCodecType::Av1Encoder, 64, 64, 0, 31, 8,
                               MediaVideoEncoder::kInputFormatI420, i420_64, &csd, &frame);
        ASSERT_GT(csd.size(), 4U);
        EXPECT_EQ(csd[0], 0x81U);
        EXPECT_EQ(csd[1] & 0x1FU, 5U);
        EXPECT_EQ((csd[2] & 0x40U), 0U);  // high_bitdepth == 0
    }

    // 6. AV1 10-bit P010 -> av1C high_bitdepth == 1 and decodes via AV1 decoder with color aspects.
    {
        const uint32_t w = 64, h = 64;
        std::vector<uint8_t> p010(static_cast<size_t>(w) * h * 3U, 0);
        for (size_t i = 0; i < static_cast<size_t>(w) * h; ++i) {
            const uint16_t y10 = static_cast<uint16_t>((200 + (i % 500)) << 6);
            std::memcpy(p010.data() + i * 2U, &y10, sizeof(y10));
        }
        for (size_t i = 0; i < static_cast<size_t>(w) * (h / 2U); ++i) {
            const uint16_t uv10 = static_cast<uint16_t>(512U << 6);
            std::memcpy(p010.data() + static_cast<size_t>(w) * h * 2U + i * 2U, &uv10,
                        sizeof(uv10));
        }
        std::vector<uint8_t> csd, frame;
        encode_one_and_get_csd(MediaCodecType::Av1Encoder, w, h, 0, 30, 10,
                               MediaVideoEncoder::kInputFormatP010, p010, &csd, &frame);
        ASSERT_GT(csd.size(), 4U);
        EXPECT_EQ(csd[0], 0x81U);
        EXPECT_EQ(csd[1] & 0x1FU, 4U);    // Level 3.0 -> seq_level_idx 4
        EXPECT_NE((csd[2] & 0x40U), 0U);  // high_bitdepth == 1
        ASSERT_FALSE(frame.empty());

        // Decode with MediaVpxDecoder (AV1) and verify GetImage returns color aspects at
        // ret+40..52.
        MediaCodecCore dec_core(nullptr, MediaCodecOptions{.allow_hw_decode = false});
        std::vector<uint8_t> dec_region(MediaCodecCore::kRegionSize, 0);
        uint8_t* dec_slot = dec_region.data();
        uint8_t* dec_ret = dec_slot + kReturnOffset;
        write_at(dec_slot, 0, uint64_t{77});
        write_at(dec_slot, 8, uint32_t{200});
        dec_core.HandlePing(make_meta(MediaCodecType::Av1Codec, 0, MediaOperation::InitContext),
                            dec_region.data(), dec_region.size());

        std::memcpy(dec_slot + kInputOffset, frame.data(), frame.size());
        write_at(dec_slot, 0, uint64_t{77});
        write_at(dec_slot, 8, static_cast<uint64_t>(kInputOffset));
        write_at(dec_slot, 16, static_cast<uint64_t>(frame.size()));
        write_at(dec_slot, 24, uint64_t{33333});
        dec_core.HandlePing(make_meta(MediaCodecType::Av1Codec, 0, MediaOperation::DecodeImage),
                            dec_region.data(), dec_region.size());

        write_at(dec_slot, 0, uint64_t{77});
        write_at(dec_slot, 8, static_cast<uint64_t>(w));
        write_at(dec_slot, 16, static_cast<uint64_t>(h));
        write_at(dec_slot, 24, static_cast<uint64_t>(w));
        write_at(dec_slot, 32, static_cast<uint64_t>(h));
        write_at(dec_slot, 40, uint64_t{1});
        write_at(dec_slot, 48, int32_t{-1});
        write_at(dec_slot, 56, static_cast<uint64_t>(kOutputOffset));
        dec_core.HandlePing(make_meta(MediaCodecType::Av1Codec, 0, MediaOperation::GetImage),
                            dec_region.data(), dec_region.size());
        ASSERT_EQ(read_at.template operator()<int32_t>(dec_ret, 0), 0);
        EXPECT_EQ(read_at.template operator()<uint32_t>(dec_ret, 40),
                  static_cast<uint32_t>(AVCOL_PRI_BT709));
        EXPECT_EQ(read_at.template operator()<uint32_t>(dec_ret, 44),
                  static_cast<uint32_t>(AVCOL_RANGE_MPEG));
        EXPECT_EQ(read_at.template operator()<uint32_t>(dec_ret, 48),
                  static_cast<uint32_t>(AVCOL_SPC_BT709));
        EXPECT_EQ(read_at.template operator()<uint32_t>(dec_ret, 52),
                  static_cast<uint32_t>(AVCOL_TRC_SMPTE170M));
    }
}

TEST(MediaVideoEncoderTest, Vp9CbrAndDynamicBitrateChange) {
    auto write_at = [](uint8_t* base, size_t off, auto val) {
        std::memcpy(base + off, &val, sizeof(val));
    };
    auto read_at = []<typename T>(const uint8_t* base, size_t off) {
        T val{};
        std::memcpy(&val, base + off, sizeof(T));
        return val;
    };
    auto make_meta = [](MediaCodecType type, uint32_t slot_idx, MediaOperation op) -> uint64_t {
        return (static_cast<uint64_t>(type) << 56) | (static_cast<uint64_t>(slot_idx) << 8) |
               static_cast<uint64_t>(op);
    };

    MediaCodecCore core(nullptr, MediaCodecOptions{.allow_hw_decode = false});
    std::vector<uint8_t> region(MediaCodecCore::kRegionSize, 0);
    uint8_t* slot = region.data();
    uint8_t* ret = slot + kReturnOffset;

    constexpr uint32_t kW = 320, kH = 240;
    write_at(slot, 0, uint64_t{55});
    write_at(slot, 8, uint64_t{kW});
    write_at(slot, 16, uint64_t{kH});
    write_at(slot, 24, uint64_t{400000});  // 400 kbps
    write_at(slot, 32, uint64_t{30});
    write_at(slot, 40, uint64_t{30});
    write_at(slot, 48, uint64_t{1});  // CBR
    core.HandlePing(make_meta(MediaCodecType::VP9Encoder, 0, MediaOperation::InitContext),
                    region.data(), region.size());
    ASSERT_EQ(read_at.template operator()<int32_t>(ret, 0), 0);

    const size_t frame_bytes = I420FrameSize(kW, kH);
    std::vector<uint8_t> frame(frame_bytes, 128);
    size_t first_half_bytes = 0;
    size_t second_half_bytes = 0;

    for (uint32_t f = 0; f < 60; ++f) {
        // Generate moving spatially-correlated video texture (4x4 macro-texels + moving stripes)
        // so CBR can realistically target both 400 kbps and 800 kbps.
        for (uint32_t y = 0; y < kH; ++y) {
            for (uint32_t x = 0; x < kW; ++x) {
                const uint32_t bx = (x + f * 5U) / 4U;
                const uint32_t by = (y + f * 3U) / 4U;
                const uint32_t h = (bx * 73856093U) ^ (by * 19349663U) ^ (f * 83492791U);
                const uint32_t grad = ((x * 3U + y * 2U + f * 11U) & 0x7FU);
                frame[static_cast<size_t>(y) * kW + x] =
                        static_cast<uint8_t>(32U + ((h >> 24) & 0x7FU) + (grad >> 1));
            }
        }
        std::memcpy(slot + kInputOffset, frame.data(), frame_bytes);
        std::memset(slot, 0, kReturnOffset + 64);
        write_at(slot, 0, uint64_t{55});
        write_at(slot, 8, static_cast<uint64_t>(kInputOffset));
        write_at(slot, 16, static_cast<uint64_t>(frame_bytes));
        write_at(slot, 24, static_cast<uint64_t>(f) * 33333ULL);
        write_at(slot, 32, uint64_t{0});
        write_at(slot, 40, f >= 30 ? uint64_t{800000} : uint64_t{0});
        write_at(slot, 48, uint64_t{0});
        write_at(slot, 56, uint64_t{0});
        core.HandlePing(make_meta(MediaCodecType::VP9Encoder, 0, MediaOperation::DecodeImage),
                        region.data(), region.size());
        ASSERT_EQ(read_at.template operator()<int32_t>(ret, 0), 0);

        for (;;) {
            write_at(slot, 0, uint64_t{55});
            write_at(slot, 56, static_cast<uint64_t>(kOutputOffset));
            core.HandlePing(make_meta(MediaCodecType::VP9Encoder, 0, MediaOperation::GetImage),
                            region.data(), region.size());
            if (read_at.template operator()<int32_t>(ret, 0) != 0) {
                break;
            }
            const uint32_t sz = read_at.template operator()<uint32_t>(ret, 8);
            const uint32_t pkt_flags = read_at.template operator()<uint32_t>(ret, 16);
            if ((pkt_flags & MediaVideoEncoder::kFlagCodecConfig) == 0) {
                if (f < 30) {
                    first_half_bytes += sz;
                } else {
                    second_half_bytes += sz;
                }
            }
        }
    }
    const double bps_first = static_cast<double>(first_half_bytes) * 8.0;
    const double bps_second = static_cast<double>(second_half_bytes) * 8.0;
    EXPECT_GT(bps_first, 280000.0);
    EXPECT_LT(bps_first, 560000.0);
    EXPECT_GT(bps_second, bps_first * 1.4);
}

TEST(FrameConvertTest, ConvertFrameToI42016Supports10BitFormatsAndOddSizes) {
    constexpr int kW = 17;
    constexpr int kH = 13;
    constexpr int kUvW = (kW + 1) / 2;
    constexpr int kUvH = (kH + 1) / 2;
    constexpr size_t kYCount = static_cast<size_t>(kW) * kH;
    constexpr size_t kUvCount = static_cast<size_t>(kUvW) * kUvH;
    const size_t expected_size = I42016FrameSize(kW, kH);

    // 1. AV_PIX_FMT_YUV420P10LE
    {
        AVFrame* f = av_frame_alloc();
        ASSERT_NE(f, nullptr);
        f->format = AV_PIX_FMT_YUV420P10LE;
        f->width = kW;
        f->height = kH;
        ASSERT_EQ(av_frame_get_buffer(f, 0), 0);
        for (int y = 0; y < kH; ++y) {
            auto* row = reinterpret_cast<uint16_t*>(f->data[0] +
                                                    static_cast<ptrdiff_t>(y) * f->linesize[0]);
            for (int x = 0; x < kW; ++x) {
                row[x] = static_cast<uint16_t>((y * kW + x) & 0x3FF);
            }
        }
        for (int y = 0; y < kUvH; ++y) {
            auto* urow = reinterpret_cast<uint16_t*>(f->data[1] +
                                                     static_cast<ptrdiff_t>(y) * f->linesize[1]);
            auto* vrow = reinterpret_cast<uint16_t*>(f->data[2] +
                                                     static_cast<ptrdiff_t>(y) * f->linesize[2]);
            for (int x = 0; x < kUvW; ++x) {
                urow[x] = static_cast<uint16_t>(300 + y * kUvW + x);
                vrow[x] = static_cast<uint16_t>(700 + y * kUvW + x);
            }
        }
        std::vector<uint8_t> out;
        ASSERT_TRUE(ConvertFrameToI42016(f, &out));
        ASSERT_EQ(out.size(), expected_size);
        const auto* out16 = reinterpret_cast<const uint16_t*>(out.data());
        EXPECT_EQ(out16[0], 0U);
        EXPECT_EQ(out16[kYCount - 1], static_cast<uint16_t>((kYCount - 1) & 0x3FFU));
        const uint16_t* out_u = out16 + kYCount;
        const uint16_t* out_v = out_u + kUvCount;
        EXPECT_EQ(out_u[0], 300U);
        EXPECT_EQ(out_u[kUvCount - 1], static_cast<uint16_t>(300 + kUvCount - 1));
        EXPECT_EQ(out_v[0], 700U);
        EXPECT_EQ(out_v[kUvCount - 1], static_cast<uint16_t>(700 + kUvCount - 1));
        av_frame_free(&f);
    }

    // 2. AV_PIX_FMT_P010LE (10 bits in MSBs -> right-shifted by 6 into LSBs)
    {
        AVFrame* f = av_frame_alloc();
        ASSERT_NE(f, nullptr);
        f->format = AV_PIX_FMT_P010LE;
        f->width = kW;
        f->height = kH;
        ASSERT_EQ(av_frame_get_buffer(f, 0), 0);
        for (int y = 0; y < kH; ++y) {
            auto* row = reinterpret_cast<uint16_t*>(f->data[0] +
                                                    static_cast<ptrdiff_t>(y) * f->linesize[0]);
            for (int x = 0; x < kW; ++x) {
                row[x] = static_cast<uint16_t>(((100 + y * kW + x) & 0x3FF) << 6);
            }
        }
        for (int y = 0; y < kUvH; ++y) {
            auto* uvrow = reinterpret_cast<uint16_t*>(f->data[1] +
                                                      static_cast<ptrdiff_t>(y) * f->linesize[1]);
            for (int x = 0; x < kUvW; ++x) {
                const size_t pair_idx = static_cast<size_t>(x) * 2U;
                uvrow[pair_idx] = static_cast<uint16_t>((400 + x) << 6);
                uvrow[pair_idx + 1] = static_cast<uint16_t>((600 + y) << 6);
            }
        }
        std::vector<uint8_t> out;
        ASSERT_TRUE(ConvertFrameToI42016(f, &out));
        ASSERT_EQ(out.size(), expected_size);
        const auto* out16 = reinterpret_cast<const uint16_t*>(out.data());
        EXPECT_EQ(out16[0], 100U);
        const uint16_t* out_u = out16 + kYCount;
        const uint16_t* out_v = out_u + kUvCount;
        EXPECT_EQ(out_u[kUvW - 1], static_cast<uint16_t>(400 + kUvW - 1));
        EXPECT_EQ(out_v[static_cast<size_t>(kUvH - 1) * kUvW],
                  static_cast<uint16_t>(600 + kUvH - 1));
        av_frame_free(&f);
    }

    // 3. 8-bit AV_PIX_FMT_YUV420P is rejected (returns false)
    {
        AVFrame* f = av_frame_alloc();
        ASSERT_NE(f, nullptr);
        f->format = AV_PIX_FMT_YUV420P;
        f->width = 16;
        f->height = 16;
        ASSERT_EQ(av_frame_get_buffer(f, 0), 0);
        std::vector<uint8_t> out;
        EXPECT_FALSE(ConvertFrameToI42016(f, &out));
        av_frame_free(&f);
    }
}

TEST(MediaVideoEncoderTest, Av1TenBitDecodeDeliversI42016WhenBpp2AndI420WhenBpp1) {
    auto write_at = [](uint8_t* base, size_t off, auto val) {
        std::memcpy(base + off, &val, sizeof(val));
    };
    auto read_at = []<typename T>(const uint8_t* base, size_t off) {
        T val{};
        std::memcpy(&val, base + off, sizeof(T));
        return val;
    };
    auto make_meta = [](MediaCodecType type, uint32_t slot_idx, MediaOperation op) -> uint64_t {
        return (static_cast<uint64_t>(type) << 56) | (static_cast<uint64_t>(slot_idx) << 8) |
               static_cast<uint64_t>(op);
    };

    constexpr uint32_t kW = 64;
    constexpr uint32_t kH = 64;

    // Encode a single 10-bit AV1 frame with distinct luma/chroma values.
    MediaCodecCore enc_core(nullptr, MediaCodecOptions{.allow_hw_decode = false});
    std::vector<uint8_t> enc_region(MediaCodecCore::kRegionSize, 0);
    uint8_t* enc_slot = enc_region.data();
    uint8_t* enc_ret = enc_slot + kReturnOffset;
    write_at(enc_slot, 0, uint64_t{88});
    write_at(enc_slot, 8, static_cast<uint64_t>(kW));
    write_at(enc_slot, 16, static_cast<uint64_t>(kH));
    write_at(enc_slot, 24, uint64_t{500000});
    write_at(enc_slot, 32, uint64_t{30});
    write_at(enc_slot, 40, uint64_t{30});
    write_at(enc_slot, 48, uint64_t{0});
    write_at(enc_slot, 56, uint64_t{2});    // limited range
    write_at(enc_slot, 64, uint64_t{1});    // BT709 primaries
    write_at(enc_slot, 72, uint64_t{3});    // SMPTE170M transfer
    write_at(enc_slot, 80, uint64_t{1});    // BT709 matrix
    write_at(enc_slot, 88, uint64_t{0});    // AV1 Main profile
    write_at(enc_slot, 96, uint64_t{30});   // Level 3.0
    write_at(enc_slot, 104, uint64_t{10});  // 10-bit
    enc_core.HandlePing(make_meta(MediaCodecType::Av1Encoder, 0, MediaOperation::InitContext),
                        enc_region.data(), enc_region.size());
    ASSERT_EQ(read_at.template operator()<int32_t>(enc_ret, 0), 0);

    // P010LE input (10-bit values in upper 10 bits: Y=640, U=384, V=704).
    const size_t y_bytes = static_cast<size_t>(kW) * kH * 2;
    const size_t uv_bytes = static_cast<size_t>(kW) * (kH / 2) * 2;
    std::vector<uint8_t> p010(y_bytes + uv_bytes, 0);
    for (size_t i = 0; i < static_cast<size_t>(kW) * kH; ++i) {
        const uint16_t y10 = static_cast<uint16_t>(640U << 6);
        std::memcpy(p010.data() + i * 2, &y10, sizeof(y10));
    }
    for (size_t i = 0; i < static_cast<size_t>(kW / 2) * (kH / 2); ++i) {
        const uint16_t u10 = static_cast<uint16_t>(384U << 6);
        const uint16_t v10 = static_cast<uint16_t>(704U << 6);
        std::memcpy(p010.data() + y_bytes + i * 4, &u10, sizeof(u10));
        std::memcpy(p010.data() + y_bytes + i * 4 + 2, &v10, sizeof(v10));
    }

    const uint64_t enc_flags = MediaVideoEncoder::kFlagKeyFrame |
                               MediaVideoEncoder::kFlagEndOfStream |
                               (static_cast<uint64_t>(MediaVideoEncoder::kInputFormatP010)
                                << MediaVideoEncoder::kInputFormatShift);
    std::memcpy(enc_slot + kInputOffset, p010.data(), p010.size());
    std::memset(enc_slot, 0, kReturnOffset + 64);
    write_at(enc_slot, 0, uint64_t{88});
    write_at(enc_slot, 8, static_cast<uint64_t>(kInputOffset));
    write_at(enc_slot, 16, static_cast<uint64_t>(p010.size()));
    write_at(enc_slot, 24, uint64_t{1000});
    write_at(enc_slot, 32, enc_flags);
    write_at(enc_slot, 40, uint64_t{0});
    write_at(enc_slot, 48, uint64_t{0});
    write_at(enc_slot, 56, uint64_t{0});
    enc_core.HandlePing(make_meta(MediaCodecType::Av1Encoder, 0, MediaOperation::DecodeImage),
                        enc_region.data(), enc_region.size());
    ASSERT_EQ(read_at.template operator()<int32_t>(enc_ret, 0), 0);

    std::vector<uint8_t> encoded_frame;
    for (;;) {
        write_at(enc_slot, 0, uint64_t{88});
        write_at(enc_slot, 56, static_cast<uint64_t>(kOutputOffset));
        enc_core.HandlePing(make_meta(MediaCodecType::Av1Encoder, 0, MediaOperation::GetImage),
                            enc_region.data(), enc_region.size());
        if (read_at.template operator()<int32_t>(enc_ret, 0) != 0) {
            break;
        }
        const uint32_t sz = read_at.template operator()<uint32_t>(enc_ret, 8);
        const uint32_t pkt_flags = read_at.template operator()<uint32_t>(enc_ret, 16);
        if ((pkt_flags & MediaVideoEncoder::kFlagCodecConfig) == 0 && sz > 0) {
            encoded_frame.assign(enc_slot + kOutputOffset, enc_slot + kOutputOffset + sz);
        }
    }
    ASSERT_FALSE(encoded_frame.empty());

    // Decode twice: once with bpp=1 (legacy 8-bit I420), once with bpp=2 (10-bit I42016).
    for (const uint64_t bpp : {uint64_t{1}, uint64_t{2}}) {
        SCOPED_TRACE(absl::StrCat("bpp=", bpp));
        MediaCodecCore dec_core(nullptr, MediaCodecOptions{.allow_hw_decode = false});
        std::vector<uint8_t> dec_region(MediaCodecCore::kRegionSize, 0);
        uint8_t* dec_slot = dec_region.data();
        uint8_t* dec_ret = dec_slot + kReturnOffset;
        write_at(dec_slot, 0, uint64_t{99});
        write_at(dec_slot, 8, uint32_t{100});
        dec_core.HandlePing(make_meta(MediaCodecType::Av1Codec, 0, MediaOperation::InitContext),
                            dec_region.data(), dec_region.size());

        std::memcpy(dec_slot + kInputOffset, encoded_frame.data(), encoded_frame.size());
        write_at(dec_slot, 0, uint64_t{99});
        write_at(dec_slot, 8, static_cast<uint64_t>(kInputOffset));
        write_at(dec_slot, 16, static_cast<uint64_t>(encoded_frame.size()));
        write_at(dec_slot, 24, uint64_t{1000});
        dec_core.HandlePing(make_meta(MediaCodecType::Av1Codec, 0, MediaOperation::DecodeImage),
                            dec_region.data(), dec_region.size());

        write_at(dec_slot, 0, uint64_t{99});
        write_at(dec_slot, 8, static_cast<uint64_t>(kW));
        write_at(dec_slot, 16, static_cast<uint64_t>(kH));
        write_at(dec_slot, 24, static_cast<uint64_t>(kW));
        write_at(dec_slot, 32, static_cast<uint64_t>(kH));
        write_at(dec_slot, 40, bpp);
        write_at(dec_slot, 48, int32_t{-1});
        write_at(dec_slot, 56, static_cast<uint64_t>(kOutputOffset));
        dec_core.HandlePing(make_meta(MediaCodecType::Av1Codec, 0, MediaOperation::GetImage),
                            dec_region.data(), dec_region.size());
        ASSERT_EQ(read_at.template operator()<int32_t>(dec_ret, 0), 0);
        EXPECT_EQ(read_at.template operator()<uint32_t>(dec_ret, 16), kW);
        EXPECT_EQ(read_at.template operator()<uint32_t>(dec_ret, 24), kH);
        const size_t center_idx = static_cast<size_t>(kH / 2) * kW + (kW / 2);
        if (bpp == 1) {
            EXPECT_EQ(read_at.template operator()<uint32_t>(dec_ret, 8), kVpxImgFmtI420);
            const uint8_t y_center = dec_slot[kOutputOffset + center_idx];
            EXPECT_NEAR(y_center, 160, 10);
        } else {
            EXPECT_EQ(read_at.template operator()<uint32_t>(dec_ret, 8), kVpxImgFmtI42016);
            uint16_t y_center = 0;
            std::memcpy(&y_center, dec_slot + kOutputOffset + center_idx * sizeof(uint16_t),
                        sizeof(y_center));
            EXPECT_NEAR(y_center, 640, 20);
        }
    }
}

TEST(MediaVideoEncoderTest, H264EncoderRespectsLevel1And1b) {
    auto write_at = [](uint8_t* base, size_t off, auto val) {
        std::memcpy(base + off, &val, sizeof(val));
    };
    auto read_at = []<typename T>(const uint8_t* base, size_t off) {
        T val{};
        std::memcpy(&val, base + off, sizeof(T));
        return val;
    };
    auto make_meta = [](MediaCodecType type, uint32_t slot_idx, MediaOperation op) -> uint64_t {
        return (static_cast<uint64_t>(type) << 56) | (static_cast<uint64_t>(slot_idx) << 8) |
               static_cast<uint64_t>(op);
    };

    struct Case {
        uint64_t host_level;
        uint8_t expected_level_idc;
        bool expect_constraint_set3;
    };
    constexpr Case kCases[] = {
        {10U, 10U, false},
        {9U, 11U, true},
    };

    constexpr uint32_t kW = 176;
    constexpr uint32_t kH = 144;
    const size_t y_bytes = static_cast<size_t>(kW) * kH;
    const size_t uv_bytes = static_cast<size_t>(kW / 2) * (kH / 2);
    std::vector<uint8_t> i420(y_bytes + 2 * uv_bytes, 128);

    for (const Case& tc : kCases) {
        SCOPED_TRACE(absl::StrCat("host_level=", tc.host_level));
        MediaCodecCore core(nullptr, MediaCodecOptions{.allow_hw_decode = false});
        std::vector<uint8_t> region(MediaCodecCore::kRegionSize, 0);
        uint8_t* slot = region.data();
        uint8_t* ret = slot + kReturnOffset;

        write_at(slot, 0, uint64_t{101});
        write_at(slot, 8, static_cast<uint64_t>(kW));
        write_at(slot, 16, static_cast<uint64_t>(kH));
        write_at(slot, 24, uint64_t{64000});
        write_at(slot, 32, uint64_t{15});
        write_at(slot, 40, uint64_t{15});
        write_at(slot, 48, uint64_t{0});
        write_at(slot, 56, uint64_t{2});
        write_at(slot, 64, uint64_t{0});
        write_at(slot, 72, uint64_t{0});
        write_at(slot, 80, uint64_t{0});
        write_at(slot, 88, uint64_t{66});  // Baseline
        write_at(slot, 96, tc.host_level);
        write_at(slot, 104, uint64_t{8});
        core.HandlePing(make_meta(MediaCodecType::H264Encoder, 0, MediaOperation::InitContext),
                        region.data(), region.size());
        ASSERT_EQ(read_at.template operator()<int32_t>(ret, 0), 0);

        std::memcpy(slot + kInputOffset, i420.data(), i420.size());
        std::memset(slot, 0, kReturnOffset + 64);
        write_at(slot, 0, uint64_t{101});
        write_at(slot, 8, static_cast<uint64_t>(kInputOffset));
        write_at(slot, 16, static_cast<uint64_t>(i420.size()));
        write_at(slot, 24, uint64_t{1000});
        write_at(slot, 32,
                 static_cast<uint64_t>(MediaVideoEncoder::kFlagKeyFrame |
                                       MediaVideoEncoder::kFlagEndOfStream));
        core.HandlePing(make_meta(MediaCodecType::H264Encoder, 0, MediaOperation::DecodeImage),
                        region.data(), region.size());
        ASSERT_EQ(read_at.template operator()<int32_t>(ret, 0), 0);

        std::vector<uint8_t> csd;
        for (;;) {
            write_at(slot, 0, uint64_t{101});
            write_at(slot, 56, static_cast<uint64_t>(kOutputOffset));
            core.HandlePing(make_meta(MediaCodecType::H264Encoder, 0, MediaOperation::GetImage),
                            region.data(), region.size());
            if (read_at.template operator()<int32_t>(ret, 0) != 0) {
                break;
            }
            const uint32_t sz = read_at.template operator()<uint32_t>(ret, 8);
            const uint32_t pkt_flags = read_at.template operator()<uint32_t>(ret, 16);
            if ((pkt_flags & MediaVideoEncoder::kFlagCodecConfig) != 0 && sz > 0) {
                csd.assign(slot + kOutputOffset, slot + kOutputOffset + sz);
                break;
            }
        }
        // Annex-B SPS: 00 00 00 01 67 <profile_idc> <constraint_flags> <level_idc>
        ASSERT_GE(csd.size(), 8U);
        EXPECT_EQ(csd[4] & 0x1FU, 7U);  // NAL type 7 = SPS
        EXPECT_EQ(csd[5], 66U);         // Baseline profile_idc
        EXPECT_EQ((csd[6] & 0x10U) != 0U, tc.expect_constraint_set3);
        EXPECT_EQ(csd[7], tc.expected_level_idc);

        write_at(slot, 0, uint64_t{101});
        core.HandlePing(make_meta(MediaCodecType::H264Encoder, 0, MediaOperation::DestroyContext),
                        region.data(), region.size());
    }
}

TEST(MediaVideoEncoderTest, Av1EncoderLargeResolutionRealtimeTiled) {
    auto write_at = [](uint8_t* base, size_t off, auto val) {
        std::memcpy(base + off, &val, sizeof(val));
    };
    auto read_at = []<typename T>(const uint8_t* base, size_t off) {
        T val{};
        std::memcpy(&val, base + off, sizeof(T));
        return val;
    };
    auto make_meta = [](MediaCodecType type, uint32_t slot_idx, MediaOperation op) -> uint64_t {
        return (static_cast<uint64_t>(type) << 56) | (static_cast<uint64_t>(slot_idx) << 8) |
               static_cast<uint64_t>(op);
    };

    struct Size {
        uint32_t w;
        uint32_t h;
    };
    constexpr Size kSizes[] = {
        {4096U, 2176U},
        {4095U, 2175U},
    };
    for (const auto& [w, h] : kSizes) {
        SCOPED_TRACE(absl::StrCat(w, "x", h));
        const size_t y_bytes = static_cast<size_t>(w) * h;
        const size_t uv_bytes = static_cast<size_t>((w + 1U) / 2U) * ((h + 1U) / 2U);
        const size_t frame_bytes = y_bytes + 2U * uv_bytes;
        const size_t region_size = kInputOffset + frame_bytes + 4096U;

        MediaCodecCore core(nullptr, MediaCodecOptions{.allow_hw_decode = false});
        std::vector<uint8_t> region(region_size, 0);
        uint8_t* slot = region.data();
        uint8_t* ret = slot + kReturnOffset;

        write_at(slot, 0, uint64_t{102});
        write_at(slot, 8, static_cast<uint64_t>(w));
        write_at(slot, 16, static_cast<uint64_t>(h));
        write_at(slot, 24, uint64_t{8000000});
        write_at(slot, 32, uint64_t{30});
        write_at(slot, 40, uint64_t{30});
        write_at(slot, 48, uint64_t{0});
        write_at(slot, 88, uint64_t{0});   // AV1 Main
        write_at(slot, 96, uint64_t{51});  // Level 5.1
        write_at(slot, 104, uint64_t{8});
        core.HandlePing(make_meta(MediaCodecType::Av1Encoder, 0, MediaOperation::InitContext),
                        region.data(), region.size());
        ASSERT_EQ(read_at.template operator()<int32_t>(ret, 0), 0);

        std::memset(slot + kInputOffset, 128, frame_bytes);
        std::memset(slot, 0, kReturnOffset + 64);
        write_at(slot, 0, uint64_t{102});
        write_at(slot, 8, static_cast<uint64_t>(kInputOffset));
        write_at(slot, 16, static_cast<uint64_t>(frame_bytes));
        write_at(slot, 24, uint64_t{0});
        write_at(slot, 32,
                 static_cast<uint64_t>(MediaVideoEncoder::kFlagKeyFrame |
                                       MediaVideoEncoder::kFlagEndOfStream));
        core.HandlePing(make_meta(MediaCodecType::Av1Encoder, 0, MediaOperation::DecodeImage),
                        region.data(), region.size());
        ASSERT_EQ(read_at.template operator()<int32_t>(ret, 0), 0);

        bool got_frame = false;
        for (;;) {
            write_at(slot, 0, uint64_t{102});
            write_at(slot, 56, static_cast<uint64_t>(kInputOffset));
            core.HandlePing(make_meta(MediaCodecType::Av1Encoder, 0, MediaOperation::GetImage),
                            region.data(), region.size());
            if (read_at.template operator()<int32_t>(ret, 0) != 0) {
                break;
            }
            const uint32_t sz = read_at.template operator()<uint32_t>(ret, 8);
            const uint32_t pkt_flags = read_at.template operator()<uint32_t>(ret, 16);
            if ((pkt_flags & MediaVideoEncoder::kFlagCodecConfig) == 0 && sz > 0) {
                got_frame = true;
            }
        }
        EXPECT_TRUE(got_frame);

        write_at(slot, 0, uint64_t{102});
        core.HandlePing(make_meta(MediaCodecType::Av1Encoder, 0, MediaOperation::DestroyContext),
                        region.data(), region.size());
    }
}

TEST(MediaCodecCoreTest, DestroyUninitializedKeyZeroIsNoOpForH264AndHevc) {
    struct Case {
        MediaCodecType codec;
        const char* clip;
    };
    const Case cases[] = {
        {MediaCodecType::H264Codec, "test_64x64_4f.h264"},
        {MediaCodecType::HevcCodec, "test_64x64_4f.h265"},
    };
    for (const Case& c : cases) {
        SCOPED_TRACE(c.clip);
        const Clip clip = LoadClip(c.clip, c.codec);
        MediaCodecCore core(nullptr);
        GuestDriver guest(&core, clip.codec, kVersion200);
        guest.InitContext();

        // Simulate a legacy guest sending DestroyContext with uninitialized
        // host_decoder_id == 0 on another slot. It must be ignored without
        // disturbing the active decoder session.
        std::vector<uint8_t> zero_region(MediaCodecCore::kRegionSize, 0);
        const uint64_t destroy_meta = (static_cast<uint64_t>(c.codec) << 56) |
                                      (static_cast<uint64_t>(1) << 8) |
                                      static_cast<uint64_t>(MediaOperation::DestroyContext);
        core.HandlePing(destroy_meta, zero_region.data(), zero_region.size());

        std::vector<DecodedFrame> frames;
        guest.Feed(clip, 0, clip.packets.size(), kNoColorBuffer, &frames);
        guest.Flush();
        for (DecodedFrame& f : guest.DrainFrames(kNoColorBuffer)) {
            frames.push_back(std::move(f));
        }
        EXPECT_THAT(frames, SizeIs(kNumFrames));
        guest.DestroyContext();
    }
}

// Regression test mirroring CTS DecodeEditEncodeTest (AV1 QCIF 176x144, 1Mbps,
// 15fps, 45 frames, two encode-decode generations with G/B swap). Verifies that
// realtime AV1 honors VBR rate control without frame-5 CBR QP spikes and that
// 8-bit RGBA->I420 conversion rounds to nearest without downward color bias.
TEST(MediaVideoEncoderTest, Av1QcifDecodeEditEncodeColorAccuracy) {
    auto write_at = [](uint8_t* base, size_t off, auto val) {
        std::memcpy(base + off, &val, sizeof(val));
    };
    auto read_at = []<typename T>(const uint8_t* base, size_t off) {
        T val{};
        std::memcpy(&val, base + off, sizeof(T));
        return val;
    };
    auto make_meta = [](MediaCodecType type, uint32_t slot_idx, MediaOperation op) -> uint64_t {
        return (static_cast<uint64_t>(type) << 56) | (static_cast<uint64_t>(slot_idx) << 8) |
               static_cast<uint64_t>(op);
    };

    for (const auto& [w, h, bitrate] : {
             std::tuple<uint32_t, uint32_t, uint32_t>{176, 144, 1000000},
             std::tuple<uint32_t, uint32_t, uint32_t>{320, 240, 2000000},
         }) {
        SCOPED_TRACE(absl::StrCat(w, "x", h));
        constexpr uint32_t kFps = 15;
        constexpr uint32_t kGop = 150;
        constexpr uint32_t kTotalFrames = 45;

        auto i420_to_rgba_bt601 = [&](const std::vector<uint8_t>& yuv, bool swap_gb) {
            std::vector<uint8_t> rgba(static_cast<size_t>(w) * h * 4U, 255);
            const uint8_t* yp = yuv.data();
            const uint8_t* up = yp + static_cast<size_t>(w) * h;
            const uint8_t* vp = up + static_cast<size_t>(w / 2U) * (h / 2U);
            for (uint32_t y = 0; y < h; ++y) {
                for (uint32_t x = 0; x < w; ++x) {
                    const double y_val =
                            static_cast<double>(yp[static_cast<size_t>(y) * w + x]) - 16.0;
                    const double u_val =
                            static_cast<double>(
                                    up[static_cast<size_t>(y / 2U) * (w / 2U) + (x / 2U)]) -
                            128.0;
                    const double v_val =
                            static_cast<double>(
                                    vp[static_cast<size_t>(y / 2U) * (w / 2U) + (x / 2U)]) -
                            128.0;
                    const auto clamp8 = [](double v) -> uint8_t {
                        return static_cast<uint8_t>(
                                std::clamp(static_cast<int>(std::lround(v)), 0, 255));
                    };
                    const uint8_t r = clamp8(1.16438356 * y_val + 1.59602678 * v_val);
                    const uint8_t g =
                            clamp8(1.16438356 * y_val - 0.39176229 * u_val - 0.81296764 * v_val);
                    const uint8_t b = clamp8(1.16438356 * y_val + 2.01723214 * u_val);
                    uint8_t* dst = rgba.data() + (static_cast<size_t>(y) * w + x) * 4U;
                    dst[0] = r;
                    dst[1] = swap_gb ? b : g;
                    dst[2] = swap_gb ? g : b;
                    dst[3] = 255;
                }
            }
            return rgba;
        };

        auto encode_and_decode = [&](const std::vector<std::vector<uint8_t>>& rgba_frames) {
            MediaCodecCore core(nullptr, MediaCodecOptions{.allow_hw_decode = false});
            std::vector<uint8_t> region(MediaCodecCore::kRegionSize, 0);
            uint8_t* slot = region.data();
            uint8_t* ret = slot + kReturnOffset;

            write_at(slot, 0, uint64_t{301});
            write_at(slot, 8, uint64_t{w});
            write_at(slot, 16, uint64_t{h});
            write_at(slot, 24, uint64_t{bitrate});
            write_at(slot, 32, uint64_t{kFps});
            write_at(slot, 40, uint64_t{kGop});
            write_at(slot, 48, uint64_t{0});  // VBR
            write_at(slot, 56, uint64_t{2});  // RANGE_LIMITED
            write_at(slot, 64, uint64_t{3});  // PRIMARIES_BT601_625
            write_at(slot, 72, uint64_t{3});  // TRANSFER_170M
            write_at(slot, 80, uint64_t{3});  // MATRIX_BT601
            write_at(slot, 88, uint64_t{0});  // Profile 0
            write_at(slot, 96, uint64_t{0});  // Level auto
            write_at(slot, 104, uint64_t{8});
            core.HandlePing(make_meta(MediaCodecType::Av1Encoder, 0, MediaOperation::InitContext),
                            region.data(), region.size());
            EXPECT_EQ(read_at.template operator()<int32_t>(ret, 0), 0);

            std::vector<std::vector<uint8_t>> packets;
            for (uint32_t f = 0; f < rgba_frames.size(); ++f) {
                std::memcpy(slot + kInputOffset, rgba_frames[f].data(), rgba_frames[f].size());
                std::memset(slot, 0, kReturnOffset + 64);
                write_at(slot, 0, uint64_t{301});
                write_at(slot, 8, static_cast<uint64_t>(kInputOffset));
                write_at(slot, 16, static_cast<uint64_t>(rgba_frames[f].size()));
                write_at(slot, 24, static_cast<uint64_t>(f) * 1000000ULL / kFps);
                const uint32_t flags =
                        (MediaVideoEncoder::kInputFormatRgba
                         << MediaVideoEncoder::kInputFormatShift) |
                        (f + 1 == rgba_frames.size() ? MediaVideoEncoder::kFlagEndOfStream : 0U);
                write_at(slot, 32, static_cast<uint64_t>(flags));
                core.HandlePing(
                        make_meta(MediaCodecType::Av1Encoder, 0, MediaOperation::DecodeImage),
                        region.data(), region.size());
                EXPECT_EQ(read_at.template operator()<int32_t>(ret, 0), 0);
                for (;;) {
                    write_at(slot, 0, uint64_t{301});
                    write_at(slot, 56, static_cast<uint64_t>(kOutputOffset));
                    core.HandlePing(
                            make_meta(MediaCodecType::Av1Encoder, 0, MediaOperation::GetImage),
                            region.data(), region.size());
                    if (read_at.template operator()<int32_t>(ret, 0) != 0) {
                        break;
                    }
                    const uint32_t sz = read_at.template operator()<uint32_t>(ret, 8);
                    const uint32_t pkt_flags = read_at.template operator()<uint32_t>(ret, 16);
                    if ((pkt_flags & MediaVideoEncoder::kFlagCodecConfig) == 0 && sz > 0) {
                        packets.emplace_back(slot + kOutputOffset, slot + kOutputOffset + sz);
                    }
                }
            }
            write_at(slot, 0, uint64_t{301});
            core.HandlePing(
                    make_meta(MediaCodecType::Av1Encoder, 0, MediaOperation::DestroyContext),
                    region.data(), region.size());

            std::vector<uint8_t> dec_region(MediaCodecCore::kRegionSize, 0);
            uint8_t* dec_slot = dec_region.data();
            uint8_t* dec_ret = dec_slot + kReturnOffset;
            write_at(dec_slot, 0, uint64_t{401});
            write_at(dec_slot, 8, uint32_t{200});
            core.HandlePing(make_meta(MediaCodecType::Av1Codec, 0, MediaOperation::InitContext),
                            dec_region.data(), dec_region.size());

            std::vector<std::vector<uint8_t>> decoded_i420;
            auto drain = [&]() {
                for (;;) {
                    write_at(dec_slot, 0, uint64_t{401});
                    write_at(dec_slot, 8, static_cast<uint64_t>(w));
                    write_at(dec_slot, 16, static_cast<uint64_t>(h));
                    write_at(dec_slot, 24, static_cast<uint64_t>(w));
                    write_at(dec_slot, 32, static_cast<uint64_t>(h));
                    write_at(dec_slot, 40, uint64_t{1});
                    write_at(dec_slot, 48, int32_t{-1});
                    write_at(dec_slot, 56, static_cast<uint64_t>(kOutputOffset));
                    core.HandlePing(
                            make_meta(MediaCodecType::Av1Codec, 0, MediaOperation::GetImage),
                            dec_region.data(), dec_region.size());
                    if (read_at.template operator()<int32_t>(dec_ret, 0) != 0) {
                        break;
                    }
                    const size_t yuv_sz = I420FrameSize(w, h);
                    decoded_i420.emplace_back(dec_slot + kOutputOffset,
                                              dec_slot + kOutputOffset + yuv_sz);
                }
            };
            for (size_t i = 0; i < packets.size(); ++i) {
                std::memcpy(dec_slot + kInputOffset, packets[i].data(), packets[i].size());
                write_at(dec_slot, 0, uint64_t{401});
                write_at(dec_slot, 8, static_cast<uint64_t>(kInputOffset));
                write_at(dec_slot, 16, static_cast<uint64_t>(packets[i].size()));
                write_at(dec_slot, 24, static_cast<uint64_t>(i) * 1000000ULL / kFps);
                core.HandlePing(make_meta(MediaCodecType::Av1Codec, 0, MediaOperation::DecodeImage),
                                dec_region.data(), dec_region.size());
                drain();
            }
            write_at(dec_slot, 0, uint64_t{401});
            core.HandlePing(make_meta(MediaCodecType::Av1Codec, 0, MediaOperation::Flush),
                            dec_region.data(), dec_region.size());
            drain();
            write_at(dec_slot, 0, uint64_t{401});
            core.HandlePing(make_meta(MediaCodecType::Av1Codec, 0, MediaOperation::DestroyContext),
                            dec_region.data(), dec_region.size());
            return decoded_i420;
        };

        std::vector<std::vector<uint8_t>> gen1_in;
        gen1_in.reserve(kTotalFrames);
        for (uint32_t f = 0; f < kTotalFrames; ++f) {
            std::vector<uint8_t> rgba(static_cast<size_t>(w) * h * 4U);
            const uint32_t rect = f % 8U;
            const uint32_t rx = (rect < 4U) ? (rect * (w / 4U)) : ((7U - rect) * (w / 4U));
            const uint32_t ry = (rect < 4U) ? 0U : (h / 2U);
            for (uint32_t y = 0; y < h; ++y) {
                for (uint32_t x = 0; x < w; ++x) {
                    const bool in_rect = (x >= rx && x < rx + w / 4U && y >= ry && y < ry + h / 2U);
                    uint8_t* p = rgba.data() + (static_cast<size_t>(y) * w + x) * 4U;
                    p[0] = in_rect ? 236U : 0U;
                    p[1] = in_rect ? 50U : 136U;
                    p[2] = in_rect ? 186U : 0U;
                    p[3] = 255U;
                }
            }
            gen1_in.push_back(std::move(rgba));
        }

        const auto gen1_dec = encode_and_decode(gen1_in);
        ASSERT_EQ(gen1_dec.size(), kTotalFrames);

        std::vector<std::vector<uint8_t>> gen2_in;
        gen2_in.reserve(kTotalFrames);
        for (uint32_t f = 0; f < kTotalFrames; ++f) {
            gen2_in.push_back(i420_to_rgba_bt601(gen1_dec[f], /*swap_gb=*/true));
        }

        const auto gen2_dec = encode_and_decode(gen2_in);
        ASSERT_EQ(gen2_dec.size(), kTotalFrames);

        int gen2_max_delta = 0;
        for (uint32_t f = 0; f < kTotalFrames; ++f) {
            const auto rgba = i420_to_rgba_bt601(gen2_dec[f], /*swap_gb=*/false);
            const int limit = (f < 30U) ? 10 : 8;
            for (uint32_t i = 0; i < 8U; ++i) {
                const uint32_t cx =
                        (i < 4U) ? (i * (w / 4U) + w / 8U) : ((7U - i) * (w / 4U) + w / 8U);
                const uint32_t cy = (i < 4U) ? (h / 4U) : ((h * 3U) / 4U);
                const uint8_t* p = rgba.data() + (static_cast<size_t>(cy) * w + cx) * 4U;
                const int er = (i == f % 8U) ? 236 : 0;
                const int eg = (i == f % 8U) ? 186 : 0;
                const int eb = (i == f % 8U) ? 50 : 136;
                const int d = std::max({std::abs(static_cast<int>(p[0]) - er),
                                        std::abs(static_cast<int>(p[1]) - eg),
                                        std::abs(static_cast<int>(p[2]) - eb)});
                gen2_max_delta = std::max(gen2_max_delta, d);
                EXPECT_LE(d, limit) << "frame " << f << " rect " << i;
            }
        }
        EXPECT_LE(gen2_max_delta, 6);
    }

    // Also verify 320x240 @ 30fps, 300kbps VBR with 1s GOP on high-motion input
    // stays within CTS VideoCodecTest's +50% VBR ceiling (i.e. <= 450kbps),
    // ensuring rc_max_quantizer is not artificially capped.
    {
        constexpr uint32_t kFbW = 320, kFbH = 240, kFbFps = 30, kFbGop = 30, kFbFrames = 90;
        constexpr uint32_t kTargetBps = 300000;
        const size_t frame_sz = I420FrameSize(kFbW, kFbH);
        MediaCodecCore core(nullptr, MediaCodecOptions{.allow_hw_decode = false});
        std::vector<uint8_t> region(MediaCodecCore::kRegionSize, 0);
        uint8_t* slot = region.data();
        uint8_t* ret = slot + kReturnOffset;
        write_at(slot, 0, uint64_t{501});
        write_at(slot, 8, uint64_t{kFbW});
        write_at(slot, 16, uint64_t{kFbH});
        write_at(slot, 24, uint64_t{kTargetBps});
        write_at(slot, 32, uint64_t{kFbFps});
        write_at(slot, 40, uint64_t{kFbGop});
        write_at(slot, 48, uint64_t{0});  // VBR
        write_at(slot, 104, uint64_t{8});
        core.HandlePing(make_meta(MediaCodecType::Av1Encoder, 0, MediaOperation::InitContext),
                        region.data(), region.size());
        ASSERT_EQ(read_at.template operator()<int32_t>(ret, 0), 0);

        uint64_t total_bytes = 0;
        std::vector<uint8_t> yuv(frame_sz, 128);
        for (uint32_t f = 0; f < kFbFrames; ++f) {
            for (uint32_t y = 0; y < kFbH; ++y) {
                for (uint32_t x = 0; x < kFbW; ++x) {
                    const uint32_t bx = (x + f * 4U) / 16U;
                    const uint32_t by = (y + f * 2U) / 16U;
                    const uint8_t patch = static_cast<uint8_t>(((bx * 37U) ^ (by * 59U)) & 0x7FU);
                    const uint8_t grad = static_cast<uint8_t>(((x + y + f * 3U) >> 2) & 0x1FU);
                    yuv[static_cast<size_t>(y) * kFbW + x] =
                            static_cast<uint8_t>(32U + patch + grad);
                }
            }
            std::memcpy(slot + kInputOffset, yuv.data(), frame_sz);
            std::memset(slot, 0, kReturnOffset + 64);
            write_at(slot, 0, uint64_t{501});
            write_at(slot, 8, static_cast<uint64_t>(kInputOffset));
            write_at(slot, 16, static_cast<uint64_t>(frame_sz));
            write_at(slot, 24, static_cast<uint64_t>(f) * 1000000ULL / kFbFps);
            write_at(slot, 32,
                     static_cast<uint64_t>(f + 1 == kFbFrames ? MediaVideoEncoder::kFlagEndOfStream
                                                              : 0U));
            core.HandlePing(make_meta(MediaCodecType::Av1Encoder, 0, MediaOperation::DecodeImage),
                            region.data(), region.size());
            ASSERT_EQ(read_at.template operator()<int32_t>(ret, 0), 0);
            for (;;) {
                write_at(slot, 0, uint64_t{501});
                write_at(slot, 56, static_cast<uint64_t>(kOutputOffset));
                core.HandlePing(make_meta(MediaCodecType::Av1Encoder, 0, MediaOperation::GetImage),
                                region.data(), region.size());
                if (read_at.template operator()<int32_t>(ret, 0) != 0) break;
                const uint32_t sz = read_at.template operator()<uint32_t>(ret, 8);
                const uint32_t pkt_flags = read_at.template operator()<uint32_t>(ret, 16);
                if ((pkt_flags & MediaVideoEncoder::kFlagCodecConfig) == 0) {
                    total_bytes += sz;
                }
            }
        }
        write_at(slot, 0, uint64_t{501});
        core.HandlePing(make_meta(MediaCodecType::Av1Encoder, 0, MediaOperation::DestroyContext),
                        region.data(), region.size());
        const double duration_sec = static_cast<double>(kFbFrames) / kFbFps;
        const double avg_bps = static_cast<double>(total_bytes * 8ULL) / duration_sec;
        EXPECT_LE(avg_bps, kTargetBps * 1.50);
    }
}

// Verifies with hardware acceleration enabled (`allow_hw_decode = true`) at
// NVENC-eligible dimensions (>= 176x144) that:
// 1. All 5 encoders emit packet #0 (+ CSD where applicable) synchronously on
//    the very first input frame without requiring EOS or multi-frame buffering
//    (catches NVENC async_depth / delay=INT_MAX buffering).
// 2. H.264, HEVC, and AV1 encoders honor explicit profile & level parameters in
//    the emitted CSD/bitstream even when bitrate_bps equals the level ceiling.
// 3. Hardware AV1 decode (`ff_av1_decoder`) preserves full vs. limited
//    color_range even when color_description_present_flag == 0.
TEST(MediaVideoEncoderTest,
     HardwareEncodersEmitFirstFrameImmediatelyAndHonorProfileLevelAndColorRange) {
    auto write_at = [](uint8_t* base, size_t off, auto val) {
        std::memcpy(base + off, &val, sizeof(val));
    };
    auto read_at = []<typename T>(const uint8_t* base, size_t off) {
        T val{};
        std::memcpy(&val, base + off, sizeof(T));
        return val;
    };
    auto make_meta = [](MediaCodecType type, uint32_t slot_idx, MediaOperation op) -> uint64_t {
        return (static_cast<uint64_t>(type) << 56) | (static_cast<uint64_t>(slot_idx) << 8) |
               static_cast<uint64_t>(op);
    };

    // 1. Synchronous 1st-frame emission (no EOS flag) at 352x288 across all 5 encoders.
    for (const MediaCodecType enc_type : {
             MediaCodecType::H264Encoder,
             MediaCodecType::HevcEncoder,
             MediaCodecType::VP8Encoder,
             MediaCodecType::VP9Encoder,
             MediaCodecType::Av1Encoder,
         }) {
        SCOPED_TRACE(static_cast<int>(enc_type));
        constexpr uint32_t kW = 352, kH = 288;
        const size_t frame_sz = I420FrameSize(kW, kH);
        MediaCodecCore core(nullptr, MediaCodecOptions{.allow_hw_decode = true});
        std::vector<uint8_t> region(MediaCodecCore::kRegionSize, 0);
        uint8_t* slot = region.data();
        uint8_t* ret = slot + kReturnOffset;

        write_at(slot, 0, uint64_t{601});
        write_at(slot, 8, uint64_t{kW});
        write_at(slot, 16, uint64_t{kH});
        write_at(slot, 24, uint64_t{512000});
        write_at(slot, 32, uint64_t{30});
        write_at(slot, 40, uint64_t{30});
        write_at(slot, 48, uint64_t{0});
        write_at(slot, 104, uint64_t{8});
        core.HandlePing(make_meta(enc_type, 0, MediaOperation::InitContext), region.data(),
                        region.size());
        ASSERT_EQ(read_at.template operator()<int32_t>(ret, 0), 0);

        std::memset(slot + kInputOffset, 96, frame_sz);
        std::memset(slot, 0, kReturnOffset + 64);
        write_at(slot, 0, uint64_t{601});
        write_at(slot, 8, static_cast<uint64_t>(kInputOffset));
        write_at(slot, 16, static_cast<uint64_t>(frame_sz));
        write_at(slot, 24, uint64_t{132});
        write_at(slot, 32, uint64_t{0});  // No EOS! Must still emit immediately.
        core.HandlePing(make_meta(enc_type, 0, MediaOperation::DecodeImage), region.data(),
                        region.size());
        ASSERT_EQ(read_at.template operator()<int32_t>(ret, 0), 0);

        bool saw_csd = (enc_type == MediaCodecType::VP8Encoder);
        bool saw_frame = false;
        uint64_t first_pts = 0;
        for (;;) {
            write_at(slot, 0, uint64_t{601});
            write_at(slot, 56, static_cast<uint64_t>(kOutputOffset));
            core.HandlePing(make_meta(enc_type, 0, MediaOperation::GetImage), region.data(),
                            region.size());
            if (read_at.template operator()<int32_t>(ret, 0) != 0) break;
            const uint32_t sz = read_at.template operator()<uint32_t>(ret, 8);
            const uint32_t pkt_flags = read_at.template operator()<uint32_t>(ret, 16);
            const uint64_t pts = read_at.template operator()<uint64_t>(ret, 24);
            if ((pkt_flags & MediaVideoEncoder::kFlagCodecConfig) != 0) {
                saw_csd = sz > 0;
            } else if (sz > 0) {
                saw_frame = true;
                first_pts = pts;
            }
        }
        EXPECT_TRUE(saw_csd);
        EXPECT_TRUE(saw_frame);
        EXPECT_EQ(first_pts, 132U);

        write_at(slot, 0, uint64_t{601});
        core.HandlePing(make_meta(enc_type, 0, MediaOperation::DestroyContext), region.data(),
                        region.size());
    }

    // 2. H.264 Baseline profile=66, level=12 (Level 1.2) at 176x144 @ 128kbps.
    {
        constexpr uint32_t kW = 176, kH = 144;
        const size_t frame_sz = I420FrameSize(kW, kH);
        MediaCodecCore core(nullptr, MediaCodecOptions{.allow_hw_decode = true});
        std::vector<uint8_t> region(MediaCodecCore::kRegionSize, 0);
        uint8_t* slot = region.data();
        uint8_t* ret = slot + kReturnOffset;

        write_at(slot, 0, uint64_t{602});
        write_at(slot, 8, uint64_t{kW});
        write_at(slot, 16, uint64_t{kH});
        write_at(slot, 24, uint64_t{128000});
        write_at(slot, 32, uint64_t{15});
        write_at(slot, 40, uint64_t{15});
        write_at(slot, 48, uint64_t{0});
        write_at(slot, 88, uint64_t{66});  // Baseline
        write_at(slot, 96, uint64_t{12});  // Level 1.2
        write_at(slot, 104, uint64_t{8});
        core.HandlePing(make_meta(MediaCodecType::H264Encoder, 0, MediaOperation::InitContext),
                        region.data(), region.size());
        ASSERT_EQ(read_at.template operator()<int32_t>(ret, 0), 0);

        std::memset(slot + kInputOffset, 128, frame_sz);
        std::memset(slot, 0, kReturnOffset + 64);
        write_at(slot, 0, uint64_t{602});
        write_at(slot, 8, static_cast<uint64_t>(kInputOffset));
        write_at(slot, 16, static_cast<uint64_t>(frame_sz));
        write_at(slot, 24, uint64_t{0});
        write_at(slot, 32, uint64_t{0});
        core.HandlePing(make_meta(MediaCodecType::H264Encoder, 0, MediaOperation::DecodeImage),
                        region.data(), region.size());
        ASSERT_EQ(read_at.template operator()<int32_t>(ret, 0), 0);

        write_at(slot, 0, uint64_t{602});
        write_at(slot, 56, static_cast<uint64_t>(kOutputOffset));
        core.HandlePing(make_meta(MediaCodecType::H264Encoder, 0, MediaOperation::GetImage),
                        region.data(), region.size());
        ASSERT_EQ(read_at.template operator()<int32_t>(ret, 0), 0);
        const uint32_t csd_sz = read_at.template operator()<uint32_t>(ret, 8);
        const uint32_t csd_flags = read_at.template operator()<uint32_t>(ret, 16);
        ASSERT_NE(csd_flags & MediaVideoEncoder::kFlagCodecConfig, 0U);
        ASSERT_GE(csd_sz, 8U);
        const uint8_t* sps = slot + kOutputOffset;
        const size_t sc = (sps[2] == 0 && sps[3] == 1) ? 4U : 3U;
        EXPECT_EQ(sps[sc] & 0x1FU, 7U);
        EXPECT_EQ(sps[sc + 1], 66U) << "H.264 SPS profile_idc must be 66 (Baseline)";
        EXPECT_EQ(sps[sc + 3], 12U) << "H.264 SPS level_idc must be 12 (Level 1.2)";

        write_at(slot, 0, uint64_t{602});
        core.HandlePing(make_meta(MediaCodecType::H264Encoder, 0, MediaOperation::DestroyContext),
                        region.data(), region.size());
    }

    // 3. AV1 Level 2.0 (level=20 -> seq_level_idx_0=0) at 426x240 @ 1.5Mbps, plus
    //    hardware AV1 decode preserving full & limited color_range when primaries/trc/matrix=0.
    for (const uint32_t c2_range : {1U, 2U}) {
        SCOPED_TRACE(absl::StrCat("c2_range=", c2_range));
        constexpr uint32_t kW = 426, kH = 240;
        const size_t frame_sz = I420FrameSize(kW, kH);
        MediaCodecCore core(nullptr, MediaCodecOptions{.allow_hw_decode = true});
        std::vector<uint8_t> region(MediaCodecCore::kRegionSize, 0);
        uint8_t* slot = region.data();
        uint8_t* ret = slot + kReturnOffset;

        write_at(slot, 0, uint64_t{603});
        write_at(slot, 8, uint64_t{kW});
        write_at(slot, 16, uint64_t{kH});
        write_at(slot, 24, uint64_t{1500000});  // Exact AV1 Level 2.0 MaxMainBitrate
        write_at(slot, 32, uint64_t{30});
        write_at(slot, 40, uint64_t{30});
        write_at(slot, 48, uint64_t{0});
        write_at(slot, 56, static_cast<uint64_t>(c2_range));  // 1=FULL, 2=LIMITED
        write_at(slot, 64, uint64_t{0});                      // UNSPECIFIED primaries
        write_at(slot, 72, uint64_t{0});                      // UNSPECIFIED transfer
        write_at(slot, 80, uint64_t{0});                      // UNSPECIFIED matrix
        write_at(slot, 88, uint64_t{0});                      // AV1 Main
        write_at(slot, 96, uint64_t{20});                     // Level 2.0
        write_at(slot, 104, uint64_t{8});
        core.HandlePing(make_meta(MediaCodecType::Av1Encoder, 0, MediaOperation::InitContext),
                        region.data(), region.size());
        ASSERT_EQ(read_at.template operator()<int32_t>(ret, 0), 0);

        std::memset(slot + kInputOffset, 128, frame_sz);
        std::memset(slot, 0, kReturnOffset + 64);
        write_at(slot, 0, uint64_t{603});
        write_at(slot, 8, static_cast<uint64_t>(kInputOffset));
        write_at(slot, 16, static_cast<uint64_t>(frame_sz));
        write_at(slot, 24, uint64_t{0});
        write_at(slot, 32, uint64_t{0});
        core.HandlePing(make_meta(MediaCodecType::Av1Encoder, 0, MediaOperation::DecodeImage),
                        region.data(), region.size());
        ASSERT_EQ(read_at.template operator()<int32_t>(ret, 0), 0);

        std::vector<uint8_t> av1_csd;
        std::vector<uint8_t> av1_pkt;
        for (;;) {
            write_at(slot, 0, uint64_t{603});
            write_at(slot, 56, static_cast<uint64_t>(kOutputOffset));
            core.HandlePing(make_meta(MediaCodecType::Av1Encoder, 0, MediaOperation::GetImage),
                            region.data(), region.size());
            if (read_at.template operator()<int32_t>(ret, 0) != 0) break;
            const uint32_t sz = read_at.template operator()<uint32_t>(ret, 8);
            const uint32_t pkt_flags = read_at.template operator()<uint32_t>(ret, 16);
            if ((pkt_flags & MediaVideoEncoder::kFlagCodecConfig) != 0) {
                av1_csd.assign(slot + kOutputOffset, slot + kOutputOffset + sz);
            } else if (sz > 0) {
                av1_pkt.assign(slot + kOutputOffset, slot + kOutputOffset + sz);
            }
        }
        ASSERT_GE(av1_csd.size(), 4U);
        EXPECT_EQ(av1_csd[1] & 0x1FU, 0U) << "av1C seq_level_idx_0 must be 0 (Level 2.0)";
        ASSERT_FALSE(av1_pkt.empty());

        write_at(slot, 0, uint64_t{603});
        core.HandlePing(make_meta(MediaCodecType::Av1Encoder, 0, MediaOperation::DestroyContext),
                        region.data(), region.size());

        // Decode with Av1Codec (hardware AV1 decode on supported hosts) and check color_range.
        std::vector<uint8_t> dec_region(MediaCodecCore::kRegionSize, 0);
        uint8_t* dec_slot = dec_region.data();
        uint8_t* dec_ret = dec_slot + kReturnOffset;
        write_at(dec_slot, 0, uint64_t{604});
        write_at(dec_slot, 8, uint32_t{200});
        core.HandlePing(make_meta(MediaCodecType::Av1Codec, 0, MediaOperation::InitContext),
                        dec_region.data(), dec_region.size());

        std::memcpy(dec_slot + kInputOffset, av1_pkt.data(), av1_pkt.size());
        write_at(dec_slot, 0, uint64_t{604});
        write_at(dec_slot, 8, static_cast<uint64_t>(kInputOffset));
        write_at(dec_slot, 16, static_cast<uint64_t>(av1_pkt.size()));
        write_at(dec_slot, 24, uint64_t{0});
        core.HandlePing(make_meta(MediaCodecType::Av1Codec, 0, MediaOperation::DecodeImage),
                        dec_region.data(), dec_region.size());
        write_at(dec_slot, 0, uint64_t{604});
        core.HandlePing(make_meta(MediaCodecType::Av1Codec, 0, MediaOperation::Flush),
                        dec_region.data(), dec_region.size());

        write_at(dec_slot, 0, uint64_t{604});
        write_at(dec_slot, 8, static_cast<uint64_t>(kW));
        write_at(dec_slot, 16, static_cast<uint64_t>(kH));
        write_at(dec_slot, 24, static_cast<uint64_t>(kW));
        write_at(dec_slot, 32, static_cast<uint64_t>(kH));
        write_at(dec_slot, 40, uint64_t{1});
        write_at(dec_slot, 48, int32_t{-1});
        write_at(dec_slot, 56, static_cast<uint64_t>(kOutputOffset));
        core.HandlePing(make_meta(MediaCodecType::Av1Codec, 0, MediaOperation::GetImage),
                        dec_region.data(), dec_region.size());
        ASSERT_EQ(read_at.template operator()<int32_t>(dec_ret, 0), 0);
        // VpxPingInfoParser v200 GetImage return layout:
        // 0: error (int32), 8: fmt (uint32), 16: d_w (uint32), 24: d_h (uint32),
        // 32: user_priv (uint64), 40: color_primaries (uint32), 44: color_range (uint32)
        const uint32_t av_range = read_at.template operator()<uint32_t>(dec_ret, 44);
        const uint32_t expected_av_range = (c2_range == 1U) ? 2U : 1U;  // JPEG=2, MPEG=1
        EXPECT_EQ(av_range, expected_av_range);

        write_at(dec_slot, 0, uint64_t{604});
        core.HandlePing(make_meta(MediaCodecType::Av1Codec, 0, MediaOperation::DestroyContext),
                        dec_region.data(), dec_region.size());
    }

    // 4. 4K (3840x2160) HEVC encode with guest C2 default level (150) and limited
    //    color_range (2) in both VBR and CBR modes: on hardware-capable hosts
    //    (including macOS VideoToolbox where libx265 is absent), each encoded 4K
    //    frame must be compressed well below the 1 MiB guest slot output area
    //    rather than falling back to 12.5 MiB uncompressed I_PCM.
#if defined(__APPLE__)
    for (const uint32_t bitrate_mode : {0U, 1U}) {
        SCOPED_TRACE(absl::StrCat("hevc_4k_bitrate_mode=", bitrate_mode));
        constexpr uint32_t kW = 3840, kH = 2160;
        const size_t frame_sz = I420FrameSize(kW, kH);
        const size_t region_sz = kInputOffset + frame_sz + MediaCodecCore::kSlotSize;
        MediaCodecCore core(nullptr, MediaCodecOptions{.allow_hw_decode = true});
        std::vector<uint8_t> region(region_sz, 0);
        uint8_t* slot = region.data();
        uint8_t* ret = slot + kReturnOffset;

        write_at(slot, 0, uint64_t{605});
        write_at(slot, 8, uint64_t{kW});
        write_at(slot, 16, uint64_t{kH});
        write_at(slot, 24, uint64_t{2000000});
        write_at(slot, 32, uint64_t{30});
        write_at(slot, 40, uint64_t{300});
        write_at(slot, 48, static_cast<uint64_t>(bitrate_mode));
        write_at(slot, 56, uint64_t{2});    // RANGE_LIMITED
        write_at(slot, 64, uint64_t{1});    // PRIMARIES_BT709
        write_at(slot, 72, uint64_t{3});    // TRANSFER_170M
        write_at(slot, 80, uint64_t{1});    // MATRIX_BT709
        write_at(slot, 88, uint64_t{1});    // HEVC Main
        write_at(slot, 96, uint64_t{150});  // Level 5.0
        write_at(slot, 104, uint64_t{8});
        core.HandlePing(make_meta(MediaCodecType::HevcEncoder, 0, MediaOperation::InitContext),
                        region.data(), region.size());
        ASSERT_EQ(read_at.template operator()<int32_t>(ret, 0), 0);

        // Feed 10 textured 4K frames at 2 Mbps (matching CTS
        // ExtractDecodeEditEncodeMuxTest#testExtractDecodeEditEncodeMux2160pHevc):
        // every input frame must produce a compressed output packet without
        // rate-control frame drops or low-delay queue stalls.
        for (uint32_t y = 0; y < kH; ++y) {
            uint8_t* row = slot + kInputOffset + static_cast<size_t>(y) * kW;
            const uint32_t by = y / 16U;
            for (uint32_t x = 0; x < kW; ++x) {
                const uint32_t bx = x / 16U;
                row[x] = static_cast<uint8_t>(32U + (((bx * 37U) ^ (by * 59U)) & 0x7FU));
            }
        }
        std::memset(slot + kInputOffset + static_cast<size_t>(kW) * kH, 128,
                    frame_sz - static_cast<size_t>(kW) * kH);

        uint32_t emitted_frames = 0;
        for (uint32_t f = 0; f < 10U; ++f) {
            slot[kInputOffset + static_cast<size_t>(f) * 64U] ^= 0x7FU;
            std::memset(slot, 0, kReturnOffset + 64);
            write_at(slot, 0, uint64_t{605});
            write_at(slot, 8, static_cast<uint64_t>(kInputOffset));
            write_at(slot, 16, static_cast<uint64_t>(frame_sz));
            write_at(slot, 24, static_cast<uint64_t>(f) * 33333ULL);
            write_at(slot, 32, uint64_t{0});
            core.HandlePing(make_meta(MediaCodecType::HevcEncoder, 0, MediaOperation::DecodeImage),
                            region.data(), region.size());
            ASSERT_EQ(read_at.template operator()<int32_t>(ret, 0), 0);

            uint32_t frame_pkt_sz = 0;
            for (;;) {
                write_at(slot, 0, uint64_t{605});
                write_at(slot, 56, static_cast<uint64_t>(kInputOffset));
                core.HandlePing(make_meta(MediaCodecType::HevcEncoder, 0, MediaOperation::GetImage),
                                region.data(), region.size());
                if (read_at.template operator()<int32_t>(ret, 0) != 0) break;
                const uint32_t sz = read_at.template operator()<uint32_t>(ret, 8);
                const uint32_t pkt_flags = read_at.template operator()<uint32_t>(ret, 16);
                if ((pkt_flags & MediaVideoEncoder::kFlagCodecConfig) == 0 && sz > 0) {
                    frame_pkt_sz = sz;
                    ++emitted_frames;
                }
            }
            EXPECT_GT(frame_pkt_sz, 0U) << "dropped 4K HEVC frame " << f;
            EXPECT_LT(frame_pkt_sz, MediaCodecCore::kSlotSize - 4096U);
        }
        EXPECT_EQ(emitted_frames, 10U);

        write_at(slot, 0, uint64_t{605});
        core.HandlePing(make_meta(MediaCodecType::HevcEncoder, 0, MediaOperation::DestroyContext),
                        region.data(), region.size());
    }
#endif
}

}  // namespace
}  // namespace goldfish::media
