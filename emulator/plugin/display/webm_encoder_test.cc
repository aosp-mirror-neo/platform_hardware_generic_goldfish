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

#include "goldfish/display/webm_encoder.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include "absl/time/clock.h"
#include "absl/time/time.h"

#include "goldfish/file/file.h"

namespace goldfish::display {
namespace {

constexpr int kDefaultFps = 24;
constexpr int kDefaultBitrate = 400000;
constexpr int kRgbChannels = 3;

std::filesystem::path GetTempOutputPath(const std::string& filename) {
    return std::filesystem::temp_directory_path() / filename;
}

std::string PathToUtf8(const std::filesystem::path& path) {
    const std::u8string u8_path = path.u8string();
    return std::string(reinterpret_cast<const char*>(u8_path.data()), u8_path.size());
}

std::vector<uint8_t> MakeSyntheticRgbFrame(int width, int height, uint8_t seed) {
    const size_t total_bytes = static_cast<size_t>(width) * height * kRgbChannels;
    std::vector<uint8_t> frame(total_bytes);
    for (size_t i = 0; i < total_bytes; ++i) {
        frame[i] = static_cast<uint8_t>((i + seed) & 0xFFU);
    }
    return frame;
}

bool WaitForEncodedFrames(const WebMEncoder& encoder, uint64_t expected_frames,
                          absl::Duration timeout = absl::Seconds(5)) {
    const absl::Time deadline = absl::Now() + timeout;
    while (encoder.FramesEncoded() < expected_frames && absl::Now() < deadline) {
        absl::SleepFor(absl::Milliseconds(2));
    }
    return encoder.FramesEncoded() >= expected_frames;
}

TEST(WebMEncoderTest, ReusesFrameBuffersAcrossEncodedFrames) {
    constexpr int kWidth = 320;
    constexpr int kHeight = 240;
    constexpr uint64_t kTotalFrames = 10;
    constexpr size_t kFrameBytes = static_cast<size_t>(kWidth) * kHeight * kRgbChannels;

    const std::filesystem::path output_path = GetTempOutputPath("webm_encoder_reuse_test.webm");
    android::base::file::rm(output_path).IgnoreError();

    WebMEncoder encoder(output_path.string(), kWidth, kHeight, kDefaultFps, kDefaultBitrate);
    ASSERT_TRUE(encoder.Init());

    for (uint64_t i = 0; i < kTotalFrames; ++i) {
        const std::vector<uint8_t> frame =
                MakeSyntheticRgbFrame(kWidth, kHeight, static_cast<uint8_t>(i * 17U));
        encoder.AddFrame(frame.data());
        ASSERT_TRUE(WaitForEncodedFrames(encoder, i + 1));
    }

    EXPECT_EQ(encoder.FramesEncoded(), kTotalFrames);
    EXPECT_LE(encoder.FrameBufferAllocations(), 2U);
    EXPECT_LE(encoder.BufferedBytes(), 2U * kFrameBytes);

    encoder.Finish();
    EXPECT_EQ(encoder.QueuedFrames(), 0U);
    EXPECT_EQ(encoder.BufferedBytes(), 0U);

    ASSERT_TRUE(android::base::file::exists(output_path));
    const auto file_size = android::base::file::file_size(output_path);
    ASSERT_TRUE(file_size.ok()) << file_size.status();
    EXPECT_GT(file_size->Bytes(), 0U);

    android::base::file::rm(output_path).IgnoreError();
}

TEST(WebMEncoderTest, BoundsQueueDepthAndBufferMemoryUnderBackpressure) {
    constexpr int kWidth = 640;
    constexpr int kHeight = 360;
    constexpr int kBurstFrames = 30;
    constexpr size_t kFrameBytes = static_cast<size_t>(kWidth) * kHeight * kRgbChannels;
    constexpr size_t kMaxExpectedBuffers = WebMEncoder::kMaxQueuedFrames + 1;

    const std::filesystem::path output_path =
            GetTempOutputPath("webm_encoder_backpressure_test.webm");
    android::base::file::rm(output_path).IgnoreError();

    WebMEncoder encoder(output_path.string(), kWidth, kHeight, kDefaultFps, kDefaultBitrate);
    ASSERT_TRUE(encoder.Init());

    const std::vector<uint8_t> frame = MakeSyntheticRgbFrame(kWidth, kHeight, 42U);
    size_t max_queued_frames = 0;
    size_t max_buffered_bytes = 0;
    for (int i = 0; i < kBurstFrames; ++i) {
        encoder.AddFrame(frame.data());
        max_queued_frames = std::max(max_queued_frames, encoder.QueuedFrames());
        max_buffered_bytes = std::max(max_buffered_bytes, encoder.BufferedBytes());
    }

    EXPECT_LE(max_queued_frames, WebMEncoder::kMaxQueuedFrames);
    EXPECT_LE(encoder.FrameBufferAllocations(), kMaxExpectedBuffers);
    EXPECT_LE(max_buffered_bytes, kMaxExpectedBuffers * kFrameBytes);

    encoder.Finish();
    EXPECT_EQ(encoder.QueuedFrames(), 0U);
    EXPECT_EQ(encoder.BufferedBytes(), 0U);

    android::base::file::rm(output_path).IgnoreError();
}

TEST(WebMEncoderTest, IgnoresNullFrameAndFramesBeforeInitOrAfterFinish) {
    constexpr int kWidth = 160;
    constexpr int kHeight = 120;

    const std::filesystem::path output_path = GetTempOutputPath("webm_encoder_lifecycle_test.webm");
    android::base::file::rm(output_path).IgnoreError();

    const std::vector<uint8_t> frame = MakeSyntheticRgbFrame(kWidth, kHeight, 7U);
    WebMEncoder encoder(output_path.string(), kWidth, kHeight, kDefaultFps, kDefaultBitrate);

    encoder.AddFrame(frame.data());
    EXPECT_EQ(encoder.FrameBufferAllocations(), 0U);
    EXPECT_EQ(encoder.QueuedFrames(), 0U);

    ASSERT_TRUE(encoder.Init());
    encoder.AddFrame(nullptr);
    EXPECT_EQ(encoder.FrameBufferAllocations(), 0U);
    EXPECT_EQ(encoder.QueuedFrames(), 0U);

    encoder.Finish();
    encoder.AddFrame(frame.data());
    EXPECT_EQ(encoder.FrameBufferAllocations(), 0U);
    EXPECT_EQ(encoder.BufferedBytes(), 0U);

    android::base::file::rm(output_path).IgnoreError();
}

TEST(WebMEncoderTest, EncodesToUnicodeOutputPath) {
    constexpr int kWidth = 160;
    constexpr int kHeight = 120;

    const std::filesystem::path output_path =
            std::filesystem::temp_directory_path() /
            std::filesystem::path(std::u8string_view(u8"webm_测试_録画.webm"));
    android::base::file::rm(output_path).IgnoreError();

    WebMEncoder encoder(PathToUtf8(output_path), kWidth, kHeight, kDefaultFps, kDefaultBitrate);
    ASSERT_TRUE(encoder.Init());

    const std::vector<uint8_t> frame = MakeSyntheticRgbFrame(kWidth, kHeight, 99U);
    encoder.AddFrame(frame.data());
    ASSERT_TRUE(WaitForEncodedFrames(encoder, 1U));

    encoder.Finish();
    ASSERT_TRUE(android::base::file::exists(output_path));
    const auto file_size = android::base::file::file_size(output_path);
    ASSERT_TRUE(file_size.ok()) << file_size.status();
    EXPECT_GT(file_size->Bytes(), 0U);

    android::base::file::rm(output_path).IgnoreError();
}

struct VideoDimensions {
    int width = 0;
    int height = 0;
};

// Reads the coded video dimensions back from a finished WebM file.
VideoDimensions ProbeVideoDimensions(const std::filesystem::path& path) {
    VideoDimensions dims;
    AVFormatContext* fmt_ctx = nullptr;
    if (avformat_open_input(&fmt_ctx, PathToUtf8(path).c_str(), nullptr, nullptr) < 0) {
        return dims;
    }
    if (avformat_find_stream_info(fmt_ctx, nullptr) >= 0) {
        const int stream = av_find_best_stream(fmt_ctx, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
        if (stream >= 0) {
            dims.width = fmt_ctx->streams[stream]->codecpar->width;
            dims.height = fmt_ctx->streams[stream]->codecpar->height;
        }
    }
    avformat_close_input(&fmt_ctx);
    return dims;
}

// Encodes one synthetic frame at the given size and returns the dimensions
// recorded in the output file.
VideoDimensions EncodeOneFrameAndProbe(const std::string& filename, int width, int height,
                                       size_t* yuv_frame_buffer_bytes = nullptr) {
    const std::filesystem::path output_path = GetTempOutputPath(filename);
    android::base::file::rm(output_path).IgnoreError();

    WebMEncoder encoder(output_path.string(), width, height, kDefaultFps, kDefaultBitrate);
    EXPECT_EQ(encoder.YuvFrameBufferBytes(), 0U);
    if (!encoder.Init()) {
        ADD_FAILURE() << "Failed to initialize encoder for " << width << "x" << height;
        return {};
    }
    const size_t allocated_yuv_bytes = encoder.YuvFrameBufferBytes();
    if (yuv_frame_buffer_bytes != nullptr) {
        *yuv_frame_buffer_bytes = allocated_yuv_bytes;
    }

    const std::vector<uint8_t> frame = MakeSyntheticRgbFrame(width, height, 23U);
    encoder.AddFrame(frame.data());
    EXPECT_TRUE(WaitForEncodedFrames(encoder, 1U));
    EXPECT_EQ(encoder.YuvFrameBufferBytes(), allocated_yuv_bytes);
    encoder.Finish();

    const VideoDimensions dims = ProbeVideoDimensions(output_path);
    android::base::file::rm(output_path).IgnoreError();
    return dims;
}

TEST(WebMEncoderTest, EncodesAtInputResolution) {
    constexpr int kWidth = 480;
    constexpr int kHeight = 800;
    constexpr size_t kYuv420Bytes = static_cast<size_t>(kWidth) * kHeight * 3 / 2;

    size_t yuv_bytes = 0;
    const VideoDimensions dims = EncodeOneFrameAndProbe("webm_encoder_input_resolution_test.webm",
                                                        kWidth, kHeight, &yuv_bytes);

    EXPECT_EQ(dims.width, kWidth);
    EXPECT_EQ(dims.height, kHeight);
    EXPECT_GE(yuv_bytes, kYuv420Bytes);
}

TEST(WebMEncoderTest, EncodesOddResolution) {
    constexpr int kWidth = 241;
    constexpr int kHeight = 401;

    const VideoDimensions dims =
            EncodeOneFrameAndProbe("webm_encoder_odd_resolution_test.webm", kWidth, kHeight);

    EXPECT_EQ(dims.width, kWidth);
    EXPECT_EQ(dims.height, kHeight);
}

}  // namespace
}  // namespace goldfish::display
