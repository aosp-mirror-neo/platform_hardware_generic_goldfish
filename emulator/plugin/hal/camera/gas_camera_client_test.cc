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

#include "goldfish/devices/camera/gas_camera_client.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "absl/strings/str_format.h"

#include "goldfish/devices/cable/cable.h"
#include "goldfish/devices/camera/camera_image_provider_registry.h"
#include "goldfish/devices/camera/create_camera_device.h"
#include "goldfish/parsing/from_chars.h"
#include "test_socket.h"

namespace goldfish::devices::camera {
namespace {

using namespace std::literals;

using cable::SocketPtr;
using imaging::AndroidPixelFormat;
using imaging::ImageFormat;
using imaging::ImageRef;

struct DecodedReply {
    bool valid = false;
    bool ok = false;
    bool hasPayload = false;
    std::string payload;
};

DecodedReply DecodeReply(std::string_view raw) {
    DecodedReply r;
    if (raw.size() < 11U) {
        return r;
    }
    const auto maybeLen = parsing::FromChars<size_t>(raw.substr(0, 8), 16);
    if (!maybeLen || *maybeLen < 3U || raw.size() != 8U + *maybeLen) {
        return r;
    }
    const std::string_view status = raw.substr(8, 2);
    if (status == "ok"sv) {
        r.ok = true;
    } else if (status == "ko"sv) {
        r.ok = false;
    } else {
        return r;
    }
    const char sep = raw[10];
    if (sep == '\0') {
        if (*maybeLen != 3U) {
            return r;
        }
        r.hasPayload = false;
    } else if (sep == ':') {
        r.hasPayload = true;
        r.payload = std::string(raw.substr(11));
    } else {
        return r;
    }
    r.valid = true;
    return r;
}

struct FakeGasGralloc : public IGrallocDetails {
    struct Mapping {
        std::vector<uint8_t> data;
    };

    GrallocType GetType() const override { return type; }

    ImageFormat GetImageFormat(AndroidPixelFormat apf) const override {
        switch (apf) {
        case AndroidPixelFormat::kRgba8888:
            return ImageFormat::kRgba8888;
        case AndroidPixelFormat::kYcbcr420888:
            return ImageFormat::kYuV4203P;
        default:
            return ImageFormat::kNone;
        }
    }

    void Map(uint64_t offset, size_t size) {
        mappings[offset] = Mapping{std::vector<uint8_t>(size, 0)};
    }

    void Unmap(uint64_t offset) { mappings.erase(offset); }

    bool IsRangeValid(std::string_view handleStr, size_t size) const override {
        const auto maybeOff = parsing::FromChars<uint64_t>(handleStr);
        if (!maybeOff) {
            return false;
        }
        const uint64_t off = *maybeOff;
        for (const auto& [base, mapping] : mappings) {
            if (off >= base && off < base + mapping.data.size() &&
                size <= base + mapping.data.size() - off) {
                return true;
            }
        }
        return false;
    }

    int Transfer(std::string_view handleStr, const ImageRef& img) const override {
        ++transferCalls;
        if (forceTransferError) {
            return -1;
        }
        const auto maybeOff = parsing::FromChars<uint64_t>(handleStr);
        if (!maybeOff) {
            return -1;
        }
        const auto [src, size] = img.GetData();
        const uint64_t off = *maybeOff;
        for (auto& [base, mapping] : mappings) {
            if (off >= base && off < base + mapping.data.size() &&
                size <= base + mapping.data.size() - off) {
                if (size > 0 && src != nullptr) {
                    std::memcpy(mapping.data.data() + (off - base), src, size);
                }
                lastHandle = std::string(handleStr);
                lastTransferSize = size;
                return 0;
            }
        }
        return -1;
    }

    GrallocType type = GrallocType::kGoldfishAddressSpace;
    mutable std::unordered_map<uint64_t, Mapping> mappings;
    mutable std::string lastHandle;
    mutable size_t lastTransferSize = 0;
    mutable int transferCalls = 0;
    bool forceTransferError = false;
};

struct FakeImageProvider {
    const char* getId() const { return "fake_gas_provider"; }

    int start(const CameraImageProviderStreamConfig* s, unsigned n) {
        ++startCalls;
        if (failNextStart) {
            return -1;
        }
        activeStreams.assign(s, s + n);
        return 0;
    }

    int capture(const CameraImageProviderCaptureOpts& opts,
                CameraImageProviderStreamCaptureSink sink, void* sinkOpaque,
                const CameraImageProviderStreamCaptureInfo* sci, unsigned scin) {
        ++captureCalls;
        lastOpts = opts;
        if (failNextCapture) {
            return -1;
        }

        for (unsigned i = 0; i < scin; ++i) {
            const CameraImageProviderStreamConfig& cfg = *sci[i].cfg;
            const auto it = std::find_if(
                    activeStreams.begin(), activeStreams.end(),
                    [&cfg](const CameraImageProviderStreamConfig& s) { return s.id == cfg.id; });
            if (it == activeStreams.end()) {
                continue;
            }

            if (customPayload.has_value()) {
                const int r =
                        sink(sinkOpaque, &sci[i], customPayload->data(), customPayload->size());
                if (r != 0) {
                    return r;
                }
                continue;
            }

            const size_t w = cfg.size.width;
            const size_t h = cfg.size.height;
            std::vector<uint8_t> buf;
            if (static_cast<ImageFormat>(cfg.format) == ImageFormat::kRgba8888) {
                buf.resize(w * h * 4U);
                for (size_t idx = 0; idx < buf.size(); ++idx) {
                    buf[idx] = static_cast<uint8_t>((idx + 17U) & 0xFFU);
                }
            } else {
                // Packed I420 (or NV12): w * h * 3 / 2
                const size_t ySize = w * h;
                const size_t chromaSize = (w / 2U) * (h / 2U);
                buf.resize(ySize + 2U * chromaSize);
                for (size_t idx = 0; idx < ySize; ++idx) {
                    buf[idx] = static_cast<uint8_t>(0x10U + (idx % 200U));
                }
                for (size_t idx = 0; idx < chromaSize; ++idx) {
                    buf[ySize + idx] = static_cast<uint8_t>(0x80U + (idx % 60U));
                    buf[ySize + chromaSize + idx] = static_cast<uint8_t>(0xC0U + (idx % 50U));
                }
            }
            if (shortBufferBytes > 0 && buf.size() > shortBufferBytes) {
                buf.resize(shortBufferBytes);
            }
            const int r = sink(sinkOpaque, &sci[i], buf.data(), buf.size());
            if (r != 0) {
                return r;
            }
        }
        return 0;
    }

    void stop() {
        ++stopCalls;
        activeStreams.clear();
    }

    void dctor() { ++dctorCalls; }

    static const CameraImageProviderVtbl* Vtbl() {
        static const CameraImageProviderVtbl kVtbl = {
            .getId =
                    [](const void* that) {
                        return static_cast<const FakeImageProvider*>(that)->getId();
                    },
            .start = [](void* that, const CameraImageProviderStreamConfig* s,
                        unsigned n) { return static_cast<FakeImageProvider*>(that)->start(s, n); },
            .capture =
                    [](void* that, const CameraImageProviderCaptureOpts* opts,
                       CameraImageProviderStreamCaptureSink sink, void* sinkOpaque,
                       const CameraImageProviderStreamCaptureInfo* sci, unsigned scin) {
                        return static_cast<FakeImageProvider*>(that)->capture(
                                *opts, sink, sinkOpaque, sci, scin);
                    },
            .stop = [](void* that) { static_cast<FakeImageProvider*>(that)->stop(); },
            .dctor = [](void* that) { static_cast<FakeImageProvider*>(that)->dctor(); },
        };
        return &kVtbl;
    }

    std::vector<CameraImageProviderStreamConfig> activeStreams;
    CameraImageProviderCaptureOpts lastOpts = {};
    std::optional<std::vector<uint8_t>> customPayload;
    size_t shortBufferBytes = 0;
    int startCalls = 0;
    int captureCalls = 0;
    int stopCalls = 0;
    int dctorCalls = 0;
    bool failNextStart = false;
    bool failNextCapture = false;
};

class GasCameraClientTest : public ::testing::Test {
  protected:
    void CreateClient(std::vector<CameraImageProviderRect> supportedSizes = {
                          {640, 480},
                          {352, 288},
                          {320, 240},
                          {176, 144},
                          {1280, 720},
                          {1280, 960},
                      }) {
        mGralloc = std::make_shared<FakeGasGralloc>();
        mClient = std::make_shared<GasCameraClient>(SocketPtr(&mSocket), &mProvider,
                                                    FakeImageProvider::Vtbl(), mGralloc,
                                                    std::move(supportedSizes));
        mSocket.plug = mClient;
    }

    void TearDown() override {
        if (mSocket.plug) {
            mSocket.plug->OnUnplug();
        }
        mSocket.plug.reset();
        mClient.reset();
    }

    FakeImageProvider mProvider;
    std::shared_ptr<FakeGasGralloc> mGralloc;
    TestSocket mSocket;
    std::shared_ptr<GasCameraClient> mClient;
};

TEST_F(GasCameraClientTest, ConnectStartStopDisconnectLifecycle) {
    CreateClient();

    auto r = DecodeReply(mSocket.SendQuery("connect"));
    ASSERT_TRUE(r.valid);
    EXPECT_TRUE(r.ok);
    EXPECT_FALSE(r.hasPayload);
    EXPECT_EQ(mProvider.startCalls, 0);

    r = DecodeReply(mSocket.SendQuery("start"));
    ASSERT_TRUE(r.valid);
    EXPECT_TRUE(r.ok);
    EXPECT_FALSE(r.hasPayload);
    EXPECT_EQ(mProvider.startCalls, 1);
    // Bootstraps only the first supported resolution (640x480 across RGB32, I420, NV12) so
    // preview does not over-render at 1280x960.
    EXPECT_EQ(mProvider.activeStreams.size(), 3U);
    EXPECT_EQ(mProvider.activeStreams[0].size.width, 640U);
    EXPECT_EQ(mProvider.activeStreams[0].size.height, 480U);

    // Calling start again is idempotent and does not restart the provider.
    r = DecodeReply(mSocket.SendQuery("start"));
    ASSERT_TRUE(r.valid);
    EXPECT_TRUE(r.ok);
    EXPECT_EQ(mProvider.startCalls, 1);

    r = DecodeReply(mSocket.SendQuery("stop"));
    ASSERT_TRUE(r.valid);
    EXPECT_TRUE(r.ok);
    EXPECT_EQ(mProvider.stopCalls, 1);

    // Disconnect after stop does not double-stop.
    r = DecodeReply(mSocket.SendQuery("disconnect"));
    ASSERT_TRUE(r.valid);
    EXPECT_TRUE(r.ok);
    EXPECT_EQ(mProvider.stopCalls, 1);
}

TEST_F(GasCameraClientTest, DestructorStopsActiveCapture) {
    CreateClient();
    ASSERT_TRUE(DecodeReply(mSocket.SendQuery("start")).ok);
    EXPECT_EQ(mProvider.stopCalls, 0);

    mSocket.plug->OnUnplug();
    mSocket.plug.reset();
    mClient.reset();

    EXPECT_EQ(mProvider.stopCalls, 1);
    EXPECT_EQ(mProvider.dctorCalls, 1);
}

TEST_F(GasCameraClientTest, StartFailureCases) {
    CreateClient(/*supportedSizes=*/{});
    auto r = DecodeReply(mSocket.SendQuery("start"));
    ASSERT_TRUE(r.valid);
    EXPECT_FALSE(r.ok);
    EXPECT_EQ(r.payload,
              "Cannot start the camera: no supported frame size within 1..16384 (0 configured)");

    mSocket.plug->OnUnplug();
    mSocket.plug.reset();
    mClient.reset();

    CreateClient({{0, 480}, {GasCameraClient::kMaxStreamDim + 1U, 480}});
    r = DecodeReply(mSocket.SendQuery("start"));
    ASSERT_TRUE(r.valid);
    EXPECT_FALSE(r.ok);
    EXPECT_EQ(r.payload,
              "Cannot start the camera: no supported frame size within 1..16384 (2 configured)");

    mSocket.plug->OnUnplug();
    mSocket.plug.reset();
    mClient.reset();

    CreateClient({{640, 480}});
    mProvider.failNextStart = true;
    r = DecodeReply(mSocket.SendQuery("start"));
    ASSERT_TRUE(r.valid);
    EXPECT_FALSE(r.ok);
    EXPECT_EQ(r.payload,
              "Cannot start the camera: image provider startCapturing failed for 640x480");

    // Subsequent frame must still report not started.
    r = DecodeReply(mSocket.SendQuery("frame dim=640x480 pix=876758866 offset=0"));
    ASSERT_TRUE(r.valid);
    EXPECT_FALSE(r.ok);
    EXPECT_EQ(r.payload, "Camera is not started");
}

TEST_F(GasCameraClientTest, UnknownQueryRepliesKo) {
    CreateClient();
    auto r = DecodeReply(mSocket.SendQuery("bogus param=1"));
    ASSERT_TRUE(r.valid);
    EXPECT_FALSE(r.ok);
    EXPECT_EQ(r.payload,
              "Unknown query 'bogus'; valid commands: connect, disconnect, start, stop, frame");

    // Long query is bounded to a prefix and marked truncated.
    const std::string long_query(100, 'x');
    r = DecodeReply(mSocket.SendQuery(long_query));
    ASSERT_TRUE(r.valid);
    EXPECT_FALSE(r.ok);
    EXPECT_EQ(r.payload, "Unknown query '" + std::string(64, 'x') +
                                 "...'; valid commands: connect, disconnect, start, stop, frame");

    // Control characters in the offending query are escaped.
    r = DecodeReply(mSocket.SendQuery("bad\nquery"));
    ASSERT_TRUE(r.valid);
    EXPECT_FALSE(r.ok);
    EXPECT_EQ(
            r.payload,
            "Unknown query 'bad\\nquery'; valid commands: connect, disconnect, start, stop, frame");
}

TEST_F(GasCameraClientTest, FrameParameterValidation) {
    CreateClient({{640, 480}});
    // Frame before start fails.
    auto r = DecodeReply(mSocket.SendQuery("frame dim=640x480 pix=876758866 offset=4096"));
    ASSERT_TRUE(r.valid);
    EXPECT_FALSE(r.ok);
    EXPECT_EQ(r.payload, "Camera is not started");

    ASSERT_TRUE(DecodeReply(mSocket.SendQuery("start")).ok);
    mGralloc->Map(4096, 640U * 480U * 4U);

    const auto expectKo = [&](std::string_view q, std::string_view expectedMsg) {
        const DecodedReply rep = DecodeReply(mSocket.SendQuery(q));
        ASSERT_TRUE(rep.valid) << "query=" << q;
        EXPECT_FALSE(rep.ok) << "query=" << q;
        EXPECT_EQ(rep.payload, expectedMsg) << "query=" << q;
    };

    // dim errors
    expectKo("frame pix=876758866 offset=4096", "Missing required parameter: 'dim'");
    expectKo("frame dim=640 pix=876758866 offset=4096", "Invalid 'dim' parameter: '640'");
    expectKo("frame dim=0x480 pix=876758866 offset=4096", "Invalid 'dim' parameter: '0x480'");
    expectKo("frame dim=640x0 pix=876758866 offset=4096", "Invalid 'dim' parameter: '640x0'");
    expectKo("frame dim=-1x480 pix=876758866 offset=4096", "Invalid 'dim' parameter: '-1x480'");
    expectKo("frame dim=16385x480 pix=876758866 offset=4096", "'dim' is out of bounds: 16385x480");
    expectKo("frame dim=640x16385 pix=876758866 offset=4096", "'dim' is out of bounds: 640x16385");

    // pix errors
    expectKo("frame dim=640x480 offset=4096", "Missing required parameter: 'pix'");
    expectKo("frame dim=640x480 pix=abc offset=4096", "Invalid 'pix' parameter: 'abc'");
    expectKo("frame dim=640x480 pix=12345 offset=4096",
             "Invalid 'pix' (12345) or 'dim' (640x480) parameter");
    // Odd YUV dimensions rejected
    expectKo(absl::StrFormat("frame dim=63x48 pix=%u offset=4096",
                             GasCameraClient::kV4l2PixFmtYuv420),
             absl::StrFormat("Invalid 'pix' (%u) or 'dim' (63x48) parameter",
                             GasCameraClient::kV4l2PixFmtYuv420));
    expectKo(absl::StrFormat("frame dim=64x47 pix=%u offset=4096",
                             GasCameraClient::kV4l2PixFmtYvu420),
             absl::StrFormat("Invalid 'pix' (%u) or 'dim' (64x47) parameter",
                             GasCameraClient::kV4l2PixFmtYvu420));
    expectKo(
            absl::StrFormat("frame dim=63x48 pix=%u offset=4096", GasCameraClient::kV4l2PixFmtNv12),
            absl::StrFormat("Invalid 'pix' (%u) or 'dim' (63x48) parameter",
                            GasCameraClient::kV4l2PixFmtNv12));
    expectKo(
            absl::StrFormat("frame dim=63x48 pix=%u offset=4096", GasCameraClient::kV4l2PixFmtNv21),
            absl::StrFormat("Invalid 'pix' (%u) or 'dim' (63x48) parameter",
                            GasCameraClient::kV4l2PixFmtNv21));

    // offset errors
    expectKo("frame dim=640x480 pix=876758866", "Missing required parameter: 'offset'");
    expectKo("frame dim=640x480 pix=876758866 offset=-1", "Invalid 'offset' parameter: '-1'");
    expectKo("frame dim=640x480 pix=876758866 offset=0x1000",
             "Invalid 'offset' parameter: '0x1000'");
    expectKo("frame dim=640x480 pix=876758866 offset=99999999",
             "Invalid 'offset' parameter: '99999999'");
    // Offset valid for start, but buffer too small by 1 byte
    expectKo("frame dim=640x480 pix=876758866 offset=4097", "Invalid 'offset' parameter: '4097'");

    // whiteb errors
    expectKo("frame dim=640x480 pix=876758866 offset=4096 whiteb=1,1",
             "Invalid 'whiteb' parameter: '1,1'");
    expectKo("frame dim=640x480 pix=876758866 offset=4096 whiteb=0,1,1",
             "Invalid 'whiteb' parameter: '0,1,1'");
    expectKo("frame dim=640x480 pix=876758866 offset=4096 whiteb=1,-0.5,1",
             "Invalid 'whiteb' parameter: '1,-0.5,1'");
    expectKo("frame dim=640x480 pix=876758866 offset=4096 whiteb=nan,1,1",
             "Invalid 'whiteb' parameter: 'nan,1,1'");
    expectKo("frame dim=640x480 pix=876758866 offset=4096 whiteb=inf,1,1",
             "Invalid 'whiteb' parameter: 'inf,1,1'");
    expectKo("frame dim=640x480 pix=876758866 offset=4096 whiteb=1,1,1,1",
             "Invalid 'whiteb' parameter: '1,1,1,1'");

    // expcomp errors
    expectKo("frame dim=640x480 pix=876758866 offset=4096 expcomp=0",
             "Invalid 'expcomp' parameter: '0'");
    expectKo("frame dim=640x480 pix=876758866 offset=4096 expcomp=-1",
             "Invalid 'expcomp' parameter: '-1'");
    expectKo("frame dim=640x480 pix=876758866 offset=4096 expcomp=nan",
             "Invalid 'expcomp' parameter: 'nan'");
    expectKo("frame dim=640x480 pix=876758866 offset=4096 expcomp=inf",
             "Invalid 'expcomp' parameter: 'inf'");
    expectKo("frame dim=640x480 pix=876758866 offset=4096 expcomp=1.0abc",
             "Invalid 'expcomp' parameter: '1.0abc'");

    // None of the invalid queries should have invoked provider capture().
    EXPECT_EQ(mProvider.captureCalls, 0);
}

TEST_F(GasCameraClientTest, FrameRgb32AndPackedYuv420For176x144) {
    CreateClient();
    ASSERT_TRUE(DecodeReply(mSocket.SendQuery("start")).ok);

    // 176x144 packed YUV420 (YU12 / YCBCR_420_888) must be exactly 176*144*3/2 = 38016 bytes
    // (NOT 39168 bytes from 16-byte chroma stride alignment, which overflows goldfish gralloc!).
    constexpr size_t kYuv176Size = 176U * 144U * 3U / 2U;
    ASSERT_EQ(kYuv176Size, 38016U);
    constexpr uint64_t kYuvOff = 0x3FFF0000ULL;
    mGralloc->Map(kYuvOff, kYuv176Size);

    auto r = DecodeReply(
            mSocket.SendQuery(absl::StrFormat("frame dim=176x144 pix=%u offset=%u expcomp=1",
                                              GasCameraClient::kV4l2PixFmtYuv420, kYuvOff)));
    ASSERT_TRUE(r.valid);
    EXPECT_TRUE(r.ok) << r.payload;
    EXPECT_FALSE(r.hasPayload);
    EXPECT_EQ(mGralloc->lastTransferSize, kYuv176Size);
    // First frame differs from the 640x480 bootstrap, so it replaces the unused bootstrap config
    // to render natively at 176x144 (avoiding 48x oversampling from 1280x960).
    EXPECT_EQ(mProvider.startCalls, 2);
    ASSERT_EQ(mProvider.activeStreams.size(), 1U);
    EXPECT_EQ(mProvider.activeStreams[0].size.width, 176U);
    EXPECT_EQ(mProvider.activeStreams[0].size.height, 144U);

    // Switching to 640x480 RGB32 appends to the active cache (one restart).
    constexpr size_t kRgb640Size = 640U * 480U * 4U;
    constexpr uint64_t kRgbOff = 0x200000ULL;
    mGralloc->Map(kRgbOff, kRgb640Size);

    r = DecodeReply(mSocket.SendQuery(
            absl::StrFormat("frame dim=640x480 pix=%u offset=%u whiteb=1.25,0.75,2.5 expcomp=0.5",
                            GasCameraClient::kV4l2PixFmtRgb32, kRgbOff)));
    ASSERT_TRUE(r.valid);
    EXPECT_TRUE(r.ok);
    EXPECT_EQ(mGralloc->lastTransferSize, kRgb640Size);
    EXPECT_EQ(mProvider.startCalls, 3);
    EXPECT_EQ(mProvider.activeStreams.size(), 2U);
    EXPECT_FLOAT_EQ(mProvider.lastOpts.whiteBalance.red, 1.25f);
    EXPECT_FLOAT_EQ(mProvider.lastOpts.whiteBalance.green, 0.75f);
    EXPECT_FLOAT_EQ(mProvider.lastOpts.whiteBalance.blue, 2.5f);
    EXPECT_FLOAT_EQ(mProvider.lastOpts.expComp, 0.5f);
    EXPECT_EQ(mGralloc->mappings[kRgbOff].data[0], 17U);

    // Alternating between cached streams must NOT restart the provider.
    r = DecodeReply(mSocket.SendQuery(absl::StrFormat(
            "frame dim=176x144 pix=%u offset=%u", GasCameraClient::kV4l2PixFmtYuv420, kYuvOff)));
    ASSERT_TRUE(r.valid);
    EXPECT_TRUE(r.ok);
    r = DecodeReply(mSocket.SendQuery(absl::StrFormat("frame dim=640x480 pix=%u offset=%u",
                                                      GasCameraClient::kV4l2PixFmtRgb32, kRgbOff)));
    ASSERT_TRUE(r.valid);
    EXPECT_TRUE(r.ok);
    EXPECT_EQ(mProvider.startCalls, 3);
}

TEST_F(GasCameraClientTest, BootstrapPreviewResolutionHasZeroRestarts) {
    CreateClient();
    ASSERT_TRUE(DecodeReply(mSocket.SendQuery("start")).ok);
    EXPECT_EQ(mProvider.startCalls, 1);

    constexpr uint64_t kOff = 0x400000ULL;
    mGralloc->Map(kOff, 640U * 480U * 4U);

    for (const uint32_t pix : {
             GasCameraClient::kV4l2PixFmtRgb32,
             GasCameraClient::kV4l2PixFmtYuv420,
             GasCameraClient::kV4l2PixFmtYvu420,
             GasCameraClient::kV4l2PixFmtNv12,
             GasCameraClient::kV4l2PixFmtNv21,
         }) {
        const auto r = DecodeReply(mSocket.SendQuery(
                absl::StrFormat("frame dim=640x480 pix=%u offset=%u", pix, kOff)));
        ASSERT_TRUE(r.valid);
        ASSERT_TRUE(r.ok) << "pix=" << pix << " payload=" << r.payload;
    }
    EXPECT_EQ(mProvider.startCalls, 1);
    EXPECT_EQ(mProvider.activeStreams.size(), 3U);
}

TEST_F(GasCameraClientTest, FrameYvu420Aligned16ConversionAndPaddingZeroed) {
    // Use 18x4 so BOTH Y stride (18 -> 32) and UV stride (9 -> 16) need padding!
    constexpr size_t kW = 18;
    constexpr size_t kH = 4;
    constexpr size_t kYStride = 32;
    constexpr size_t kUvStride = 16;
    constexpr size_t kYv12Size = kYStride * kH + 2U * kUvStride * (kH / 2U);
    ASSERT_EQ(kYv12Size, 32U * 4U + 2U * 16U * 2U);

    CreateClient({{kW, kH}});
    ASSERT_TRUE(DecodeReply(mSocket.SendQuery("start")).ok);

    // Construct deterministic packed I420: Y = 0x10.. , U = 0xA0.. , V = 0xE0..
    std::vector<uint8_t> i420(kW * kH * 3U / 2U);
    for (size_t i = 0; i < kW * kH; ++i) {
        i420[i] = static_cast<uint8_t>(0x10U + i);
    }
    const size_t uvCount = (kW / 2U) * (kH / 2U);
    for (size_t i = 0; i < uvCount; ++i) {
        i420[kW * kH + i] = static_cast<uint8_t>(0xA0U + i);            // U
        i420[kW * kH + uvCount + i] = static_cast<uint8_t>(0xE0U + i);  // V
    }
    mProvider.customPayload = i420;

    // Pre-fill destination with 0xFF so we verify padding bytes are actively zeroed.
    constexpr uint64_t kOff = 0x8000ULL;
    mGralloc->Map(kOff, kYv12Size);
    std::fill(mGralloc->mappings[kOff].data.begin(), mGralloc->mappings[kOff].data.end(), 0xFF);

    const auto r = DecodeReply(
            mSocket.SendQuery(absl::StrFormat("frame dim=%zux%zu pix=%u offset=%u", kW, kH,
                                              GasCameraClient::kV4l2PixFmtYvu420, kOff)));
    ASSERT_TRUE(r.valid);
    ASSERT_TRUE(r.ok) << r.payload;
    EXPECT_EQ(mGralloc->lastTransferSize, kYv12Size);

    const std::vector<uint8_t>& out = mGralloc->mappings[kOff].data;
    // Check Y rows and trailing padding [18..31].
    for (size_t row = 0; row < kH; ++row) {
        for (size_t col = 0; col < kW; ++col) {
            EXPECT_EQ(out[row * kYStride + col], static_cast<uint8_t>(0x10U + row * kW + col));
        }
        for (size_t col = kW; col < kYStride; ++col) {
            EXPECT_EQ(out[row * kYStride + col], 0U);
        }
    }
    // Check V plane comes BEFORE U plane, each row padded [9..15] with 0.
    const size_t vBase = kYStride * kH;
    const size_t uBase = vBase + kUvStride * (kH / 2U);
    for (size_t row = 0; row < kH / 2U; ++row) {
        for (size_t col = 0; col < kW / 2U; ++col) {
            EXPECT_EQ(out[vBase + row * kUvStride + col],
                      static_cast<uint8_t>(0xE0U + row * (kW / 2U) + col));
            EXPECT_EQ(out[uBase + row * kUvStride + col],
                      static_cast<uint8_t>(0xA0U + row * (kW / 2U) + col));
        }
        for (size_t col = kW / 2U; col < kUvStride; ++col) {
            EXPECT_EQ(out[vBase + row * kUvStride + col], 0U);
            EXPECT_EQ(out[uBase + row * kUvStride + col], 0U);
        }
    }
}

TEST_F(GasCameraClientTest, FrameNv12DirectAndNv21InterleavedConversion) {
    constexpr size_t kW = 8;
    constexpr size_t kH = 4;
    constexpr size_t kYSize = kW * kH;
    constexpr size_t kChroma = (kW / 2U) * (kH / 2U);
    constexpr size_t kTotal = kYSize + 2U * kChroma;

    CreateClient({{kW, kH}});
    ASSERT_TRUE(DecodeReply(mSocket.SendQuery("start")).ok);

    std::vector<uint8_t> i420(kTotal);
    for (size_t i = 0; i < kYSize; ++i) {
        i420[i] = static_cast<uint8_t>(i);
    }
    for (size_t i = 0; i < kChroma; ++i) {
        i420[kYSize + i] = static_cast<uint8_t>(0x40U + i);            // U
        i420[kYSize + kChroma + i] = static_cast<uint8_t>(0x90U + i);  // V
    }
    mProvider.customPayload = i420;

    constexpr uint64_t kNv21Off = 0x1000ULL;
    mGralloc->Map(kNv21Off, kTotal);
    auto r = DecodeReply(
            mSocket.SendQuery(absl::StrFormat("frame dim=%zux%zu pix=%u offset=%u", kW, kH,
                                              GasCameraClient::kV4l2PixFmtNv21, kNv21Off)));
    ASSERT_TRUE(r.valid);
    ASSERT_TRUE(r.ok) << r.payload;

    const std::vector<uint8_t>& out = mGralloc->mappings[kNv21Off].data;
    for (size_t i = 0; i < kYSize; ++i) {
        EXPECT_EQ(out[i], static_cast<uint8_t>(i));
    }
    for (size_t i = 0; i < kChroma; ++i) {
        EXPECT_EQ(out[kYSize + 2U * i], static_cast<uint8_t>(0x90U + i));       // V first
        EXPECT_EQ(out[kYSize + 2U * i + 1U], static_cast<uint8_t>(0x40U + i));  // U second
    }

    // NV12 passes directly through without conversion.
    constexpr uint64_t kNv12Off = 0x2000ULL;
    mGralloc->Map(kNv12Off, kTotal);
    r = DecodeReply(mSocket.SendQuery(absl::StrFormat("frame dim=%zux%zu pix=%u offset=%u", kW, kH,
                                                      GasCameraClient::kV4l2PixFmtNv12, kNv12Off)));
    ASSERT_TRUE(r.valid);
    ASSERT_TRUE(r.ok) << r.payload;
    EXPECT_EQ(mGralloc->mappings[kNv12Off].data, i420);
}

TEST_F(GasCameraClientTest, DynamicUnlistedResolutionsCachedAndBounded) {
    CreateClient({{64, 48}});
    ASSERT_TRUE(DecodeReply(mSocket.SendQuery("start")).ok);
    EXPECT_EQ(mProvider.startCalls, 1);

    constexpr uint64_t kOff = 0x10000ULL;
    mGralloc->Map(kOff, 1024U * 1024U * 4U);

    // Odd dimensions allowed for RGB32.
    auto r = DecodeReply(mSocket.SendQuery(absl::StrFormat(
            "frame dim=17x13 pix=%u offset=%u", GasCameraClient::kV4l2PixFmtRgb32, kOff)));
    ASSERT_TRUE(r.valid);
    EXPECT_TRUE(r.ok);
    EXPECT_EQ(mProvider.startCalls, 2);

    // Repeating the same unlisted size does NOT restart.
    r = DecodeReply(mSocket.SendQuery(absl::StrFormat("frame dim=17x13 pix=%u offset=%u",
                                                      GasCameraClient::kV4l2PixFmtRgb32, kOff)));
    ASSERT_TRUE(r.valid);
    EXPECT_TRUE(r.ok);
    EXPECT_EQ(mProvider.startCalls, 2);

    // Sweep > 130 unique unlisted dimensions to exercise bounded cache eviction.
    bool sawEviction = false;
    size_t maxSeen = 0;
    for (uint32_t w = 20; w < 160; ++w) {
        r = DecodeReply(mSocket.SendQuery(absl::StrFormat(
                "frame dim=%ux12 pix=%u offset=%u", w, GasCameraClient::kV4l2PixFmtRgb32, kOff)));
        ASSERT_TRUE(r.valid);
        ASSERT_TRUE(r.ok) << "w=" << w << " payload=" << r.payload;
        EXPECT_LE(mProvider.activeStreams.size(), 128U);
        if (mProvider.activeStreams.size() < maxSeen) {
            sawEviction = true;
        }
        maxSeen = std::max(maxSeen, mProvider.activeStreams.size());
    }
    EXPECT_TRUE(sawEviction);
    EXPECT_EQ(maxSeen, 128U);

    // Repeating the most recently requested size after eviction requires no restart.
    const int startsBefore = mProvider.startCalls;
    r = DecodeReply(mSocket.SendQuery(absl::StrFormat("frame dim=159x12 pix=%u offset=%u",
                                                      GasCameraClient::kV4l2PixFmtRgb32, kOff)));
    ASSERT_TRUE(r.valid);
    EXPECT_TRUE(r.ok);
    EXPECT_EQ(mProvider.startCalls, startsBefore);
}

TEST_F(GasCameraClientTest, ConcurrentUnmapDuringTransferAndProviderErrors) {
    CreateClient({{64, 48}});
    ASSERT_TRUE(DecodeReply(mSocket.SendQuery("start")).ok);

    constexpr uint64_t kOff = 0x1000ULL;
    mGralloc->Map(kOff, 64U * 48U * 4U);

    // Case 1: IsRangeValid succeeds, Transfer fails (concurrent unmap race).
    mGralloc->forceTransferError = true;
    auto r = DecodeReply(mSocket.SendQuery(absl::StrFormat(
            "frame dim=64x48 pix=%u offset=%u", GasCameraClient::kV4l2PixFmtRgb32, kOff)));
    ASSERT_TRUE(r.valid);
    EXPECT_FALSE(r.ok);
    EXPECT_EQ(r.payload, "Unable to obtain video frame from the camera");
    mGralloc->forceTransferError = false;

    // Case 2: Provider capture fails directly.
    mProvider.failNextCapture = true;
    r = DecodeReply(mSocket.SendQuery(absl::StrFormat("frame dim=64x48 pix=%u offset=%u",
                                                      GasCameraClient::kV4l2PixFmtRgb32, kOff)));
    ASSERT_TRUE(r.valid);
    EXPECT_FALSE(r.ok);
    EXPECT_EQ(r.payload, "Unable to obtain video frame from the camera");
    mProvider.failNextCapture = false;

    // Case 3: Provider returns a short buffer.
    mProvider.shortBufferBytes = 16;
    r = DecodeReply(mSocket.SendQuery(absl::StrFormat("frame dim=64x48 pix=%u offset=%u",
                                                      GasCameraClient::kV4l2PixFmtRgb32, kOff)));
    ASSERT_TRUE(r.valid);
    EXPECT_FALSE(r.ok);
    EXPECT_EQ(r.payload, "Unable to obtain video frame from the camera");
    mProvider.shortBufferBytes = 0;

    // Case 4: Stop then restart recovers cleanly.
    ASSERT_TRUE(DecodeReply(mSocket.SendQuery("stop")).ok);
    ASSERT_TRUE(DecodeReply(mSocket.SendQuery("start")).ok);
    r = DecodeReply(mSocket.SendQuery(absl::StrFormat("frame dim=64x48 pix=%u offset=%u",
                                                      GasCameraClient::kV4l2PixFmtRgb32, kOff)));
    ASSERT_TRUE(r.valid);
    EXPECT_TRUE(r.ok);
}

TEST(CreateCameraDevicePlugTest, DispatchesByGrallocTypeAndApiLevelAndAvoidsEofSpin) {
    FakeImageProvider provider;
    static const CameraImageProviderRect kSizes[] = {{64, 48}};
    // Use a no-op dctor so CameraImageProviderInfoCpp::~CameraImageProviderInfoCpp is happy.
    static const CameraImageProviderInfoVtbl kSafeInfoVtbl = {
        .create =
                [](const CameraImageProviderInfo* info, const CameraImageProviderVtbl** vtbl) {
                    *vtbl = FakeImageProvider::Vtbl();
                    return const_cast<void*>(info->createArg);
                },
        .createArgDctor = [](void*) {},
    };

    CameraImageProviderRegistry registry;
    {
        CameraImageProviderInfo info = {
            .vtbl = &kSafeInfoVtbl,
            .supportedFrameSizes = kSizes,
            .createArg = &provider,
            .supportedFrameSizesNum = 1,
            .isBackFacing = 1,
            .needFreeSupportedSizes = 0,
        };
        registry.add(info);
    }

    // 1. GAS gralloc on API 35 selects GasCameraClient (`connect` -> `ok`).
    {
        TestSocket sock;
        auto gasGralloc = std::make_shared<FakeGasGralloc>();
        gasGralloc->type = GrallocType::kGoldfishAddressSpace;
        sock.plug = CreateCameraDevicePlug(SocketPtr(&sock), "name=0", registry, /*avdApi=*/35,
                                           [gasGralloc]() { return gasGralloc; });
        const auto r = DecodeReply(sock.SendQuery("connect"));
        ASSERT_TRUE(r.valid);
        EXPECT_TRUE(r.ok);
        sock.plug->OnUnplug();
    }

    // 2. GAS gralloc on API 29 returns a `ko`-replying error plug instead of EOF.
    {
        TestSocket sock;
        auto gasGralloc = std::make_shared<FakeGasGralloc>();
        gasGralloc->type = GrallocType::kGoldfishAddressSpace;
        sock.plug = CreateCameraDevicePlug(SocketPtr(&sock), "name=0", registry, /*avdApi=*/29,
                                           [gasGralloc]() { return gasGralloc; });
        const auto r = DecodeReply(sock.SendQuery("connect"));
        ASSERT_TRUE(r.valid);
        EXPECT_FALSE(r.ok);
        EXPECT_EQ(r.payload, "Unsupported camera protocol");
        sock.plug->OnUnplug();
    }

    // 3. VirtioGpu gralloc selects Minigbm CameraDevice (`configure` -> `ok`).
    {
        TestSocket sock;
        auto minigbmGralloc = std::make_shared<FakeGasGralloc>();
        minigbmGralloc->type = GrallocType::kVirtioGpu;
        sock.plug = CreateCameraDevicePlug(SocketPtr(&sock), "name=0", registry, /*avdApi=*/37,
                                           [minigbmGralloc]() { return minigbmGralloc; });
        const auto r = DecodeReply(sock.SendQuery("configure streams=0:64x48@1"));
        ASSERT_TRUE(r.valid);
        EXPECT_TRUE(r.ok);
        sock.plug->OnUnplug();
    }

    // 4. GrallocType::kNone / nullptr returns a `ko`-replying error plug (never EOF).
    {
        TestSocket sock;
        auto stubGralloc = std::make_shared<FakeGasGralloc>();
        stubGralloc->type = GrallocType::kNone;
        sock.plug = CreateCameraDevicePlug(SocketPtr(&sock), "name=0", registry, /*avdApi=*/36,
                                           [stubGralloc]() { return stubGralloc; });
        const auto r = DecodeReply(sock.SendQuery("connect"));
        ASSERT_TRUE(r.valid);
        EXPECT_FALSE(r.ok);
        EXPECT_EQ(r.payload, "Gralloc is not available");
        sock.plug->OnUnplug();
    }

    // 5. Missing/unknown camera name returns a `ko`-replying error plug.
    {
        TestSocket sock;
        auto gasGralloc = std::make_shared<FakeGasGralloc>();
        sock.plug = CreateCameraDevicePlug(SocketPtr(&sock), "name=99", registry, /*avdApi=*/36,
                                           [gasGralloc]() { return gasGralloc; });
        const auto r = DecodeReply(sock.SendQuery("connect"));
        ASSERT_TRUE(r.valid);
        EXPECT_FALSE(r.ok);
        EXPECT_EQ(r.payload, "Camera not found");
        sock.plug->OnUnplug();
    }
}

}  // namespace
}  // namespace goldfish::devices::camera
