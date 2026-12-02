/* Copyright 2026 The Android Open Source Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 * http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include "goldfish/devices/camera/serial_camera_client.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "absl/strings/str_format.h"

#include "android/camera/camera_image_provider_api.h"
#include "fake_image_provider.h"
#include "goldfish/devices/cable/cable.h"
#include "goldfish/devices/camera/legacy_camera_utils.h"
#include "image_format.h"
#include "test_socket.h"

namespace goldfish::devices::camera {
namespace {

using cable::SocketPtr;
using imaging::ImageFormat;

class SerialCameraClientTest : public ::testing::Test {
  protected:
    void SetUp() override {
        client_ = std::make_shared<SerialCameraClient>(SocketPtr(&socket_), &provider_,
                                                       FakeImageProvider::Vtbl());
        socket_.plug = client_;
    }

    void TearDown() override {
        if (socket_.plug != nullptr) {
            socket_.plug->OnUnplug();
        }
        socket_.plug.reset();
        client_.reset();
    }

    FakeImageProvider provider_;
    TestSocket socket_;
    std::shared_ptr<SerialCameraClient> client_;
};

TEST_F(SerialCameraClientTest, ConnectStartStopDisconnectAndRestartLifecycle) {
    // Stop before start is a no-op (hit by QemuSensor::shutDown before first frame).
    DecodedReply reply = DecodeReply(socket_.SendQuery("stop"));
    ASSERT_TRUE(reply.valid);
    EXPECT_TRUE(reply.ok);
    EXPECT_EQ(provider_.stop_calls, 0);

    reply = DecodeReply(socket_.SendQuery("connect"));
    ASSERT_TRUE(reply.valid);
    EXPECT_TRUE(reply.ok);
    EXPECT_FALSE(reply.has_payload);
    EXPECT_EQ(provider_.start_calls, 0);

    const std::string start_nv21 =
            absl::StrFormat("start dim=640x480 pix=%u", SerialCameraClient::kV4l2PixFmtNv21);
    reply = DecodeReply(socket_.SendQuery(start_nv21));
    ASSERT_TRUE(reply.valid);
    EXPECT_TRUE(reply.ok) << reply.payload;
    EXPECT_FALSE(reply.has_payload);
    EXPECT_EQ(provider_.start_calls, 1);
    ASSERT_EQ(provider_.active_streams.size(), 2U);
    EXPECT_EQ(provider_.active_streams[0].id, 0);
    EXPECT_EQ(static_cast<ImageFormat>(provider_.active_streams[0].format), ImageFormat::kYuV4203P);
    EXPECT_EQ(provider_.active_streams[0].size.width, 640U);
    EXPECT_EQ(provider_.active_streams[0].size.height, 480U);
    EXPECT_EQ(provider_.active_streams[1].id, 1);
    EXPECT_EQ(static_cast<ImageFormat>(provider_.active_streams[1].format), ImageFormat::kRgba8888);
    EXPECT_EQ(provider_.active_streams[1].size.width, 640U);
    EXPECT_EQ(provider_.active_streams[1].size.height, 480U);

    // Repeating start with identical parameters is idempotent.
    reply = DecodeReply(socket_.SendQuery(start_nv21));
    ASSERT_TRUE(reply.valid);
    EXPECT_TRUE(reply.ok);
    EXPECT_EQ(provider_.start_calls, 1);

    // Starting with different dimensions or pixel format while started fails cleanly.
    reply = DecodeReply(socket_.SendQuery(
            absl::StrFormat("start dim=320x240 pix=%u", SerialCameraClient::kV4l2PixFmtNv21)));
    ASSERT_TRUE(reply.valid);
    EXPECT_FALSE(reply.ok);
    EXPECT_NE(reply.payload.find("different capturing parameters"), std::string::npos);
    EXPECT_EQ(provider_.start_calls, 1);

    reply = DecodeReply(socket_.SendQuery(
            absl::StrFormat("start dim=640x480 pix=%u", SerialCameraClient::kV4l2PixFmtRgb32)));
    ASSERT_TRUE(reply.valid);
    EXPECT_FALSE(reply.ok);
    EXPECT_NE(reply.payload.find("different capturing parameters"), std::string::npos);
    EXPECT_EQ(provider_.start_calls, 1);

    reply = DecodeReply(socket_.SendQuery("stop"));
    ASSERT_TRUE(reply.valid);
    EXPECT_TRUE(reply.ok);
    EXPECT_EQ(provider_.stop_calls, 1);

    // Disconnect after stop does not double-stop.
    reply = DecodeReply(socket_.SendQuery("disconnect"));
    ASSERT_TRUE(reply.valid);
    EXPECT_TRUE(reply.ok);
    EXPECT_EQ(provider_.stop_calls, 1);

    // Restarting after stop with new dimensions and format succeeds (QemuSensor switch flow).
    reply = DecodeReply(socket_.SendQuery(
            absl::StrFormat("start dim=1280x720 pix=%u", SerialCameraClient::kV4l2PixFmtYuv420)));
    ASSERT_TRUE(reply.valid);
    EXPECT_TRUE(reply.ok) << reply.payload;
    EXPECT_EQ(provider_.start_calls, 2);
    ASSERT_EQ(provider_.active_streams.size(), 2U);
    EXPECT_EQ(provider_.active_streams[0].size.width, 1280U);
    EXPECT_EQ(provider_.active_streams[0].size.height, 720U);

    // Disconnect while started stops active capture and rejects subsequent frames.
    reply = DecodeReply(socket_.SendQuery("disconnect"));
    ASSERT_TRUE(reply.valid);
    EXPECT_TRUE(reply.ok);
    EXPECT_EQ(provider_.stop_calls, 2);

    reply = DecodeReply(socket_.SendQuery("frame video=1382400 preview=0"));
    ASSERT_TRUE(reply.valid);
    EXPECT_FALSE(reply.ok);
    EXPECT_EQ(reply.payload, "Camera is not started");
}

TEST_F(SerialCameraClientTest, DestructorStopsActiveCapture) {
    ASSERT_TRUE(DecodeReply(socket_.SendQuery(absl::StrFormat("start dim=640x480 pix=%u",
                                                              SerialCameraClient::kV4l2PixFmtNv21)))
                        .ok);
    EXPECT_EQ(provider_.stop_calls, 0);

    socket_.plug->OnUnplug();
    socket_.plug.reset();
    client_.reset();

    EXPECT_EQ(provider_.stop_calls, 1);
    EXPECT_EQ(provider_.dctor_calls, 1);
}

TEST_F(SerialCameraClientTest, EmptyAndUnknownQueriesReplyKo) {
    DecodedReply reply = DecodeReply(socket_.SendQuery(" "));
    ASSERT_TRUE(reply.valid);
    EXPECT_FALSE(reply.ok);
    EXPECT_EQ(reply.payload, "Empty query");

    reply = DecodeReply(socket_.SendQuery("bogus param=1"));
    ASSERT_TRUE(reply.valid);
    EXPECT_FALSE(reply.ok);
    EXPECT_EQ(reply.payload,
              "Unknown query 'bogus'; valid commands: connect, disconnect, start, stop, frame");

    const std::string long_query(100U, 'x');
    reply = DecodeReply(socket_.SendQuery(long_query));
    ASSERT_TRUE(reply.valid);
    EXPECT_FALSE(reply.ok);
    EXPECT_EQ(reply.payload,
              "Unknown query '" + std::string(64U, 'x') +
                      "...'; valid commands: connect, disconnect, start, stop, frame");

    reply = DecodeReply(socket_.SendQuery("bad\nquery"));
    ASSERT_TRUE(reply.valid);
    EXPECT_FALSE(reply.ok);
    EXPECT_EQ(
            reply.payload,
            "Unknown query 'bad\\nquery'; valid commands: connect, disconnect, start, stop, frame");
}

TEST_F(SerialCameraClientTest, StartParameterValidationAndProviderFailure) {
    const auto expect_ko = [&](const std::string_view query, const std::string_view expected_msg) {
        const DecodedReply reply = DecodeReply(socket_.SendQuery(query));
        ASSERT_TRUE(reply.valid) << "query=" << query;
        EXPECT_FALSE(reply.ok) << "query=" << query;
        EXPECT_EQ(reply.payload, expected_msg) << "query=" << query;
    };

    expect_ko("start pix=876758866", "Missing required parameter: 'dim'");
    expect_ko("start dim=640 pix=876758866", "Invalid 'dim' parameter: '640'");
    expect_ko("start dim=0x480 pix=876758866", "Invalid 'dim' parameter: '0x480'");
    expect_ko("start dim=640x0 pix=876758866", "Invalid 'dim' parameter: '640x0'");
    expect_ko("start dim=-1x480 pix=876758866", "Invalid 'dim' parameter: '-1x480'");
    expect_ko("start dim=16385x480 pix=876758866",
              "'dim' is out of bounds: 16385x480 (max 16384x16384)");
    expect_ko("start dim=640x16385 pix=876758866",
              "'dim' is out of bounds: 640x16385 (max 16384x16384)");

    expect_ko("start dim=640x480", "Missing required parameter: 'pix'");
    expect_ko("start dim=640x480 pix=abc", "Invalid 'pix' parameter: 'abc'");
    expect_ko("start dim=640x480 pix=12345",
              "Unsupported 'pix' format: 12345; supported: RGB4, YU12, YV12, NV12, NV21");

    for (const uint32_t pix : {
             SerialCameraClient::kV4l2PixFmtYuv420,
             SerialCameraClient::kV4l2PixFmtYvu420,
             SerialCameraClient::kV4l2PixFmtNv12,
             SerialCameraClient::kV4l2PixFmtNv21,
         }) {
        expect_ko(absl::StrFormat("start dim=63x48 pix=%u", pix),
                  absl::StrFormat("YUV 'pix' format %u requires even 'dim', got 63x48", pix));
        expect_ko(absl::StrFormat("start dim=64x47 pix=%u", pix),
                  absl::StrFormat("YUV 'pix' format %u requires even 'dim', got 64x47", pix));
    }

    EXPECT_EQ(provider_.start_calls, 0);

    // Provider start failure leaves the client stopped.
    provider_.fail_next_start = true;
    expect_ko(absl::StrFormat("start dim=640x480 pix=%u", SerialCameraClient::kV4l2PixFmtNv21),
              "Cannot start the camera: image provider startCapturing failed for 640x480");
    expect_ko("frame video=460800 preview=0", "Camera is not started");
}

TEST_F(SerialCameraClientTest, FrameParameterValidation) {
    const auto expect_ko = [&](const std::string_view query, const std::string_view expected_msg) {
        const DecodedReply reply = DecodeReply(socket_.SendQuery(query));
        ASSERT_TRUE(reply.valid) << "query=" << query;
        EXPECT_FALSE(reply.ok) << "query=" << query;
        EXPECT_EQ(reply.payload, expected_msg) << "query=" << query;
    };

    expect_ko("frame video=48 preview=0", "Camera is not started");

    ASSERT_TRUE(DecodeReply(socket_.SendQuery(absl::StrFormat("start dim=8x4 pix=%u",
                                                              SerialCameraClient::kV4l2PixFmtNv21)))
                        .ok);

    // Invalid video / preview sizes.
    expect_ko("frame video=-1 preview=0", "Invalid 'video' parameter: '-1'");
    expect_ko("frame video=abc preview=0", "Invalid 'video' parameter: 'abc'");
    expect_ko("frame video=0 preview=-1", "Invalid 'preview' parameter: '-1'");
    expect_ko("frame video=0 preview=xyz", "Invalid 'preview' parameter: 'xyz'");

    // Nothing requested (omitted or both 0).
    expect_ko("frame", "Nothing requested: 'video' and 'preview' sizes are both 0");
    expect_ko("frame video=0 preview=0",
              "Nothing requested: 'video' and 'preview' sizes are both 0");

    // Size mismatches (NV21 8x4 = 48 bytes; RGB32 8x4 = 128 bytes).
    expect_ko("frame video=47 preview=0",
              "Video frame size mismatch: requested 47 bytes, expected 48 bytes");
    expect_ko("frame video=49 preview=0",
              "Video frame size mismatch: requested 49 bytes, expected 48 bytes");
    expect_ko("frame video=0 preview=127",
              "Preview frame size mismatch: requested 127 bytes, expected 128 bytes");
    expect_ko("frame video=48 preview=129",
              "Preview frame size mismatch: requested 129 bytes, expected 128 bytes");

    // time errors.
    expect_ko("frame video=48 time=2", "Invalid 'time' parameter: '2'");
    expect_ko("frame video=48 time=true", "Invalid 'time' parameter: 'true'");
    expect_ko("frame video=48 time=abc", "Invalid 'time' parameter: 'abc'");

    // whiteb errors.
    expect_ko("frame video=48 whiteb=1,1", "Invalid 'whiteb' parameter: '1,1'");
    expect_ko("frame video=48 whiteb=0,1,1", "Invalid 'whiteb' parameter: '0,1,1'");
    expect_ko("frame video=48 whiteb=1,-0.5,1", "Invalid 'whiteb' parameter: '1,-0.5,1'");
    expect_ko("frame video=48 whiteb=nan,1,1", "Invalid 'whiteb' parameter: 'nan,1,1'");
    expect_ko("frame video=48 whiteb=inf,1,1", "Invalid 'whiteb' parameter: 'inf,1,1'");
    expect_ko("frame video=48 whiteb=1,1,1,1", "Invalid 'whiteb' parameter: '1,1,1,1'");

    // expcomp errors.
    expect_ko("frame video=48 expcomp=0", "Invalid 'expcomp' parameter: '0'");
    expect_ko("frame video=48 expcomp=-1", "Invalid 'expcomp' parameter: '-1'");
    expect_ko("frame video=48 expcomp=nan", "Invalid 'expcomp' parameter: 'nan'");
    expect_ko("frame video=48 expcomp=inf", "Invalid 'expcomp' parameter: 'inf'");
    expect_ko("frame video=48 expcomp=1.0abc", "Invalid 'expcomp' parameter: '1.0abc'");

    EXPECT_EQ(provider_.capture_calls, 0);
}

TEST_F(SerialCameraClientTest, Api28QemuSensorNv21AndRgbaPreviewFlow) {
    constexpr size_t kW = 8U;
    constexpr size_t kH = 4U;
    constexpr size_t kYSize = kW * kH;
    constexpr size_t kChroma = (kW / 2U) * (kH / 2U);
    constexpr size_t kNv21Size = kYSize + 2U * kChroma;
    constexpr size_t kRgb32Size = kW * kH * 4U;

    std::vector<uint8_t> i420(kNv21Size);
    for (size_t i = 0; i < kYSize; ++i) {
        i420[i] = static_cast<uint8_t>(i);
    }
    for (size_t i = 0; i < kChroma; ++i) {
        i420[kYSize + i] = static_cast<uint8_t>(0x40U + i);            // U
        i420[kYSize + kChroma + i] = static_cast<uint8_t>(0x90U + i);  // V
    }
    provider_.custom_video_payload = i420;

    ASSERT_TRUE(DecodeReply(socket_.SendQuery("connect")).ok);
    ASSERT_TRUE(DecodeReply(socket_.SendQuery(absl::StrFormat("start dim=%zux%zu pix=%u", kW, kH,
                                                              SerialCameraClient::kV4l2PixFmtNv21)))
                        .ok);

    // QemuSensor::captureNV21 sends video=<nv21_size> preview=0 ... time=1.
    DecodedReply reply = DecodeReply(socket_.SendQuery(
            absl::StrFormat("frame video=%zu preview=0 whiteb=1,1,1 expcomp=1 time=1", kNv21Size)));
    ASSERT_TRUE(reply.valid);
    ASSERT_TRUE(reply.ok) << reply.payload;
    ASSERT_TRUE(reply.has_payload);
    // Exact NV21 payload with no 8-byte host timestamp trailer (guest falls back to
    // CLOCK_MONOTONIC).
    ASSERT_EQ(reply.payload.size(), kNv21Size);
    EXPECT_EQ(provider_.last_captured_stream_ids, (std::vector<int32_t>{0}));
    for (size_t i = 0; i < kYSize; ++i) {
        EXPECT_EQ(static_cast<uint8_t>(reply.payload[i]), static_cast<uint8_t>(i));
    }
    for (size_t i = 0; i < kChroma; ++i) {
        EXPECT_EQ(static_cast<uint8_t>(reply.payload[kYSize + 2U * i]),
                  static_cast<uint8_t>(0x90U + i));  // V first
        EXPECT_EQ(static_cast<uint8_t>(reply.payload[kYSize + 2U * i + 1U]),
                  static_cast<uint8_t>(0x40U + i));  // U second
    }

    // QemuSensor::captureRGBA sends video=0 preview=<rgb32_size> ... time=1.
    reply = DecodeReply(socket_.SendQuery(absl::StrFormat(
            "frame video=0 preview=%zu whiteb=1.25,0.75,2.5 expcomp=0.5 time=1", kRgb32Size)));
    ASSERT_TRUE(reply.valid);
    ASSERT_TRUE(reply.ok) << reply.payload;
    ASSERT_EQ(reply.payload.size(), kRgb32Size);
    EXPECT_EQ(provider_.last_captured_stream_ids, (std::vector<int32_t>{1}));
    EXPECT_FLOAT_EQ(provider_.last_opts.whiteBalance.red, 1.25F);
    EXPECT_FLOAT_EQ(provider_.last_opts.whiteBalance.green, 0.75F);
    EXPECT_FLOAT_EQ(provider_.last_opts.whiteBalance.blue, 2.5F);
    EXPECT_FLOAT_EQ(provider_.last_opts.expComp, 0.5F);
    EXPECT_EQ(static_cast<uint8_t>(reply.payload[0]), 17U);
    EXPECT_EQ(static_cast<uint8_t>(reply.payload[kRgb32Size - 1U]),
              static_cast<uint8_t>((kRgb32Size - 1U + 17U) & 0xFFU));

    // Omitting whiteb and expcomp resets options back to neutral defaults (1.0F).
    reply = DecodeReply(
            socket_.SendQuery(absl::StrFormat("frame video=0 preview=%zu", kRgb32Size)));
    ASSERT_TRUE(reply.valid);
    ASSERT_TRUE(reply.ok) << reply.payload;
    EXPECT_FLOAT_EQ(provider_.last_opts.whiteBalance.red, 1.0F);
    EXPECT_FLOAT_EQ(provider_.last_opts.whiteBalance.green, 1.0F);
    EXPECT_FLOAT_EQ(provider_.last_opts.whiteBalance.blue, 1.0F);
    EXPECT_FLOAT_EQ(provider_.last_opts.expComp, 1.0F);
}

TEST_F(SerialCameraClientTest, CombinedVideoAndPreviewUsesSingleCaptureAndConcatenatesInOrder) {
    constexpr size_t kW = 8U;
    constexpr size_t kH = 4U;
    constexpr size_t kNv12Size = kW * kH * 3U / 2U;
    constexpr size_t kRgb32Size = kW * kH * 4U;

    std::vector<uint8_t> video_bytes(kNv12Size, 0x3AU);
    video_bytes.front() = 0x11U;
    video_bytes.back() = 0x22U;
    std::vector<uint8_t> preview_bytes(kRgb32Size, 0x7CU);
    preview_bytes.front() = 0xAAU;
    preview_bytes.back() = 0xBBU;
    provider_.custom_video_payload = video_bytes;
    provider_.custom_preview_payload = preview_bytes;

    ASSERT_TRUE(DecodeReply(socket_.SendQuery(absl::StrFormat("start dim=%zux%zu pix=%u", kW, kH,
                                                              SerialCameraClient::kV4l2PixFmtNv12)))
                        .ok);

    // HAL v1 (EmulatedQemuCameraDevice::produceFrame) requests both video and preview together.
    const DecodedReply reply = DecodeReply(socket_.SendQuery(absl::StrFormat(
            "frame video=%zu preview=%zu whiteb=1,1,1 expcomp=1 time=0", kNv12Size, kRgb32Size)));
    ASSERT_TRUE(reply.valid);
    ASSERT_TRUE(reply.ok) << reply.payload;
    EXPECT_EQ(provider_.capture_calls, 1);
    EXPECT_EQ(provider_.last_captured_stream_ids, (std::vector<int32_t>{0, 1}));
    ASSERT_EQ(reply.payload.size(), kNv12Size + kRgb32Size);

    // Video frame comes first, followed immediately by RGB32 preview frame.
    const std::vector<uint8_t> got_video(
            reply.payload.begin(), reply.payload.begin() + static_cast<std::ptrdiff_t>(kNv12Size));
    const std::vector<uint8_t> got_preview(
            reply.payload.begin() + static_cast<std::ptrdiff_t>(kNv12Size), reply.payload.end());
    EXPECT_EQ(got_video, video_bytes);
    EXPECT_EQ(got_preview, preview_bytes);

    // Delivering preview before video from the provider still writes [video][preview] in order.
    provider_.reverse_capture_order = true;
    const DecodedReply reversed_reply = DecodeReply(socket_.SendQuery(
            absl::StrFormat("frame video=%zu preview=%zu", kNv12Size, kRgb32Size)));
    provider_.reverse_capture_order = false;
    ASSERT_TRUE(reversed_reply.valid);
    ASSERT_TRUE(reversed_reply.ok) << reversed_reply.payload;
    ASSERT_EQ(reversed_reply.payload.size(), kNv12Size + kRgb32Size);
    EXPECT_EQ(std::vector<uint8_t>(
                      reversed_reply.payload.begin(),
                      reversed_reply.payload.begin() + static_cast<std::ptrdiff_t>(kNv12Size)),
              video_bytes);
    EXPECT_EQ(std::vector<uint8_t>(
                      reversed_reply.payload.begin() + static_cast<std::ptrdiff_t>(kNv12Size),
                      reversed_reply.payload.end()),
              preview_bytes);

    // Combined video + preview also works when the video format itself is RGB32.
    ASSERT_TRUE(DecodeReply(socket_.SendQuery("stop")).ok);
    std::vector<uint8_t> rgb_video(kRgb32Size, 0x55U);
    provider_.custom_video_payload = rgb_video;
    ASSERT_TRUE(
            DecodeReply(socket_.SendQuery(absl::StrFormat("start dim=%zux%zu pix=%u", kW, kH,
                                                          SerialCameraClient::kV4l2PixFmtRgb32)))
                    .ok);
    const DecodedReply rgb_reply = DecodeReply(socket_.SendQuery(
            absl::StrFormat("frame video=%zu preview=%zu", kRgb32Size, kRgb32Size)));
    ASSERT_TRUE(rgb_reply.valid);
    ASSERT_TRUE(rgb_reply.ok) << rgb_reply.payload;
    ASSERT_EQ(rgb_reply.payload.size(), 2U * kRgb32Size);
    EXPECT_EQ(std::vector<uint8_t>(
                      rgb_reply.payload.begin(),
                      rgb_reply.payload.begin() + static_cast<std::ptrdiff_t>(kRgb32Size)),
              rgb_video);
    EXPECT_EQ(std::vector<uint8_t>(
                      rgb_reply.payload.begin() + static_cast<std::ptrdiff_t>(kRgb32Size),
                      rgb_reply.payload.end()),
              preview_bytes);
}

TEST_F(SerialCameraClientTest, Aligned16Yuv420AndYvu420LayoutAndPaddingZeroed) {
    // 176x144 YU12 in SerialCameraClient uses 16-byte chroma alignment:
    // y_stride=176, uv_stride=AlignUp16(88)=96 -> 176*144 + 2*96*72 = 39168 bytes
    // (NOT packed 38016 bytes as in GasCameraClient).
    constexpr size_t kAligned176Size = 176U * 144U + 2U * 96U * 72U;
    ASSERT_EQ(kAligned176Size, 39168U);
    constexpr size_t kPacked176Size = 176U * 144U * 3U / 2U;
    ASSERT_EQ(kPacked176Size, 38016U);

    ASSERT_TRUE(
            DecodeReply(socket_.SendQuery(absl::StrFormat("start dim=176x144 pix=%u",
                                                          SerialCameraClient::kV4l2PixFmtYuv420)))
                    .ok);
    DecodedReply reply = DecodeReply(
            socket_.SendQuery(absl::StrFormat("frame video=%zu preview=0", kPacked176Size)));
    ASSERT_TRUE(reply.valid);
    EXPECT_FALSE(reply.ok);
    EXPECT_EQ(reply.payload,
              "Video frame size mismatch: requested 38016 bytes, expected 39168 bytes");

    reply = DecodeReply(
            socket_.SendQuery(absl::StrFormat("frame video=%zu preview=0", kAligned176Size)));
    ASSERT_TRUE(reply.valid);
    ASSERT_TRUE(reply.ok) << reply.payload;
    EXPECT_EQ(reply.payload.size(), kAligned176Size);

    // 18x4 exercises padding on BOTH Y stride (18 -> 32) and UV stride (9 -> 16).
    constexpr size_t kW = 18U;
    constexpr size_t kH = 4U;
    constexpr size_t kYStride = 32U;
    constexpr size_t kUvStride = 16U;
    constexpr size_t kAlignedSize = kYStride * kH + 2U * kUvStride * (kH / 2U);
    ASSERT_EQ(kAlignedSize, 192U);

    std::vector<uint8_t> i420(kW * kH * 3U / 2U);
    for (size_t i = 0; i < kW * kH; ++i) {
        i420[i] = static_cast<uint8_t>(0x10U + i);
    }
    const size_t uv_count = (kW / 2U) * (kH / 2U);
    for (size_t i = 0; i < uv_count; ++i) {
        i420[kW * kH + i] = static_cast<uint8_t>(0xA0U + i);             // U
        i420[kW * kH + uv_count + i] = static_cast<uint8_t>(0xE0U + i);  // V
    }

    // Dirty response_buffer_ with 0xFF via an RGB32 preview capture first so we prove
    // aligned planar conversion actively zeroes padding bytes across reused buffers.
    ASSERT_TRUE(DecodeReply(socket_.SendQuery("stop")).ok);
    provider_.custom_preview_payload = std::vector<uint8_t>(kW * kH * 4U, 0xFFU);
    provider_.custom_video_payload = i420;

    // YU12: Y, then U, then V (each 16-byte aligned, trailing pad bytes zeroed).
    ASSERT_TRUE(
            DecodeReply(socket_.SendQuery(absl::StrFormat("start dim=%zux%zu pix=%u", kW, kH,
                                                          SerialCameraClient::kV4l2PixFmtYuv420)))
                    .ok);
    ASSERT_TRUE(DecodeReply(socket_.SendQuery(
                                    absl::StrFormat("frame video=0 preview=%zu", kW * kH * 4U)))
                        .ok);
    reply = DecodeReply(
            socket_.SendQuery(absl::StrFormat("frame video=%zu preview=0", kAlignedSize)));
    ASSERT_TRUE(reply.valid);
    ASSERT_TRUE(reply.ok) << reply.payload;
    ASSERT_EQ(reply.payload.size(), kAlignedSize);

    for (size_t row = 0; row < kH; ++row) {
        for (size_t col = 0; col < kW; ++col) {
            EXPECT_EQ(static_cast<uint8_t>(reply.payload[row * kYStride + col]),
                      static_cast<uint8_t>(0x10U + row * kW + col));
        }
        for (size_t col = kW; col < kYStride; ++col) {
            EXPECT_EQ(static_cast<uint8_t>(reply.payload[row * kYStride + col]), 0U);
        }
    }
    const size_t first_chroma_base = kYStride * kH;
    const size_t second_chroma_base = first_chroma_base + kUvStride * (kH / 2U);
    for (size_t row = 0; row < kH / 2U; ++row) {
        for (size_t col = 0; col < kW / 2U; ++col) {
            // YU12: U first, V second.
            EXPECT_EQ(
                    static_cast<uint8_t>(reply.payload[first_chroma_base + row * kUvStride + col]),
                    static_cast<uint8_t>(0xA0U + row * (kW / 2U) + col));
            EXPECT_EQ(
                    static_cast<uint8_t>(reply.payload[second_chroma_base + row * kUvStride + col]),
                    static_cast<uint8_t>(0xE0U + row * (kW / 2U) + col));
        }
        for (size_t col = kW / 2U; col < kUvStride; ++col) {
            EXPECT_EQ(
                    static_cast<uint8_t>(reply.payload[first_chroma_base + row * kUvStride + col]),
                    0U);
            EXPECT_EQ(
                    static_cast<uint8_t>(reply.payload[second_chroma_base + row * kUvStride + col]),
                    0U);
        }
    }

    // YV12: Y, then V, then U (each 16-byte aligned, trailing pad bytes zeroed).
    ASSERT_TRUE(DecodeReply(socket_.SendQuery("stop")).ok);
    ASSERT_TRUE(
            DecodeReply(socket_.SendQuery(absl::StrFormat("start dim=%zux%zu pix=%u", kW, kH,
                                                          SerialCameraClient::kV4l2PixFmtYvu420)))
                    .ok);
    ASSERT_TRUE(DecodeReply(socket_.SendQuery(
                                    absl::StrFormat("frame video=0 preview=%zu", kW * kH * 4U)))
                        .ok);
    reply = DecodeReply(
            socket_.SendQuery(absl::StrFormat("frame video=%zu preview=0", kAlignedSize)));
    ASSERT_TRUE(reply.valid);
    ASSERT_TRUE(reply.ok) << reply.payload;
    ASSERT_EQ(reply.payload.size(), kAlignedSize);
    for (size_t row = 0; row < kH / 2U; ++row) {
        for (size_t col = 0; col < kW / 2U; ++col) {
            // YV12: V first, U second.
            EXPECT_EQ(
                    static_cast<uint8_t>(reply.payload[first_chroma_base + row * kUvStride + col]),
                    static_cast<uint8_t>(0xE0U + row * (kW / 2U) + col));
            EXPECT_EQ(
                    static_cast<uint8_t>(reply.payload[second_chroma_base + row * kUvStride + col]),
                    static_cast<uint8_t>(0xA0U + row * (kW / 2U) + col));
        }
        for (size_t col = kW / 2U; col < kUvStride; ++col) {
            EXPECT_EQ(
                    static_cast<uint8_t>(reply.payload[first_chroma_base + row * kUvStride + col]),
                    0U);
            EXPECT_EQ(
                    static_cast<uint8_t>(reply.payload[second_chroma_base + row * kUvStride + col]),
                    0U);
        }
    }
}

TEST_F(SerialCameraClientTest, Aligned16FastPathWhenStridesMatchWidth) {
    // 32x4 has y_stride=32==width and uv_stride=16==width/2, exercising the contiguous
    // memcpy fast path in CopyPlaneAligned for both YU12 and YV12.
    constexpr size_t kW = 32U;
    constexpr size_t kH = 4U;
    constexpr size_t kYSize = kW * kH;
    constexpr size_t kChromaSize = (kW / 2U) * (kH / 2U);
    constexpr size_t kFrameSize = kYSize + 2U * kChromaSize;

    std::vector<uint8_t> i420(kFrameSize);
    for (size_t i = 0; i < kYSize; ++i) {
        i420[i] = static_cast<uint8_t>(0x10U + (i & 0x7FU));
    }
    for (size_t i = 0; i < kChromaSize; ++i) {
        i420[kYSize + i] = static_cast<uint8_t>(0x80U + i);                // U
        i420[kYSize + kChromaSize + i] = static_cast<uint8_t>(0xC0U + i);  // V
    }
    provider_.custom_video_payload = i420;

    // YU12 fast path: exact byte match with I420 (Y, U, V).
    ASSERT_TRUE(
            DecodeReply(socket_.SendQuery(absl::StrFormat("start dim=%zux%zu pix=%u", kW, kH,
                                                          SerialCameraClient::kV4l2PixFmtYuv420)))
                    .ok);
    DecodedReply reply = DecodeReply(
            socket_.SendQuery(absl::StrFormat("frame video=%zu preview=0", kFrameSize)));
    ASSERT_TRUE(reply.valid);
    ASSERT_TRUE(reply.ok) << reply.payload;
    ASSERT_EQ(reply.payload.size(), kFrameSize);
    EXPECT_EQ(std::vector<uint8_t>(reply.payload.begin(), reply.payload.end()), i420);

    // YV12 fast path: Y, then V, then U.
    ASSERT_TRUE(DecodeReply(socket_.SendQuery("stop")).ok);
    ASSERT_TRUE(
            DecodeReply(socket_.SendQuery(absl::StrFormat("start dim=%zux%zu pix=%u", kW, kH,
                                                          SerialCameraClient::kV4l2PixFmtYvu420)))
                    .ok);
    reply = DecodeReply(
            socket_.SendQuery(absl::StrFormat("frame video=%zu preview=0", kFrameSize)));
    ASSERT_TRUE(reply.valid);
    ASSERT_TRUE(reply.ok) << reply.payload;
    ASSERT_EQ(reply.payload.size(), kFrameSize);
    for (size_t i = 0; i < kYSize; ++i) {
        EXPECT_EQ(static_cast<uint8_t>(reply.payload[i]), i420[i]);
    }
    for (size_t i = 0; i < kChromaSize; ++i) {
        EXPECT_EQ(static_cast<uint8_t>(reply.payload[kYSize + i]),
                  static_cast<uint8_t>(0xC0U + i));  // V first
        EXPECT_EQ(static_cast<uint8_t>(reply.payload[kYSize + kChromaSize + i]),
                  static_cast<uint8_t>(0x80U + i));  // U second
    }
}

TEST(LegacyCameraUtilsTest, ConversionHelpersRejectInvalidArgumentsAndOverflowDims) {
    const std::vector<uint8_t> src(64U, 0x11U);
    std::vector<uint8_t> dst(256U, 0x00U);

    // ConvertPackedI420ToAlignedPlanar negative cases.
    EXPECT_FALSE(ConvertPackedI420ToAlignedPlanar(nullptr, 8U, 4U, false, dst.data(), 128U));
    EXPECT_FALSE(ConvertPackedI420ToAlignedPlanar(src.data(), 8U, 4U, false, nullptr, 128U));
    EXPECT_FALSE(ConvertPackedI420ToAlignedPlanar(src.data(), 0U, 4U, false, dst.data(), 0U));
    EXPECT_FALSE(ConvertPackedI420ToAlignedPlanar(src.data(), 8U, 0U, false, dst.data(), 0U));
    EXPECT_FALSE(ConvertPackedI420ToAlignedPlanar(src.data(), 7U, 4U, false, dst.data(), 128U));
    EXPECT_FALSE(ConvertPackedI420ToAlignedPlanar(src.data(), 8U, 3U, false, dst.data(), 128U));
    EXPECT_FALSE(ConvertPackedI420ToAlignedPlanar(src.data(), kLegacyCameraMaxStreamDim + 2U, 4U,
                                                  false, dst.data(), 128U));
    EXPECT_FALSE(ConvertPackedI420ToAlignedPlanar(src.data(), 8U, kLegacyCameraMaxStreamDim + 2U,
                                                  false, dst.data(), 128U));
    EXPECT_FALSE(ConvertPackedI420ToAlignedPlanar(src.data(), 8U, 4U, false, dst.data(), 127U));

    // ConvertPackedI420ToNv21 negative cases.
    EXPECT_FALSE(ConvertPackedI420ToNv21(nullptr, 8U, 4U, dst.data(), 48U));
    EXPECT_FALSE(ConvertPackedI420ToNv21(src.data(), 8U, 4U, nullptr, 48U));
    EXPECT_FALSE(ConvertPackedI420ToNv21(src.data(), 0U, 4U, dst.data(), 0U));
    EXPECT_FALSE(ConvertPackedI420ToNv21(src.data(), 8U, 0U, dst.data(), 0U));
    EXPECT_FALSE(ConvertPackedI420ToNv21(src.data(), 7U, 4U, dst.data(), 48U));
    EXPECT_FALSE(ConvertPackedI420ToNv21(src.data(), 8U, 3U, dst.data(), 48U));
    EXPECT_FALSE(ConvertPackedI420ToNv21(src.data(), kLegacyCameraMaxStreamDim + 2U, 4U, dst.data(),
                                         48U));
    EXPECT_FALSE(ConvertPackedI420ToNv21(src.data(), 8U, kLegacyCameraMaxStreamDim + 2U, dst.data(),
                                         48U));
    EXPECT_FALSE(ConvertPackedI420ToNv21(src.data(), 8U, 4U, dst.data(), 47U));
}

TEST_F(SerialCameraClientTest, OddDimensionsAllowedForRgb32) {
    constexpr size_t kW = 17U;
    constexpr size_t kH = 13U;
    constexpr size_t kRgb32Size = kW * kH * 4U;

    ASSERT_TRUE(
            DecodeReply(socket_.SendQuery(absl::StrFormat("start dim=%zux%zu pix=%u", kW, kH,
                                                          SerialCameraClient::kV4l2PixFmtRgb32)))
                    .ok);
    const DecodedReply reply = DecodeReply(
            socket_.SendQuery(absl::StrFormat("frame video=%zu preview=0", kRgb32Size)));
    ASSERT_TRUE(reply.valid);
    ASSERT_TRUE(reply.ok) << reply.payload;
    EXPECT_EQ(reply.payload.size(), kRgb32Size);
}

TEST_F(SerialCameraClientTest, ProviderErrorsShortBuffersAndUnfilledStream) {
    constexpr size_t kW = 8U;
    constexpr size_t kH = 4U;
    constexpr size_t kNv21Size = kW * kH * 3U / 2U;
    constexpr size_t kRgb32Size = kW * kH * 4U;

    ASSERT_TRUE(DecodeReply(socket_.SendQuery(absl::StrFormat("start dim=%zux%zu pix=%u", kW, kH,
                                                              SerialCameraClient::kV4l2PixFmtNv21)))
                        .ok);

    // 1. Provider capture fails directly.
    provider_.fail_next_capture = true;
    DecodedReply reply =
            DecodeReply(socket_.SendQuery(absl::StrFormat("frame video=%zu preview=0", kNv21Size)));
    ASSERT_TRUE(reply.valid);
    EXPECT_FALSE(reply.ok);
    EXPECT_EQ(reply.payload, "Unable to obtain video frame from the camera");
    provider_.fail_next_capture = false;

    // 2. Provider delivers a short buffer for NV21 conversion.
    provider_.short_buffer_bytes = 16U;
    reply = DecodeReply(socket_.SendQuery(absl::StrFormat("frame video=%zu preview=0", kNv21Size)));
    ASSERT_TRUE(reply.valid);
    EXPECT_FALSE(reply.ok);
    EXPECT_EQ(reply.payload, "Unable to obtain video frame from the camera");

    // 3. Provider delivers a short buffer for RGB32 preview.
    reply = DecodeReply(
            socket_.SendQuery(absl::StrFormat("frame video=0 preview=%zu", kRgb32Size)));
    ASSERT_TRUE(reply.valid);
    EXPECT_FALSE(reply.ok);
    EXPECT_EQ(reply.payload, "Unable to obtain video frame from the camera");
    provider_.short_buffer_bytes = 0U;

    // 4. Provider delivers a null/empty buffer to imageSink.
    provider_.send_null_buffer = true;
    reply = DecodeReply(socket_.SendQuery(absl::StrFormat("frame video=%zu preview=0", kNv21Size)));
    ASSERT_TRUE(reply.valid);
    EXPECT_FALSE(reply.ok);
    EXPECT_EQ(reply.payload, "Unable to obtain video frame from the camera");
    provider_.send_null_buffer = false;

    // 5. Provider returns 0 without invoking imageSink for one of the requested streams.
    provider_.skip_stream_id = 1;
    reply = DecodeReply(socket_.SendQuery(
            absl::StrFormat("frame video=%zu preview=%zu", kNv21Size, kRgb32Size)));
    ASSERT_TRUE(reply.valid);
    EXPECT_FALSE(reply.ok);
    EXPECT_EQ(reply.payload, "Unable to obtain video frame from the camera");
    provider_.skip_stream_id.reset();

    // 6. Short buffer for aligned planar YUV420 fails cleanly.
    ASSERT_TRUE(DecodeReply(socket_.SendQuery("stop")).ok);
    ASSERT_TRUE(
            DecodeReply(socket_.SendQuery(absl::StrFormat("start dim=%zux%zu pix=%u", kW, kH,
                                                          SerialCameraClient::kV4l2PixFmtYuv420)))
                    .ok);
    constexpr size_t kAligned8x4Size = 16U * 4U + 2U * 16U * 2U;
    provider_.short_buffer_bytes = 10U;
    reply = DecodeReply(
            socket_.SendQuery(absl::StrFormat("frame video=%zu preview=0", kAligned8x4Size)));
    ASSERT_TRUE(reply.valid);
    EXPECT_FALSE(reply.ok);
    EXPECT_EQ(reply.payload, "Unable to obtain video frame from the camera");
    provider_.short_buffer_bytes = 0U;

    // 7. Stop then restart recovers cleanly.
    ASSERT_TRUE(DecodeReply(socket_.SendQuery("stop")).ok);
    ASSERT_TRUE(DecodeReply(socket_.SendQuery(absl::StrFormat("start dim=%zux%zu pix=%u", kW, kH,
                                                              SerialCameraClient::kV4l2PixFmtNv21)))
                        .ok);
    reply = DecodeReply(socket_.SendQuery(
            absl::StrFormat("frame video=%zu preview=%zu", kNv21Size, kRgb32Size)));
    ASSERT_TRUE(reply.valid);
    EXPECT_TRUE(reply.ok) << reply.payload;
    EXPECT_EQ(reply.payload.size(), kNv21Size + kRgb32Size);
}

}  // namespace
}  // namespace goldfish::devices::camera
