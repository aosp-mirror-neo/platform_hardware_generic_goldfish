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
#include "goldfish/devices/media/media_device.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "absl/base/internal/endian.h"
#include "absl/base/thread_annotations.h"
#include "absl/log/log.h"
#include "absl/synchronization/mutex.h"
#include "absl/time/time.h"

#include "goldfish/archive/reader.h"
#include "goldfish/archive/writer.h"
#include "goldfish/devices/media/image_transfer.h"
#include "goldfish/devices/media/media_wire.h"
#include "goldfish/media/GoldfishMediaDefs.h"
#include "goldfish/media/MediaH264Decoder.h"
#include "goldfish/media/VideoEncoderPingInfoParser.h"
#include "goldfish/media/media_codec_core.h"
#include "virtio_gpu_frame_sink.h"

namespace goldfish::devices::media {
namespace {

using ::goldfish::media::IsEncoder;
using ::goldfish::media::MediaCodecCore;
using ::goldfish::media::MediaCodecType;
using ::goldfish::media::MediaH264Decoder;
using ::goldfish::media::MediaOperation;
using ::goldfish::media::VideoEncoderPingInfoParser;

// 2: the decoders record their backend (see MediaH264Decoder.cc).
// 3: serializes partial wire requests buffered in receive_buffer_.
constexpr uint32_t kSnapshotVersion = 3;

// Requests the client loop may park for the decoder thread before answering
// kStatusQueueFull. A well-behaved guest has at most one request in flight.
constexpr size_t kMaxQueuedRequests = 64;
// Payload bytes the queue may hold (a DecodeImage carries up to
// wire::kMaxPayloadSize); a lone request is always accepted.
constexpr size_t kMaxQueuedBytes = 64U << 20;

// Slot layout the parsers expect (relative to the slot): the 256-byte
// parameter block at 0, the return block at 256, data at 4096.
constexpr size_t kReturnBlockOffset = 256;
constexpr size_t kSlotHeaderSize = 4096;

// Largest host-side ColorBuffer readback into scratch_ (never sent over the
// guest wire): fits 4K with 4096-pixel row stride as well as 4096x4096 32-bpp
// RGBA/ABGR2101010 encoder surface frames (64 MiB).
constexpr size_t kMaxColorBufferReadSize = 64U << 20;

// Scratch layout: the 32 slots (parameter and return blocks only), then the
// bitstream or raw encoder frame of the request in progress, then the decoded
// frame. Keeping the data out of the slots means a 32 MiB wire payload, a
// 64 MiB host ColorBuffer readback, or a frame larger than a slot (anything
// above ~830x830) cannot clobber another slot's parameter block. 32 MiB of
// output fits 4K 8-bit and 10-bit; larger streams are not supported.
constexpr size_t kInputAreaOffset = MediaCodecCore::kRegionSize;
constexpr size_t kInputAreaSize = kMaxColorBufferReadSize;
constexpr size_t kOutputAreaOffset = kInputAreaOffset + kInputAreaSize;
constexpr size_t kOutputAreaSize = wire::kMaxOutputSize;
constexpr size_t kScratchSize = kOutputAreaOffset + kOutputAreaSize;

// Parameter block fields holding guest-local offsets that the host rewrites
// (see {H264,Hevc,Vpx}PingInfoParser; encoder offsets use
// VideoEncoderPingInfoParser).
constexpr size_t kDecodeDataOffsetField = 8;
constexpr size_t kDecodeDataSizeField = 16;
constexpr size_t kH264OutputOffsetField = 8;
constexpr size_t kVpxOutputOffsetField = 56;

// How long SaveToSnapshot() waits for the decoder thread to finish the
// request it is working on.
constexpr absl::Duration kSnapshotIdleTimeout = absl::Seconds(30);

constexpr size_t kMaxResponseOutput = kOutputAreaSize;

struct Request {
    uint64_t metadata = 0;
    std::array<uint8_t, wire::kParamsSize> params{};
    std::vector<uint8_t> payload;
    size_t accounted_bytes = 0;
    uint64_t trailing_queue_full = 0;
};

// A response whose delivery goes through the QEMU loop: when `frame` is set
// it is uploaded first, then `response` (followed by any trailing
// `kStatusQueueFull` rejections attached behind this request) is sent.
// Responses queued behind one of those keep their order by travelling the
// same way.
struct Outgoing {
    std::optional<PendingNv12Frame> frame;
    std::string response;
    uint64_t trailing_queue_full = 0;
};

std::string BuildResponse(uint32_t status, const uint8_t* ret_params, const uint8_t* output,
                          uint32_t output_len) {
    std::string packet(wire::kResponseOutputOffset + output_len, '\0');
    char* p = packet.data();
    absl::little_endian::Store32(p + wire::kResponseMagicOffset, wire::kResponseMagic);
    absl::little_endian::Store32(p + wire::kResponseVersionOffset, wire::kVersion);
    absl::little_endian::Store32(p + wire::kResponseTotalLenOffset,
                                 wire::kResponseFixedTotalLen + output_len);
    absl::little_endian::Store32(p + wire::kResponseStatusOffset, status);
    if (ret_params != nullptr) {
        std::memcpy(p + wire::kResponseParamsOffset, ret_params, wire::kParamsSize);
    }
    absl::little_endian::Store32(p + wire::kResponseOutputLenOffset, output_len);
    if (output_len > 0) {
        std::memcpy(p + wire::kResponseOutputOffset, output, output_len);
    }
    return packet;
}

bool IsVpx(MediaCodecType codec) {
    return codec == MediaCodecType::VP8Codec || codec == MediaCodecType::VP9Codec ||
           codec == MediaCodecType::Av1Codec;
}

template <class T>
T ReadAt(const uint8_t* base, size_t offset) {
    T value;
    std::memcpy(&value, base + offset, sizeof(value));
    return value;
}

template <class T>
void WriteAt(uint8_t* base, size_t offset, T value) {
    std::memcpy(base + offset, &value, sizeof(value));
}

class MediaDevice final : public IMediaDevice, public std::enable_shared_from_this<MediaDevice> {
  public:
    MediaDevice(async::EventLoop* qemu_loop, std::shared_ptr<IImageTransfer> transfer,
                const ::goldfish::media::MediaCodecOptions& options)
            : qemu_loop_(qemu_loop)
            , transfer_(std::move(transfer))
            , sink_(transfer_.get())
            , core_(&sink_, options) {}

    ~MediaDevice() override { StopDecoderThread(); }

    MediaDevice(const MediaDevice&) = delete;
    MediaDevice& operator=(const MediaDevice&) = delete;

    // --- HalPlug (client loop) ------------------------------------------

    void OnConnect() override { StartDecoderThread(); }

    void OnReceive(std::string_view data) override {
        {
            absl::MutexLock lock(&mutex_);
            if (closed_) {
                return;
            }
        }
        receive_buffer_.insert(receive_buffer_.end(), data.begin(), data.end());
        while (receive_buffer_.size() >= wire::kRequestPrefixSize) {
            const uint8_t* p = receive_buffer_.data();
            const uint32_t magic = absl::little_endian::Load32(p + wire::kRequestMagicOffset);
            const uint32_t version = absl::little_endian::Load32(p + wire::kRequestVersionOffset);
            const uint32_t total_len =
                    absl::little_endian::Load32(p + wire::kRequestTotalLenOffset);
            if (magic != wire::kRequestMagic || version != wire::kVersion) {
                LOG(ERROR) << "media: bad request header (magic 0x" << std::hex << magic
                           << ", version " << std::dec << version << "), closing";
                CloseFromHost();
                return;
            }
            if (total_len < wire::kRequestFixedTotalLen ||
                total_len > wire::kRequestFixedTotalLen + wire::kMaxPayloadSize) {
                LOG(ERROR) << "media: bad request length " << total_len << ", closing";
                CloseFromHost();
                return;
            }
            const size_t frame_size = wire::kRequestPrefixSize + total_len;
            if (receive_buffer_.size() < frame_size) {
                return;  // Wait for the rest of the request.
            }
            const uint32_t payload_len =
                    absl::little_endian::Load32(p + wire::kRequestPayloadLenOffset);
            if (total_len != wire::kRequestFixedTotalLen + payload_len) {
                LOG(ERROR) << "media: request length " << total_len
                           << " does not match payload length " << payload_len << ", closing";
                CloseFromHost();
                return;
            }
            Request request;
            request.metadata = absl::little_endian::Load64(p + wire::kRequestMetadataOffset);
            std::memcpy(request.params.data(), p + wire::kRequestParamsOffset, wire::kParamsSize);
            request.payload.assign(p + wire::kRequestPayloadOffset,
                                   p + wire::kRequestPayloadOffset + payload_len);
            receive_buffer_.erase(receive_buffer_.begin(),
                                  receive_buffer_.begin() + static_cast<ptrdiff_t>(frame_size));
            RouteIncoming(std::move(request));
        }
    }

    void OnClose() override {
        VLOG(1) << "media: connection closed";
        StopDecoderThread();
    }

    // --- Snapshot ---------------------------------------------------------
    //
    // SaveToSnapshot() runs on the QEMU thread. It first drains any pending
    // ColorBuffer reads on the QEMU thread, then lets the decoder thread
    // finish the request in progress (a wait on our own thread, which never
    // blocks on QEMU), then delivers responses still parked for the QEMU loop
    // itself: that loop is the thread we are on, so the posted task cannot
    // run until we return.

    bool SupportsSnapshot() const override { return true; }

    bool SaveToSnapshot(archive::IWriter& writer) const override {
        const_cast<MediaDevice*>(this)->FlushIncomingReads();
        {
            absl::MutexLock lock(&mutex_);
            if (!mutex_.AwaitWithTimeout(absl::Condition(this, &MediaDevice::IsIdle),
                                         kSnapshotIdleTimeout)) {
                LOG(ERROR) << "media: decoder thread did not become idle within "
                           << kSnapshotIdleTimeout << ", cannot snapshot";
                return false;
            }
            if (!queue_.empty() || !pending_reads_.empty()) {
                LOG(ERROR) << "media: " << (queue_.size() + pending_reads_.size())
                           << " requests received before the connection was established, "
                              "cannot snapshot";
                return false;
            }
        }
        FlushOutgoing();
        writer << kSnapshotVersion;
        writer << static_cast<uint32_t>(receive_buffer_.size());
        if (!receive_buffer_.empty()) {
            writer.Write(receive_buffer_.data(), receive_buffer_.size());
        }
        core_.Save(writer);
        return true;
    }

    bool LoadFromSnapshot(archive::IReader& reader) override {
        receive_buffer_.clear();
        const absl::StatusOr<uint32_t> version = archive::ReadOneValue<uint32_t>(reader);
        if (!version.ok()) {
            LOG(WARNING) << "media: failed to read snapshot version (expected " << kSnapshotVersion
                         << "): " << version.status();
            return false;
        }
        if (*version != kSnapshotVersion) {
            LOG(WARNING) << "media: unsupported snapshot version " << *version << " (expected "
                         << kSnapshotVersion << ")";
            return false;
        }
        const absl::StatusOr<uint32_t> rx_size = archive::ReadOneValue<uint32_t>(reader);
        if (!rx_size.ok()) {
            LOG(WARNING) << "media: failed to read receive buffer size in snapshot: "
                         << rx_size.status();
            return false;
        }
        if (*rx_size > wire::kMaxRequestSize) {
            LOG(WARNING) << "media: invalid receive buffer size " << *rx_size
                         << " in snapshot (max " << wire::kMaxRequestSize << ")";
            return false;
        }
        std::vector<uint8_t> loaded_rx(*rx_size);
        if (*rx_size > 0) {
            if (const absl::Status status = reader.Read(loaded_rx.data(), *rx_size); !status.ok()) {
                LOG(WARNING) << "media: truncated receive buffer in snapshot: " << status;
                return false;
            }
        }
        if (const absl::Status status = core_.Load(reader); !status.ok()) {
            LOG(WARNING) << "media: corrupt decoder snapshot: " << status;
            return false;
        }
        receive_buffer_ = std::move(loaded_rx);
        return true;
    }

    void OnRestore() override { StartDecoderThread(); }

  private:
    // Called when the host gives up on the connection: the framework does
    // not deliver OnClose() for a host-initiated close.
    void CloseFromHost() {
        receive_buffer_.clear();
        StopDecoderThread();
        Socket()->Close();
    }

    static bool NeedsColorBufferRead(const Request& request) {
        const MediaCodecType codec = MediaCodecCore::CodecTypeOf(request.metadata);
        const MediaOperation op = MediaCodecCore::OperationOf(request.metadata);
        if (!IsEncoder(codec) || op != MediaOperation::DecodeImage || !request.payload.empty()) {
            return false;
        }
        return VideoEncoderPingInfoParser::RequestsColorBufferRead(request.params.data());
    }

    static size_t EffectiveRequestBytes(const Request& request, bool needs_cb_read) {
        if (!needs_cb_read) {
            return request.payload.size();
        }
        const VideoEncoderPingInfoParser::ColorBufferReadParams cb =
                VideoEncoderPingInfoParser::ParseColorBufferReadParams(request.params.data());
        if (cb.resource_id == 0U || cb.buf_width == 0U || cb.buf_height == 0U ||
            cb.transfer_size == 0U || cb.transfer_size > kMaxColorBufferReadSize) {
            return 0U;
        }
        return cb.transfer_size;
    }

    // Admits `request` once against `kMaxQueuedRequests` / `kMaxQueuedBytes`
    // (counting `cb.transfer_size` for encoder ColorBuffer reads as well as any
    // in-flight ColorBuffer read) and routes it to `pending_reads_` when a
    // QEMU-loop readback is required (or earlier reads are still pending / in
    // flight) or directly to `queue_` otherwise. Rejected overflow requests are
    // recorded on the newest admitted request so `kStatusQueueFull` is always
    // delivered in strict FIFO order without O(N) memory growth.
    void RouteIncoming(Request request) {
        const bool needs_cb_read = NeedsColorBufferRead(request);
        const size_t effective_bytes = EffectiveRequestBytes(request, needs_cb_read);
        bool full = false;
        bool routed_to_qemu = false;
        {
            absl::MutexLock lock(&mutex_);
            if (closed_) {
                return;
            }
            const size_t total_requests =
                    pending_reads_.size() + (reading_incoming_ ? 1U : 0U) + queue_.size();
            const size_t total_bytes = pending_read_bytes_ + in_flight_read_bytes_ + queued_bytes_;
            if (total_requests >= kMaxQueuedRequests ||
                (total_requests > 0U && total_bytes + effective_bytes > kMaxQueuedBytes)) {
                full = true;
                if (!pending_reads_.empty()) {
                    ++pending_reads_.back().trailing_queue_full;
                } else if (reading_incoming_) {
                    ++in_flight_read_trailing_queue_full_;
                } else if (!queue_.empty()) {
                    ++queue_.back().trailing_queue_full;
                }
            } else {
                request.accounted_bytes = effective_bytes;
                if (needs_cb_read || reading_incoming_ || !pending_reads_.empty()) {
                    pending_read_bytes_ += effective_bytes;
                    pending_reads_.push_back(std::move(request));
                    routed_to_qemu = true;
                } else {
                    queued_bytes_ += effective_bytes;
                    queue_.push_back(std::move(request));
                }
            }
        }
        if (full) {
            LOG_EVERY_N_SEC(WARNING, 5)
                    << "media: more than " << kMaxQueuedRequests << " requests or "
                    << (kMaxQueuedBytes >> 20) << " MiB in flight, rejecting with status "
                    << wire::kStatusQueueFull;
            return;
        }
        if (routed_to_qemu) {
            qemu_loop_
                    ->Post([weak = weak_from_this()] {
                        if (const auto self = weak.lock()) {
                            self->FlushIncomingReads();
                        }
                    })
                    .IgnoreError();
        }
    }

    // Reads ColorBuffers for requests parked in pending_reads_ and transfers
    // already-admitted requests to queue_, in order. QEMU loop, or the QEMU
    // thread inside SaveToSnapshot().
    void FlushIncomingReads() ABSL_LOCKS_EXCLUDED(read_mutex_, mutex_) {
        absl::MutexLock read_lock(&read_mutex_);
        Request request;
        {
            absl::MutexLock lock(&mutex_);
            if (closed_ || pending_reads_.empty()) {
                reading_incoming_ = false;
                in_flight_read_bytes_ = 0;
                in_flight_read_trailing_queue_full_ = 0;
                return;
            }
            request = std::move(pending_reads_.front());
            pending_reads_.pop_front();
            pending_read_bytes_ -= request.accounted_bytes;
            in_flight_read_bytes_ = request.accounted_bytes;
            in_flight_read_trailing_queue_full_ = request.trailing_queue_full;
            request.trailing_queue_full = 0;
            reading_incoming_ = true;
        }
        for (;;) {
            if (NeedsColorBufferRead(request)) {
                const VideoEncoderPingInfoParser::ColorBufferReadParams cb =
                        VideoEncoderPingInfoParser::ParseColorBufferReadParams(
                                request.params.data());
                if (transfer_ != nullptr && cb.resource_id != 0U && cb.buf_width > 0U &&
                    cb.buf_height > 0U && cb.transfer_size > 0U &&
                    cb.transfer_size <= kMaxColorBufferReadSize) {
                    request.payload.resize(cb.transfer_size);
                    const int32_t rc = transfer_->ReadColorBuffer(
                            cb.resource_id, cb.buf_width, cb.buf_height, /*stride=*/0,
                            request.payload.data(), cb.transfer_size);
                    if (rc == 0) {
                        VideoEncoderPingInfoParser::SetEncodeDataSize(request.params.data(),
                                                                      cb.transfer_size);
                    } else {
                        request.payload.clear();
                        VideoEncoderPingInfoParser::SetEncodeDataSize(request.params.data(), 0);
                    }
                } else {
                    VideoEncoderPingInfoParser::SetEncodeDataSize(request.params.data(), 0);
                }
            }
            Request next_request;
            {
                absl::MutexLock lock(&mutex_);
                if (closed_) {
                    reading_incoming_ = false;
                    in_flight_read_bytes_ = 0;
                    in_flight_read_trailing_queue_full_ = 0;
                    return;
                }
                request.accounted_bytes = request.payload.size();
                request.trailing_queue_full = in_flight_read_trailing_queue_full_;
                in_flight_read_bytes_ = 0;
                in_flight_read_trailing_queue_full_ = 0;
                queued_bytes_ += request.accounted_bytes;
                queue_.push_back(std::move(request));
                if (pending_reads_.empty()) {
                    reading_incoming_ = false;
                    return;
                }
                next_request = std::move(pending_reads_.front());
                pending_reads_.pop_front();
                pending_read_bytes_ -= next_request.accounted_bytes;
                in_flight_read_bytes_ = next_request.accounted_bytes;
                in_flight_read_trailing_queue_full_ = next_request.trailing_queue_full;
                next_request.trailing_queue_full = 0;
            }
            request = std::move(next_request);
        }
    }

    // --- Decoder thread -----------------------------------------------------

    void StartDecoderThread() {
        absl::MutexLock lock(&mutex_);
        if (thread_.joinable() || closed_) {
            return;
        }
        stop_ = false;
        thread_ = std::thread([this] { DecoderThreadMain(); });
    }

    // Safe from any thread except the decoder thread. Idempotent.
    void StopDecoderThread() {
        std::thread thread;
        {
            absl::MutexLock lock(&mutex_);
            closed_ = true;
            stop_ = true;
            pending_reads_.clear();
            pending_read_bytes_ = 0;
            in_flight_read_bytes_ = 0;
            in_flight_read_trailing_queue_full_ = 0;
            queue_.clear();
            queued_bytes_ = 0;
            outgoing_.clear();
            thread = std::move(thread_);
        }
        if (thread.joinable()) {
            thread.join();
        }
    }

    bool HasWork() const ABSL_EXCLUSIVE_LOCKS_REQUIRED(mutex_) { return stop_ || !queue_.empty(); }

    bool IsIdle() const ABSL_EXCLUSIVE_LOCKS_REQUIRED(mutex_) {
        return !busy_ && !reading_incoming_ && pending_reads_.empty() &&
               (queue_.empty() || !thread_.joinable());
    }

    void DecoderThreadMain() {
        for (;;) {
            Request request;
            {
                absl::MutexLock lock(&mutex_);
                mutex_.Await(absl::Condition(this, &MediaDevice::HasWork));
                if (stop_) {
                    return;
                }
                request = std::move(queue_.front());
                queue_.pop_front();
                queued_bytes_ -= request.accounted_bytes;
                busy_ = true;
            }
            Process(request);
            absl::MutexLock lock(&mutex_);
            busy_ = false;
        }
    }

    // Runs one request through the core and dispatches its response.
    void Process(const Request& request) {
        if (scratch_ == nullptr) {
            // Uninitialized on purpose: only the pages a stream touches are
            // ever committed.
            scratch_.reset(new uint8_t[kScratchSize]);
        }
        const MediaCodecType codec = MediaCodecCore::CodecTypeOf(request.metadata);
        const MediaOperation op = MediaCodecCore::OperationOf(request.metadata);
        const uint32_t slot = MediaCodecCore::SlotOf(request.metadata);
        if (slot >= MediaCodecCore::kNumSlots || op >= MediaOperation::Max ||
            codec >= MediaCodecType::Max) {
            LOG(ERROR) << "media: invalid request metadata 0x" << std::hex << request.metadata;
            Dispatch(std::nullopt, BuildResponse(wire::kStatusInvalidRequest, nullptr, nullptr, 0),
                     request.trailing_queue_full);
            return;
        }
        const size_t slot_offset = static_cast<size_t>(slot) * MediaCodecCore::kSlotSize;
        uint8_t* slot_ptr = scratch_.get() + slot_offset;
        std::memset(slot_ptr, 0, kSlotHeaderSize);
        std::memcpy(slot_ptr, request.params.data(), wire::kParamsSize);

        if (op == MediaOperation::DecodeImage) {
            const uint64_t size = ReadAt<uint64_t>(slot_ptr, kDecodeDataSizeField);
            if (size > request.payload.size()) {
                LOG(ERROR) << "media: DecodeImage size " << size << " exceeds payload of "
                           << request.payload.size() << " bytes";
                Dispatch(std::nullopt,
                         BuildResponse(wire::kStatusInvalidRequest, nullptr, nullptr, 0),
                         request.trailing_queue_full);
                return;
            }
            if (!request.payload.empty()) {
                std::memcpy(scratch_.get() + kInputAreaOffset, request.payload.data(),
                            request.payload.size());
            }
            // The guest wrote its own local offset; point the parser at the
            // input area (offsets are slot relative).
            WriteAt<uint64_t>(slot_ptr, kDecodeDataOffsetField, kInputAreaOffset - slot_offset);
            if (IsEncoder(codec)) {
                VideoEncoderPingInfoParser::SetEncodeInlineOutputOffset(
                        slot_ptr, kOutputAreaOffset - slot_offset);
            }
        } else if (!request.payload.empty()) {
            LOG(ERROR) << "media: unexpected payload of " << request.payload.size()
                       << " bytes for operation " << static_cast<int>(op);
            Dispatch(std::nullopt, BuildResponse(wire::kStatusInvalidRequest, nullptr, nullptr, 0),
                     request.trailing_queue_full);
            return;
        }
        if (op == MediaOperation::GetImage) {
            // Decoded frames / encoded packets go to the output area (offsets
            // are slot relative).
            if (IsEncoder(codec)) {
                VideoEncoderPingInfoParser::SetGetPacketOutputOffset(
                        slot_ptr, kOutputAreaOffset - slot_offset);
                // Seed the return block with "empty" (1) so an ignored ping
                // (unknown session) never reads as status 0.
                VideoEncoderPingInfoParser::WriteStatus(slot_ptr, 1);
            } else {
                const bool is_vpx = IsVpx(codec);
                WriteAt<uint64_t>(slot_ptr, is_vpx ? kVpxOutputOffsetField : kH264OutputOffsetField,
                                  kOutputAreaOffset - slot_offset);
                // Seed the return block with "no frame" (VPX: err 1,
                // H.264 / HEVC: Err::NoDecodedFrame): a ping the core ignores
                // (unknown codec id) must not read as a 0x0 frame with err 0.
                WriteAt<int32_t>(
                        slot_ptr + kReturnBlockOffset, 0,
                        is_vpx ? 1 : static_cast<int32_t>(MediaH264Decoder::Err::NoDecodedFrame));
            }
        }

        core_.HandlePing(request.metadata, scratch_.get(), kScratchSize);

        std::optional<PendingNv12Frame> frame = sink_.TakePendingFrame();
        const uint8_t* ret = slot_ptr + kReturnBlockOffset;
        const uint8_t* output = nullptr;
        uint32_t output_len = 0;
        if (op == MediaOperation::DecodeImage && IsEncoder(codec) && !frame.has_value()) {
            const uint32_t inline_pkt_size =
                    VideoEncoderPingInfoParser::ReadEncodeInlinePacketSize(ret);
            if (inline_pkt_size > 0 && inline_pkt_size <= kMaxResponseOutput) {
                output = scratch_.get() + kOutputAreaOffset;
                output_len = inline_pkt_size;
            }
        }
        if (op == MediaOperation::GetImage && !frame.has_value()) {
            if (IsEncoder(codec)) {
                const uint32_t pkt_size = VideoEncoderPingInfoParser::ReadGetPacketSize(ret);
                if (pkt_size > 0 && pkt_size <= kMaxResponseOutput) {
                    output = scratch_.get() + kOutputAreaOffset;
                    output_len = pkt_size;
                }
            } else {
                // The frame was copied to the output area: return it to the guest.
                uint32_t width = 0;
                uint32_t height = 0;
                uint32_t fmt = 0;
                int32_t ret_size = 0;
                bool have_frame = false;
                if (IsVpx(codec)) {
                    have_frame = ReadAt<int32_t>(ret, 0) == 0;
                    fmt = ReadAt<uint32_t>(ret, 8);
                    width = ReadAt<uint32_t>(ret, 16);
                    height = ReadAt<uint32_t>(ret, 24);
                } else {
                    ret_size = ReadAt<int32_t>(ret, 0);
                    have_frame = ret_size > 0;
                    width = ReadAt<uint32_t>(ret, 8);
                    height = ReadAt<uint32_t>(ret, 16);
                }
                if (have_frame) {
                    const size_t i42016_size = goldfish::media::I42016FrameSize(width, height);
                    const bool is_16bit =
                            (IsVpx(codec) && fmt == goldfish::media::kVpxImgFmtI42016) ||
                            (codec == MediaCodecType::HevcCodec && i42016_size > 0 &&
                             static_cast<size_t>(ret_size) == i42016_size);
                    const size_t size =
                            is_16bit ? i42016_size : goldfish::media::I420FrameSize(width, height);
                    if (size == 0 || size > kMaxResponseOutput) {
                        LOG(ERROR) << "media: decoded frame of " << width << "x" << height
                                   << " does not fit the output area, dropping it";
                    } else {
                        output = scratch_.get() + kOutputAreaOffset;
                        output_len = static_cast<uint32_t>(size);
                    }
                }
            }
        }
        Dispatch(std::move(frame), BuildResponse(wire::kStatusOk, ret, output, output_len),
                 request.trailing_queue_full);
    }

    void SendResponses(std::string_view response, uint64_t trailing_queue_full) const {
        Socket()->Send(response);
        if (trailing_queue_full > 0U) {
            const std::string full_response =
                    BuildResponse(wire::kStatusQueueFull, nullptr, nullptr, 0);
            for (uint64_t i = 0; i < trailing_queue_full; ++i) {
                Socket()->Send(full_response);
            }
        }
    }

    // Sends `response` directly, unless it must wait for GPU work (its own
    // upload, or an earlier one still queued or mid-flush in
    // FlushOutgoing()), in which case it goes through the QEMU loop.
    void Dispatch(std::optional<PendingNv12Frame> frame, std::string response,
                  uint64_t trailing_queue_full) {
        {
            absl::MutexLock lock(&mutex_);
            if (closed_) {
                return;
            }
            if (frame.has_value() || flushing_outgoing_ || !outgoing_.empty()) {
                outgoing_.push_back(
                        Outgoing{std::move(frame), std::move(response), trailing_queue_full});
                qemu_loop_
                        ->Post([weak = weak_from_this()] {
                            if (const auto self = weak.lock()) {
                                self->FlushOutgoing();
                            }
                        })
                        .IgnoreError();
                return;
            }
        }
        SendResponses(response, trailing_queue_full);
    }

    // Uploads and sends everything parked in outgoing_, in order. QEMU loop,
    // or the QEMU thread inside SaveToSnapshot().
    void FlushOutgoing() const ABSL_LOCKS_EXCLUDED(flush_mutex_, mutex_) {
        absl::MutexLock flush_lock(&flush_mutex_);
        for (;;) {
            Outgoing item;
            {
                absl::MutexLock lock(&mutex_);
                if (closed_ || outgoing_.empty()) {
                    flushing_outgoing_ = false;
                    return;
                }
                item = std::move(outgoing_.front());
                outgoing_.pop_front();
                flushing_outgoing_ = true;
            }
            if (item.frame.has_value()) {
                Upload(*item.frame);
            }
            SendResponses(item.response, item.trailing_queue_full);
        }
    }

    // --- Uploads (QEMU loop) ----------------------------------------------

    void Upload(const PendingNv12Frame& f) const {
        TransferNv12(f.resource_id, f.width, f.height, f.nv12);
    }

    void TransferNv12(uint32_t resource_id, uint32_t width, uint32_t height,
                      const std::vector<uint8_t>& nv12) const {
        if (nv12.size() > std::numeric_limits<uint32_t>::max()) {
            LOG(ERROR) << "media: NV12 frame size " << nv12.size() << " exceeds 32-bit limit";
            return;
        }
        const int32_t rc = transfer_->TransferNv12(resource_id, width, height, /*stride=*/width,
                                                   nv12.data(), static_cast<uint32_t>(nv12.size()));
        if (rc != 0) {
            // The guest already consumed the GetImage response by the
            // time we know; it keeps whatever the resource held.
            absl::MutexLock lock(&mutex_);
            if (!transfer_failure_logged_) {
                transfer_failure_logged_ = true;
                LOG(ERROR) << "media: uploading a " << width << "x" << height
                           << " frame into virtio-gpu resource " << resource_id << " failed (" << rc
                           << "); the guest shows stale frames";
            }
        }
    }

    async::EventLoop* const qemu_loop_;
    const std::shared_ptr<IImageTransfer> transfer_;

    // Decoder thread state (sink_, core_ and scratch_ are used from the
    // decoder thread while it runs; from the client loop / QEMU thread only
    // while it is idle or stopped).
    VirtioGpuFrameSink sink_;
    MediaCodecCore core_;
    std::unique_ptr<uint8_t[]> scratch_;

    // Client loop only.
    std::vector<uint8_t> receive_buffer_;

    mutable absl::Mutex mutex_;
    std::thread thread_ ABSL_GUARDED_BY(mutex_);
    bool stop_ ABSL_GUARDED_BY(mutex_) = false;
    bool closed_ ABSL_GUARDED_BY(mutex_) = false;
    bool busy_ ABSL_GUARDED_BY(mutex_) = false;
    bool reading_incoming_ ABSL_GUARDED_BY(mutex_) = false;
    std::deque<Request> pending_reads_ ABSL_GUARDED_BY(mutex_);
    size_t pending_read_bytes_ ABSL_GUARDED_BY(mutex_) = 0;  // Effective bytes in pending_reads_.
    size_t in_flight_read_bytes_ ABSL_GUARDED_BY(mutex_) =
            0;  // Effective bytes in ReadColorBuffer.
    uint64_t in_flight_read_trailing_queue_full_ ABSL_GUARDED_BY(mutex_) = 0;
    std::deque<Request> queue_ ABSL_GUARDED_BY(mutex_);
    size_t queued_bytes_ ABSL_GUARDED_BY(mutex_) = 0;  // Payload bytes in queue_.
    mutable bool flushing_outgoing_ ABSL_GUARDED_BY(mutex_) = false;
    mutable std::deque<Outgoing> outgoing_ ABSL_GUARDED_BY(mutex_);
    mutable bool transfer_failure_logged_ ABSL_GUARDED_BY(mutex_) = false;
    // Serializes FlushIncomingReads() / FlushOutgoing() callers so requests
    // and responses stay in order.
    mutable absl::Mutex read_mutex_ ABSL_ACQUIRED_BEFORE(mutex_);
    mutable absl::Mutex flush_mutex_ ABSL_ACQUIRED_BEFORE(mutex_);
};

}  // namespace

// static
void IMediaDevice::RegisterDevice(IConnectorRegistry* registry, async::EventLoop* client_loop,
                                  async::EventLoop* qemu_loop,
                                  std::shared_ptr<IImageTransfer> transfer,
                                  ::goldfish::media::MediaCodecOptions options) {
    registry->RegisterHalDevice(std::string(kServiceName), client_loop, qemu_loop,
                                [qemu_loop, transfer = std::move(transfer),
                                 options = std::move(options)](std::string_view /*args*/) {
                                    return std::make_shared<MediaDevice>(qemu_loop, transfer,
                                                                         options);
                                });
}

}  // namespace goldfish::devices::media
