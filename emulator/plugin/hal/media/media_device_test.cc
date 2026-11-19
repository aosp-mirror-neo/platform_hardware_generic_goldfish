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

// Drives IMediaDevice through the "media" pipe wire format (media_wire.h)
// the way the API >= 37 guest's goldfish_media_utils does, with the clips of
// //emulator/plugin/media:testdata, and checks framing, threading, GPU upload
// sequencing and snapshots.

#include "goldfish/devices/media/media_device.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#include "absl/base/internal/endian.h"
#include "absl/base/thread_annotations.h"
#include "absl/strings/str_cat.h"
#include "absl/synchronization/mutex.h"
#include "absl/synchronization/notification.h"
#include "absl/time/clock.h"
#include "absl/time/time.h"

#include "android/base/bazel_info.h"
#include "goldfish/archive/deque_archive.h"
#include "goldfish/async/testing/test_event_loop.h"
#include "goldfish/devices/cable/cable.h"
#include "goldfish/devices/cable/saveload.h"
#include "goldfish/devices/connector_registry_impl.h"
#include "goldfish/devices/media/media_wire.h"
#include "goldfish/devices/test_connector_registry.h"
#include "goldfish/media/GoldfishMediaDefs.h"
#include "goldfish/media/media_codec_core.h"
#include "goldfish/media/media_test_helpers.h"
#include "testing/guest_media_pipe_wire.h"
#include "virtio_gpu_frame_sink.h"

namespace goldfish::devices::media {
namespace {

using ::goldfish::async::testing::TestEventLoop;
using ::goldfish::media::I420FrameSize;
using ::goldfish::media::MediaCodecCore;
using ::goldfish::media::MediaCodecType;
using ::goldfish::media::MediaOperation;
using ::testing::ElementsAre;
using ::testing::SizeIs;

// The guest's copy of the framing (testing/guest_media_pipe_wire.h).
namespace guest_wire = ::goldfish::media::c2::wire;

static_assert(guest_wire::kRequestMagic == wire::kRequestMagic);
static_assert(guest_wire::kResponseMagic == wire::kResponseMagic);
static_assert(guest_wire::kVersion == wire::kVersion);
static_assert(guest_wire::kParamsSize == wire::kParamsSize);
static_assert(guest_wire::kMaxPayloadSize == wire::kMaxPayloadSize);
static_assert(guest_wire::kMaxOutputSize == wire::kMaxOutputSize);
static_assert(guest_wire::kRequestMetadataOffset == wire::kRequestMetadataOffset);
static_assert(guest_wire::kRequestParamsOffset == wire::kRequestParamsOffset);
static_assert(guest_wire::kRequestPayloadLenOffset == wire::kRequestPayloadLenOffset);
static_assert(guest_wire::kRequestPayloadOffset == wire::kRequestPayloadOffset);
static_assert(guest_wire::kRequestFixedTotalLen == wire::kRequestFixedTotalLen);
static_assert(guest_wire::kMaxRequestSize == wire::kMaxRequestSize);
static_assert(guest_wire::kResponseStatusOffset == wire::kResponseStatusOffset);
static_assert(guest_wire::kResponseParamsOffset == wire::kResponseParamsOffset);
static_assert(guest_wire::kResponseOutputLenOffset == wire::kResponseOutputLenOffset);
static_assert(guest_wire::kResponseOutputOffset == wire::kResponseOutputOffset);
static_assert(guest_wire::kResponseFixedTotalLen == wire::kResponseFixedTotalLen);
static_assert(guest_wire::kMaxResponseSize == wire::kMaxResponseSize);
static_assert(guest_wire::kStatusOk == wire::kStatusOk);
static_assert(guest_wire::kStatusQueueFull == wire::kStatusQueueFull);
static_assert(guest_wire::kStatusInvalidRequest == wire::kStatusInvalidRequest);

constexpr uint32_t kWidth = 64;
constexpr uint32_t kHeight = 64;
constexpr int kNumFrames = 4;
constexpr size_t kFrameSize = kWidth * kHeight * 3 / 2;
constexpr uint32_t kVersion200 = 200;
constexpr uint32_t kSlot = 3;
constexpr int32_t kNoColorBuffer = -1;
constexpr uint32_t kResourceId = 7;
constexpr uint32_t kVpxImgFmtI420 = 0x102;
constexpr absl::Duration kTimeout = absl::Seconds(30);

// The guest's own (local) offset of the slot data area; the host must not
// trust it, so the tests use a value that is wrong for the host.
constexpr uint64_t kGuestLocalDataOffset = 0xDEAD0000ULL;

// FNV-1a-64 over the I420 bytes, the same hash media_decoder_test prints.
uint64_t Fnv1a64(const uint8_t* data, size_t size) {
    uint64_t hash = 0xcbf29ce484222325ULL;
    for (size_t i = 0; i < size; ++i) {
        hash ^= data[i];
        hash *= 0x100000001b3ULL;
    }
    return hash;
}

// Checksums printed by //emulator/plugin/media:media_decoder_test for the
// same clips, fed one packet at a time and drained after each packet.
constexpr std::array<uint64_t, 4> kH264Checksums = {0xac6a3d02ffeec16dULL, 0x6a4a563d1934f8b3ULL,
                                                    0xb9562b28ab009d5bULL, 0x5df3b5c74b9d9df1ULL};
constexpr std::array<uint64_t, 4> kVp9Checksums = {0x98e6f523b19faec6ULL, 0xb599379dc1dc4473ULL,
                                                   0x49d20259bb47be66ULL, 0xafd64ef0def3d455ULL};

std::vector<uint8_t> ReadFile(const std::string& name) {
    return goldfish::media::testing::LoadTestDataFile(name);
}

std::vector<std::vector<uint8_t>> SplitAnnexB(const std::vector<uint8_t>& stream) {
    return goldfish::media::testing::SplitAnnexBNalus(stream);
}

std::vector<std::vector<uint8_t>> SplitIvf(const std::vector<uint8_t>& file) {
    return goldfish::media::testing::SplitIvfPackets(file);
}

struct Clip {
    MediaCodecType codec;
    std::vector<std::vector<uint8_t>> packets;
};

Clip LoadClip(const char* name, MediaCodecType codec) {
    const std::vector<uint8_t> file = ReadFile(name);
    const bool ivf = codec == MediaCodecType::VP8Codec || codec == MediaCodecType::VP9Codec ||
                     codec == MediaCodecType::Av1Codec;
    return Clip{codec, ivf ? SplitIvf(file) : SplitAnnexB(file)};
}

uint64_t Metadata(MediaCodecType codec, MediaOperation op, uint32_t slot = kSlot) {
    return (static_cast<uint64_t>(codec) << 56) | (static_cast<uint64_t>(slot) << 8) |
           static_cast<uint64_t>(op);
}

using Params = std::array<uint8_t, wire::kParamsSize>;

template <class T>
void WriteParam(Params& params, size_t offset, T value) {
    std::memcpy(params.data() + offset, &value, sizeof(value));
}

std::string EncodeRequest(uint64_t metadata, const Params& params,
                          const std::vector<uint8_t>& payload = {},
                          uint32_t magic = wire::kRequestMagic, uint32_t version = wire::kVersion) {
    std::string packet(wire::kRequestPayloadOffset + payload.size(), '\0');
    char* p = packet.data();
    absl::little_endian::Store32(p + wire::kRequestMagicOffset, magic);
    absl::little_endian::Store32(p + wire::kRequestVersionOffset, version);
    absl::little_endian::Store32(p + wire::kRequestTotalLenOffset,
                                 wire::kRequestFixedTotalLen + payload.size());
    absl::little_endian::Store64(p + wire::kRequestMetadataOffset, metadata);
    std::memcpy(p + wire::kRequestParamsOffset, params.data(), params.size());
    absl::little_endian::Store32(p + wire::kRequestPayloadLenOffset, payload.size());
    if (!payload.empty()) {
        std::memcpy(p + wire::kRequestPayloadOffset, payload.data(), payload.size());
    }
    return packet;
}

// A host response as media_device.cc builds it, with `output_len` bytes of
// output.
std::string BuildResponseForTest(uint32_t status, uint32_t output_len) {
    std::string packet(wire::kResponseOutputOffset + output_len, '\0');
    char* p = packet.data();
    absl::little_endian::Store32(p + wire::kResponseMagicOffset, wire::kResponseMagic);
    absl::little_endian::Store32(p + wire::kResponseVersionOffset, wire::kVersion);
    absl::little_endian::Store32(p + wire::kResponseTotalLenOffset,
                                 wire::kResponseFixedTotalLen + output_len);
    absl::little_endian::Store32(p + wire::kResponseStatusOffset, status);
    absl::little_endian::Store32(p + wire::kResponseOutputLenOffset, output_len);
    return packet;
}

// The same request produced by the guest's encoder.
std::string GuestEncodeRequest(uint64_t metadata, const Params& params,
                               const std::vector<uint8_t>& payload = {}) {
    std::string packet(guest_wire::RequestSize(payload.size()), '\0');
    const size_t n =
            guest_wire::EncodeRequest(metadata, params.data(), payload.data(), payload.size(),
                                      reinterpret_cast<uint8_t*>(packet.data()), packet.size());
    EXPECT_EQ(n, packet.size());
    return packet;
}

struct Response {
    uint32_t status = 0;
    Params ret{};
    std::vector<uint8_t> output;

    template <class T>
    T Ret(size_t offset) const {
        T value;
        std::memcpy(&value, ret.data() + offset, sizeof(value));
        return value;
    }
};

// Collects what the device sends and splits it into responses. The device
// sends from its decoder thread and from the QEMU loop, so everything is
// guarded; the test never reads TestHalSocket::storage directly.
class ResponseSink {
  public:
    void Append(std::string_view data) ABSL_LOCKS_EXCLUDED(mutex_) {
        absl::MutexLock lock(&mutex_);
        buffer_.append(data);
    }

    std::optional<Response> Next(absl::Duration timeout = kTimeout) ABSL_LOCKS_EXCLUDED(mutex_) {
        absl::MutexLock lock(&mutex_);
        if (!mutex_.AwaitWithTimeout(absl::Condition(this, &ResponseSink::HasResponse), timeout)) {
            return std::nullopt;
        }
        const char* p = buffer_.data();
        const uint32_t total_len = absl::little_endian::Load32(p + wire::kResponseTotalLenOffset);
        Response response;
        if (parse_with_guest_header) {
            // Exactly what goldfish_media_utils.cpp does with the bytes.
            uint32_t guest_total_len = 0;
            EXPECT_TRUE(guest_wire::DecodeResponseHeader(reinterpret_cast<const uint8_t*>(p),
                                                         guest_wire::kResponsePrefixSize,
                                                         &guest_total_len));
            EXPECT_EQ(guest_total_len, total_len);
            const uint8_t* ret_params = nullptr;
            const uint8_t* output = nullptr;
            uint32_t output_len = 0;
            EXPECT_TRUE(guest_wire::ParseResponse(reinterpret_cast<const uint8_t*>(p),
                                                  guest_wire::kResponsePrefixSize + total_len,
                                                  &response.status, &ret_params, &output,
                                                  &output_len));
            std::memcpy(response.ret.data(), ret_params, guest_wire::kParamsSize);
            if (output_len > 0) {
                response.output.assign(output, output + output_len);
            } else {
                EXPECT_EQ(output, nullptr);
            }
        } else {
            EXPECT_EQ(absl::little_endian::Load32(p + wire::kResponseMagicOffset),
                      wire::kResponseMagic);
            EXPECT_EQ(absl::little_endian::Load32(p + wire::kResponseVersionOffset),
                      wire::kVersion);
            response.status = absl::little_endian::Load32(p + wire::kResponseStatusOffset);
            std::memcpy(response.ret.data(), p + wire::kResponseParamsOffset, wire::kParamsSize);
            const uint32_t output_len =
                    absl::little_endian::Load32(p + wire::kResponseOutputLenOffset);
            EXPECT_EQ(total_len, wire::kResponseFixedTotalLen + output_len);
            response.output.assign(p + wire::kResponseOutputOffset,
                                   p + wire::kResponseOutputOffset + output_len);
        }
        buffer_.erase(0, wire::kResponsePrefixSize + total_len);
        return response;
    }

    // Set before any response arrives.
    std::atomic<bool> parse_with_guest_header{false};

    size_t PendingBytes() ABSL_LOCKS_EXCLUDED(mutex_) {
        absl::MutexLock lock(&mutex_);
        return buffer_.size();
    }

  private:
    bool HasResponse() const ABSL_EXCLUSIVE_LOCKS_REQUIRED(mutex_) {
        if (buffer_.size() < wire::kResponsePrefixSize) {
            return false;
        }
        const uint32_t total_len =
                absl::little_endian::Load32(buffer_.data() + wire::kResponseTotalLenOffset);
        return buffer_.size() >= wire::kResponsePrefixSize + total_len;
    }

    absl::Mutex mutex_;
    std::string buffer_ ABSL_GUARDED_BY(mutex_);
};

struct Transfer {
    uint32_t resource_id;
    uint32_t width;
    uint32_t height;
    uint32_t stride;
    std::vector<uint8_t> nv12;
};

// Records the NV12 uploads the device performs on the QEMU loop.
class FakeTransfer : public IImageTransfer {
  public:
    std::shared_ptr<IImageTransfer> Fn(TestEventLoop* qemu_loop) {
        qemu_loop_ = qemu_loop;
        // Not owned: the fixture outlives every device.
        return std::shared_ptr<IImageTransfer>(this, [](IImageTransfer*) {});
    }

    int32_t TransferNv12(uint32_t resource_id, uint32_t width, uint32_t height, uint32_t stride,
                         const void* nv12, uint32_t size) override {
        ExpectQemuThread();
        std::function<void()> hook;
        {
            absl::MutexLock lock(&mutex_);
            hook = on_transfer_nv12_;
        }
        if (hook) {
            hook();
        }
        absl::MutexLock lock(&mutex_);
        const auto* bytes = static_cast<const uint8_t*>(nv12);
        transfers_.push_back(Transfer{resource_id, width, height, stride,
                                      std::vector<uint8_t>(bytes, bytes + size)});
        return result.load();
    }

    int32_t ReadColorBuffer(uint32_t resource_id, uint32_t width, uint32_t height, uint32_t stride,
                            void* out, uint32_t size) override {
        ExpectQemuThread();
        std::function<void()> hook;
        {
            absl::MutexLock lock(&mutex_);
            hook = on_read_color_buffer_;
        }
        if (hook) {
            hook();
        }
        absl::MutexLock lock(&mutex_);
        ++color_buffer_reads_;
        last_read_resource_id_ = resource_id;
        last_read_width_ = width;
        last_read_height_ = height;
        last_read_stride_ = stride;
        last_read_size_ = size;
        const int32_t rc = read_result.load();
        if (rc == 0 && out != nullptr && size > 0) {
            std::memset(out, 0x80, size);
        }
        return rc;
    }

    std::vector<Transfer> Transfers() ABSL_LOCKS_EXCLUDED(mutex_) {
        absl::MutexLock lock(&mutex_);
        return transfers_;
    }
    int ColorBufferReads() ABSL_LOCKS_EXCLUDED(mutex_) {
        absl::MutexLock lock(&mutex_);
        return color_buffer_reads_;
    }
    uint32_t LastReadResourceId() ABSL_LOCKS_EXCLUDED(mutex_) {
        absl::MutexLock lock(&mutex_);
        return last_read_resource_id_;
    }
    uint32_t LastReadSize() ABSL_LOCKS_EXCLUDED(mutex_) {
        absl::MutexLock lock(&mutex_);
        return last_read_size_;
    }

    void SetOnTransferNv12(std::function<void()> hook) ABSL_LOCKS_EXCLUDED(mutex_) {
        absl::MutexLock lock(&mutex_);
        on_transfer_nv12_ = std::move(hook);
    }

    void SetOnReadColorBuffer(std::function<void()> hook) ABSL_LOCKS_EXCLUDED(mutex_) {
        absl::MutexLock lock(&mutex_);
        on_read_color_buffer_ = std::move(hook);
    }

    // Back to a fresh fake (between devices in one test).
    void Reset() ABSL_LOCKS_EXCLUDED(mutex_) {
        absl::MutexLock lock(&mutex_);
        transfers_.clear();
        color_buffer_reads_ = 0;
        last_read_resource_id_ = 0;
        last_read_width_ = 0;
        last_read_height_ = 0;
        last_read_stride_ = 0;
        last_read_size_ = 0;
        on_transfer_nv12_ = nullptr;
        on_read_color_buffer_ = nullptr;
        result = 0;
        read_result = 0;
        allow_inline = false;
    }

    std::atomic<int32_t> result{0};
    std::atomic<int32_t> read_result{0};
    std::atomic<bool> allow_inline{false};

  private:
    void ExpectQemuThread() const {
        // Only the QEMU loop (or the QEMU thread in SaveToSnapshot) may upload.
        EXPECT_TRUE(qemu_loop_->IsOnLoopThread() || allow_inline.load());
    }

    TestEventLoop* qemu_loop_ = nullptr;
    absl::Mutex mutex_;
    std::vector<Transfer> transfers_ ABSL_GUARDED_BY(mutex_);
    int color_buffer_reads_ ABSL_GUARDED_BY(mutex_) = 0;
    uint32_t last_read_resource_id_ ABSL_GUARDED_BY(mutex_) = 0;
    uint32_t last_read_width_ ABSL_GUARDED_BY(mutex_) = 0;
    uint32_t last_read_height_ ABSL_GUARDED_BY(mutex_) = 0;
    uint32_t last_read_stride_ ABSL_GUARDED_BY(mutex_) = 0;
    uint32_t last_read_size_ ABSL_GUARDED_BY(mutex_) = 0;
    std::function<void()> on_transfer_nv12_ ABSL_GUARDED_BY(mutex_);
    std::function<void()> on_read_color_buffer_ ABSL_GUARDED_BY(mutex_);
};

struct DecodedFrame {
    uint32_t width = 0;
    uint32_t height = 0;
    uint64_t pts = 0;
    std::vector<uint8_t> i420;  // Empty when the host uploaded the frame.
};

class MediaDeviceTest : public ::testing::Test {
  protected:
    void TearDown() override {
        registry_.Close();  // No-op when the test already closed it.
        client_loop_->RunAll();
        qemu_loop_->RunAll();
    }

    // Registers and constructs the device; `connect` runs OnConnect().
    void Start(std::shared_ptr<IImageTransfer> transfer, bool connect = true,
               ::goldfish::media::MediaCodecOptions options = {}) {
        IMediaDevice::RegisterDevice(&registry_, client_loop_.get(), qemu_loop_.get(),
                                     std::move(transfer), std::move(options));
        device_ = registry_.ConstructHalDevice<IMediaDevice>();
        socket_ = registry_.HalSocket();
        socket_->storage.clear();
        socket_->on_send = [this](std::string_view data) { responses_.Append(data); };
        if (connect) {
            device_->OnConnect();
        }
    }

    void Receive(std::string_view bytes) { device_->OnReceive(bytes); }

    Response Expect() {
        std::optional<Response> r = responses_.Next();
        EXPECT_TRUE(r.has_value()) << "no response within " << kTimeout;
        return r.value_or(Response{});
    }

    // Lets the decoder thread post its upload task, then runs the QEMU loop.
    void RunQemuLoopUploads() {
        const absl::Time deadline = absl::Now() + kTimeout;
        while (qemu_loop_->TaskCount() == 0 && absl::Now() < deadline) {
            absl::SleepFor(absl::Milliseconds(1));
        }
        ASSERT_GT(qemu_loop_->TaskCount(), 0U) << "no upload task was posted";
        qemu_loop_->RunAll();
    }

    // --- Guest C2 decoder emulation ------------------------------------

    // Frames requests with the guest's encoder and parses responses with the
    // guest's decoder (testing/guest_media_pipe_wire.h) instead of the
    // host's constants.
    void UseGuestFraming() {
        guest_framing_ = true;
        responses_.parse_with_guest_header = true;
    }

    std::string Encode(uint64_t metadata, const Params& params,
                       const std::vector<uint8_t>& payload = {}) const {
        return guest_framing_ ? GuestEncodeRequest(metadata, params, payload)
                              : EncodeRequest(metadata, params, payload);
    }

    bool IsVpx() const {
        return codec_ == MediaCodecType::VP8Codec || codec_ == MediaCodecType::VP9Codec ||
               codec_ == MediaCodecType::Av1Codec;
    }

    void InitContext(MediaCodecType codec, uint32_t version = kVersion200) {
        codec_ = codec;
        Params params{};
        if (IsVpx()) {
            id_ = 0x5a5a1234;
            WriteParam<uint64_t>(params, 0, id_);
            WriteParam<uint32_t>(params, 8, version);
            Receive(Encode(Metadata(codec_, MediaOperation::InitContext, slot_), params));
            ASSERT_EQ(Expect().status, wire::kStatusOk);
        } else {
            WriteParam<uint32_t>(params, 0, version);
            WriteParam<uint32_t>(params, 8, kWidth);
            WriteParam<uint32_t>(params, 16, kHeight);
            WriteParam<uint32_t>(params, 24, kWidth);
            WriteParam<uint32_t>(params, 32, kHeight);
            WriteParam<uint8_t>(params, 40, 0);  // YUV420P
            Receive(Encode(Metadata(codec_, MediaOperation::InitContext, slot_), params));
            const Response r = Expect();
            ASSERT_EQ(r.status, wire::kStatusOk);
            id_ = r.Ret<uint64_t>(0);
            ASSERT_NE(id_, 0U);
        }
    }

    std::string DecodeImageRequest(const std::vector<uint8_t>& packet, uint64_t pts) const {
        Params params{};
        WriteParam<uint64_t>(params, 0, id_);
        WriteParam<uint64_t>(params, 8, kGuestLocalDataOffset);
        WriteParam<uint64_t>(params, 16, packet.size());
        WriteParam<uint64_t>(params, 24, pts);
        return Encode(Metadata(codec_, MediaOperation::DecodeImage, slot_), params, packet);
    }

    void DecodeImage(const std::vector<uint8_t>& packet, uint64_t pts) {
        Receive(DecodeImageRequest(packet, pts));
        const Response r = Expect();
        ASSERT_EQ(r.status, wire::kStatusOk);
        EXPECT_TRUE(r.output.empty());
        if (!IsVpx()) {
            EXPECT_EQ(r.Ret<uint64_t>(0), packet.size());
            EXPECT_EQ(r.Ret<int32_t>(8), 0);
        }
    }

    std::string GetImageRequest(int32_t color_buffer) const {
        Params params{};
        WriteParam<uint64_t>(params, 0, id_);
        if (IsVpx()) {
            WriteParam<uint64_t>(params, 8, kWidth);
            WriteParam<uint64_t>(params, 16, kHeight);
            WriteParam<uint64_t>(params, 24, kWidth);
            WriteParam<uint64_t>(params, 32, kHeight);
            WriteParam<uint64_t>(params, 40, 1);
            WriteParam<int32_t>(params, 48, color_buffer);
            WriteParam<uint64_t>(params, 56, kGuestLocalDataOffset);
        } else {
            WriteParam<uint64_t>(params, 8, kGuestLocalDataOffset);
            WriteParam<int32_t>(params, 16, color_buffer);
        }
        return Encode(Metadata(codec_, MediaOperation::GetImage, slot_), params);
    }

    // Parses a GetImage response; false when the host had no frame.
    bool ParseFrame(const Response& r, DecodedFrame* frame) {
        EXPECT_EQ(r.status, wire::kStatusOk);
        if (IsVpx()) {
            const int32_t err = r.Ret<int32_t>(0);
            if (err != 0) {
                EXPECT_EQ(err, 1);
                EXPECT_TRUE(r.output.empty());
                return false;
            }
            EXPECT_EQ(r.Ret<uint32_t>(8), kVpxImgFmtI420);
            frame->width = r.Ret<uint32_t>(16);
            frame->height = r.Ret<uint32_t>(24);
            frame->pts = r.Ret<uint64_t>(32);
        } else {
            const int32_t err = r.Ret<int32_t>(0);
            if (err < 0) {
                EXPECT_EQ(err, -1);
                EXPECT_TRUE(r.output.empty());
                return false;
            }
            frame->width = r.Ret<uint32_t>(8);
            frame->height = r.Ret<uint32_t>(16);
            frame->pts = r.Ret<uint64_t>(24);
            EXPECT_EQ(static_cast<size_t>(err), I420FrameSize(frame->width, frame->height));
        }
        frame->i420 = r.output;
        return true;
    }

    // GetImage whose response arrives directly (guest CPU rendering or no
    // frame available).
    bool GetImage(int32_t color_buffer, DecodedFrame* frame) {
        Receive(GetImageRequest(color_buffer));
        return ParseFrame(Expect(), frame);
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
        Params params{};
        WriteParam<uint64_t>(params, 0, id_);
        Receive(Encode(Metadata(codec_, MediaOperation::Flush, slot_), params));
        ASSERT_EQ(Expect().status, wire::kStatusOk);
    }

    void DestroyContext() {
        Params params{};
        WriteParam<uint64_t>(params, 0, id_);
        Receive(Encode(Metadata(codec_, MediaOperation::DestroyContext, slot_), params));
        ASSERT_EQ(Expect().status, wire::kStatusOk);
    }

    // Feeds packets [begin, end) one at a time, draining frames after each.
    void Feed(const Clip& clip, size_t begin, size_t end, int32_t color_buffer,
              std::vector<DecodedFrame>* frames) {
        for (size_t i = begin; i < end; ++i) {
            DecodeImage(clip.packets[i], 1000 * (i + 1));
            for (DecodedFrame& f : DrainFrames(color_buffer)) {
                frames->push_back(std::move(f));
            }
        }
    }

    std::vector<DecodedFrame> DecodeClip(const Clip& clip, int32_t color_buffer) {
        InitContext(clip.codec);
        std::vector<DecodedFrame> frames;
        Feed(clip, 0, clip.packets.size(), color_buffer, &frames);
        Flush();
        for (DecodedFrame& f : DrainFrames(color_buffer)) {
            frames.push_back(std::move(f));
        }
        DestroyContext();
        return frames;
    }

    static void ExpectChecksums(const std::vector<DecodedFrame>& frames,
                                const std::array<uint64_t, 4>& expected) {
        ASSERT_THAT(frames, SizeIs(kNumFrames));
        for (int i = 0; i < kNumFrames; ++i) {
            EXPECT_EQ(frames[i].width, kWidth);
            EXPECT_EQ(frames[i].height, kHeight);
            ASSERT_EQ(frames[i].i420.size(), kFrameSize) << "frame " << i;
            EXPECT_EQ(Fnv1a64(frames[i].i420.data(), frames[i].i420.size()), expected[i])
                    << "frame " << i;
        }
    }

    std::unique_ptr<TestEventLoop> client_loop_ = TestEventLoop::Create("client");
    std::unique_ptr<TestEventLoop> qemu_loop_ = TestEventLoop::Create("qemu");
    TestConnectorRegistry registry_;
    TestHalSocket* socket_ = nullptr;
    IMediaDevice* device_ = nullptr;
    ResponseSink responses_;
    FakeTransfer transfer_;

    MediaCodecType codec_ = MediaCodecType::H264Codec;
    uint32_t slot_ = kSlot;
    uint64_t id_ = 0;
    bool guest_framing_ = false;
};

// --- Framing ------------------------------------------------------------

TEST_F(MediaDeviceTest, RequestSplitAcrossChunksIsReassembled) {
    Start(nullptr);
    const Clip clip = LoadClip("test_64x64_4f.h264", MediaCodecType::H264Codec);
    ASSERT_NO_FATAL_FAILURE(InitContext(clip.codec));

    const std::string request = DecodeImageRequest(clip.packets[0], 1000);
    // Header split mid-field, params split, payload split.
    const size_t cuts[] = {1, 7, 13, 100, wire::kRequestPayloadOffset + 3, request.size()};
    size_t start = 0;
    for (const size_t cut : cuts) {
        EXPECT_EQ(responses_.PendingBytes(), 0U);
        Receive(std::string_view(request).substr(start, cut - start));
        start = cut;
    }
    const Response r = Expect();
    EXPECT_EQ(r.status, wire::kStatusOk);
    EXPECT_EQ(r.Ret<uint64_t>(0), clip.packets[0].size());
}

TEST_F(MediaDeviceTest, CoalescedRequestsAreAnsweredInOrder) {
    Start(nullptr);
    const Clip clip = LoadClip("test_64x64_4f.h264", MediaCodecType::H264Codec);
    ASSERT_NO_FATAL_FAILURE(InitContext(clip.codec));

    Receive(absl::StrCat(DecodeImageRequest(clip.packets[0], 1000),
                         DecodeImageRequest(clip.packets[1], 2000)));
    EXPECT_EQ(Expect().Ret<uint64_t>(0), clip.packets[0].size());
    EXPECT_EQ(Expect().Ret<uint64_t>(0), clip.packets[1].size());
}

TEST_F(MediaDeviceTest, BadMagicClosesTheSocket) {
    Start(nullptr);
    Receive(EncodeRequest(Metadata(MediaCodecType::H264Codec, MediaOperation::Flush), Params{}, {},
                          /*magic=*/0x12345678));
    EXPECT_TRUE(socket_->closed);
    EXPECT_FALSE(responses_.Next(absl::Milliseconds(100)).has_value());
}

TEST_F(MediaDeviceTest, BadVersionClosesTheSocket) {
    Start(nullptr);
    Receive(EncodeRequest(Metadata(MediaCodecType::H264Codec, MediaOperation::Flush), Params{}, {},
                          wire::kRequestMagic, /*version=*/2));
    EXPECT_TRUE(socket_->closed);
}

TEST_F(MediaDeviceTest, OversizedPayloadLengthClosesTheSocket) {
    Start(nullptr);
    std::string request =
            EncodeRequest(Metadata(MediaCodecType::H264Codec, MediaOperation::Flush), Params{});
    absl::little_endian::Store32(request.data() + wire::kRequestTotalLenOffset,
                                 wire::kRequestFixedTotalLen + wire::kMaxPayloadSize + 1);
    Receive(request);
    EXPECT_TRUE(socket_->closed);
}

TEST_F(MediaDeviceTest, InconsistentLengthsCloseTheSocket) {
    Start(nullptr);
    std::string request =
            EncodeRequest(Metadata(MediaCodecType::H264Codec, MediaOperation::Flush), Params{});
    // total_len promises 16 payload bytes but payload_len says 0.
    absl::little_endian::Store32(request.data() + wire::kRequestTotalLenOffset,
                                 wire::kRequestFixedTotalLen + 16);
    request.append(16, 'x');
    Receive(request);
    EXPECT_TRUE(socket_->closed);
}

TEST_F(MediaDeviceTest, DecodeSizeLargerThanPayloadIsRejected) {
    Start(nullptr);
    const Clip clip = LoadClip("test_64x64_4f.h264", MediaCodecType::H264Codec);
    ASSERT_NO_FATAL_FAILURE(InitContext(clip.codec));
    Params params{};
    WriteParam<uint64_t>(params, 0, id_);
    WriteParam<uint64_t>(params, 8, kGuestLocalDataOffset);
    WriteParam<uint64_t>(params, 16, clip.packets[0].size() + 1);
    Receive(EncodeRequest(Metadata(codec_, MediaOperation::DecodeImage, slot_), params,
                          clip.packets[0]));
    const Response r = Expect();
    EXPECT_EQ(r.status, wire::kStatusInvalidRequest);
    EXPECT_TRUE(r.output.empty());
    EXPECT_FALSE(socket_->closed);
}

TEST_F(MediaDeviceTest, InvalidSlotIsRejected) {
    Start(nullptr);
    Receive(EncodeRequest(Metadata(MediaCodecType::H264Codec, MediaOperation::Flush, /*slot=*/32),
                          Params{}));
    EXPECT_EQ(Expect().status, wire::kStatusInvalidRequest);
}

// The device rewrites the guest's offsets, so the only guest-controlled
// quantity that reaches the decoder is the DecodeImage size, bounded by the
// payload (at most kMaxPayloadSize, 32 MiB). The bitstream lives in the
// input area past the slots, so even the largest payload addressed from the
// last slot must be accepted (garbage decodes to nothing) and the output
// area must remain usable for that slot's GetImage.
TEST_F(MediaDeviceTest, LastSlotWithLargestPayloadStaysInBounds) {
    Start(nullptr);
    slot_ = MediaCodecCore::kNumSlots - 1;
    const Clip clip = LoadClip("test_64x64_4f.h264", MediaCodecType::H264Codec);
    ASSERT_NO_FATAL_FAILURE(InitContext(clip.codec));

    std::vector<uint8_t> garbage(wire::kMaxPayloadSize, 0xA5);
    Receive(DecodeImageRequest(garbage, /*pts=*/1));
    const Response r = Expect();
    EXPECT_EQ(r.status, wire::kStatusOk);
    EXPECT_EQ(r.Ret<uint64_t>(0), garbage.size());  // consumed, not rejected
    EXPECT_EQ(r.Ret<int32_t>(8), 0);
    DecodedFrame frame;
    EXPECT_FALSE(GetImage(kNoColorBuffer, &frame));
    DestroyContext();

    // Frames of the last slot land in the output area beyond its 1 MiB.
    ExpectChecksums(DecodeClip(clip, kNoColorBuffer), kH264Checksums);
}

// A payload above the former 1 MiB slot limit (a 4K I-frame is a few MiB)
// is consumed like any other packet.
TEST_F(MediaDeviceTest, PayloadLargerThanOneMiBIsAccepted) {
    Start(nullptr);
    const Clip clip = LoadClip("test_64x64_4f.h264", MediaCodecType::H264Codec);
    ASSERT_NO_FATAL_FAILURE(InitContext(clip.codec));
    std::vector<uint8_t> garbage(2U << 20, 0x5A);
    Receive(DecodeImageRequest(garbage, /*pts=*/1));
    const Response r = Expect();
    EXPECT_EQ(r.status, wire::kStatusOk);
    EXPECT_EQ(r.Ret<uint64_t>(0), garbage.size());
    EXPECT_EQ(r.Ret<int32_t>(8), 0);
    EXPECT_TRUE(r.output.empty());
    DecodedFrame frame;
    EXPECT_FALSE(GetImage(kNoColorBuffer, &frame));
    // The decoder still works afterwards.
    ExpectChecksums(DecodeClip(clip, kNoColorBuffer), kH264Checksums);
}

// Queued payload bytes are bounded too (kMaxQueuedBytes = 64 MiB), so a
// guest bursting maximum-size requests cannot exhaust host memory. A
// single request is always accepted.
TEST_F(MediaDeviceTest, QueuedPayloadBytesAreBounded) {
    Start(nullptr, /*connect=*/false);
    const Clip clip = LoadClip("test_64x64_4f.h264", MediaCodecType::H264Codec);
    Params params{};
    WriteParam<uint32_t>(params, 0, kVersion200);
    WriteParam<uint32_t>(params, 8, kWidth);
    WriteParam<uint32_t>(params, 16, kHeight);
    WriteParam<uint32_t>(params, 24, kWidth);
    WriteParam<uint32_t>(params, 32, kHeight);
    Receive(Encode(Metadata(clip.codec, MediaOperation::InitContext, slot_), params));

    const std::vector<uint8_t> garbage(wire::kMaxPayloadSize, 0xA5);
    constexpr int kFit = 2;  // 2 x 32 MiB = kMaxQueuedBytes.
    for (int i = 0; i < kFit; ++i) {
        Receive(DecodeImageRequest(garbage, 1000 * static_cast<uint64_t>(i + 1)));
    }
    EXPECT_FALSE(responses_.Next(absl::Milliseconds(100)).has_value());
    // Rejected at admission, but its kStatusQueueFull response must not
    // overtake the 3 earlier queued requests on the FIFO byte stream.
    Receive(DecodeImageRequest(garbage, 9999));
    EXPECT_FALSE(responses_.Next(absl::Milliseconds(100)).has_value());

    device_->OnConnect();
    const Response init = Expect();
    EXPECT_EQ(init.status, wire::kStatusOk);
    // The decodes were framed before InitContext was answered, so they name
    // an unknown decoder and are no-ops; only their delivery matters here.
    for (int i = 0; i < kFit; ++i) {
        EXPECT_EQ(Expect().status, wire::kStatusOk);
    }
    EXPECT_EQ(Expect().status, wire::kStatusQueueFull);
    EXPECT_FALSE(responses_.Next(absl::Milliseconds(100)).has_value());
}

// --- Guest framing compatibility ----------------------------------------------
//
// The requests come from the guest's own encoder and the responses go through
// the guest's own parser (testing/guest_media_pipe_wire.h, a verbatim copy of
// codecs/c2/decoders/base/include/goldfish_media_pipe_wire.h).

TEST_F(MediaDeviceTest, GuestFramingDecodesH264InFirstSlot) {
    UseGuestFraming();
    Start(nullptr);
    slot_ = 0;
    const Clip clip = LoadClip("test_64x64_4f.h264", MediaCodecType::H264Codec);
    ExpectChecksums(DecodeClip(clip, kNoColorBuffer), kH264Checksums);
}

TEST_F(MediaDeviceTest, GuestFramingDecodesH264InLastSlot) {
    UseGuestFraming();
    Start(nullptr);
    slot_ = MediaCodecCore::kNumSlots - 1;
    const Clip clip = LoadClip("test_64x64_4f.h264", MediaCodecType::H264Codec);
    ExpectChecksums(DecodeClip(clip, kNoColorBuffer), kH264Checksums);
}

TEST_F(MediaDeviceTest, GuestFramingDecodesVp9) {
    UseGuestFraming();
    Start(nullptr);
    const Clip clip = LoadClip("test_64x64_4f.vp9.ivf", MediaCodecType::VP9Codec);
    ExpectChecksums(DecodeClip(clip, kNoColorBuffer), kVp9Checksums);
}

// ~2 MiB of garbage, above the old 1 MiB cap: consumed, no frame, and the
// guest parser accepts the status-only responses.
TEST_F(MediaDeviceTest, GuestFramingCarriesLargePayload) {
    UseGuestFraming();
    Start(nullptr);
    const Clip clip = LoadClip("test_64x64_4f.h264", MediaCodecType::H264Codec);
    ASSERT_NO_FATAL_FAILURE(InitContext(clip.codec));
    std::vector<uint8_t> garbage((2U << 20) + 123, 0xC3);
    Receive(DecodeImageRequest(garbage, /*pts=*/1));
    const Response r = Expect();
    EXPECT_EQ(r.status, wire::kStatusOk);
    EXPECT_EQ(r.Ret<uint64_t>(0), garbage.size());
    EXPECT_TRUE(r.output.empty());
    DecodedFrame frame;
    EXPECT_FALSE(GetImage(kNoColorBuffer, &frame));
    DestroyContext();
}

TEST_F(MediaDeviceTest, GuestFramingSeesRejectedStatuses) {
    UseGuestFraming();
    Start(nullptr);
    Receive(Encode(Metadata(MediaCodecType::H264Codec, MediaOperation::Flush, /*slot=*/32),
                   Params{}));
    EXPECT_EQ(Expect().status, wire::kStatusInvalidRequest);
}

TEST(GuestMediaPipeWireTest, EncoderRejectsBadArguments) {
    Params params{};
    std::vector<uint8_t> out(guest_wire::RequestSize(0));
    EXPECT_EQ(guest_wire::EncodeRequest(1, params.data(), nullptr, 0, out.data(), out.size()),
              out.size());
    // Too small a buffer, a payload without bytes, an oversized payload.
    EXPECT_EQ(guest_wire::EncodeRequest(1, params.data(), nullptr, 0, out.data(), out.size() - 1),
              0U);
    EXPECT_EQ(guest_wire::EncodeRequest(1, params.data(), nullptr, 4, out.data(), out.size()), 0U);
    const uint8_t byte = 0;
    EXPECT_EQ(guest_wire::EncodeRequest(1, params.data(), &byte, guest_wire::kMaxPayloadSize + 1,
                                        out.data(), out.size()),
              0U);
}

TEST(GuestMediaPipeWireTest, ParserRejectsCorruptResponses) {
    const std::string ok = BuildResponseForTest(wire::kStatusOk, 3);
    const auto* p = reinterpret_cast<const uint8_t*>(ok.data());
    uint32_t status = 1;
    const uint8_t* ret = nullptr;
    const uint8_t* output = nullptr;
    uint32_t output_len = 0;
    ASSERT_TRUE(guest_wire::ParseResponse(p, ok.size(), &status, &ret, &output, &output_len));
    EXPECT_EQ(status, wire::kStatusOk);
    EXPECT_EQ(ret, p + wire::kResponseParamsOffset);
    EXPECT_EQ(output, p + wire::kResponseOutputOffset);
    EXPECT_EQ(output_len, 3U);

    // Truncated, wrong magic, wrong version, output_len disagreeing with
    // total_len, total_len above the output cap.
    EXPECT_FALSE(guest_wire::ParseResponse(p, ok.size() - 1, &status, &ret, &output, &output_len));
    std::string bad = ok;
    bad[0] = 'X';
    EXPECT_FALSE(guest_wire::ParseResponse(reinterpret_cast<const uint8_t*>(bad.data()), bad.size(),
                                           &status, &ret, &output, &output_len));
    bad = ok;
    absl::little_endian::Store32(bad.data() + wire::kResponseVersionOffset, 2);
    EXPECT_FALSE(guest_wire::ParseResponse(reinterpret_cast<const uint8_t*>(bad.data()), bad.size(),
                                           &status, &ret, &output, &output_len));
    bad = ok;
    absl::little_endian::Store32(bad.data() + wire::kResponseOutputLenOffset, 2);
    EXPECT_FALSE(guest_wire::ParseResponse(reinterpret_cast<const uint8_t*>(bad.data()), bad.size(),
                                           &status, &ret, &output, &output_len));
    bad = ok;
    absl::little_endian::Store32(bad.data() + wire::kResponseTotalLenOffset,
                                 wire::kResponseFixedTotalLen + wire::kMaxOutputSize + 1);
    uint32_t total_len = 0;
    EXPECT_FALSE(guest_wire::DecodeResponseHeader(reinterpret_cast<const uint8_t*>(bad.data()),
                                                  wire::kResponsePrefixSize, &total_len));
}

// --- Decoding -------------------------------------------------------------

TEST_F(MediaDeviceTest, DecodesH264ToGuestMemory) {
    Start(nullptr);
    const Clip clip = LoadClip("test_64x64_4f.h264", MediaCodecType::H264Codec);
    ExpectChecksums(DecodeClip(clip, kNoColorBuffer), kH264Checksums);
}

TEST_F(MediaDeviceTest, DecodesVp9ToGuestMemory) {
    Start(nullptr);
    const Clip clip = LoadClip("test_64x64_4f.vp9.ivf", MediaCodecType::VP9Codec);
    ExpectChecksums(DecodeClip(clip, kNoColorBuffer), kVp9Checksums);
}

TEST_F(MediaDeviceTest, DecodesHevcVp8AndAv1) {
    Start(nullptr);
    for (const auto& [name, codec] :
         {std::pair{"test_64x64_4f.h265", MediaCodecType::HevcCodec},
          std::pair{"test_64x64_4f.vp8.ivf", MediaCodecType::VP8Codec},
          std::pair{"test_64x64_4f.av1.ivf", MediaCodecType::Av1Codec}}) {
        SCOPED_TRACE(name);
        const std::vector<DecodedFrame> frames = DecodeClip(LoadClip(name, codec), kNoColorBuffer);
        ASSERT_THAT(frames, SizeIs(kNumFrames));
        for (const DecodedFrame& f : frames) {
            EXPECT_EQ(f.i420.size(), kFrameSize);
        }
    }
}

// Without a GPU (-gpu off) a hostColorBufferId >= 0 cannot be served: the
// host answers "no frame" (the guest would not read a copy in this mode)
// and nothing is posted to the QEMU loop; guest CPU rendering still works.
TEST_F(MediaDeviceTest, NullTransferReportsNoFramesForGpuRendering) {
    Start(nullptr);
    const Clip clip = LoadClip("test_64x64_4f.h264", MediaCodecType::H264Codec);
    EXPECT_THAT(DecodeClip(clip, kResourceId), SizeIs(0));
    EXPECT_EQ(qemu_loop_->TaskCount(), 0U);
    ExpectChecksums(DecodeClip(clip, kNoColorBuffer), kH264Checksums);
}

// A GetImage for a decoder id the core does not know is ignored by the core;
// the device still answers "no frame" (VPX err 1, H.264 Err::NoDecodedFrame)
// rather than a zeroed return block that reads as a 0x0 frame.
TEST_F(MediaDeviceTest, GetImageForUnknownDecoderReportsNoFrame) {
    Start(nullptr);
    codec_ = MediaCodecType::VP9Codec;
    id_ = 0x1234;  // never InitContext'ed
    Receive(GetImageRequest(kNoColorBuffer));
    Response r = Expect();
    EXPECT_EQ(r.status, wire::kStatusOk);
    EXPECT_EQ(r.Ret<int32_t>(0), 1);
    EXPECT_TRUE(r.output.empty());

    codec_ = MediaCodecType::H264Codec;
    Receive(GetImageRequest(kNoColorBuffer));
    r = Expect();
    EXPECT_EQ(r.status, wire::kStatusOk);
    EXPECT_EQ(r.Ret<int32_t>(0), -1);
    EXPECT_TRUE(r.output.empty());
}

// Odd dimensions: the guest copy is the floor-chroma I420 layout, the
// virtio-gpu upload is the NV12 layout gfxstream expects for a 65x33
// resource (UV stride 65, 16 rows).
TEST_F(MediaDeviceTest, OddDimensionFramesUseFloorChromaAndNv12Padding) {
    Start(transfer_.Fn(qemu_loop_.get()));
    const Clip clip = LoadClip("test_65x33_4f.vp9.ivf", MediaCodecType::VP9Codec);
    const std::vector<DecodedFrame> reference = DecodeClip(clip, kNoColorBuffer);
    ASSERT_THAT(reference, SizeIs(kNumFrames));
    for (const DecodedFrame& f : reference) {
        EXPECT_EQ(f.width, 65U);
        EXPECT_EQ(f.height, 33U);
        EXPECT_EQ(f.i420.size(), I420FrameSize(65, 33));
    }

    ASSERT_NO_FATAL_FAILURE(InitContext(clip.codec));
    int frames = 0;
    for (size_t i = 0; i < clip.packets.size(); ++i) {
        ASSERT_NO_FATAL_FAILURE(DecodeImage(clip.packets[i], 1000 * (i + 1)));
        for (;;) {
            Receive(GetImageRequest(kResourceId));
            std::optional<Response> r = responses_.Next(absl::Milliseconds(200));
            if (!r.has_value()) {
                RunQemuLoopUploads();
                r = responses_.Next();
                ASSERT_TRUE(r.has_value());
            }
            DecodedFrame frame;
            if (!ParseFrame(*r, &frame)) {
                break;
            }
            EXPECT_TRUE(frame.i420.empty());
            ++frames;
        }
    }
    DestroyContext();
    EXPECT_EQ(frames, kNumFrames);
    const std::vector<Transfer> transfers = transfer_.Transfers();
    ASSERT_THAT(transfers, SizeIs(kNumFrames));
    for (int i = 0; i < kNumFrames; ++i) {
        SCOPED_TRACE(i);
        EXPECT_EQ(transfers[i].width, 65U);
        EXPECT_EQ(transfers[i].height, 33U);
        EXPECT_EQ(transfers[i].stride, 65U);
        ASSERT_EQ(transfers[i].nv12.size(), Nv12FrameSize(65, 33));
        std::vector<uint8_t> expected;
        ConvertI420ToNv12(reference[i].i420.data(), 65, 33, &expected);
        EXPECT_EQ(transfers[i].nv12, expected);
    }
}

// A transfer function that fails still answers the guest (the frame is lost).
TEST_F(MediaDeviceTest, FailingTransferStillAnswers) {
    Start(transfer_.Fn(qemu_loop_.get()));
    transfer_.result = -5;
    const Clip clip = LoadClip("test_64x64_4f.h264", MediaCodecType::H264Codec);
    ASSERT_NO_FATAL_FAILURE(InitContext(clip.codec));
    for (size_t i = 0; i < clip.packets.size(); ++i) {
        ASSERT_NO_FATAL_FAILURE(DecodeImage(clip.packets[i], 1000 * (i + 1)));
    }
    Flush();
    Receive(GetImageRequest(kResourceId));
    RunQemuLoopUploads();
    DecodedFrame frame;
    EXPECT_TRUE(ParseFrame(Expect(), &frame));
    EXPECT_TRUE(frame.i420.empty());
    EXPECT_THAT(transfer_.Transfers(), SizeIs(1));
}

// --- GPU upload -------------------------------------------------------------

TEST_F(MediaDeviceTest, UploadsNv12ToResourceFromQemuLoop) {
    Start(transfer_.Fn(qemu_loop_.get()));
    const Clip clip = LoadClip("test_64x64_4f.h264", MediaCodecType::H264Codec);
    // Reference I420 frames from a CPU-rendered pass on a second connection
    // are not available here; decode once to guest memory first.
    const std::vector<DecodedFrame> reference = DecodeClip(clip, kNoColorBuffer);
    ExpectChecksums(reference, kH264Checksums);

    ASSERT_NO_FATAL_FAILURE(InitContext(clip.codec));
    std::vector<DecodedFrame> frames;
    for (size_t i = 0; i < clip.packets.size() + 1; ++i) {
        if (i < clip.packets.size()) {
            ASSERT_NO_FATAL_FAILURE(DecodeImage(clip.packets[i], 1000 * (i + 1)));
        } else {
            Flush();
        }
        for (;;) {
            Receive(GetImageRequest(kResourceId));
            // The response must not arrive before the QEMU loop ran the upload,
            // unless there was no frame (answered directly).
            std::optional<Response> r = responses_.Next(absl::Milliseconds(200));
            const bool answered_early = r.has_value();
            if (!answered_early) {
                RunQemuLoopUploads();
                r = responses_.Next();
                ASSERT_TRUE(r.has_value());
            }
            DecodedFrame frame;
            if (!ParseFrame(*r, &frame)) {
                break;
            }
            EXPECT_FALSE(answered_early) << "response sent before the upload ran";
            EXPECT_TRUE(frame.i420.empty()) << "frame must not travel over the pipe";
            frames.push_back(std::move(frame));
        }
    }
    DestroyContext();

    ASSERT_THAT(frames, SizeIs(kNumFrames));
    const std::vector<Transfer> transfers = transfer_.Transfers();
    ASSERT_THAT(transfers, SizeIs(kNumFrames));
    for (int i = 0; i < kNumFrames; ++i) {
        SCOPED_TRACE(i);
        EXPECT_EQ(transfers[i].resource_id, kResourceId);
        EXPECT_EQ(transfers[i].width, kWidth);
        EXPECT_EQ(transfers[i].height, kHeight);
        EXPECT_EQ(transfers[i].stride, kWidth);
        ASSERT_EQ(transfers[i].nv12.size(), 6144U);
        std::vector<uint8_t> expected;
        ConvertI420ToNv12(reference[i].i420.data(), kWidth, kHeight, &expected);
        EXPECT_EQ(transfers[i].nv12, expected);
        EXPECT_EQ(frames[i].pts, reference[i].pts);
    }
}

TEST(ConvertI420ToNv12Test, InterleavesChroma) {
    // 4x2: Y = 8 bytes, U = 2, V = 2.
    const std::vector<uint8_t> i420 = {1, 2, 3, 4, 5, 6, 7, 8, 10, 11, 20, 21};
    std::vector<uint8_t> nv12;
    ConvertI420ToNv12(i420.data(), 4, 2, &nv12);
    EXPECT_THAT(nv12, ElementsAre(1, 2, 3, 4, 5, 6, 7, 8, 10, 20, 11, 21));
    EXPECT_EQ(Nv12FrameSize(4, 2), 12U);
}

// Odd dimensions: the I420 input has floor-sized chroma planes (3x3: U and V
// of 1x1), the NV12 output has width-stride UV rows for height / 2 rows, with
// a padding byte at the end of each odd row.
TEST(ConvertI420ToNv12Test, OddDimensions) {
    EXPECT_EQ(I420FrameSize(3, 3), 9U + 2U);
    EXPECT_EQ(Nv12FrameSize(3, 3), 9U + 3U);
    const std::vector<uint8_t> i420 = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 20};
    std::vector<uint8_t> nv12;
    ConvertI420ToNv12(i420.data(), 3, 3, &nv12);
    EXPECT_THAT(nv12, ElementsAre(1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 20, 0x80));

    // 5x4: Y = 20, U = V = 2x2; NV12 UV = 2 rows of 5 bytes.
    EXPECT_EQ(I420FrameSize(5, 4), 20U + 8U);
    EXPECT_EQ(Nv12FrameSize(5, 4), 20U + 10U);
    std::vector<uint8_t> i420b(20, 0);
    i420b.insert(i420b.end(), {10, 11, 12, 13, 20, 21, 22, 23});
    ConvertI420ToNv12(i420b.data(), 5, 4, &nv12);
    ASSERT_EQ(nv12.size(), 30U);
    EXPECT_THAT(std::vector<uint8_t>(nv12.begin() + 20, nv12.end()),
                ElementsAre(10, 20, 11, 21, 0x80, 12, 22, 13, 23, 0x80));

    // The sink accepts an I420 frame of the floor size, not the 3/2 size.
    FakeTransfer transfer;
    VirtioGpuFrameSink sink(&transfer);
    EXPECT_FALSE(sink.UploadI420(1, 3, 3, i420.data(), 10, {}).ok());
    ASSERT_TRUE(sink.UploadI420(1, 3, 3, i420.data(), 11, {}).ok());
    EXPECT_EQ(sink.TakePendingFrame()->nv12.size(), 12U);
}

TEST(VirtioGpuFrameSinkTest, DisabledSinkDeclines) {
    VirtioGpuFrameSink sink(nullptr);
    const std::vector<uint8_t> i420(kFrameSize, 7);
    EXPECT_FALSE(sink.UploadI420(1, kWidth, kHeight, i420.data(), i420.size(), {}).ok());
    EXPECT_FALSE(sink.TakePendingFrame().has_value());
}

TEST(VirtioGpuFrameSinkTest, EnabledSinkParksOneFrame) {
    FakeTransfer transfer;
    VirtioGpuFrameSink sink(&transfer);
    const std::vector<uint8_t> i420(kFrameSize, 7);
    ASSERT_TRUE(sink.UploadI420(9, kWidth, kHeight, i420.data(), i420.size(), {}).ok());
    std::optional<PendingNv12Frame> pending = sink.TakePendingFrame();
    ASSERT_TRUE(pending.has_value());
    const auto& frame = *pending;
    EXPECT_EQ(frame.resource_id, 9U);
    EXPECT_EQ(frame.nv12.size(), kFrameSize);
    EXPECT_FALSE(sink.TakePendingFrame().has_value());
    EXPECT_FALSE(sink.UploadI420(9, kWidth, kHeight, i420.data(), 10, {}).ok());
}

// --- Queueing and shutdown ----------------------------------------------------

// Requests that arrive before OnConnect() wait for the decoder thread; once
// the queue is full the device rejects overflow without blocking the client
// loop and delivers kStatusQueueFull in strict FIFO order after the 64 earlier
// admitted requests.
TEST_F(MediaDeviceTest, QueueFullIsReportedWithoutBlocking) {
    Start(nullptr, /*connect=*/false);
    Params params{};
    WriteParam<uint64_t>(params, 0, 0x1234);  // Unknown decoder id: Flush is a no-op.
    const std::string flush =
            EncodeRequest(Metadata(MediaCodecType::H264Codec, MediaOperation::Flush), params);
    constexpr int kQueueDepth = 64;
    for (int i = 0; i < kQueueDepth; ++i) {
        Receive(flush);
    }
    EXPECT_FALSE(responses_.Next(absl::Milliseconds(100)).has_value());
    Receive(flush);
    Receive(flush);
    EXPECT_FALSE(responses_.Next(absl::Milliseconds(100)).has_value());

    device_->OnConnect();
    for (int i = 0; i < kQueueDepth; ++i) {
        EXPECT_EQ(Expect().status, wire::kStatusOk);
    }
    EXPECT_EQ(Expect().status, wire::kStatusQueueFull);
    EXPECT_EQ(Expect().status, wire::kStatusQueueFull);
    EXPECT_FALSE(responses_.Next(absl::Milliseconds(100)).has_value());
}

TEST_F(MediaDeviceTest, CloseWithQueuedRequestsJoinsThread) {
    Start(nullptr);
    const Clip clip = LoadClip("test_64x64_4f.h264", MediaCodecType::H264Codec);
    ASSERT_NO_FATAL_FAILURE(InitContext(clip.codec));
    std::string burst;
    for (size_t i = 0; i < clip.packets.size(); ++i) {
        absl::StrAppend(&burst, DecodeImageRequest(clip.packets[i], 1000 * (i + 1)));
    }
    Receive(burst);
    // OnClose() joins the decoder thread; run it off the test thread so a
    // deadlock fails the test instead of hanging it.
    absl::Notification closed;
    std::thread closer([&] {
        registry_.Close();
        closed.Notify();
    });
    EXPECT_TRUE(closed.WaitForNotificationWithTimeout(kTimeout)) << "OnClose() deadlocked";
    closer.join();
    // Whatever was answered before the close is well formed; nothing hangs.
    while (responses_.Next(absl::Milliseconds(50)).has_value()) {
    }
}

TEST_F(MediaDeviceTest, CloseWithPendingUploadDropsIt) {
    Start(transfer_.Fn(qemu_loop_.get()));
    const Clip clip = LoadClip("test_64x64_4f.h264", MediaCodecType::H264Codec);
    ASSERT_NO_FATAL_FAILURE(InitContext(clip.codec));
    for (size_t i = 0; i < clip.packets.size(); ++i) {
        ASSERT_NO_FATAL_FAILURE(DecodeImage(clip.packets[i], 1000 * (i + 1)));
    }
    Flush();
    Receive(GetImageRequest(kResourceId));
    const absl::Time deadline = absl::Now() + kTimeout;
    while (qemu_loop_->TaskCount() == 0 && absl::Now() < deadline) {
        absl::SleepFor(absl::Milliseconds(1));
    }
    registry_.Close();
    qemu_loop_->RunAll();
    EXPECT_THAT(transfer_.Transfers(), SizeIs(0));
    EXPECT_FALSE(responses_.Next(absl::Milliseconds(100)).has_value());
}

// --- Snapshots ----------------------------------------------------------------

class MediaDeviceSnapshotTest : public MediaDeviceTest {
  protected:
    void ConstructRestoredDevice(std::shared_ptr<IImageTransfer> transfer,
                                 ::goldfish::media::MediaCodecOptions options = {}) {
        IMediaDevice::RegisterDevice(&restored_registry_, client_loop_.get(), qemu_loop_.get(),
                                     std::move(transfer), std::move(options));
        restored_ = restored_registry_.ConstructHalDevice<IMediaDevice>();
        restored_registry_.HalSocket()->on_send = [this](std::string_view data) {
            responses_.Append(data);
        };
    }

    bool Restore(archive::IReader& reader) {
        bool loaded = false;
        (void)client_loop_->Post([&, this] {
            loaded = restored_->LoadFromSnapshot(reader);
            if (loaded) {
                restored_->OnRestore();
            }
        });
        client_loop_->RunAll();
        return loaded;
    }

    void TearDown() override {
        restored_registry_.Close();
        MediaDeviceTest::TearDown();
    }

    TestConnectorRegistry restored_registry_;
    IMediaDevice* restored_ = nullptr;
};

TEST_F(MediaDeviceSnapshotTest, SupportsSnapshot) {
    Start(nullptr);
    EXPECT_TRUE(device_->SupportsSnapshot());
}

TEST_F(MediaDeviceSnapshotTest, RoundTripContinuesTheStream) {
    Start(nullptr);
    const Clip clip = LoadClip("test_64x64_4f.h264", MediaCodecType::H264Codec);
    ASSERT_NO_FATAL_FAILURE(InitContext(clip.codec));
    std::vector<DecodedFrame> frames;
    const size_t half = clip.packets.size() / 2;
    Feed(clip, 0, half, kNoColorBuffer, &frames);

    archive::DequeArchive archive;
    ASSERT_TRUE(device_->SaveToSnapshot(archive));

    ConstructRestoredDevice(nullptr);
    ASSERT_TRUE(Restore(archive));
    EXPECT_TRUE(archive.Empty()) << "LoadFromSnapshot must consume exactly what was saved";

    // The guest keeps talking on the restored connection.
    registry_.Close();
    device_ = restored_;
    restored_ = nullptr;
    Feed(clip, half, clip.packets.size(), kNoColorBuffer, &frames);
    Flush();
    for (DecodedFrame& f : DrainFrames(kNoColorBuffer)) {
        frames.push_back(std::move(f));
    }
    DestroyContext();
    ExpectChecksums(frames, kH264Checksums);
}

TEST_F(MediaDeviceSnapshotTest, LoadRejectsWrongVersion) {
    ConstructRestoredDevice(nullptr);
    archive::DequeArchive archive;
    archive << uint32_t{99};
    EXPECT_FALSE(Restore(archive));
}

// SaveToSnapshot() runs on the QEMU thread, where the posted upload task
// cannot run concurrently: the device must perform the upload and send the
// response inline instead of waiting for it.
TEST_F(MediaDeviceSnapshotTest, SaveWithPendingUploadDeliversItInline) {
    Start(transfer_.Fn(qemu_loop_.get()));
    const Clip clip = LoadClip("test_64x64_4f.h264", MediaCodecType::H264Codec);
    ASSERT_NO_FATAL_FAILURE(InitContext(clip.codec));
    for (size_t i = 0; i < clip.packets.size(); ++i) {
        ASSERT_NO_FATAL_FAILURE(DecodeImage(clip.packets[i], 1000 * (i + 1)));
    }
    Flush();
    Receive(GetImageRequest(kResourceId));
    const absl::Time deadline = absl::Now() + kTimeout;
    while (qemu_loop_->TaskCount() == 0 && absl::Now() < deadline) {
        absl::SleepFor(absl::Milliseconds(1));
    }
    ASSERT_GT(qemu_loop_->TaskCount(), 0U);
    EXPECT_FALSE(responses_.Next(absl::Milliseconds(100)).has_value());

    archive::DequeArchive archive;
    absl::Notification saved;
    bool ok = false;
    transfer_.allow_inline = true;
    std::thread saver([&] {
        ok = device_->SaveToSnapshot(archive);
        saved.Notify();
    });
    ASSERT_TRUE(saved.WaitForNotificationWithTimeout(kTimeout)) << "SaveToSnapshot deadlocked";
    saver.join();
    EXPECT_TRUE(ok);
    EXPECT_THAT(transfer_.Transfers(), SizeIs(1));
    DecodedFrame frame;
    EXPECT_TRUE(ParseFrame(Expect(), &frame));
    EXPECT_TRUE(frame.i420.empty());

    // The task that was posted finds nothing left to do.
    qemu_loop_->RunAll();
    EXPECT_THAT(transfer_.Transfers(), SizeIs(1));
    EXPECT_FALSE(responses_.Next(absl::Milliseconds(100)).has_value());

    // The remaining frames are still in the snapshot.
    ConstructRestoredDevice(nullptr);
    ASSERT_TRUE(Restore(archive));
    registry_.Close();
    device_ = restored_;
    restored_ = nullptr;
    const std::vector<DecodedFrame> rest = DrainFrames(kNoColorBuffer);
    EXPECT_THAT(rest, SizeIs(kNumFrames - 1));
    for (size_t i = 0; i < rest.size(); ++i) {
        EXPECT_EQ(Fnv1a64(rest[i].i420.data(), rest[i].i420.size()), kH264Checksums[i + 1]);
    }
}

TEST_F(MediaDeviceSnapshotTest, LoadRejectsOversizedOrTruncatedReceiveBuffer) {
    ConstructRestoredDevice(nullptr);
    archive::DequeArchive oversized;
    oversized << uint32_t{3} << static_cast<uint32_t>(wire::kMaxRequestSize + 1);
    EXPECT_FALSE(Restore(oversized));

    archive::DequeArchive truncated;
    truncated << uint32_t{3} << uint32_t{16};
    EXPECT_FALSE(Restore(truncated));
}

struct CableSocketRecord {
    ResponseSink sink;
    cable::PlugPtr plug;
    std::atomic<bool> unplugged{false};
};

class CableRecordingSocket final : public cable::ISocket {
  public:
    explicit CableRecordingSocket(std::shared_ptr<CableSocketRecord> record)
            : record_(std::move(record)) {}

    void SendAsync(const void* data, size_t size) override {
        record_->sink.Append(std::string_view(static_cast<const char*>(data), size));
    }

    cable::PlugPtr SwitchPlug(cable::PlugPtr new_plug) override {
        record_->plug.swap(new_plug);
        return new_plug;
    }

    cable::PlugPtr UnplugImpl() override {
        record_->unplugged = true;
        cable::PlugPtr old = std::move(record_->plug);
        delete this;
        return old;
    }

  private:
    std::shared_ptr<CableSocketRecord> record_;
};

cable::SocketPtr MakeCableSocket(const std::shared_ptr<CableSocketRecord>& record) {
    return cable::SocketPtr(new CableRecordingSocket(record));
}

// End-to-end snapshot round-trip through HalPlugToIPlugAdapter and
// MarshallingHalSocket:
// 1. A response drained inline during MediaDevice::SaveToSnapshot() must be
//    captured in pending_send by HalPlugToIPlugAdapter and delivered after
//    restore.
// 2. A partial wire request already delivered into MediaDevice::receive_buffer_
//    must survive the snapshot and reassemble when the remaining bytes arrive
//    after restore.
TEST_F(MediaDeviceSnapshotTest, AdapterRoundTripPreservesDrainedResponseAndPartialRequest) {
    ConnectorRegistry conn_registry;
    IMediaDevice::RegisterDevice(&conn_registry, client_loop_.get(), qemu_loop_.get(),
                                 transfer_.Fn(qemu_loop_.get()));

    auto record1 = std::make_shared<CableSocketRecord>();
    cable::PlugPtr conn_plug;
    ASSERT_TRUE(conn_registry.Listen([&](HostPortListener listener) {
        cable::PlugOrSocket res = listener(MakeCableSocket(record1));
        if (!std::holds_alternative<cable::PlugPtr>(res)) {
            return false;
        }
        conn_plug = std::get<cable::PlugPtr>(std::move(res));
        record1->plug = conn_plug;
        return true;
    }));

    constexpr std::string_view kHandshake("pipe:media\0", 11);
    ASSERT_TRUE(conn_plug->OnReceive(kHandshake.data(), kHandshake.size()));
    conn_plug.reset();
    cable::PlugPtr adapter = std::move(record1->plug);
    ASSERT_NE(adapter, nullptr);
    ASSERT_TRUE(adapter->SupportsLoadingFromSnapshot());
    client_loop_->RunAll();  // Runs MediaDevice::OnConnect().

    auto next_response = [&](CableSocketRecord& rec) -> Response {
        const absl::Time deadline = absl::Now() + kTimeout;
        while (absl::Now() < deadline) {
            qemu_loop_->RunAll();
            if (std::optional<Response> r = rec.sink.Next(absl::Milliseconds(5)); r.has_value()) {
                return *r;
            }
        }
        ADD_FAILURE() << "no response within " << kTimeout;
        return Response{};
    };

    const Clip clip = LoadClip("test_64x64_4f.h264", MediaCodecType::H264Codec);
    codec_ = clip.codec;
    Params init_params{};
    WriteParam<uint32_t>(init_params, 0, kVersion200);
    WriteParam<uint32_t>(init_params, 8, kWidth);
    WriteParam<uint32_t>(init_params, 16, kHeight);
    WriteParam<uint32_t>(init_params, 24, kWidth);
    WriteParam<uint32_t>(init_params, 32, kHeight);
    WriteParam<uint8_t>(init_params, 40, 0);
    const std::string init_req =
            Encode(Metadata(codec_, MediaOperation::InitContext, slot_), init_params);
    ASSERT_TRUE(adapter->OnReceive(init_req.data(), init_req.size()));
    client_loop_->RunAll();
    const Response init_resp = next_response(*record1);
    ASSERT_EQ(init_resp.status, wire::kStatusOk);
    id_ = init_resp.Ret<uint64_t>(0);
    ASSERT_NE(id_, 0U);

    for (size_t i = 0; i < clip.packets.size(); ++i) {
        const std::string req =
                DecodeImageRequest(clip.packets[i], 1000ULL * static_cast<uint64_t>(i + 1));
        ASSERT_TRUE(adapter->OnReceive(req.data(), req.size()));
        client_loop_->RunAll();
        ASSERT_EQ(next_response(*record1).status, wire::kStatusOk);
    }
    Params flush_params{};
    WriteParam<uint64_t>(flush_params, 0, id_);
    const std::string flush_req =
            Encode(Metadata(codec_, MediaOperation::Flush, slot_), flush_params);
    ASSERT_TRUE(adapter->OnReceive(flush_req.data(), flush_req.size()));
    client_loop_->RunAll();
    ASSERT_EQ(next_response(*record1).status, wire::kStatusOk);

    // 1. Park a GPU upload response in MediaDevice::outgoing_ (do not run qemu_loop_).
    const std::string gpu_get_req = GetImageRequest(kResourceId);
    ASSERT_TRUE(adapter->OnReceive(gpu_get_req.data(), gpu_get_req.size()));
    client_loop_->RunAll();
    const absl::Time deadline = absl::Now() + kTimeout;
    while (qemu_loop_->TaskCount() == 0 && absl::Now() < deadline) {
        absl::SleepFor(absl::Milliseconds(1));
    }
    ASSERT_GT(qemu_loop_->TaskCount(), 0U);
    EXPECT_EQ(record1->sink.PendingBytes(), 0U);

    // 2. Deliver the first half of a second request into MediaDevice::receive_buffer_.
    const std::string split_req = GetImageRequest(kNoColorBuffer);
    constexpr size_t kSplitOffset = 40;
    ASSERT_LT(kSplitOffset, split_req.size());
    ASSERT_TRUE(adapter->OnReceive(split_req.data(), kSplitOffset));
    client_loop_->RunAll();

    // Save through the real cable / HalPlugToIPlugAdapter path.
    archive::DequeArchive archive;
    transfer_.allow_inline = true;
    ASSERT_TRUE(cable::SavePlugToSnapshot(*adapter, archive));
    transfer_.allow_inline = false;
    EXPECT_THAT(transfer_.Transfers(), SizeIs(1));

    // Tear down the live connection before restoring.
    adapter->OnUnplug();
    adapter.reset();
    client_loop_->RunAll();
    qemu_loop_->RunAll();
    EXPECT_TRUE(record1->unplugged);

    // Restore through the real cable / HalPlugSnapshotRegistry path.
    auto record2 = std::make_shared<CableSocketRecord>();
    cable::PlugOrSocket loaded = cable::LoadPlugFromSnapshot(MakeCableSocket(record2), archive);
    ASSERT_TRUE(std::holds_alternative<cable::PlugPtr>(loaded));
    cable::PlugPtr adapter2 = std::get<cable::PlugPtr>(std::move(loaded));
    ASSERT_NE(adapter2, nullptr);
    EXPECT_TRUE(archive.Empty());

    client_loop_->RunAll();
    qemu_loop_->RunAll();

    // The response drained inline during SaveToSnapshot() must arrive on record2.
    const std::optional<Response> drained = record2->sink.Next(kTimeout);
    ASSERT_TRUE(drained.has_value()) << "response drained during SaveToSnapshot was dropped";
    DecodedFrame frame0;
    ASSERT_TRUE(ParseFrame(*drained, &frame0));
    EXPECT_TRUE(frame0.i420.empty());

    // Delivering the second half of split_req must reassemble against the
    // restored receive_buffer_ and return frame 1.
    ASSERT_TRUE(
            adapter2->OnReceive(split_req.data() + kSplitOffset, split_req.size() - kSplitOffset));
    client_loop_->RunAll();
    DecodedFrame frame1;
    ASSERT_TRUE(ParseFrame(next_response(*record2), &frame1));
    ASSERT_EQ(frame1.i420.size(), kFrameSize);
    EXPECT_EQ(Fnv1a64(frame1.i420.data(), frame1.i420.size()), kH264Checksums[1]);

    // Remaining frames still decode identically.
    for (int i = 2; i < kNumFrames; ++i) {
        const std::string req = GetImageRequest(kNoColorBuffer);
        ASSERT_TRUE(adapter2->OnReceive(req.data(), req.size()));
        client_loop_->RunAll();
        DecodedFrame frame;
        ASSERT_TRUE(ParseFrame(next_response(*record2), &frame));
        ASSERT_EQ(frame.i420.size(), kFrameSize);
        EXPECT_EQ(Fnv1a64(frame.i420.data(), frame.i420.size()), kH264Checksums[i]);
    }

    adapter2->OnUnplug();
    adapter2.reset();
    client_loop_->RunAll();
    qemu_loop_->RunAll();
    EXPECT_TRUE(record2->unplugged);
}

// Host video encoder DecodeImage with kFlagUseHostColorBuffer + kFlagInlineOutput:
// reads the host ColorBuffer on the QEMU loop with 0 vsock request payload bytes
// and returns the encoded packet inline in the DecodeImage response.
TEST_F(MediaDeviceTest, EncoderHostColorBufferReadAndInlineOutput) {
    UseGuestFraming();
    Start(transfer_.Fn(qemu_loop_.get()));

    constexpr uint64_t kEncSessionId = 0x12340001ULL;
    Params init_params{};
    WriteParam<uint64_t>(init_params, 0, kEncSessionId);
    WriteParam<uint64_t>(init_params, 8, kWidth);
    WriteParam<uint64_t>(init_params, 16, kHeight);
    WriteParam<uint64_t>(init_params, 24, 500000);
    WriteParam<uint64_t>(init_params, 32, 30);
    WriteParam<uint64_t>(init_params, 40, 30);
    WriteParam<uint64_t>(init_params, 48, 1);
    Receive(Encode(Metadata(MediaCodecType::VP8Encoder, MediaOperation::InitContext, slot_),
                   init_params));
    const Response init_resp = Expect();
    ASSERT_EQ(init_resp.status, wire::kStatusOk);
    ASSERT_EQ(init_resp.Ret<int32_t>(0), 0);

    // 1. Successful ReadColorBuffer on qemu_loop_ + inline encoded packet in DecodeImage response.
    constexpr uint32_t kFlagUseHostColorBuffer = 1U << 2;
    constexpr uint32_t kFlagInlineOutput = 1U << 3;
    constexpr uint32_t kInputFormatNv12 = 1U << 8;
    constexpr uint32_t kNv12Bytes = kWidth * kHeight * 3 / 2;

    Params enc_params{};
    WriteParam<uint64_t>(enc_params, 0, kEncSessionId);
    WriteParam<uint64_t>(enc_params, 8, kGuestLocalDataOffset);
    WriteParam<uint64_t>(enc_params, 16, 0);  // 0 guest payload bytes
    WriteParam<uint64_t>(enc_params, 24, 33333);
    WriteParam<uint64_t>(enc_params, 32,
                         kFlagUseHostColorBuffer | kFlagInlineOutput | kInputFormatNv12);
    WriteParam<uint64_t>(enc_params, 40, 500000);
    WriteParam<uint64_t>(enc_params, 48, kWidth);
    WriteParam<uint64_t>(enc_params, 56, kHeight);
    WriteParam<uint64_t>(enc_params, 64, (static_cast<uint64_t>(kWidth) << 32) | kResourceId);
    WriteParam<uint64_t>(enc_params, 72, (static_cast<uint64_t>(kNv12Bytes) << 32) | kHeight);
    WriteParam<uint64_t>(enc_params, 88, kGuestLocalDataOffset);

    Receive(Encode(Metadata(MediaCodecType::VP8Encoder, MediaOperation::DecodeImage, slot_),
                   enc_params));
    // Must wait for qemu_loop_ to run ReadColorBuffer before dispatching to encoder thread.
    RunQemuLoopUploads();
    const Response enc_resp = Expect();
    ASSERT_EQ(enc_resp.status, wire::kStatusOk);
    EXPECT_EQ(enc_resp.Ret<int32_t>(0), 0);
    EXPECT_EQ(enc_resp.Ret<uint32_t>(4), kFlagInlineOutput);
    EXPECT_EQ(enc_resp.Ret<uint32_t>(8), 0U);
    const uint32_t inline_size = enc_resp.Ret<uint32_t>(16);
    EXPECT_GT(inline_size, 0U);
    EXPECT_EQ(enc_resp.output.size(), inline_size);
    EXPECT_EQ(enc_resp.Ret<uint64_t>(32), 33333ULL);
    EXPECT_EQ(transfer_.ColorBufferReads(), 1);
    EXPECT_EQ(transfer_.LastReadResourceId(), kResourceId);
    EXPECT_EQ(transfer_.LastReadSize(), kNv12Bytes);

    // 2. ReadColorBuffer failure reports kStatusColorBufferReadFailed (-2) to the guest.
    transfer_.read_result = -1;
    Receive(Encode(Metadata(MediaCodecType::VP8Encoder, MediaOperation::DecodeImage, slot_),
                   enc_params));
    RunQemuLoopUploads();
    const Response fail_resp = Expect();
    ASSERT_EQ(fail_resp.status, wire::kStatusOk);
    EXPECT_EQ(fail_resp.Ret<int32_t>(0), -2);
    EXPECT_TRUE(fail_resp.output.empty());
}

Params BuildVp8EncoderInitParams(uint64_t session_id) {
    Params params{};
    WriteParam<uint64_t>(params, 0, session_id);
    WriteParam<uint64_t>(params, 8, kWidth);
    WriteParam<uint64_t>(params, 16, kHeight);
    WriteParam<uint64_t>(params, 24, 500000);
    WriteParam<uint64_t>(params, 32, 30);
    WriteParam<uint64_t>(params, 40, 30);
    WriteParam<uint64_t>(params, 48, 1);
    return params;
}

Params BuildVp8EncoderColorBufferDecodeParams(uint64_t session_id, uint64_t pts,
                                              uint32_t transfer_size = kWidth * kHeight * 3U / 2U) {
    constexpr uint32_t kFlagUseHostColorBuffer = 1U << 2;
    constexpr uint32_t kFlagInlineOutput = 1U << 3;
    constexpr uint32_t kInputFormatNv12 = 1U << 8;

    Params params{};
    WriteParam<uint64_t>(params, 0, session_id);
    WriteParam<uint64_t>(params, 8, kGuestLocalDataOffset);
    WriteParam<uint64_t>(params, 16, 0);
    WriteParam<uint64_t>(params, 24, pts);
    WriteParam<uint64_t>(params, 32,
                         kFlagUseHostColorBuffer | kFlagInlineOutput | kInputFormatNv12);
    WriteParam<uint64_t>(params, 40, 500000);
    WriteParam<uint64_t>(params, 48, kWidth);
    WriteParam<uint64_t>(params, 56, kHeight);
    WriteParam<uint64_t>(params, 64, (static_cast<uint64_t>(kWidth) << 32) | kResourceId);
    WriteParam<uint64_t>(params, 72, (static_cast<uint64_t>(transfer_size) << 32) | kHeight);
    WriteParam<uint64_t>(params, 88, kGuestLocalDataOffset);
    return params;
}

// Under -gpu off (`transfer == nullptr`), a host-ColorBuffer encoder request
// must fall through cleanly instead of dereferencing a null transfer pointer.
TEST_F(MediaDeviceTest, EncoderHostColorBufferWithNullTransferDoesNotCrash) {
    Start(nullptr);
    constexpr uint64_t kEncSessionId = 0x12340002ULL;
    Receive(Encode(Metadata(MediaCodecType::VP8Encoder, MediaOperation::InitContext, slot_),
                   BuildVp8EncoderInitParams(kEncSessionId)));
    const Response init_resp = Expect();
    ASSERT_EQ(init_resp.status, wire::kStatusOk);
    ASSERT_EQ(init_resp.Ret<int32_t>(0), 0);

    Receive(Encode(Metadata(MediaCodecType::VP8Encoder, MediaOperation::DecodeImage, slot_),
                   BuildVp8EncoderColorBufferDecodeParams(kEncSessionId, 33333ULL)));
    RunQemuLoopUploads();
    const Response enc_resp = Expect();
    ASSERT_EQ(enc_resp.status, wire::kStatusOk);
    EXPECT_EQ(enc_resp.Ret<int32_t>(0), -2);
    EXPECT_TRUE(enc_resp.output.empty());

    // Connection remains healthy after the rejected ColorBuffer read.
    Params destroy_params{};
    WriteParam<uint64_t>(destroy_params, 0, kEncSessionId);
    Receive(Encode(Metadata(MediaCodecType::VP8Encoder, MediaOperation::DestroyContext, slot_),
                   destroy_params));
    EXPECT_EQ(Expect().status, wire::kStatusOk);
}

// A non-ColorBuffer request arriving while FlushIncomingReads() has already
// popped the previous request and is mid-ReadColorBuffer() must wait behind it
// instead of overtaking it into Enqueue().
TEST_F(MediaDeviceTest, IncomingNonColorBufferRequestWaitsForInFlightColorBufferRead) {
    Start(transfer_.Fn(qemu_loop_.get()));
    constexpr uint64_t kEncSessionId = 0x12340003ULL;
    Receive(Encode(Metadata(MediaCodecType::VP8Encoder, MediaOperation::InitContext, slot_),
                   BuildVp8EncoderInitParams(kEncSessionId)));
    const Response init_resp = Expect();
    ASSERT_EQ(init_resp.status, wire::kStatusOk);
    ASSERT_EQ(init_resp.Ret<int32_t>(0), 0);

    absl::Notification read_entered;
    absl::Notification read_release;
    transfer_.SetOnReadColorBuffer([&] {
        read_entered.Notify();
        EXPECT_TRUE(read_release.WaitForNotificationWithTimeout(kTimeout));
    });

    Receive(Encode(Metadata(MediaCodecType::VP8Encoder, MediaOperation::DecodeImage, slot_),
                   BuildVp8EncoderColorBufferDecodeParams(kEncSessionId, 11111ULL)));
    const absl::Time deadline = absl::Now() + kTimeout;
    while (qemu_loop_->TaskCount() == 0 && absl::Now() < deadline) {
        absl::SleepFor(absl::Milliseconds(1));
    }
    ASSERT_GT(qemu_loop_->TaskCount(), 0U);

    std::thread qemu_runner([&] { qemu_loop_->RunAll(); });
    if (!read_entered.WaitForNotificationWithTimeout(kTimeout)) {
        read_release.Notify();
        qemu_runner.join();
        transfer_.SetOnReadColorBuffer(nullptr);
        FAIL() << "ReadColorBuffer was not entered";
    }

    // Request 1 has been popped from pending_reads_ and is blocked in ReadColorBuffer().
    // Request 2 needs no ColorBuffer read and must still stay behind Request 1.
    Receive(EncodeRequest(Metadata(MediaCodecType::H264Codec, MediaOperation::Flush, /*slot=*/32),
                          Params{}));
    EXPECT_FALSE(responses_.Next(absl::Milliseconds(100)).has_value())
            << "request 2 bypassed in-flight ColorBuffer read";

    read_release.Notify();
    qemu_runner.join();
    transfer_.SetOnReadColorBuffer(nullptr);

    const Response first = Expect();
    EXPECT_EQ(first.status, wire::kStatusOk);
    EXPECT_EQ(first.Ret<int32_t>(0), 0);
    const Response second = Expect();
    EXPECT_EQ(second.status, wire::kStatusInvalidRequest);
}

// A direct response arriving while FlushOutgoing() has already popped an
// earlier GPU upload and is mid-TransferNv12() must wait behind it instead of
// overtaking it on Socket()->Send().
TEST_F(MediaDeviceTest, OutgoingDirectResponseWaitsForInFlightGpuUpload) {
    Start(transfer_.Fn(qemu_loop_.get()));
    const Clip clip = LoadClip("test_64x64_4f.h264", MediaCodecType::H264Codec);
    ASSERT_NO_FATAL_FAILURE(InitContext(clip.codec));
    for (size_t i = 0; i < clip.packets.size(); ++i) {
        ASSERT_NO_FATAL_FAILURE(
                DecodeImage(clip.packets[i], 1000ULL * static_cast<uint64_t>(i + 1)));
    }
    Flush();

    absl::Notification upload_entered;
    absl::Notification upload_release;
    transfer_.SetOnTransferNv12([&] {
        upload_entered.Notify();
        EXPECT_TRUE(upload_release.WaitForNotificationWithTimeout(kTimeout));
    });

    Receive(GetImageRequest(kResourceId));
    const absl::Time deadline = absl::Now() + kTimeout;
    while (qemu_loop_->TaskCount() == 0 && absl::Now() < deadline) {
        absl::SleepFor(absl::Milliseconds(1));
    }
    ASSERT_GT(qemu_loop_->TaskCount(), 0U);

    std::thread qemu_runner([&] { qemu_loop_->RunAll(); });
    if (!upload_entered.WaitForNotificationWithTimeout(kTimeout)) {
        upload_release.Notify();
        qemu_runner.join();
        transfer_.SetOnTransferNv12(nullptr);
        FAIL() << "TransferNv12 was not entered";
    }

    // Response 1 has been popped from outgoing_ and is blocked in TransferNv12().
    // Request 2 produces a direct response and must still stay behind Response 1.
    Receive(EncodeRequest(Metadata(MediaCodecType::H264Codec, MediaOperation::Flush, /*slot=*/32),
                          Params{}));
    EXPECT_FALSE(responses_.Next(absl::Milliseconds(100)).has_value())
            << "response 2 overtook in-flight GPU upload";

    upload_release.Notify();
    qemu_runner.join();
    transfer_.SetOnTransferNv12(nullptr);

    DecodedFrame frame;
    ASSERT_TRUE(ParseFrame(Expect(), &frame));
    EXPECT_TRUE(frame.i420.empty());

    std::optional<Response> second;
    const absl::Time resp_deadline = absl::Now() + kTimeout;
    while (!second.has_value() && absl::Now() < resp_deadline) {
        qemu_loop_->RunAll();
        second = responses_.Next(absl::Milliseconds(10));
    }
    ASSERT_TRUE(second.has_value()) << "response 2 never arrived";
    EXPECT_EQ(second->status, wire::kStatusInvalidRequest);
}

// Effective bytes buffered in pending_reads_ (including Request 0's ColorBuffer
// transfer_size) are checked once at RouteIncoming() against kMaxQueuedBytes
// (64 MiB), transferred cleanly into queue_ without a second rejection, and
// any overflow kStatusQueueFull arrives strictly in FIFO order.
TEST_F(MediaDeviceTest, PendingReadsPayloadBytesAreBounded) {
    Start(transfer_.Fn(qemu_loop_.get()), /*connect=*/false);

    // Request 0: ColorBuffer read of kNv12Bytes (6144 bytes, 0 wire payload bytes).
    constexpr uint32_t kNv12Bytes = kWidth * kHeight * 3U / 2U;
    Receive(Encode(Metadata(MediaCodecType::VP8Encoder, MediaOperation::DecodeImage, slot_),
                   BuildVp8EncoderColorBufferDecodeParams(0x12340004ULL, 1000ULL, kNv12Bytes)));

    // Request 1 brings effective bytes to 32 MiB; Request 2 (a full 32 MiB
    // payload) brings effective bytes to exactly 64 MiB (kMaxQueuedBytes).
    const std::vector<uint8_t> first_payload(wire::kMaxPayloadSize - kNv12Bytes, 0xA5);
    const std::vector<uint8_t> full_payload(wire::kMaxPayloadSize, 0x5A);
    Receive(DecodeImageRequest(first_payload, 2000ULL));
    Receive(DecodeImageRequest(full_payload, 3000ULL));

    // Request 3 (even 1 byte) exceeds 64 MiB and is rejected; its response
    // waits behind Requests 0..2 instead of overtaking them.
    const std::vector<uint8_t> one_byte(1, 0x11);
    Receive(DecodeImageRequest(one_byte, 9999ULL));
    EXPECT_FALSE(responses_.Next(absl::Milliseconds(100)).has_value());

    // Connect and drain: all 3 admitted requests complete cleanly, followed by
    // kStatusQueueFull for Request 3.
    device_->OnConnect();
    RunQemuLoopUploads();
    for (int i = 0; i < 3; ++i) {
        EXPECT_EQ(Expect().status, wire::kStatusOk);
    }
    EXPECT_EQ(Expect().status, wire::kStatusQueueFull);
    EXPECT_FALSE(responses_.Next(absl::Milliseconds(100)).has_value());
}

// ColorBuffer-backed encoder requests carry 0 wire payload bytes, so
// RouteIncoming() must count cb.transfer_size against kMaxQueuedBytes.
TEST_F(MediaDeviceTest, ColorBufferTransferSizeCountedAgainstMaxQueuedBytes) {
    Start(transfer_.Fn(qemu_loop_.get()), /*connect=*/false);

    // Two 32 MiB ColorBuffer read requests fill the 64 MiB budget despite
    // having 0 wire payload bytes; the 3rd is rejected with kStatusQueueFull.
    Receive(Encode(
            Metadata(MediaCodecType::VP8Encoder, MediaOperation::DecodeImage, slot_),
            BuildVp8EncoderColorBufferDecodeParams(0x12340006ULL, 1000ULL, wire::kMaxPayloadSize)));
    Receive(Encode(
            Metadata(MediaCodecType::VP8Encoder, MediaOperation::DecodeImage, slot_),
            BuildVp8EncoderColorBufferDecodeParams(0x12340006ULL, 2000ULL, wire::kMaxPayloadSize)));
    Receive(Encode(Metadata(MediaCodecType::VP8Encoder, MediaOperation::DecodeImage, slot_),
                   BuildVp8EncoderColorBufferDecodeParams(0x12340006ULL, 3000ULL)));
    EXPECT_FALSE(responses_.Next(absl::Milliseconds(100)).has_value());

    device_->OnConnect();
    RunQemuLoopUploads();
    EXPECT_EQ(Expect().status, wire::kStatusOk);
    EXPECT_EQ(Expect().status, wire::kStatusOk);
    EXPECT_EQ(Expect().status, wire::kStatusQueueFull);
    EXPECT_EQ(transfer_.ColorBufferReads(), 2);
    EXPECT_FALSE(responses_.Next(absl::Milliseconds(100)).has_value());
}

// While FlushIncomingReads() has popped a ColorBuffer request and is mid-read,
// its in_flight_read_bytes_ still counts against kMaxQueuedBytes, and any
// rejected overflow request stays behind both the in-flight read and pending
// requests.
TEST_F(MediaDeviceTest, InFlightColorBufferReadBytesCountedAndQueueFullStaysFifo) {
    Start(transfer_.Fn(qemu_loop_.get()));

    absl::Notification read_entered;
    absl::Notification read_release;
    transfer_.SetOnReadColorBuffer([&] {
        read_entered.Notify();
        EXPECT_TRUE(read_release.WaitForNotificationWithTimeout(kTimeout));
    });

    // Request 0 (32 MiB ColorBuffer read) enters ReadColorBuffer() on qemu_loop_.
    Receive(Encode(
            Metadata(MediaCodecType::VP8Encoder, MediaOperation::DecodeImage, slot_),
            BuildVp8EncoderColorBufferDecodeParams(0x12340007ULL, 1000ULL, wire::kMaxPayloadSize)));
    const absl::Time deadline = absl::Now() + kTimeout;
    while (qemu_loop_->TaskCount() == 0 && absl::Now() < deadline) {
        absl::SleepFor(absl::Milliseconds(1));
    }
    ASSERT_GT(qemu_loop_->TaskCount(), 0U);

    std::thread qemu_runner([&] { qemu_loop_->RunAll(); });
    if (!read_entered.WaitForNotificationWithTimeout(kTimeout)) {
        read_release.Notify();
        qemu_runner.join();
        transfer_.SetOnReadColorBuffer(nullptr);
        FAIL() << "ReadColorBuffer was not entered";
    }
    // Only capture the first ReadColorBuffer call so Request 0 blocks here.
    transfer_.SetOnReadColorBuffer(nullptr);

    // Request 1 (32 MiB wire payload) brings in_flight_read_bytes_ +
    // pending_read_bytes_ to 64 MiB and is admitted.
    const std::vector<uint8_t> full_payload(wire::kMaxPayloadSize, 0x33);
    Receive(DecodeImageRequest(full_payload, 2000ULL));

    // Request 2 (1 byte) overflows 64 MiB because Request 0's 32 MiB in-flight
    // read is still accounted for, and must not emit kStatusQueueFull early.
    const std::vector<uint8_t> one_byte(1, 0x44);
    Receive(DecodeImageRequest(one_byte, 3000ULL));
    EXPECT_FALSE(responses_.Next(absl::Milliseconds(100)).has_value())
            << "kStatusQueueFull overtook in-flight ColorBuffer read";

    read_release.Notify();
    qemu_runner.join();

    EXPECT_EQ(Expect().status, wire::kStatusOk);
    EXPECT_EQ(Expect().status, wire::kStatusOk);
    EXPECT_EQ(Expect().status, wire::kStatusQueueFull);
    EXPECT_FALSE(responses_.Next(absl::Milliseconds(100)).has_value());
}

// When the request immediately ahead of a kStatusQueueFull rejection produces a
// GPU upload (Outgoing on qemu_loop_), kStatusQueueFull must travel behind that
// Outgoing upload as well.
TEST_F(MediaDeviceTest, QueueFullBehindOutgoingGpuUploadPreservesFifo) {
    Start(transfer_.Fn(qemu_loop_.get()));
    const Clip clip = LoadClip("test_64x64_4f.h264", MediaCodecType::H264Codec);
    ASSERT_NO_FATAL_FAILURE(InitContext(clip.codec));
    for (size_t i = 0; i < clip.packets.size(); ++i) {
        ASSERT_NO_FATAL_FAILURE(
                DecodeImage(clip.packets[i], 1000ULL * static_cast<uint64_t>(i + 1)));
    }
    Flush();

    // Block qemu_loop_ inside Request 0's ReadColorBuffer so we can build a
    // full 64-request queue ending with GetImage(kResourceId) and attach a
    // trailing kStatusQueueFull to GetImage(kResourceId).
    absl::Notification read_entered;
    absl::Notification read_release;
    transfer_.SetOnReadColorBuffer([&] {
        read_entered.Notify();
        EXPECT_TRUE(read_release.WaitForNotificationWithTimeout(kTimeout));
    });

    Receive(Encode(Metadata(MediaCodecType::VP8Encoder, MediaOperation::DecodeImage, slot_),
                   BuildVp8EncoderColorBufferDecodeParams(0x12340008ULL, 1000ULL)));
    const absl::Time deadline = absl::Now() + kTimeout;
    while (qemu_loop_->TaskCount() == 0 && absl::Now() < deadline) {
        absl::SleepFor(absl::Milliseconds(1));
    }
    ASSERT_GT(qemu_loop_->TaskCount(), 0U);

    std::thread qemu_runner([&] { qemu_loop_->RunAll(); });
    if (!read_entered.WaitForNotificationWithTimeout(kTimeout)) {
        read_release.Notify();
        qemu_runner.join();
        transfer_.SetOnReadColorBuffer(nullptr);
        FAIL() << "ReadColorBuffer was not entered";
    }
    transfer_.SetOnReadColorBuffer(nullptr);

    // Requests 1..62: 62 invalid-slot no-ops (total in flight with Request 0 = 63).
    const std::string invalid_req = EncodeRequest(
            Metadata(MediaCodecType::H264Codec, MediaOperation::Flush, /*slot=*/32), Params{});
    for (int i = 0; i < 62; ++i) {
        Receive(invalid_req);
    }
    // Request 63 (the 64th request): GetImage(kResourceId), which parks a GPU
    // upload in outgoing_.
    Receive(GetImageRequest(kResourceId));
    // Request 64 (the 65th request): rejected with kStatusQueueFull, attached
    // behind GetImage(kResourceId).
    Receive(invalid_req);
    EXPECT_FALSE(responses_.Next(absl::Milliseconds(100)).has_value());

    read_release.Notify();
    qemu_runner.join();

    // Expect: Request 0 (kStatusOk), 62 x kStatusInvalidRequest, then after
    // pumping qemu_loop_ for the GPU upload, GetImage's frame and finally
    // kStatusQueueFull.
    EXPECT_EQ(Expect().status, wire::kStatusOk);
    for (int i = 0; i < 62; ++i) {
        EXPECT_EQ(Expect().status, wire::kStatusInvalidRequest);
    }

    auto pump_next = [&]() -> Response {
        const absl::Time resp_deadline = absl::Now() + kTimeout;
        while (absl::Now() < resp_deadline) {
            qemu_loop_->RunAll();
            if (std::optional<Response> r = responses_.Next(absl::Milliseconds(10));
                r.has_value()) {
                return *r;
            }
        }
        ADD_FAILURE() << "timed out waiting for response";
        return Response{};
    };

    DecodedFrame frame;
    ASSERT_TRUE(ParseFrame(pump_next(), &frame));
    EXPECT_TRUE(frame.i420.empty());
    EXPECT_EQ(pump_next().status, wire::kStatusQueueFull);
    EXPECT_FALSE(responses_.Next(absl::Milliseconds(100)).has_value());
}

// If OnClose() runs while FlushIncomingReads() is mid-ReadColorBuffer(), the
// subsequent Enqueue() must observe closed_ and drop the request without
// queueing or sending on the closed socket.
TEST_F(MediaDeviceTest, EnqueueAfterCloseFromInFlightColorBufferReadDoesNotSend) {
    Start(transfer_.Fn(qemu_loop_.get()));
    constexpr uint64_t kEncSessionId = 0x12340005ULL;
    Receive(Encode(Metadata(MediaCodecType::VP8Encoder, MediaOperation::InitContext, slot_),
                   BuildVp8EncoderInitParams(kEncSessionId)));
    const Response init_resp = Expect();
    ASSERT_EQ(init_resp.status, wire::kStatusOk);
    ASSERT_EQ(init_resp.Ret<int32_t>(0), 0);

    absl::Notification read_entered;
    absl::Notification read_release;
    transfer_.SetOnReadColorBuffer([&] {
        read_entered.Notify();
        EXPECT_TRUE(read_release.WaitForNotificationWithTimeout(kTimeout));
    });

    Receive(Encode(Metadata(MediaCodecType::VP8Encoder, MediaOperation::DecodeImage, slot_),
                   BuildVp8EncoderColorBufferDecodeParams(kEncSessionId, 22222ULL)));
    const absl::Time deadline = absl::Now() + kTimeout;
    while (qemu_loop_->TaskCount() == 0 && absl::Now() < deadline) {
        absl::SleepFor(absl::Milliseconds(1));
    }
    ASSERT_GT(qemu_loop_->TaskCount(), 0U);

    std::thread qemu_runner([&] { qemu_loop_->RunAll(); });
    if (!read_entered.WaitForNotificationWithTimeout(kTimeout)) {
        read_release.Notify();
        qemu_runner.join();
        transfer_.SetOnReadColorBuffer(nullptr);
        FAIL() << "ReadColorBuffer was not entered";
    }

    // Close while ReadColorBuffer() is still running; FlushIncomingReads() will
    // invoke Enqueue() immediately after read_release is signalled.
    registry_.Close();
    read_release.Notify();
    qemu_runner.join();
    transfer_.SetOnReadColorBuffer(nullptr);

    EXPECT_FALSE(responses_.Next(absl::Milliseconds(100)).has_value());
}

// Strided 4K (4096x2160 = 33.75 MiB) and 4096x4096 (64 MiB) 32-bpp RGBA /
// ABGR2101010 surface inputs exceed wire::kMaxPayloadSize (32 MiB) but never
// cross the guest wire. Verify ReadColorBuffer() accepts up to 64 MiB and
// counts those bytes against kMaxQueuedBytes.
TEST_F(MediaDeviceTest, Strided4kRgbaColorBufferReadUpTo64MiBIsAcceptedAndCounted) {
    Start(transfer_.Fn(qemu_loop_.get()), /*connect=*/false);
    constexpr uint32_t kStrided4kRgbaBytes = 4096U * 2160U * 4U;  // 35,389,440 bytes (> 32 MiB)

    // First 33.75 MiB read is admitted; a second 33.75 MiB read exceeds 64 MiB
    // and is rejected with kStatusQueueFull in FIFO order.
    Receive(Encode(
            Metadata(MediaCodecType::VP8Encoder, MediaOperation::DecodeImage, slot_),
            BuildVp8EncoderColorBufferDecodeParams(0x12340009ULL, 1000ULL, kStrided4kRgbaBytes)));
    Receive(Encode(
            Metadata(MediaCodecType::VP8Encoder, MediaOperation::DecodeImage, slot_),
            BuildVp8EncoderColorBufferDecodeParams(0x12340009ULL, 2000ULL, kStrided4kRgbaBytes)));
    EXPECT_FALSE(responses_.Next(absl::Milliseconds(100)).has_value());

    device_->OnConnect();
    RunQemuLoopUploads();
    EXPECT_EQ(Expect().status, wire::kStatusOk);
    EXPECT_EQ(Expect().status, wire::kStatusQueueFull);
    EXPECT_EQ(transfer_.ColorBufferReads(), 1);
    EXPECT_EQ(transfer_.LastReadSize(), kStrided4kRgbaBytes);
    EXPECT_FALSE(responses_.Next(absl::Milliseconds(100)).has_value());

    // Exact 64 MiB boundary (4096x4096 RGBA) is accepted, whereas 64 MiB + 4
    // falls outside kMaxColorBufferReadSize and is not read into scratch_.
    constexpr uint32_t kExact64MiB = 64U << 20;
    Receive(Encode(Metadata(MediaCodecType::VP8Encoder, MediaOperation::DecodeImage, slot_),
                   BuildVp8EncoderColorBufferDecodeParams(0x12340009ULL, 3000ULL, kExact64MiB)));
    RunQemuLoopUploads();
    EXPECT_EQ(Expect().status, wire::kStatusOk);
    EXPECT_EQ(transfer_.ColorBufferReads(), 2);
    EXPECT_EQ(transfer_.LastReadSize(), kExact64MiB);

    Receive(Encode(
            Metadata(MediaCodecType::VP8Encoder, MediaOperation::DecodeImage, slot_),
            BuildVp8EncoderColorBufferDecodeParams(0x12340009ULL, 4000ULL, kExact64MiB + 4U)));
    RunQemuLoopUploads();
    (void)Expect();
    EXPECT_EQ(transfer_.ColorBufferReads(), 2);
}

}  // namespace
}  // namespace goldfish::devices::media
