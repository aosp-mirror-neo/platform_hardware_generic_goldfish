// Copyright (C) 2026 The Android Open Source Project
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

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#if defined(__linux__)
#include <unistd.h>
#endif

#include "absl/cleanup/cleanup.h"
#include "absl/status/status.h"
#include "absl/synchronization/notification.h"

#include "android/base/testing/needs_winsock.h"
#include "goldfish/archive/reader.h"
#include "goldfish/archive/writer.h"
#include "goldfish/async/async_socket_server.h"
#include "goldfish/async/libuv_event_loop.h"
#include "goldfish/async/libuv_socket_factory.h"
#include "goldfish/async/testing/fake_async_socket.h"
#include "goldfish/async/testing/test_event_loop.h"
#include "goldfish/async/threaded_event_loop.h"
#include "goldfish/devices/cable/cable.h"
#include "goldfish/network/endpoint.h"
#include "goldfish/network/ip_address.h"
#include "goldfish/network/un_endpoint.h"
#include "goldfish/vsock/clear.h"
#include "goldfish/vsock/connect.h"
#include "goldfish/vsock/vsock_low_level.h"
#include "vsock_port_fwd_internal.h"

struct QEMUFile {
    std::string buffer;
    size_t read_offset = 0;
};

// Runs inside the qemu_put_buffer() stub. In QEMU a put can qemu_fflush() to the
// block layer, which polls the AIO context on the calling thread and so runs
// qemu_loop tasks (e.g. a MarshallingHalSocket flush) re-entrantly.
std::function<void()> g_put_buffer_hook;

// clang-format off
// IWYU pragma: begin_keep
extern "C" {
#include "qemu/osdep.h"
#include "standard-headers/linux/virtio_vsock.h"

size_t qemu_get_buffer(QEMUFile* f, uint8_t* buf, size_t size) {
    if (f == nullptr || f->read_offset >= f->buffer.size()) {
        return 0;
    }
    const size_t avail = std::min(size, f->buffer.size() - f->read_offset);
    std::memcpy(buf, f->buffer.data() + f->read_offset, avail);
    f->read_offset += avail;
    return avail;
}

void qemu_put_buffer(QEMUFile* f, const uint8_t* buf, size_t size) {
    if (f != nullptr && buf != nullptr && size > 0) {
        f->buffer.append(reinterpret_cast<const char*>(buf), size);
    }
    if (g_put_buffer_hook) {
        g_put_buffer_hook();
    }
}
}
// IWYU pragma: end_keep
// clang-format on

namespace goldfish::vsock {
namespace {

using devices::cable::IPlug;
using devices::cable::PlugOrSocket;
using devices::cable::PlugPtr;
using devices::cable::RegisterPlugLoader;
using devices::cable::SocketPtr;

constexpr uint32_t kGuestPort = 5555;
constexpr uint64_t kGuestCid = 3;
constexpr uint64_t kHostCid = 2;
constexpr uint32_t kExpectedHostBufAlloc = 1024 * 1024;

struct CapturedPacket {
    struct virtio_vsock_hdr hdr;
    std::string payload;
};

class SnapshottablePlug : public IPlug {
  public:
    static constexpr const char* kTypeId = "vsock_test_snapshottable_plug";

    explicit SnapshottablePlug(uint32_t tag) : tag_(tag) {}

    void SetSocket(SocketPtr socket) { socket_ = std::move(socket); }
    devices::cable::ISocket* socket() const { return socket_.get(); }
    uint32_t tag() const { return tag_; }
    const std::string& received() const { return received_; }

    void OnConnect() override {}

    SocketPtr OnUnplug() override { return std::move(socket_); }

    bool OnReceive(const void* data, size_t size) override {
        received_.append(static_cast<const char*>(data), size);
        return true;
    }

    bool SupportsLoadingFromSnapshot() const override { return true; }

    TypeId GetSnapshotTypeId() const override { return kTypeId; }

    bool SaveStateToSnapshot(archive::IWriter& writer) const override {
        writer << tag_;
        return true;
    }

    static std::unordered_map<uint32_t, std::shared_ptr<SnapshottablePlug>>& RestoredPlugs() {
        static auto* restored =
                new std::unordered_map<uint32_t, std::shared_ptr<SnapshottablePlug>>();
        return *restored;
    }

    static void EnsureLoaderRegistered() {
        static const bool kRegistered = RegisterPlugLoader(
                kTypeId, [](SocketPtr socket, archive::IReader& reader) -> PlugOrSocket {
                    uint32_t tag = 0;
                    if (!archive::ReadValue(reader, tag).ok()) {
                        return std::move(socket);
                    }
                    auto plug = std::make_shared<SnapshottablePlug>(tag);
                    plug->SetSocket(std::move(socket));
                    RestoredPlugs()[tag] = plug;
                    return PlugPtr(plug);
                });
        (void)kRegistered;
    }

  private:
    uint32_t tag_ = 0;
    SocketPtr socket_;
    std::string received_;
};

class VsockSnapshotFlagsTest : public ::testing::Test {
  protected:
    void SetUp() override {
        SnapshottablePlug::EnsureLoaderRegistered();
        SnapshottablePlug::RestoredPlugs().clear();
        static const GoldfishVirtIOVSockDevAPI kApi = {
            .haveHostToGuestPackets = &VsockSnapshotFlagsTest::OnHaveHostToGuestPackets,
            .sendPacketHostToGuest = &VsockSnapshotFlagsTest::OnSendPacketHostToGuest,
            .haveHostToGuestEvents = &VsockSnapshotFlagsTest::OnHaveHostToGuestEvents,
            .sendEventHostToGuest = &VsockSnapshotFlagsTest::OnSendEventHostToGuest,
        };
        impl_ = goldfish_virtio_vsock_impl_realize(this, &kApi);
    }

    void TearDown() override {
        g_put_buffer_hook = nullptr;
        SnapshottablePlug::RestoredPlugs().clear();
        clear();
        goldfish_virtio_vsock_impl_unrealize(impl_);
    }

    uint32_t CompleteHandshake(uint32_t guest_port, uint32_t guest_buf_alloc) {
        uint32_t host_port = 0;
        for (auto it = packets_.rbegin(); it != packets_.rend(); ++it) {
            if (it->hdr.op == VIRTIO_VSOCK_OP_REQUEST && it->hdr.dst_port == guest_port) {
                host_port = it->hdr.src_port;
                break;
            }
        }
        EXPECT_NE(host_port, 0U);

        struct virtio_vsock_hdr resp = {
            .src_cid = kGuestCid,
            .dst_cid = kHostCid,
            .src_port = guest_port,
            .dst_port = host_port,
            .len = 0,
            .type = VIRTIO_VSOCK_TYPE_STREAM,
            .op = VIRTIO_VSOCK_OP_RESPONSE,
            .flags = 0,
            .buf_alloc = guest_buf_alloc,
            .fwd_cnt = 0,
        };
        goldfish_virtio_vsock_accept_guest_to_host_control(impl_, &resp);
        return host_port;
    }

    static void OnHaveHostToGuestPackets(void* opaque) {
        static_cast<VsockSnapshotFlagsTest*>(opaque)->notify_count_++;
    }

    static VirtIOVSockSendResult OnSendPacketHostToGuest(void* opaque, struct virtio_vsock_hdr* hdr,
                                                         const void* data) {
        auto* self = static_cast<VsockSnapshotFlagsTest*>(opaque);
        if (self->vq_full_) {
            return MakeVirtIOVSockSendResult(/*is_vq_full=*/true, /*need_notify=*/false, 0);
        }
        const size_t len = hdr->len;
        CapturedPacket pkt;
        pkt.hdr = *hdr;
        if (data != nullptr && len > 0) {
            pkt.payload.assign(static_cast<const char*>(data), len);
        }
        self->packets_.push_back(std::move(pkt));
        return MakeVirtIOVSockSendResult(/*is_vq_full=*/false, /*need_notify=*/true, len);
    }

    static void OnHaveHostToGuestEvents(void* /*opaque*/) {}

    static VirtIOVSockSendResult OnSendEventHostToGuest(void* /*opaque*/,
                                                        const struct virtio_vsock_event* /*evt*/) {
        return MakeVirtIOVSockSendResult(false, false, 1);
    }

    void* impl_ = nullptr;
    bool vq_full_ = false;
    size_t notify_count_ = 0;
    std::vector<CapturedPacket> packets_;
};

TEST_F(VsockSnapshotFlagsTest, HighBitSendOpMaskDoesNotCorruptSnapshotStreamViaVarint) {
    auto plug = std::make_shared<SnapshottablePlug>(/*tag=*/101);
    SocketPtr sock = Connect(kGuestPort, plug);
    const uint32_t host_port = CompleteHandshake(kGuestPort, /*guest_buf_alloc=*/0);
    plug->SetSocket(std::move(sock));

    vq_full_ = true;
    const std::string kPayload = "hello";
    plug->socket()->SendAsync(kPayload.data(), kPayload.size());

    QEMUFile snapshot;
    ASSERT_EQ(goldfish_virtio_vsock_impl_save(impl_, &snapshot), 0);

    vq_full_ = false;
    packets_.clear();
    ASSERT_EQ(goldfish_virtio_vsock_impl_load(impl_, &snapshot), 0);

    ASSERT_EQ(SnapshottablePlug::RestoredPlugs().size(), 1U);
    ASSERT_TRUE(SnapshottablePlug::RestoredPlugs().count(101));

    // Grant guest credit and verify the buffered payload is transmitted intact
    // without a phantom varint byte.
    struct virtio_vsock_hdr credit = {
        .src_cid = kGuestCid,
        .dst_cid = kHostCid,
        .src_port = kGuestPort,
        .dst_port = host_port,
        .len = 0,
        .type = VIRTIO_VSOCK_TYPE_STREAM,
        .op = VIRTIO_VSOCK_OP_CREDIT_UPDATE,
        .flags = 0,
        .buf_alloc = 65536,
        .fwd_cnt = 0,
    };
    goldfish_virtio_vsock_accept_guest_to_host_control(impl_, &credit);
    goldfish_virtio_vsock_handle_host_to_guest(impl_);

    std::string transmitted;
    for (const CapturedPacket& pkt : packets_) {
        if (pkt.hdr.op == VIRTIO_VSOCK_OP_RW) {
            transmitted.append(pkt.payload);
        }
    }
    EXPECT_EQ(transmitted, kPayload);
}

TEST_F(VsockSnapshotFlagsTest, MultipleStreamsSavedAndRestored) {
    auto plug1 = std::make_shared<SnapshottablePlug>(/*tag=*/201);
    SocketPtr sock1 = Connect(kGuestPort, plug1);
    (void)CompleteHandshake(kGuestPort, /*guest_buf_alloc=*/65536);
    plug1->SetSocket(std::move(sock1));

    auto plug2 = std::make_shared<SnapshottablePlug>(/*tag=*/202);
    SocketPtr sock2 = Connect(kGuestPort + 1, plug2);
    (void)CompleteHandshake(kGuestPort + 1, /*guest_buf_alloc=*/65536);
    plug2->SetSocket(std::move(sock2));

    QEMUFile snapshot;
    ASSERT_EQ(goldfish_virtio_vsock_impl_save(impl_, &snapshot), 0);

    ASSERT_EQ(goldfish_virtio_vsock_impl_load(impl_, &snapshot), 0);
    EXPECT_EQ(SnapshottablePlug::RestoredPlugs().size(), 2U);
    EXPECT_TRUE(SnapshottablePlug::RestoredPlugs().count(201));
    EXPECT_TRUE(SnapshottablePlug::RestoredPlugs().count(202));
}

TEST_F(VsockSnapshotFlagsTest, SaveDoesNotHoldStateLockWhileWritingToQemuFile) {
    // Regression test for the exit-time -savevm stall at
    // '0000:00:12.0/virtio-goldfish-vsock-base': writing to the QEMUFile under
    // the vsock state lock flushed to disk, which ran a qemu_loop task that
    // called SendAsync() on a stream and so took the same lock again on the
    // QEMU main thread.
    auto plug = std::make_shared<SnapshottablePlug>(/*tag=*/401);
    SocketPtr sock = Connect(kGuestPort, plug);
    (void)CompleteHandshake(kGuestPort, /*guest_buf_alloc=*/65536);
    plug->SetSocket(std::move(sock));

    int reentrant_sends = 0;
    const std::string kPayload = "ping";
    g_put_buffer_hook = [&] {
        ++reentrant_sends;
        plug->socket()->SendAsync(kPayload.data(), kPayload.size());
    };
    absl::Cleanup clear_hook = [] { g_put_buffer_hook = nullptr; };
    QEMUFile snapshot;
    ASSERT_EQ(goldfish_virtio_vsock_impl_save(impl_, &snapshot), 0);
    std::move(clear_hook).Invoke();

    EXPECT_GE(reentrant_sends, 1);
    // The re-entrant send went out to the guest rather than deadlocking.
    EXPECT_TRUE(std::any_of(packets_.begin(), packets_.end(), [&](const CapturedPacket& pkt) {
        return pkt.hdr.op == VIRTIO_VSOCK_OP_RW && pkt.payload == kPayload;
    }));

    ASSERT_EQ(goldfish_virtio_vsock_impl_load(impl_, &snapshot), 0);
    EXPECT_TRUE(SnapshottablePlug::RestoredPlugs().count(401));
}

TEST_F(VsockSnapshotFlagsTest, UnplugBeforeRequestTransmittedDoesNotQueueOrphanShutdown) {
    // Simulate host-to-guest VQ unavailable (e.g. before DRIVER_OK).
    vq_full_ = true;
    for (uint32_t i = 0; i < 5; ++i) {
        SocketPtr sock = Connect(kGuestPort, std::make_shared<SnapshottablePlug>(500 + i));
        sock.reset();
    }
    EXPECT_TRUE(packets_.empty());

    // Once the VQ becomes ready, no orphan OP_SHUTDOWN packets should flush.
    vq_full_ = false;
    EXPECT_EQ(goldfish_virtio_vsock_handle_host_to_guest(impl_), 0);
    EXPECT_TRUE(packets_.empty());

    // Once OP_REQUEST has been transmitted, unplugging still emits OP_SHUTDOWN.
    SocketPtr sock = Connect(kGuestPort, std::make_shared<SnapshottablePlug>(505));
    ASSERT_EQ(packets_.size(), 1U);
    EXPECT_EQ(packets_[0].hdr.op, VIRTIO_VSOCK_OP_REQUEST);
    const uint32_t host_port = packets_[0].hdr.src_port;
    packets_.clear();

    sock.reset();
    ASSERT_EQ(packets_.size(), 1U);
    EXPECT_EQ(packets_[0].hdr.op, VIRTIO_VSOCK_OP_SHUTDOWN);
    EXPECT_EQ(packets_[0].hdr.src_port, host_port);
}

TEST_F(VsockSnapshotFlagsTest, CorruptedSnapshotRejectedGracefully) {
    auto plug = std::make_shared<SnapshottablePlug>(/*tag=*/301);
    SocketPtr sock = Connect(kGuestPort, plug);
    (void)CompleteHandshake(kGuestPort, /*guest_buf_alloc=*/65536);
    plug->SetSocket(std::move(sock));

    QEMUFile valid_snapshot;
    ASSERT_EQ(goldfish_virtio_vsock_impl_save(impl_, &valid_snapshot), 0);

    // Truncated at every possible prefix length must fail cleanly without crashing.
    for (size_t cut = 0; cut < valid_snapshot.buffer.size(); ++cut) {
        QEMUFile truncated;
        truncated.buffer = valid_snapshot.buffer.substr(0, cut);
        EXPECT_NE(goldfish_virtio_vsock_impl_load(impl_, &truncated), 0) << "cut=" << cut;
    }
}

class RecordingPlug : public IPlug {
  public:
    explicit RecordingPlug(std::string* received_out = nullptr) : received_out_(received_out) {}

    void OnConnect() override { connected_ = true; }

    SocketPtr OnUnplug() override { return nullptr; }

    bool OnReceive(const void* data, size_t size) override {
        if (received_out_ != nullptr) {
            received_out_->append(static_cast<const char*>(data), size);
        }
        return true;
    }

    bool SupportsLoadingFromSnapshot() const override { return false; }

  private:
    std::string* received_out_;
    bool connected_ = false;
};

class VsockTest : public ::testing::Test {
  protected:
    void SetUp() override {
        static const GoldfishVirtIOVSockDevAPI kApi = {
            .haveHostToGuestPackets = &VsockTest::OnHaveHostToGuestPackets,
            .sendPacketHostToGuest = &VsockTest::OnSendPacketHostToGuest,
            .haveHostToGuestEvents = &VsockTest::OnHaveHostToGuestEvents,
            .sendEventHostToGuest = &VsockTest::OnSendEventHostToGuest,
        };
        impl_ = goldfish_virtio_vsock_impl_realize(this, &kApi);
    }

    void TearDown() override {
        clear();
        goldfish_virtio_vsock_impl_unrealize(impl_);
    }

    SocketPtr ConnectStream(uint32_t guest_port, uint32_t guest_buf_alloc,
                            std::string* received_out = nullptr) {
        SocketPtr socket = Connect(guest_port, PlugPtr(new RecordingPlug(received_out)));
        uint32_t host_port = 0;
        for (auto it = packets_.rbegin(); it != packets_.rend(); ++it) {
            if (it->hdr.op == VIRTIO_VSOCK_OP_REQUEST && it->hdr.dst_port == guest_port) {
                host_port = it->hdr.src_port;
                break;
            }
        }
        EXPECT_NE(host_port, 0U);

        struct virtio_vsock_hdr resp = {
            .src_cid = kGuestCid,
            .dst_cid = kHostCid,
            .src_port = guest_port,
            .dst_port = host_port,
            .len = 0,
            .type = VIRTIO_VSOCK_TYPE_STREAM,
            .op = VIRTIO_VSOCK_OP_RESPONSE,
            .flags = 0,
            .buf_alloc = guest_buf_alloc,
            .fwd_cnt = 0,
        };
        goldfish_virtio_vsock_accept_guest_to_host_control(impl_, &resp);
        return socket;
    }

    void SendCreditUpdate(uint32_t guest_port, uint32_t host_port, uint32_t buf_alloc,
                          uint32_t fwd_cnt) {
        struct virtio_vsock_hdr credit = {
            .src_cid = kGuestCid,
            .dst_cid = kHostCid,
            .src_port = guest_port,
            .dst_port = host_port,
            .len = 0,
            .type = VIRTIO_VSOCK_TYPE_STREAM,
            .op = VIRTIO_VSOCK_OP_CREDIT_UPDATE,
            .flags = 0,
            .buf_alloc = buf_alloc,
            .fwd_cnt = fwd_cnt,
        };
        goldfish_virtio_vsock_accept_guest_to_host_control(impl_, &credit);
    }

    static void OnHaveHostToGuestPackets(void* opaque) {
        static_cast<VsockTest*>(opaque)->notify_count_++;
    }

    static VirtIOVSockSendResult OnSendPacketHostToGuest(void* opaque, struct virtio_vsock_hdr* hdr,
                                                         const void* data) {
        auto* self = static_cast<VsockTest*>(opaque);
        if (self->vq_bytes_allowance_ == 0 && hdr->len > 0) {
            return MakeVirtIOVSockSendResult(/*is_vq_full=*/true, /*need_notify=*/false, 0);
        }

        const size_t len = hdr->len;
        const size_t sent = std::min(len, self->vq_bytes_allowance_);
        const bool is_vq_full = sent < len;
        if (self->vq_bytes_allowance_ != SIZE_MAX) {
            self->vq_bytes_allowance_ -= sent;
        }

        CapturedPacket pkt;
        pkt.hdr = *hdr;
        pkt.hdr.len = static_cast<uint32_t>(sent);
        if (data != nullptr && sent > 0) {
            pkt.payload.assign(static_cast<const char*>(data), sent);
        }
        self->packets_.push_back(std::move(pkt));
        return MakeVirtIOVSockSendResult(is_vq_full, /*need_notify=*/true, sent);
    }

    static void OnHaveHostToGuestEvents(void* /*opaque*/) {}

    static VirtIOVSockSendResult OnSendEventHostToGuest(void* /*opaque*/,
                                                        const struct virtio_vsock_event* /*evt*/) {
        return MakeVirtIOVSockSendResult(false, false, 1);
    }

    void* impl_ = nullptr;
    size_t vq_bytes_allowance_ = SIZE_MAX;
    size_t notify_count_ = 0;
    std::vector<CapturedPacket> packets_;
};

TEST_F(VsockTest, AdvertisesOneMiBHostReceiveCreditWindow) {
    SocketPtr socket = Connect(kGuestPort, PlugPtr(new RecordingPlug()));
    ASSERT_FALSE(packets_.empty());
    EXPECT_EQ(packets_.front().hdr.buf_alloc, kExpectedHostBufAlloc);
    socket.reset();
}

TEST_F(VsockTest, IdleStreamsDoNotSendSpuriousCreditRequestsOnActiveStreamSend) {
    // Create an unaccepted stream whose guestBufAlloc is still 0.
    SocketPtr idle_socket = Connect(kGuestPort + 1, PlugPtr(new RecordingPlug()));
    ASSERT_FALSE(packets_.empty());
    const uint32_t idle_host_port = packets_.front().hdr.src_port;

    SocketPtr active_socket = ConnectStream(kGuestPort, /*guest_buf_alloc=*/65536);
    packets_.clear();

    const std::string payload = "adb-payload";
    active_socket->SendAsync(payload.data(), payload.size());

    for (const CapturedPacket& pkt : packets_) {
        EXPECT_NE(pkt.hdr.src_port, idle_host_port)
                << "Idle stream emitted spurious packet op=" << pkt.hdr.op;
    }

    active_socket.reset();
    idle_socket.reset();
}

TEST_F(VsockTest, CreditStarvationBuffersWithoutCreditRequestStormAndResumesOnCreditUpdate) {
    SocketPtr socket = ConnectStream(kGuestPort, /*guest_buf_alloc=*/8);
    const uint32_t host_port = packets_.front().hdr.src_port;
    packets_.clear();

    const std::string payload = "0123456789ABCDEF";
    socket->SendAsync(payload.data(), payload.size());

    // First 8 bytes should be sent via OP_RW, and the remaining 8 bytes must
    // be buffered without emitting VIRTIO_VSOCK_OP_CREDIT_REQUEST (which would
    // trigger an OP_CREDIT_REQUEST <-> OP_CREDIT_UPDATE ping-pong storm).
    ASSERT_EQ(packets_.size(), 1U);
    EXPECT_EQ(packets_[0].hdr.op, VIRTIO_VSOCK_OP_RW);
    EXPECT_EQ(packets_[0].payload, "01234567");

    // Repeated host_to_guest virtqueue drains while credit is 0 must not emit
    // spurious OP_CREDIT_REQUEST packets.
    EXPECT_EQ(goldfish_virtio_vsock_handle_host_to_guest(impl_), 0);
    EXPECT_EQ(packets_.size(), 1U);

    packets_.clear();
    SendCreditUpdate(kGuestPort, host_port, /*buf_alloc=*/8, /*fwd_cnt=*/8);
    EXPECT_NE(goldfish_virtio_vsock_handle_host_to_guest(impl_), 0);

    ASSERT_EQ(packets_.size(), 1U);
    EXPECT_EQ(packets_[0].hdr.op, VIRTIO_VSOCK_OP_RW);
    EXPECT_EQ(packets_[0].payload, "89ABCDEF");
    socket.reset();
}

TEST_F(VsockTest, CreditStarvedStreamDoesNotBlockOtherStreamsAndResumesOnPiggybackedRwCredit) {
    SocketPtr starved_socket = ConnectStream(kGuestPort, /*guest_buf_alloc=*/8);
    ASSERT_FALSE(packets_.empty());
    const uint32_t starved_host_port = packets_.back().hdr.src_port;

    SocketPtr active_socket = ConnectStream(kGuestPort + 1, /*guest_buf_alloc=*/65536);
    const uint32_t active_host_port = packets_.back().hdr.src_port;

    SocketPtr idle_socket = ConnectStream(kGuestPort + 2, /*guest_buf_alloc=*/65536);
    packets_.clear();

    // Fill starved_socket's 8-byte credit window and leave 8 bytes buffered.
    const std::string starved_payload = "0123456789ABCDEF";
    starved_socket->SendAsync(starved_payload.data(), starved_payload.size());
    ASSERT_EQ(packets_.size(), 1U);
    EXPECT_EQ(packets_[0].hdr.src_port, starved_host_port);
    EXPECT_EQ(packets_[0].payload, "01234567");
    packets_.clear();

    // Sending on active_socket while starved_socket is credit-starved must
    // deliver active_socket's packet immediately without stalling behind
    // starved_socket or touching idle_socket.
    const std::string active_payload = "active-stream-payload";
    active_socket->SendAsync(active_payload.data(), active_payload.size());
    ASSERT_EQ(packets_.size(), 1U);
    EXPECT_EQ(packets_[0].hdr.src_port, active_host_port);
    EXPECT_EQ(packets_[0].hdr.op, VIRTIO_VSOCK_OP_RW);
    EXPECT_EQ(packets_[0].payload, active_payload);
    packets_.clear();

    // Guest sends an OP_RW packet to starved_socket with piggybacked fwd_cnt=8,
    // reopening its credit window without an explicit OP_CREDIT_UPDATE packet.
    const std::string guest_reply = "ok";
    struct virtio_vsock_hdr rw_hdr = {
        .src_cid = kGuestCid,
        .dst_cid = kHostCid,
        .src_port = kGuestPort,
        .dst_port = starved_host_port,
        .len = static_cast<uint32_t>(guest_reply.size()),
        .type = VIRTIO_VSOCK_TYPE_STREAM,
        .op = VIRTIO_VSOCK_OP_RW,
        .flags = 0,
        .buf_alloc = 8,
        .fwd_cnt = 8,
    };
    void* stream = goldfish_virtio_vsock_accept_guest_to_host_rw_start(impl_, &rw_hdr);
    ASSERT_NE(stream, nullptr);
    const int erase = goldfish_virtio_vsock_accept_guest_to_host_rw(
            impl_, stream, guest_reply.data(), guest_reply.size());
    EXPECT_EQ(erase, 0);
    goldfish_virtio_vsock_accept_guest_to_host_rw_end(impl_, stream, erase);

    EXPECT_NE(goldfish_virtio_vsock_handle_host_to_guest(impl_), 0);
    ASSERT_EQ(packets_.size(), 1U);
    EXPECT_EQ(packets_[0].hdr.src_port, starved_host_port);
    EXPECT_EQ(packets_[0].hdr.op, VIRTIO_VSOCK_OP_RW);
    EXPECT_EQ(packets_[0].hdr.buf_alloc, kExpectedHostBufAlloc);
    EXPECT_EQ(packets_[0].hdr.fwd_cnt, static_cast<uint32_t>(guest_reply.size()));
    EXPECT_EQ(packets_[0].payload, "89ABCDEF");

    // guest_reply (2 bytes) met the scaled threshold for guest_buf_alloc=8
    // (8 / 4 = 2), so OP_CREDIT_UPDATE was queued and suppressed by OP_RW;
    // draining again must emit no leftover standalone OP_CREDIT_UPDATE.
    packets_.clear();
    EXPECT_EQ(goldfish_virtio_vsock_handle_host_to_guest(impl_), 0);
    EXPECT_TRUE(packets_.empty());

    idle_socket.reset();
    active_socket.reset();
    starved_socket.reset();
}

TEST_F(VsockTest, CoalescesHostCreditUpdatesUntilThresholdOrCreditRequestOrOutgoingRw) {
    std::string received;
    SocketPtr socket = ConnectStream(kGuestPort, /*guest_buf_alloc=*/1U << 20, &received);
    const uint32_t host_port = packets_.back().hdr.src_port;
    packets_.clear();

    auto send_guest_rw = [&](std::string_view chunk) {
        struct virtio_vsock_hdr rw_hdr = {
            .src_cid = kGuestCid,
            .dst_cid = kHostCid,
            .src_port = kGuestPort,
            .dst_port = host_port,
            .len = static_cast<uint32_t>(chunk.size()),
            .type = VIRTIO_VSOCK_TYPE_STREAM,
            .op = VIRTIO_VSOCK_OP_RW,
            .flags = 0,
            .buf_alloc = 1U << 20,
            .fwd_cnt = 0,
        };
        void* stream = goldfish_virtio_vsock_accept_guest_to_host_rw_start(impl_, &rw_hdr);
        ASSERT_NE(stream, nullptr);
        const int erase = goldfish_virtio_vsock_accept_guest_to_host_rw(impl_, stream, chunk.data(),
                                                                        chunk.size());
        EXPECT_EQ(erase, 0);
        goldfish_virtio_vsock_accept_guest_to_host_rw_end(impl_, stream, erase);
    };

    // 1. Small 24-byte ADB A_OKAY replies below 256 KiB must not emit standalone
    // OP_CREDIT_UPDATE packets, and outgoing OP_RW piggybacks fwd_cnt and resets
    // the unadvertised byte counter.
    const std::string adb_okay(24, 'K');
    const std::string host_wrte(4096, 'W');
    for (int i = 0; i < 32; ++i) {
        send_guest_rw(adb_okay);
        EXPECT_EQ(goldfish_virtio_vsock_handle_host_to_guest(impl_), 0);
        EXPECT_TRUE(packets_.empty());

        socket->SendAsync(host_wrte.data(), host_wrte.size());
        ASSERT_EQ(packets_.size(), 1U);
        EXPECT_EQ(packets_[0].hdr.op, VIRTIO_VSOCK_OP_RW);
        EXPECT_EQ(packets_[0].hdr.fwd_cnt, static_cast<uint32_t>((i + 1) * adb_okay.size()));
        packets_.clear();
    }

    // 2. Streaming 64 KiB guest->host packets emit OP_CREDIT_UPDATE once 256 KiB
    // of unadvertised RX payload has accumulated.
    const uint32_t base_fwd = static_cast<uint32_t>(32 * adb_okay.size());
    const std::string chunk_64kib(size_t{64} * 1024, 'P');
    for (int i = 0; i < 3; ++i) {
        send_guest_rw(chunk_64kib);
        EXPECT_EQ(goldfish_virtio_vsock_handle_host_to_guest(impl_), 0);
        EXPECT_TRUE(packets_.empty());
    }
    send_guest_rw(chunk_64kib);
    EXPECT_NE(goldfish_virtio_vsock_handle_host_to_guest(impl_), 0);
    ASSERT_EQ(packets_.size(), 1U);
    EXPECT_EQ(packets_[0].hdr.op, VIRTIO_VSOCK_OP_CREDIT_UPDATE);
    EXPECT_EQ(packets_[0].hdr.fwd_cnt, base_fwd + 256U * 1024U);
    packets_.clear();

    // 3. Explicit VIRTIO_VSOCK_OP_CREDIT_REQUEST from guest always gets an
    // immediate OP_CREDIT_UPDATE even below the 256 KiB threshold.
    send_guest_rw(adb_okay);
    EXPECT_EQ(goldfish_virtio_vsock_handle_host_to_guest(impl_), 0);
    EXPECT_TRUE(packets_.empty());

    struct virtio_vsock_hdr req_hdr = {
        .src_cid = kGuestCid,
        .dst_cid = kHostCid,
        .src_port = kGuestPort,
        .dst_port = host_port,
        .len = 0,
        .type = VIRTIO_VSOCK_TYPE_STREAM,
        .op = VIRTIO_VSOCK_OP_CREDIT_REQUEST,
        .flags = 0,
        .buf_alloc = 1U << 20,
        .fwd_cnt = 0,
    };
    goldfish_virtio_vsock_accept_guest_to_host_control(impl_, &req_hdr);
    EXPECT_NE(goldfish_virtio_vsock_handle_host_to_guest(impl_), 0);
    ASSERT_EQ(packets_.size(), 1U);
    EXPECT_EQ(packets_[0].hdr.op, VIRTIO_VSOCK_OP_CREDIT_UPDATE);
    EXPECT_EQ(packets_[0].hdr.fwd_cnt,
              base_fwd + 256U * 1024U + static_cast<uint32_t>(adb_okay.size()));

    socket.reset();
}

TEST_F(VsockTest, AdvertisesCreditBeforeSmallGuestTxWindowStalls) {
    // Android Common Kernels (CVE-2026-23086) cap guest TX credit to
    // min(peer_buf_alloc, guest_buf_alloc) and never send OP_CREDIT_REQUEST.
    constexpr uint32_t kSmallGuestBufAlloc = 64 * 1024;
    std::string received;
    SocketPtr socket = ConnectStream(kGuestPort, kSmallGuestBufAlloc, &received);
    const uint32_t host_port = packets_.back().hdr.src_port;
    packets_.clear();

    const std::string chunk_16kib(size_t{16} * 1024, 'G');
    bool advertised_before_exhaustion = false;
    for (int i = 0; i < 4; ++i) {
        struct virtio_vsock_hdr rw_hdr = {
            .src_cid = kGuestCid,
            .dst_cid = kHostCid,
            .src_port = kGuestPort,
            .dst_port = host_port,
            .len = static_cast<uint32_t>(chunk_16kib.size()),
            .type = VIRTIO_VSOCK_TYPE_STREAM,
            .op = VIRTIO_VSOCK_OP_RW,
            .flags = 0,
            .buf_alloc = kSmallGuestBufAlloc,
            .fwd_cnt = 0,
        };
        void* stream = goldfish_virtio_vsock_accept_guest_to_host_rw_start(impl_, &rw_hdr);
        ASSERT_NE(stream, nullptr);
        const int erase = goldfish_virtio_vsock_accept_guest_to_host_rw(
                impl_, stream, chunk_16kib.data(), chunk_16kib.size());
        EXPECT_EQ(erase, 0);
        goldfish_virtio_vsock_accept_guest_to_host_rw_end(impl_, stream, erase);
        if (goldfish_virtio_vsock_handle_host_to_guest(impl_) != 0 && !packets_.empty() &&
            packets_.back().hdr.op == VIRTIO_VSOCK_OP_CREDIT_UPDATE) {
            advertised_before_exhaustion = true;
            break;
        }
    }
    EXPECT_TRUE(advertised_before_exhaustion);
    socket.reset();
}

TEST_F(VsockTest, AdvertisesCreditWhenGuestShrinksBufAllocBelowUnadvertisedRx) {
    std::string received;
    SocketPtr socket = ConnectStream(kGuestPort, /*guest_buf_alloc=*/1U << 20, &received);
    const uint32_t host_port = packets_.back().hdr.src_port;
    packets_.clear();

    const std::string chunk_100kib(size_t{100} * 1024, 'S');
    struct virtio_vsock_hdr rw_hdr = {
        .src_cid = kGuestCid,
        .dst_cid = kHostCid,
        .src_port = kGuestPort,
        .dst_port = host_port,
        .len = static_cast<uint32_t>(chunk_100kib.size()),
        .type = VIRTIO_VSOCK_TYPE_STREAM,
        .op = VIRTIO_VSOCK_OP_RW,
        .flags = 0,
        .buf_alloc = 1U << 20,
        .fwd_cnt = 0,
    };
    void* stream = goldfish_virtio_vsock_accept_guest_to_host_rw_start(impl_, &rw_hdr);
    ASSERT_NE(stream, nullptr);
    const int erase = goldfish_virtio_vsock_accept_guest_to_host_rw(
            impl_, stream, chunk_100kib.data(), chunk_100kib.size());
    EXPECT_EQ(erase, 0);
    goldfish_virtio_vsock_accept_guest_to_host_rw_end(impl_, stream, erase);
    EXPECT_EQ(goldfish_virtio_vsock_handle_host_to_guest(impl_), 0);
    EXPECT_TRUE(packets_.empty());

    SendCreditUpdate(kGuestPort, host_port, /*buf_alloc=*/64 * 1024, /*fwd_cnt=*/0);
    EXPECT_NE(goldfish_virtio_vsock_handle_host_to_guest(impl_), 0);
    ASSERT_EQ(packets_.size(), 1U);
    EXPECT_EQ(packets_[0].hdr.op, VIRTIO_VSOCK_OP_CREDIT_UPDATE);
    EXPECT_EQ(packets_[0].hdr.fwd_cnt, static_cast<uint32_t>(chunk_100kib.size()));
    socket.reset();
}

TEST_F(VsockTest, SuppressesQueuedCreditUpdateWhenOutgoingRwPiggybacksCredit) {
    // Default Android VSOCK_DEFAULT_BUFFER_SIZE (256 KiB) scales the standalone
    // credit-update threshold to 64 KiB, keeping >= 192 KiB of open headroom.
    constexpr uint32_t kDefaultAndroidGuestBufAlloc = 256 * 1024;
    std::string received;
    SocketPtr socket = ConnectStream(kGuestPort, kDefaultAndroidGuestBufAlloc, &received);
    const uint32_t host_port = packets_.back().hdr.src_port;
    packets_.clear();

    // Buffer an outgoing host->guest OP_RW while the virtqueue is full so
    // will_send_rw is true once virtqueue space reopens.
    vq_bytes_allowance_ = 0;
    const std::string host_payload = "piggyback-credit";
    socket->SendAsync(host_payload.data(), host_payload.size());
    EXPECT_TRUE(packets_.empty());

    // Receive 64 KiB (exactly 25% of 256 KiB) so VIRTIO_VSOCK_OP_CREDIT_UPDATE
    // is queued in sendOpMask alongside the pending outgoing OP_RW.
    const std::string guest_chunk(size_t{64} * 1024, 'R');
    struct virtio_vsock_hdr rw_hdr = {
        .src_cid = kGuestCid,
        .dst_cid = kHostCid,
        .src_port = kGuestPort,
        .dst_port = host_port,
        .len = static_cast<uint32_t>(guest_chunk.size()),
        .type = VIRTIO_VSOCK_TYPE_STREAM,
        .op = VIRTIO_VSOCK_OP_RW,
        .flags = 0,
        .buf_alloc = kDefaultAndroidGuestBufAlloc,
        .fwd_cnt = 0,
    };
    void* stream = goldfish_virtio_vsock_accept_guest_to_host_rw_start(impl_, &rw_hdr);
    ASSERT_NE(stream, nullptr);
    const int erase = goldfish_virtio_vsock_accept_guest_to_host_rw(
            impl_, stream, guest_chunk.data(), guest_chunk.size());
    EXPECT_EQ(erase, 0);
    goldfish_virtio_vsock_accept_guest_to_host_rw_end(impl_, stream, erase);

    // While the virtqueue is still full, OP_RW cannot send any bytes and the
    // queued OP_CREDIT_UPDATE must remain pending rather than being dropped.
    EXPECT_EQ(goldfish_virtio_vsock_handle_host_to_guest(impl_), 0);
    EXPECT_TRUE(packets_.empty());

    // Reopen the virtqueue: OP_CREDIT_UPDATE is suppressed because OP_RW
    // piggybacks buf_alloc and fwd_cnt, and no standalone OP_CREDIT_UPDATE
    // remains queued afterward.
    vq_bytes_allowance_ = SIZE_MAX;
    EXPECT_NE(goldfish_virtio_vsock_handle_host_to_guest(impl_), 0);
    ASSERT_EQ(packets_.size(), 1U);
    EXPECT_EQ(packets_[0].hdr.op, VIRTIO_VSOCK_OP_RW);
    EXPECT_EQ(packets_[0].hdr.buf_alloc, kExpectedHostBufAlloc);
    EXPECT_EQ(packets_[0].hdr.fwd_cnt, static_cast<uint32_t>(guest_chunk.size()));
    EXPECT_EQ(packets_[0].payload, host_payload);

    packets_.clear();
    EXPECT_EQ(goldfish_virtio_vsock_handle_host_to_guest(impl_), 0);
    EXPECT_TRUE(packets_.empty());

    // Verify the VQ-full preservation path explicitly: if OP_RW hits VQ-full
    // (0 bytes sent) and guest credit then drops to 0 before the next drain,
    // the preserved OP_CREDIT_UPDATE is still emitted standalone.
    vq_bytes_allowance_ = 0;
    socket->SendAsync(host_payload.data(), host_payload.size());
    EXPECT_TRUE(packets_.empty());

    stream = goldfish_virtio_vsock_accept_guest_to_host_rw_start(impl_, &rw_hdr);
    ASSERT_NE(stream, nullptr);
    const int erase2 = goldfish_virtio_vsock_accept_guest_to_host_rw(
            impl_, stream, guest_chunk.data(), guest_chunk.size());
    EXPECT_EQ(erase2, 0);
    goldfish_virtio_vsock_accept_guest_to_host_rw_end(impl_, stream, erase2);
    EXPECT_EQ(goldfish_virtio_vsock_handle_host_to_guest(impl_), 0);
    EXPECT_TRUE(packets_.empty());

    // Shrink guest buf_alloc to 0 so will_send_rw becomes false (buf_alloc=0
    // uses the 256 KiB fallback threshold, so SendCreditUpdate itself will not
    // re-queue OP_CREDIT_UPDATE for 64 KiB of unadvertised RX).
    SendCreditUpdate(kGuestPort, host_port, /*buf_alloc=*/0, /*fwd_cnt=*/0);
    EXPECT_NE(goldfish_virtio_vsock_handle_host_to_guest(impl_), 0);
    ASSERT_EQ(packets_.size(), 1U);
    EXPECT_EQ(packets_[0].hdr.op, VIRTIO_VSOCK_OP_CREDIT_UPDATE);
    EXPECT_EQ(packets_[0].hdr.fwd_cnt, static_cast<uint32_t>(2 * guest_chunk.size()));
    socket.reset();
}

TEST_F(VsockTest, PiggybackedRwResetsUnadvertisedRxAndClearsQueuedCreditUpdate) {
    constexpr uint32_t kGuestBufAlloc = 256 * 1024;
    constexpr size_t kThreshold = kGuestBufAlloc / 4;
    SocketPtr socket = ConnectStream(kGuestPort, kGuestBufAlloc);
    const uint32_t host_port = packets_.back().hdr.src_port;
    packets_.clear();

    auto send_guest_rw = [&](const std::string& chunk) {
        struct virtio_vsock_hdr rw_hdr = {
            .src_cid = kGuestCid,
            .dst_cid = kHostCid,
            .src_port = kGuestPort,
            .dst_port = host_port,
            .len = static_cast<uint32_t>(chunk.size()),
            .type = VIRTIO_VSOCK_TYPE_STREAM,
            .op = VIRTIO_VSOCK_OP_RW,
            .flags = 0,
            .buf_alloc = kGuestBufAlloc,
            .fwd_cnt = 0,
        };
        void* stream = goldfish_virtio_vsock_accept_guest_to_host_rw_start(impl_, &rw_hdr);
        ASSERT_NE(stream, nullptr);
        const int erase = goldfish_virtio_vsock_accept_guest_to_host_rw(impl_, stream, chunk.data(),
                                                                        chunk.size());
        EXPECT_EQ(erase, 0);
        goldfish_virtio_vsock_accept_guest_to_host_rw_end(impl_, stream, erase);
    };

    // Reaching the threshold queues OP_CREDIT_UPDATE; the OP_RW sent in the same
    // drain carries fwd_cnt instead.
    send_guest_rw(std::string(kThreshold, 'R'));
    const std::string wrte = "w";
    socket->SendAsync(wrte.data(), wrte.size());
    ASSERT_EQ(packets_.size(), 1U);
    EXPECT_EQ(packets_[0].hdr.op, VIRTIO_VSOCK_OP_RW);
    EXPECT_EQ(packets_[0].hdr.fwd_cnt, static_cast<uint32_t>(kThreshold));
    packets_.clear();

    // The piggybacked fwd_cnt restarted the unadvertised count.
    send_guest_rw(std::string(kThreshold - 1, 'R'));
    EXPECT_EQ(goldfish_virtio_vsock_handle_host_to_guest(impl_), 0);
    EXPECT_TRUE(packets_.empty());

    // No stale OP_CREDIT_UPDATE stays queued: once guest credit is exhausted, a
    // buffered host send must not emit a standalone update.
    const std::string fill(kGuestBufAlloc, 'F');
    socket->SendAsync(fill.data(), fill.size());
    packets_.clear();
    socket->SendAsync(wrte.data(), wrte.size());
    EXPECT_TRUE(packets_.empty());
    socket.reset();
}

TEST_F(VsockTest, ClampsTinyGuestBufAllocThresholdToOneByteWithoutPingPong) {
    constexpr uint32_t kTinyGuestBufAlloc = 2;
    std::string received;
    SocketPtr socket = ConnectStream(kGuestPort, kTinyGuestBufAlloc, &received);
    const uint32_t host_port = packets_.back().hdr.src_port;
    packets_.clear();

    // With 0 unadvertised RX bytes, the 1-byte floor prevents OP_CREDIT_UPDATE
    // ping-pong even when guest_buf_alloc / 4 truncates to 0.
    SendCreditUpdate(kGuestPort, host_port, kTinyGuestBufAlloc, /*fwd_cnt=*/0);
    EXPECT_EQ(goldfish_virtio_vsock_handle_host_to_guest(impl_), 0);
    EXPECT_TRUE(packets_.empty());

    // A single RX byte meets the 1-byte threshold floor and triggers an update.
    const std::string one_byte = "X";
    struct virtio_vsock_hdr rw_hdr = {
        .src_cid = kGuestCid,
        .dst_cid = kHostCid,
        .src_port = kGuestPort,
        .dst_port = host_port,
        .len = static_cast<uint32_t>(one_byte.size()),
        .type = VIRTIO_VSOCK_TYPE_STREAM,
        .op = VIRTIO_VSOCK_OP_RW,
        .flags = 0,
        .buf_alloc = kTinyGuestBufAlloc,
        .fwd_cnt = 0,
    };
    void* stream = goldfish_virtio_vsock_accept_guest_to_host_rw_start(impl_, &rw_hdr);
    ASSERT_NE(stream, nullptr);
    const int erase = goldfish_virtio_vsock_accept_guest_to_host_rw(impl_, stream, one_byte.data(),
                                                                    one_byte.size());
    EXPECT_EQ(erase, 0);
    goldfish_virtio_vsock_accept_guest_to_host_rw_end(impl_, stream, erase);
    EXPECT_NE(goldfish_virtio_vsock_handle_host_to_guest(impl_), 0);
    ASSERT_EQ(packets_.size(), 1U);
    EXPECT_EQ(packets_[0].hdr.op, VIRTIO_VSOCK_OP_CREDIT_UPDATE);
    EXPECT_EQ(packets_[0].hdr.fwd_cnt, 1U);

    packets_.clear();
    SendCreditUpdate(kGuestPort, host_port, kTinyGuestBufAlloc, /*fwd_cnt=*/0);
    EXPECT_EQ(goldfish_virtio_vsock_handle_host_to_guest(impl_), 0);
    EXPECT_TRUE(packets_.empty());
    socket.reset();
}

TEST_F(VsockSnapshotFlagsTest, FirstGuestRxAfterSnapshotLoadAdvertisesCreditImmediately) {
    auto plug = std::make_shared<SnapshottablePlug>(/*tag=*/501);
    SocketPtr sock = Connect(kGuestPort, plug);
    const uint32_t host_port = CompleteHandshake(kGuestPort, /*guest_buf_alloc=*/65536);
    plug->SetSocket(std::move(sock));

    QEMUFile snapshot;
    ASSERT_EQ(goldfish_virtio_vsock_impl_save(impl_, &snapshot), 0);
    packets_.clear();
    ASSERT_EQ(goldfish_virtio_vsock_impl_load(impl_, &snapshot), 0);

    const std::string tiny_chunk = "hi";
    struct virtio_vsock_hdr rw_hdr = {
        .src_cid = kGuestCid,
        .dst_cid = kHostCid,
        .src_port = kGuestPort,
        .dst_port = host_port,
        .len = static_cast<uint32_t>(tiny_chunk.size()),
        .type = VIRTIO_VSOCK_TYPE_STREAM,
        .op = VIRTIO_VSOCK_OP_RW,
        .flags = 0,
        .buf_alloc = 65536,
        .fwd_cnt = 0,
    };
    void* stream = goldfish_virtio_vsock_accept_guest_to_host_rw_start(impl_, &rw_hdr);
    ASSERT_NE(stream, nullptr);
    EXPECT_EQ(goldfish_virtio_vsock_accept_guest_to_host_rw(impl_, stream, tiny_chunk.data(),
                                                            tiny_chunk.size()),
              0);
    goldfish_virtio_vsock_accept_guest_to_host_rw_end(impl_, stream, /*erase_stream=*/0);
    EXPECT_NE(goldfish_virtio_vsock_handle_host_to_guest(impl_), 0);

    ASSERT_EQ(packets_.size(), 1U);
    EXPECT_EQ(packets_[0].hdr.op, VIRTIO_VSOCK_OP_CREDIT_UPDATE);
    EXPECT_EQ(packets_[0].hdr.buf_alloc, kExpectedHostBufAlloc);
    EXPECT_EQ(packets_[0].hdr.fwd_cnt, static_cast<uint32_t>(tiny_chunk.size()));

    // Normal coalescing resumes once the post-restore credit window is advertised.
    packets_.clear();
    stream = goldfish_virtio_vsock_accept_guest_to_host_rw_start(impl_, &rw_hdr);
    ASSERT_NE(stream, nullptr);
    EXPECT_EQ(goldfish_virtio_vsock_accept_guest_to_host_rw(impl_, stream, tiny_chunk.data(),
                                                            tiny_chunk.size()),
              0);
    goldfish_virtio_vsock_accept_guest_to_host_rw_end(impl_, stream, /*erase_stream=*/0);
    EXPECT_EQ(goldfish_virtio_vsock_handle_host_to_guest(impl_), 0);
    EXPECT_TRUE(packets_.empty());
}

TEST_F(VsockTest, VqFullDuringMultiStreamSendResumesRemainingStreamsAndHandlesUnplugWhilePending) {
    SocketPtr socket_a = ConnectStream(kGuestPort, /*guest_buf_alloc=*/65536);
    const uint32_t host_port_a = packets_.back().hdr.src_port;

    SocketPtr socket_b = ConnectStream(kGuestPort + 1, /*guest_buf_alloc=*/65536);
    const uint32_t host_port_b = packets_.back().hdr.src_port;

    SocketPtr socket_c = ConnectStream(kGuestPort + 2, /*guest_buf_alloc=*/65536);
    const uint32_t host_port_c = packets_.back().hdr.src_port;
    packets_.clear();

    // Allow only 4 bytes before the virtqueue reports full.
    vq_bytes_allowance_ = 4;
    const std::string payload_a = "AAAAAAAA";
    const std::string payload_b = "BBBB";
    const std::string payload_c = "CCCC";
    socket_a->SendAsync(payload_a.data(), payload_a.size());
    socket_b->SendAsync(payload_b.data(), payload_b.size());
    socket_c->SendAsync(payload_c.data(), payload_c.size());

    // Only the first 4 bytes of socket_a fit before the virtqueue filled.
    ASSERT_EQ(packets_.size(), 1U);
    EXPECT_EQ(packets_[0].hdr.src_port, host_port_a);
    EXPECT_EQ(packets_[0].payload, "AAAA");
    packets_.clear();

    // Unplug socket_b while it is queued in the middle of the pending list.
    socket_b.reset();
    ASSERT_EQ(packets_.size(), 1U);
    EXPECT_EQ(packets_[0].hdr.src_port, host_port_b);
    EXPECT_EQ(packets_[0].hdr.op, VIRTIO_VSOCK_OP_SHUTDOWN);
    packets_.clear();

    // Reopen virtqueue space and drain: socket_a's remaining 4 bytes and
    // socket_c's 4 bytes must be sent in order, and socket_b's buffered data
    // must not be sent after unplug.
    vq_bytes_allowance_ = SIZE_MAX;
    EXPECT_NE(goldfish_virtio_vsock_handle_host_to_guest(impl_), 0);
    ASSERT_EQ(packets_.size(), 2U);
    EXPECT_EQ(packets_[0].hdr.src_port, host_port_a);
    EXPECT_EQ(packets_[0].hdr.op, VIRTIO_VSOCK_OP_RW);
    EXPECT_EQ(packets_[0].payload, "AAAA");
    EXPECT_EQ(packets_[1].hdr.src_port, host_port_c);
    EXPECT_EQ(packets_[1].hdr.op, VIRTIO_VSOCK_OP_RW);
    EXPECT_EQ(packets_[1].payload, "CCCC");

    socket_c.reset();
    socket_a.reset();
}

class MockAsyncSocketServer : public goldfish::async::AsyncSocketServer {
  public:
    MOCK_METHOD(goldfish::network::Endpoint, GetEndpoint, (), (const, override));
    MOCK_METHOD(void, Close, (), (override));
    MOCK_METHOD(goldfish::async::EventLoop*, GetLoop, (), (const, override));
};

constexpr uint16_t kTestHostPort = 10525;

TEST(VsockPortFwdTest, ResolveForwarderEndpointsOrdersIpv4BeforeIpv6) {
    auto ipv4_endpoints = ResolveForwarderEndpoints("127.0.0.1:10525");
    ASSERT_TRUE(ipv4_endpoints.ok()) << ipv4_endpoints.status();
    ASSERT_FALSE(ipv4_endpoints->empty());
    EXPECT_TRUE(IsIpv4Endpoint(ipv4_endpoints->front()));
    EXPECT_EQ(goldfish::network::ToString(ipv4_endpoints->front()), "[127.0.0.1]:10525");

    auto ipv6_endpoints = ResolveForwarderEndpoints("[::1]:10525");
    if (ipv6_endpoints.ok()) {
        ASSERT_FALSE(ipv6_endpoints->empty());
        EXPECT_FALSE(IsIpv4Endpoint(ipv6_endpoints->front()));
        EXPECT_EQ(goldfish::network::ToString(ipv6_endpoints->front()), "[::1]:10525");
    }

    auto localhost_endpoints = ResolveForwarderEndpoints("localhost:10525");
    ASSERT_TRUE(localhost_endpoints.ok()) << localhost_endpoints.status();
    ASSERT_FALSE(localhost_endpoints->empty());
    EXPECT_TRUE(std::is_partitioned(localhost_endpoints->begin(), localhost_endpoints->end(),
                                    IsIpv4Endpoint));
}

TEST(VsockPortFwdTest, ResolveForwarderEndpointsRejectsInvalidHostname) {
    auto endpoints = ResolveForwarderEndpoints("invalid.host.that.does.not.exist.invalid:10525");
    EXPECT_FALSE(endpoints.ok());
    EXPECT_NE(endpoints.status().message().find("invalid.host.that.does.not.exist.invalid:10525"),
              std::string_view::npos);
}

TEST(VsockPortFwdTest, BindForwarderServerPrefersIpv4WhenAvailable) {
    using ::goldfish::async::testing::MockAsyncSocketFactory;
    using ::goldfish::network::Endpoint;
    using ::goldfish::network::kIPv4LoopbackAddress;
    using ::goldfish::network::kIPv6LoopbackAddress;
    using ::goldfish::network::ToEndpoint;
    using ::testing::_;
    using ::testing::Return;

    auto loop = goldfish::async::testing::TestEventLoop::Create();
    ::testing::NiceMock<MockAsyncSocketFactory> factory;

    const Endpoint ipv4_endpoint = ToEndpoint(kIPv4LoopbackAddress, kTestHostPort);
    const Endpoint ipv6_endpoint = ToEndpoint(kIPv6LoopbackAddress, kTestHostPort);
    const std::vector<Endpoint> endpoints = {ipv4_endpoint, ipv6_endpoint};

    auto mock_ipv4_server = std::make_shared<::testing::NiceMock<MockAsyncSocketServer>>();
    EXPECT_CALL(factory, CreateServer(loop.get(), ipv4_endpoint, _, _))
            .WillOnce(Return(mock_ipv4_server));
    EXPECT_CALL(factory, CreateServer(loop.get(), ipv6_endpoint, _, _)).Times(0);

    auto bound = BindForwarderServer(
            factory, loop.get(), endpoints, kGuestPort,
            [](std::shared_ptr<goldfish::async::AsyncSocket> /*socket*/) { return false; });
    ASSERT_TRUE(bound.ok()) << bound.status();
    EXPECT_EQ(bound->server, mock_ipv4_server);
    EXPECT_EQ(bound->endpoint, ipv4_endpoint);
}

TEST(VsockPortFwdTest, BindForwarderServerFallsBackToIpv6WhenIpv4Fails) {
    using ::goldfish::async::testing::MockAsyncSocketFactory;
    using ::goldfish::network::Endpoint;
    using ::goldfish::network::kIPv4LoopbackAddress;
    using ::goldfish::network::kIPv6LoopbackAddress;
    using ::goldfish::network::ToEndpoint;
    using ::testing::_;
    using ::testing::InSequence;
    using ::testing::Return;

    auto loop = goldfish::async::testing::TestEventLoop::Create();
    ::testing::NiceMock<MockAsyncSocketFactory> factory;

    const Endpoint ipv4_endpoint = ToEndpoint(kIPv4LoopbackAddress, kTestHostPort);
    const Endpoint ipv6_endpoint = ToEndpoint(kIPv6LoopbackAddress, kTestHostPort);
    const std::vector<Endpoint> endpoints = {ipv4_endpoint, ipv6_endpoint};

    auto mock_ipv6_server = std::make_shared<::testing::NiceMock<MockAsyncSocketServer>>();
    {
        InSequence seq;
        EXPECT_CALL(factory, CreateServer(loop.get(), ipv4_endpoint, _, _))
                .WillOnce(Return(nullptr));
        EXPECT_CALL(factory, CreateServer(loop.get(), ipv6_endpoint, _, _))
                .WillOnce(Return(mock_ipv6_server));
    }

    auto bound = BindForwarderServer(
            factory, loop.get(), endpoints, kGuestPort,
            [](std::shared_ptr<goldfish::async::AsyncSocket> /*socket*/) { return false; });
    ASSERT_TRUE(bound.ok()) << bound.status();
    EXPECT_EQ(bound->server, mock_ipv6_server);
    EXPECT_EQ(bound->endpoint, ipv6_endpoint);
}

TEST(VsockPortFwdTest, BindForwarderServerReturnsUnavailableWhenAllEndpointsFail) {
    using ::goldfish::async::testing::MockAsyncSocketFactory;
    using ::goldfish::network::Endpoint;
    using ::goldfish::network::kIPv4LoopbackAddress;
    using ::goldfish::network::kIPv6LoopbackAddress;
    using ::goldfish::network::ToEndpoint;
    using ::testing::_;
    using ::testing::Return;

    auto loop = goldfish::async::testing::TestEventLoop::Create();
    ::testing::NiceMock<MockAsyncSocketFactory> factory;

    const Endpoint ipv4_endpoint = ToEndpoint(kIPv4LoopbackAddress, kTestHostPort);
    const Endpoint ipv6_endpoint = ToEndpoint(kIPv6LoopbackAddress, kTestHostPort);
    const std::vector<Endpoint> endpoints = {ipv4_endpoint, ipv6_endpoint};

    EXPECT_CALL(factory, CreateServer(loop.get(), ipv4_endpoint, _, _)).WillOnce(Return(nullptr));
    EXPECT_CALL(factory, CreateServer(loop.get(), ipv6_endpoint, _, _)).WillOnce(Return(nullptr));

    auto bound = BindForwarderServer(
            factory, loop.get(), endpoints, kGuestPort,
            [](std::shared_ptr<goldfish::async::AsyncSocket> /*socket*/) { return false; });
    EXPECT_EQ(bound.status().code(), absl::StatusCode::kUnavailable);
    EXPECT_NE(bound.status().message().find("[127.0.0.1]:10525"), std::string_view::npos);
    EXPECT_NE(bound.status().message().find("[::1]:10525"), std::string_view::npos);
}

TEST(VsockPortFwdTest, BindForwarderServerRejectsEmptyEndpoints) {
    auto loop = goldfish::async::testing::TestEventLoop::Create();
    ::testing::NiceMock<goldfish::async::testing::MockAsyncSocketFactory> factory;

    auto bound = BindForwarderServer(
            factory, loop.get(), {}, kGuestPort,
            [](std::shared_ptr<goldfish::async::AsyncSocket> /*socket*/) { return false; });
    EXPECT_EQ(bound.status().code(), absl::StatusCode::kInvalidArgument);
}

TEST(VsockPortFwdTest, ShouldProbeGuestPortRespectsWaitForBoot) {
    int boot_checks = 0;
    EXPECT_FALSE(ShouldProbeGuestPort(/*wait_for_boot=*/true, [&] {
        ++boot_checks;
        return false;
    }));
    EXPECT_EQ(boot_checks, 1);

    EXPECT_TRUE(ShouldProbeGuestPort(/*wait_for_boot=*/true, [&] {
        ++boot_checks;
        return true;
    }));
    EXPECT_EQ(boot_checks, 2);

    EXPECT_TRUE(ShouldProbeGuestPort(/*wait_for_boot=*/false, [&] {
        ++boot_checks;
        return false;
    }));
    EXPECT_EQ(boot_checks, 2);
}

TEST(VsockPortFwdTest, BuildForwarderServerAddressFormatsTcpAndUnix) {
    EXPECT_EQ(BuildForwarderServerAddress(nullptr, 5555), "localhost:5555");
    EXPECT_EQ(BuildForwarderServerAddress("", 5555), "localhost:5555");
    EXPECT_EQ(BuildForwarderServerAddress("127.0.0.1", 5555), "127.0.0.1:5555");
    EXPECT_EQ(BuildForwarderServerAddress("unix:/tmp/test.sock", 0), "unix:/tmp/test.sock");
    EXPECT_EQ(BuildForwarderServerAddress("unix:@my_sock:5555", 0), "unix:@my_sock:5555");
}

TEST(VsockPortFwdTest, ResolveForwarderEndpointsParsesUnixFilesystemPath) {
    auto endpoints = ResolveForwarderEndpoints("unix:/tmp/vsock_fwd_test.sock");
    ASSERT_TRUE(endpoints.ok()) << endpoints.status();
    ASSERT_EQ(endpoints->size(), 1U);
    const auto* un_ep = std::get_if<goldfish::network::UnEndpoint>(&endpoints->front());
    ASSERT_NE(un_ep, nullptr);
    EXPECT_EQ(un_ep->Address(), "/tmp/vsock_fwd_test.sock");
    EXPECT_EQ(FormatForwarderEndpoint(endpoints->front()), "unix:/tmp/vsock_fwd_test.sock");
}

TEST(VsockPortFwdTest, ResolveForwarderEndpointsParsesUtf8UnixPath) {
    const std::string utf8_path = "/tmp/vsock_caf\xc3\xa9.sock";
    const std::string address = absl::StrCat("unix:", utf8_path);
    auto endpoints = ResolveForwarderEndpoints(address);
    ASSERT_TRUE(endpoints.ok()) << endpoints.status();
    ASSERT_EQ(endpoints->size(), 1U);
    const auto* un_ep = std::get_if<goldfish::network::UnEndpoint>(&endpoints->front());
    ASSERT_NE(un_ep, nullptr);
    EXPECT_EQ(un_ep->Address(), utf8_path);
    EXPECT_EQ(FormatForwarderEndpoint(endpoints->front()), address);
}

TEST(VsockPortFwdTest, ResolveForwarderEndpointsRejectsEmptyUnixPaths) {
    EXPECT_EQ(ResolveForwarderEndpoints("unix:").status().code(),
              absl::StatusCode::kInvalidArgument);
#if defined(__linux__)
    EXPECT_EQ(ResolveForwarderEndpoints("unix:@").status().code(),
              absl::StatusCode::kInvalidArgument);
#endif
}

#if defined(__linux__)
TEST(VsockPortFwdTest, ResolveAndBindAbstractUnixSocket) {
    const std::string sock_name =
            absl::StrFormat("vsock_port_fwd_test_%d", static_cast<int>(getpid()));
    const std::string address = absl::StrCat("unix:@", sock_name);

    auto endpoints = ResolveForwarderEndpoints(address);
    ASSERT_TRUE(endpoints.ok()) << endpoints.status();
    ASSERT_EQ(endpoints->size(), 1U);
    const auto* un_ep = std::get_if<goldfish::network::UnEndpoint>(&endpoints->front());
    ASSERT_NE(un_ep, nullptr);
    ASSERT_FALSE(un_ep->Address().empty());
    EXPECT_EQ(un_ep->Address()[0], '\0');
    EXPECT_EQ(un_ep->Address().substr(1), sock_name);
    EXPECT_EQ(FormatForwarderEndpoint(endpoints->front()), address);

    auto loop =
            goldfish::async::ThreadedEventLoop::Create(goldfish::async::LibuvEventLoop::Create());
    goldfish::async::LibuvAsyncSocketFactory factory;

    absl::Notification accepted;
    std::shared_ptr<goldfish::async::AsyncSocket> server_conn;
    std::shared_ptr<goldfish::async::AsyncSocketServer> server;
    ASSERT_TRUE(loop->PostAndWait([&]() -> absl::Status {
                        auto bound = BindForwarderServer(
                                factory, loop.get(), *endpoints, kGuestPort,
                                [&](std::shared_ptr<goldfish::async::AsyncSocket> sock) {
                                    server_conn = std::move(sock);
                                    server_conn->SetOnReadCallbackNoFlowControl(
                                            [](std::string_view, absl::Status) {});
                                    accepted.Notify();
                                    return true;
                                });
                        if (!bound.ok()) {
                            return bound.status();
                        }
                        server = std::move(bound->server);
                        return absl::OkStatus();
                    }).ok());

    absl::Notification client_connected;
    std::shared_ptr<goldfish::async::AsyncSocket> client;
    ASSERT_TRUE(loop->PostAndWait([&]() -> absl::Status {
                        client = factory.CreateSocket(loop.get(), endpoints->front());
                        client->SetOnReadCallbackNoFlowControl(
                                [](std::string_view, absl::Status) {});
                        client->SetOnConnectedCallback(
                                [&](goldfish::async::AsyncSocket&, const absl::Status& status) {
                                    EXPECT_TRUE(status.ok()) << status;
                                    client_connected.Notify();
                                });
                        return client->Connect();
                    }).ok());

    ASSERT_TRUE(accepted.WaitForNotificationWithTimeout(absl::Seconds(5)));
    ASSERT_TRUE(client_connected.WaitForNotificationWithTimeout(absl::Seconds(5)));

    loop->PostAndWait([&]() {
            if (client) client->Close();
            if (server_conn) server_conn->Close();
            if (server) server->Close();
        }).IgnoreError();
}
#endif

}  // namespace
}  // namespace goldfish::vsock
