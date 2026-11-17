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

#include "goldfish/legacy/adb_qemud_pipe_plug.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#include "absl/base/thread_annotations.h"
#include "absl/status/status.h"
#include "absl/synchronization/mutex.h"
#include "absl/time/clock.h"
#include "absl/time/time.h"

#include "android/status/status_matcher_macros.h"
#include "emulator/plugin/legacy/goldfish_pipe/goldfish_pipe.h"
#include "goldfish/adb/adb_message_logger.h"
#include "goldfish/archive/deque_archive.h"
#include "goldfish/async/async_socket.h"
#include "goldfish/async/async_socket_server.h"
#include "goldfish/async/event_loop.h"
#include "goldfish/async/libuv_event_loop.h"
#include "goldfish/async/threaded_event_loop.h"
#include "goldfish/devices/cable/cable.h"
#include "goldfish/devices/connector_registry_impl.h"
#include "goldfish/legacy/adb_qemud_service.h"
#include "goldfish/legacy/common/fake_guest_memory.h"
#include "goldfish/legacy/goldfish_gpu/fake_goldfish_gpu.h"
#include "goldfish/network/endpoint.h"
#include "goldfish/network/ip_address.h"
#include "goldfish/network/ip_endpoint.h"

struct QEMUFile {
    goldfish::archive::DequeArchive archive;
};

extern "C" size_t qemu_get_buffer(  // NOLINT(readability-identifier-naming)
        QEMUFile* f, uint8_t* buf, size_t size) {
    if (f == nullptr || size == 0) {
        return 0;
    }
    const size_t avail = std::min(size, f->archive.Size());
    if (avail > 0 && !f->archive.Read(buf, avail).ok()) {
        return 0;
    }
    return avail;
}

extern "C" void qemu_put_buffer(  // NOLINT(readability-identifier-naming)
        QEMUFile* f, const uint8_t* buf, size_t size) {
    if (f != nullptr && size > 0) {
        f->archive.Write(buf, size);
    }
}

namespace goldfish::legacy {
namespace {

// Deterministic in-memory AsyncSocket implementation running on `loop_`.
class FakeAsyncSocket final : public async::AsyncSocket {
  public:
    explicit FakeAsyncSocket(async::EventLoop* loop) : loop_(loop) {}

    ~FakeAsyncSocket() override { EXPECT_TRUE(closed_); }

    void SetOnReadCallbackNoFlowControl(OnReadCallback on_read) override {
        on_read_ = std::move(on_read);
    }

    void OnFlowControlEvent(bool enable_reading) override ABSL_LOCKS_EXCLUDED(mu_) {
        absl::MutexLock lock(&mu_);
        flow_events_.push_back(enable_reading);
    }

    void SetOnCloseCallback(OnCloseCallback on_close) override { on_close_ = std::move(on_close); }

    void SetOnConnectedCallback(OnConnectCallback on_connected) override {
        on_connected_ = std::move(on_connected);
    }

    absl::Status Send(const char* buffer, size_t buffer_size, OnSendCallback on_send) override
            ABSL_LOCKS_EXCLUDED(mu_) {
        if (closed_) {
            return absl::FailedPreconditionError("socket is closed");
        }
        {
            absl::MutexLock lock(&mu_);
            if (buffer != nullptr && buffer_size > 0) {
                sent_data_.append(buffer, buffer_size);
            }
        }
        if (on_send) {
            on_send(absl::OkStatus());
        }
        return absl::OkStatus();
    }

    void Close() override {
        if (closed_) {
            return;
        }
        closed_ = true;
        if (on_close_) {
            auto cb = std::move(on_close_);
            cb();
        }
    }

    absl::Status Connect() override { return absl::OkStatus(); }

    bool Connected() const override { return !closed_; }

    async::EventLoop* GetLoop() const override { return loop_; }

    void DeliverHostDataOnLoop(std::string_view data) {
        ASSERT_TRUE(loop_->IsOnLoopThread());
        ASSERT_FALSE(closed_);
        ASSERT_TRUE(on_read_ != nullptr);
        on_read_(data, absl::OkStatus());
    }

    void DisconnectFromHostOnLoop() {
        ASSERT_TRUE(loop_->IsOnLoopThread());
        Close();
    }

    std::string SentData() const ABSL_LOCKS_EXCLUDED(mu_) {
        absl::MutexLock lock(&mu_);
        return sent_data_;
    }

    void ClearSentData() ABSL_LOCKS_EXCLUDED(mu_) {
        absl::MutexLock lock(&mu_);
        sent_data_.clear();
    }

    bool IsClosed() const { return closed_; }

  private:
    async::EventLoop* const loop_;
    OnReadCallback on_read_;
    OnCloseCallback on_close_;
    OnConnectCallback on_connected_;
    std::string sent_data_ ABSL_GUARDED_BY(mu_);
    std::vector<bool> flow_events_ ABSL_GUARDED_BY(mu_);
    bool closed_ = false;
    mutable absl::Mutex mu_;
};

class FakeAsyncSocketServer final : public async::AsyncSocketServer {
  public:
    FakeAsyncSocketServer(async::EventLoop* loop, network::Endpoint endpoint,
                          ConnectCallback on_connect)
            : loop_(loop), on_connect_(std::move(on_connect)), endpoint_(std::move(endpoint)) {}

    ~FakeAsyncSocketServer() override { EXPECT_TRUE(closed_); }

    network::Endpoint GetEndpoint() const override { return endpoint_; }

    void Close() override { closed_ = true; }

    async::EventLoop* GetLoop() const override { return loop_; }

    bool IsClosed() const { return closed_; }

    // Simulates an incoming host TCP connection on `loop_`.
    std::shared_ptr<FakeAsyncSocket> SimulateHostConnectOnLoop(bool* accepted_out = nullptr) {
        EXPECT_TRUE(loop_->IsOnLoopThread());
        auto sock = std::make_shared<FakeAsyncSocket>(loop_);
        const bool accepted = !closed_ && on_connect_ && on_connect_(sock);
        if (!accepted) {
            sock->SetOnReadCallbackNoFlowControl(
                    [](std::string_view /*data*/, absl::Status /*status*/) {});
            sock->Close();
        }
        if (accepted_out != nullptr) {
            *accepted_out = accepted;
        }
        return sock;
    }

  private:
    async::EventLoop* const loop_;
    ConnectCallback on_connect_;
    const network::Endpoint endpoint_;
    bool closed_ = false;
};

struct RecordedSnifferState {
    std::string to_guest ABSL_GUARDED_BY(mu);
    std::string to_host ABSL_GUARDED_BY(mu);
    absl::Mutex mu;
};

class RecordingSniffer final : public devices::cable::IDataSniffer {
  public:
    explicit RecordingSniffer(std::shared_ptr<RecordedSnifferState> state)
            : state_(std::move(state)) {}

    void ToSocket(const void* data, size_t data_size) override ABSL_LOCKS_EXCLUDED(state_->mu) {
        absl::MutexLock lock(&state_->mu);
        state_->to_guest.append(static_cast<const char*>(data), data_size);
    }

    void ToPlug(const void* data, size_t data_size) override ABSL_LOCKS_EXCLUDED(state_->mu) {
        absl::MutexLock lock(&state_->mu);
        state_->to_host.append(static_cast<const char*>(data), data_size);
    }

  private:
    std::shared_ptr<RecordedSnifferState> state_;
};

// `arg0` of an ADB AUTH packet.
constexpr uint32_t kAdbAuthToken = 1;
constexpr uint32_t kAdbAuthSignature = 2;
constexpr uint32_t kAdbAuthRsaPublicKey = 3;

// Returns the wire bytes of one ADB packet: the 24-byte header and `payload`.
std::string AdbPacket(uint32_t command, uint32_t arg0, std::string_view payload) {
    const adb::AMessage header{
        .command = command,
        .arg0 = arg0,
        .arg1 = 0,
        .data_length = static_cast<uint32_t>(payload.size()),
        .data_check = 0,
        .magic = command ^ 0xffffffffU,
    };
    std::string packet(sizeof(header), '\0');
    std::memcpy(packet.data(), &header, sizeof(header));
    packet.append(payload);
    return packet;
}

class AdbQemudPipePlugTest : public ::testing::Test {
  protected:
    static constexpr uint64_t kOpenBufGpa = 0x1000;
    static constexpr uint64_t kSignalBufGpa = 0x1800;
    static constexpr uint64_t kCmdBufBaseGpa = 0x2000;
    static constexpr uint64_t kDataBaseGpa = 0x4000;
    static constexpr uint32_t kMaxBufs = 4;

    void SetUp() override {
        client_loop_ =
                async::ThreadedEventLoop::Create(async::LibuvEventLoop::Create("adb_client_loop"));
        qemu_loop_ =
                async::ThreadedEventLoop::Create(async::LibuvEventLoop::Create("adb_qemu_loop"));

        service_ = AdbQemudService::Create(
                client_loop_.get(), /*adb_port=*/5555, /*serial_number=*/5554,
                /*monitor_adb=*/false,
                [this](uint16_t port) ABSL_LOCKS_EXCLUDED(notify_mu_) {
                    absl::MutexLock lock(&notify_mu_);
                    notified_ports_.push_back(port);
                },
                [this](async::EventLoop* loop, const network::Endpoint& endpoint,
                       async::AsyncSocketServer::ConnectCallback on_connect)
                        ABSL_LOCKS_EXCLUDED(
                                server_mu_) -> std::shared_ptr<async::AsyncSocketServer> {
                            absl::MutexLock lock(&server_mu_);
                            attempted_endpoints_.push_back(endpoint);
                            if (fail_all_binds_ ||
                                (fail_ipv4_bind_ &&
                                 std::holds_alternative<network::Ipv4Endpoint>(endpoint))) {
                                return nullptr;
                            }
                            fake_server_ = std::make_shared<FakeAsyncSocketServer>(
                                    loop, endpoint, std::move(on_connect));
                            return fake_server_;
                        });

        RegisterAdbQemudService(registry_, client_loop_.get(), qemu_loop_.get(), service_);
        ASSERT_TRUE(registry_.Listen(5000));

        InitDevice(dev_, mem_ptr_);
    }

    void TearDown() override {
        dev_.reset();
        FlushBothLoops();
        if (service_ != nullptr) {
            service_->Shutdown();
            service_.reset();
        }
        FlushBothLoops();
        qemu_loop_->ShutdownAndWait(::goldfish::async::EventLoop::kDefaultShutdownTimeout)
                .IgnoreError();
        client_loop_->ShutdownAndWait(::goldfish::async::EventLoop::kDefaultShutdownTimeout)
                .IgnoreError();
    }

    void InitDevice(std::unique_ptr<GoldfishPipeDevice>& dev_out, FakeGuestMemory*& mem_ptr_out) {
        auto mem = std::make_unique<FakeGuestMemory>(0x400000);
        mem_ptr_out = mem.get();
        dev_out = std::make_unique<GoldfishPipeDevice>(
                std::move(mem), [this](bool high) { irq_ = high; }, gpu_);
        dev_out->Write(0x24, 4);
        dev_out->Write(kPipeRegOpenBufferHigh, 0);
        dev_out->Write(kPipeRegOpenBuffer, static_cast<uint32_t>(kOpenBufGpa));
        dev_out->Write(kPipeRegSignalBufferHigh, 0);
        dev_out->Write(kPipeRegSignalBuffer, static_cast<uint32_t>(kSignalBufGpa));
        dev_out->Write(kPipeRegSignalBufferCount, 16);
    }

    void FlushBothLoops() {
        for (int i = 0; i < 4; ++i) {
            client_loop_->Flush();
            qemu_loop_->Flush();
        }
    }

    static uint64_t CmdGpaForPipe(int32_t pipe_id) {
        return kCmdBufBaseGpa + static_cast<uint64_t>(pipe_id) * 0x100;
    }

    static uint64_t DataGpaForPipe(int32_t pipe_id) {
        return kDataBaseGpa + static_cast<uint64_t>(pipe_id) * 0x1000;
    }

    static void SetupBuffers(FakeGuestMemory* mem, uint64_t cmd_gpa,
                             const std::vector<GuestIoBuffer>& bufs, uint32_t read_index = 0) {
        const uint64_t ptrs_gpa = cmd_gpa + sizeof(PipeCommandHeader);
        const uint64_t sizes_gpa = ptrs_gpa + static_cast<uint64_t>(kMaxBufs) * sizeof(uint64_t);
        const uint64_t read_index_gpa =
                sizes_gpa + static_cast<uint64_t>(kMaxBufs) * sizeof(uint32_t);
        for (size_t i = 0; i < bufs.size(); ++i) {
            mem->Put<uint64_t>(ptrs_gpa + i * sizeof(uint64_t), bufs[i].gpa);
            mem->Put<uint32_t>(sizes_gpa + i * sizeof(uint32_t), bufs[i].size);
        }
        mem->Put<uint32_t>(read_index_gpa, read_index);
    }

    void OpenGuestAdbPipe(int32_t pipe_id, std::string_view initial_payload = "") {
        OpenGuestAdbPipeOn(*dev_, mem_ptr_, pipe_id, initial_payload);
    }

    void OpenGuestAdbPipeOn(GoldfishPipeDevice& dev, FakeGuestMemory* mem, int32_t pipe_id,
                            std::string_view initial_payload = "") {
        const uint64_t cmd_gpa = CmdGpaForPipe(pipe_id);
        const uint64_t data_gpa = DataGpaForPipe(pipe_id);

        mem->Put(kOpenBufGpa,
                 OpenCommandBuffer{.command_buffer_ptr = cmd_gpa, .rw_params_max_count = kMaxBufs});
        mem->Put(cmd_gpa, PipeCommandHeader{.cmd = kPipeCmdOpen, .id = pipe_id});
        dev.Write(kPipeRegCmd, pipe_id);
        ASSERT_EQ(mem->Get<PipeCommandHeader>(cmd_gpa).status, kPipeStatusOk);

        std::string write_bytes = "pipe:qemud:adb:5555";
        write_bytes.push_back('\0');
        write_bytes.append(initial_payload.data(), initial_payload.size());
        mem->Write(data_gpa, write_bytes.data(), write_bytes.size());

        mem->Put(cmd_gpa,
                 PipeCommandHeader{.cmd = kPipeCmdWrite, .id = pipe_id, .buffers_count = 1});
        SetupBuffers(mem, cmd_gpa, {{data_gpa, static_cast<uint32_t>(write_bytes.size())}});
        dev.Write(kPipeRegCmd, pipe_id);
        ASSERT_EQ(mem->Get<PipeCommandHeader>(cmd_gpa).status,
                  static_cast<int32_t>(write_bytes.size()));
        FlushBothLoops();
    }

    int32_t GuestWrite(int32_t pipe_id, std::string_view data) {
        return GuestWriteOn(*dev_, mem_ptr_, pipe_id, data);
    }

    int32_t GuestWriteOn(GoldfishPipeDevice& dev, FakeGuestMemory* mem, int32_t pipe_id,
                         std::string_view data) {
        const uint64_t cmd_gpa = CmdGpaForPipe(pipe_id);
        const uint64_t data_gpa = DataGpaForPipe(pipe_id);
        mem->Write(data_gpa, data.data(), data.size());
        mem->Put(cmd_gpa,
                 PipeCommandHeader{.cmd = kPipeCmdWrite, .id = pipe_id, .buffers_count = 1});
        SetupBuffers(mem, cmd_gpa, {{data_gpa, static_cast<uint32_t>(data.size())}});
        dev.Write(kPipeRegCmd, pipe_id);
        FlushBothLoops();
        const auto hdr = mem->Get<PipeCommandHeader>(cmd_gpa);
        return (hdr.status == static_cast<int32_t>(data.size())) ? kPipeStatusOk : hdr.status;
    }

    absl::StatusOr<std::string> GuestRead(int32_t pipe_id, size_t max_bytes = 4096) {
        return GuestReadOn(*dev_, mem_ptr_, pipe_id, max_bytes);
    }

    absl::StatusOr<std::string> GuestReadOn(GoldfishPipeDevice& dev, FakeGuestMemory* mem,
                                            int32_t pipe_id, size_t max_bytes = 4096) {
        FlushBothLoops();
        const uint64_t cmd_gpa = CmdGpaForPipe(pipe_id);
        const uint64_t data_gpa = DataGpaForPipe(pipe_id);
        mem->Put(cmd_gpa,
                 PipeCommandHeader{.cmd = kPipeCmdRead, .id = pipe_id, .buffers_count = 1});
        SetupBuffers(mem, cmd_gpa, {{data_gpa, static_cast<uint32_t>(max_bytes)}});
        dev.Write(kPipeRegCmd, pipe_id);
        const auto hdr = mem->Get<PipeCommandHeader>(cmd_gpa);
        if (hdr.status <= 0) {
            return absl::FailedPreconditionError(std::to_string(hdr.status));
        }
        std::string result(hdr.consumed_size, '\0');
        mem->Read(data_gpa, result.data(), result.size());
        return result;
    }

    uint32_t GuestPollOn(GoldfishPipeDevice& dev, FakeGuestMemory* mem, int32_t pipe_id) {
        FlushBothLoops();
        const uint64_t cmd_gpa = CmdGpaForPipe(pipe_id);
        mem->Put(cmd_gpa, PipeCommandHeader{.cmd = kPipeCmdPoll, .id = pipe_id});
        dev.Write(kPipeRegCmd, pipe_id);
        return static_cast<uint32_t>(mem->Get<PipeCommandHeader>(cmd_gpa).status);
    }

    void GuestClose(int32_t pipe_id) {
        const uint64_t cmd_gpa = CmdGpaForPipe(pipe_id);
        mem_ptr_->Put(cmd_gpa, PipeCommandHeader{.cmd = kPipeCmdClose, .id = pipe_id});
        dev_->Write(kPipeRegCmd, pipe_id);
        FlushBothLoops();
    }

    std::shared_ptr<FakeAsyncSocket> ConnectHostClient(bool* accepted_out = nullptr) {
        std::shared_ptr<FakeAsyncSocket> host_sock;
        client_loop_
                ->PostAndWait([this, &host_sock, accepted_out]() ABSL_LOCKS_EXCLUDED(server_mu_) {
                    std::shared_ptr<FakeAsyncSocketServer> srv;
                    {
                        absl::MutexLock lock(&server_mu_);
                        srv = fake_server_;
                    }
                    ASSERT_NE(srv, nullptr);
                    host_sock = srv->SimulateHostConnectOnLoop(accepted_out);
                })
                .IgnoreError();
        FlushBothLoops();
        return host_sock;
    }

    void SendHostData(const std::shared_ptr<FakeAsyncSocket>& sock, std::string_view data) {
        client_loop_->PostAndWait([&sock, data] { sock->DeliverHostDataOnLoop(data); })
                .IgnoreError();
        FlushBothLoops();
    }

    void CloseHostClient(const std::shared_ptr<FakeAsyncSocket>& sock) {
        client_loop_->PostAndWait([&sock] { sock->DisconnectFromHostOnLoop(); }).IgnoreError();
        FlushBothLoops();
    }

    std::vector<uint16_t> NotifiedPorts() const ABSL_LOCKS_EXCLUDED(notify_mu_) {
        absl::MutexLock lock(&notify_mu_);
        return notified_ports_;
    }

    void SetFailIpv4Bind(bool fail) ABSL_LOCKS_EXCLUDED(server_mu_) {
        absl::MutexLock lock(&server_mu_);
        fail_ipv4_bind_ = fail;
    }

    void SetFailAllBinds(bool fail) ABSL_LOCKS_EXCLUDED(server_mu_) {
        absl::MutexLock lock(&server_mu_);
        fail_all_binds_ = fail;
    }

    std::unique_ptr<async::ThreadedEventLoop> client_loop_;
    std::unique_ptr<async::ThreadedEventLoop> qemu_loop_;
    devices::ConnectorRegistry registry_;
    std::shared_ptr<AdbQemudService> service_;

    FakeGoldfishGpu gpu_;
    FakeGuestMemory* mem_ptr_ = nullptr;
    std::unique_ptr<GoldfishPipeDevice> dev_;
    std::shared_ptr<FakeAsyncSocketServer> fake_server_ ABSL_GUARDED_BY(server_mu_);
    std::vector<network::Endpoint> attempted_endpoints_ ABSL_GUARDED_BY(server_mu_);
    std::vector<uint16_t> notified_ports_ ABSL_GUARDED_BY(notify_mu_);
    bool irq_ = false;
    bool fail_ipv4_bind_ ABSL_GUARDED_BY(server_mu_) = false;
    bool fail_all_binds_ ABSL_GUARDED_BY(server_mu_) = false;

    mutable absl::Mutex notify_mu_;
    mutable absl::Mutex server_mu_;
};

TEST_F(AdbQemudPipePlugTest, HandshakeAcceptOkStart) {
    OpenGuestAdbPipe(/*pipe_id=*/1, "accept");
    EXPECT_EQ(NotifiedPorts(), std::vector<uint16_t>{5555});

    bool accepted = false;
    auto host_sock = ConnectHostClient(&accepted);
    ASSERT_TRUE(accepted);

    ASSERT_OK_AND_ASSIGN(std::string ok_reply, GuestRead(1));
    EXPECT_EQ(ok_reply, "ok");

    EXPECT_EQ(GuestWrite(1, "start"), kPipeStatusOk);

    // Bidirectional ADB packet exchange.
    const std::string host_cnxn = "CNXN\x01\x00\x00\x01\x00\x10\x00\x00host::";
    SendHostData(host_sock, host_cnxn);
    ASSERT_OK_AND_ASSIGN(std::string guest_rx, GuestRead(1));
    EXPECT_EQ(guest_rx, host_cnxn);

    const std::string guest_cnxn = "CNXN\x01\x00\x00\x01\x00\x10\x00\x00device::";
    EXPECT_EQ(GuestWrite(1, guest_cnxn), kPipeStatusOk);
    EXPECT_EQ(host_sock->SentData(), guest_cnxn);
}

TEST_F(AdbQemudPipePlugTest, HostDataSentBeforeGuestStartIsBufferedUntilStart) {
    OpenGuestAdbPipe(/*pipe_id=*/1, "accept");

    bool accepted = false;
    auto host_sock = ConnectHostClient(&accepted);
    ASSERT_TRUE(accepted);

    // Host ADB server immediately sends 24-byte A_CNXN before guest writes "start".
    const std::string early_cnxn("CNXN0123456789abcdefghij", 24);
    SendHostData(host_sock, early_cnxn);

    // Guest must read ONLY "ok" first while in kWaitingForGuestStart.
    ASSERT_OK_AND_ASSIGN(std::string ok_reply, GuestRead(1));
    EXPECT_EQ(ok_reply, "ok");
    EXPECT_FALSE(GuestRead(1).ok());

    // Once guest writes "start", buffered early_cnxn is flushed to guest pipe.
    EXPECT_EQ(GuestWrite(1, "start"), kPipeStatusOk);
    ASSERT_OK_AND_ASSIGN(std::string flushed_cnxn, GuestRead(1));
    EXPECT_EQ(flushed_cnxn, early_cnxn);
}

TEST_F(AdbQemudPipePlugTest, CoalescedStartAndPayload) {
    OpenGuestAdbPipe(/*pipe_id=*/1, "accept");

    bool accepted = false;
    auto host_sock = ConnectHostClient(&accepted);
    ASSERT_TRUE(accepted);
    ASSERT_OK_AND_ASSIGN(std::string ok_reply, GuestRead(1));
    EXPECT_EQ(ok_reply, "ok");

    const std::string coalesced = "startCNXN_PAYLOAD_AFTER_START";
    EXPECT_EQ(GuestWrite(1, coalesced), kPipeStatusOk);
    EXPECT_EQ(host_sock->SentData(), "CNXN_PAYLOAD_AFTER_START");
}

TEST_F(AdbQemudPipePlugTest, InvalidAcceptRepliesKo) {
    OpenGuestAdbPipe(/*pipe_id=*/1, "bogus!");
    EXPECT_TRUE(NotifiedPorts().empty());

    ASSERT_OK_AND_ASSIGN(std::string reply, GuestRead(1));
    EXPECT_EQ(reply, "ko");
    EXPECT_TRUE((GuestPollOn(*dev_, mem_ptr_, 1) & kPipePollHup) != 0);
}

TEST_F(AdbQemudPipePlugTest, InvalidStartRepliesKoAndClosesHostSocket) {
    OpenGuestAdbPipe(/*pipe_id=*/1, "accept");

    bool accepted = false;
    auto host_sock = ConnectHostClient(&accepted);
    ASSERT_TRUE(accepted);
    ASSERT_OK_AND_ASSIGN(std::string ok_reply, GuestRead(1));
    EXPECT_EQ(ok_reply, "ok");

    EXPECT_EQ(GuestWrite(1, "wrong"), kPipeStatusOk);
    EXPECT_TRUE(host_sock->IsClosed());
    ASSERT_OK_AND_ASSIGN(std::string ko_reply, GuestRead(1));
    EXPECT_EQ(ko_reply, "ko");
    EXPECT_TRUE((GuestPollOn(*dev_, mem_ptr_, 1) & kPipePollHup) != 0);
}

TEST_F(AdbQemudPipePlugTest, MultiplePipesSequentialConnections) {
    // Pipe 1 accepts and connects.
    OpenGuestAdbPipe(/*pipe_id=*/1, "accept");
    bool accepted1 = false;
    auto host_sock1 = ConnectHostClient(&accepted1);
    ASSERT_TRUE(accepted1);
    ASSERT_OK_AND_ASSIGN(std::string ok1, GuestRead(1));
    EXPECT_EQ(ok1, "ok");
    EXPECT_EQ(GuestWrite(1, "start"), kPipeStatusOk);

    // While no second pipe is waiting yet, an extra host connection is rejected immediately.
    bool accepted_unpaired = true;
    auto unpaired_sock = ConnectHostClient(&accepted_unpaired);
    EXPECT_FALSE(accepted_unpaired);
    EXPECT_TRUE(unpaired_sock->IsClosed());

    // Guest adbd opens Pipe 2 with "accept" while Pipe 1 is still active.
    OpenGuestAdbPipe(/*pipe_id=*/2, "accept");
    // Host ADB server was only notified once at initial listener bind.
    EXPECT_EQ(NotifiedPorts(), std::vector<uint16_t>{5555});

    bool accepted2 = false;
    auto host_sock2 = ConnectHostClient(&accepted2);
    ASSERT_TRUE(accepted2);
    ASSERT_OK_AND_ASSIGN(std::string ok2, GuestRead(2));
    EXPECT_EQ(ok2, "ok");
    EXPECT_EQ(GuestWrite(2, "start"), kPipeStatusOk);

    // Both pipes proxy independently without interfering with each other.
    SendHostData(host_sock1, "from_host_1");
    SendHostData(host_sock2, "from_host_2");
    ASSERT_OK_AND_ASSIGN(std::string rx1, GuestRead(1));
    ASSERT_OK_AND_ASSIGN(std::string rx2, GuestRead(2));
    EXPECT_EQ(rx1, "from_host_1");
    EXPECT_EQ(rx2, "from_host_2");
}

TEST_F(AdbQemudPipePlugTest, LargeHostBurstDeliveredInOrder) {
    OpenGuestAdbPipe(/*pipe_id=*/1, "accept");
    bool accepted = false;
    auto host_sock = ConnectHostClient(&accepted);
    ASSERT_TRUE(accepted);
    ASSERT_OK_AND_ASSIGN(std::string ok_reply, GuestRead(1));
    EXPECT_EQ(ok_reply, "ok");

    constexpr size_t kTotalBytes = size_t{1} << 20;  // 1 MiB
    std::string expected(kTotalBytes, '\0');
    for (size_t i = 0; i < kTotalBytes; ++i) {
        expected[i] = static_cast<char>((i * 131 + 17) & 0xFF);
    }

    // Send first half while in kWaitingForGuestStart, then guest sends "start",
    // then send second half in 64 KiB chunks.
    const size_t half = kTotalBytes / 2;
    SendHostData(host_sock, std::string_view(expected).substr(0, half));
    EXPECT_EQ(GuestWrite(1, "start"), kPipeStatusOk);

    constexpr size_t kChunk = size_t{64} * 1024;
    for (size_t off = half; off < kTotalBytes; off += kChunk) {
        SendHostData(host_sock, std::string_view(expected).substr(off, kChunk));
    }

    std::string received;
    received.reserve(kTotalBytes);
    while (received.size() < kTotalBytes) {
        ASSERT_OK_AND_ASSIGN(std::string part, GuestRead(1, kChunk));
        ASSERT_FALSE(part.empty());
        received.append(part);
    }
    EXPECT_EQ(received, expected);
}

TEST_F(AdbQemudPipePlugTest, GuestCloseWhileWaitingUnregistersAndHostCloseClosesGuestPipe) {
    // 1. Guest opens pipe 1 with "accept", then closes it before any host connects.
    OpenGuestAdbPipe(/*pipe_id=*/1, "accept");
    client_loop_->PostAndWait([this] { EXPECT_EQ(service_->WaitingPipeCountForTesting(), 1U); })
            .IgnoreError();
    GuestClose(1);
    client_loop_->PostAndWait([this] { EXPECT_EQ(service_->WaitingPipeCountForTesting(), 0U); })
            .IgnoreError();

    // 2. Host disconnect while in kWaitingForGuestStart closes the guest pipe.
    OpenGuestAdbPipe(/*pipe_id=*/2, "accept");
    bool accepted2 = false;
    auto host_sock2 = ConnectHostClient(&accepted2);
    ASSERT_TRUE(accepted2);
    ASSERT_OK_AND_ASSIGN(std::string ok2, GuestRead(2));
    EXPECT_EQ(ok2, "ok");
    CloseHostClient(host_sock2);
    EXPECT_TRUE((GuestPollOn(*dev_, mem_ptr_, 2) & kPipePollHup) != 0);

    // 3. Host disconnect while in kProxyingData flushes pending data and closes the guest pipe.
    OpenGuestAdbPipe(/*pipe_id=*/3, "accept");
    bool accepted3 = false;
    auto host_sock3 = ConnectHostClient(&accepted3);
    ASSERT_TRUE(accepted3);
    ASSERT_OK_AND_ASSIGN(std::string ok3, GuestRead(3));
    EXPECT_EQ(ok3, "ok");
    EXPECT_EQ(GuestWrite(3, "start"), kPipeStatusOk);
    SendHostData(host_sock3, "final_bytes");
    CloseHostClient(host_sock3);
    ASSERT_OK_AND_ASSIGN(std::string final_rx, GuestRead(3));
    EXPECT_EQ(final_rx, "final_bytes");
    EXPECT_TRUE((GuestPollOn(*dev_, mem_ptr_, 3) & kPipePollHup) != 0);
}

TEST_F(AdbQemudPipePlugTest, Ipv4ToIpv6FallbackBinding) {
    SetFailIpv4Bind(true);
    OpenGuestAdbPipe(/*pipe_id=*/1, "accept");
    EXPECT_EQ(NotifiedPorts(), std::vector<uint16_t>{5555});

    const std::optional<network::Endpoint> bound = service_->bound_endpoint();
    ASSERT_TRUE(bound.has_value());
    EXPECT_TRUE(std::holds_alternative<network::Ipv6Endpoint>(*bound));
}

TEST_F(AdbQemudPipePlugTest, ListenerBindFailureRepliesKoAndClosesGuestPipe) {
    SetFailAllBinds(true);
    OpenGuestAdbPipe(/*pipe_id=*/1, "accept");
    EXPECT_TRUE(NotifiedPorts().empty());

    ASSERT_OK_AND_ASSIGN(std::string reply, GuestRead(1));
    EXPECT_EQ(reply, "ko");
    EXPECT_TRUE((GuestPollOn(*dev_, mem_ptr_, 1) & kPipePollHup) != 0);
}

TEST_F(AdbQemudPipePlugTest, AdbMonitorSniffsPacketsAfterHandshake) {
    auto sniffer_state = std::make_shared<RecordedSnifferState>();
    auto read_sniffer = [&sniffer_state]() ABSL_LOCKS_EXCLUDED(
                                sniffer_state->mu) -> std::pair<std::string, std::string> {
        absl::MutexLock lock(&sniffer_state->mu);
        return {sniffer_state->to_guest, sniffer_state->to_host};
    };
    service_->SetSnifferFactory([sniffer_state](uint16_t /*host_port*/, uint16_t /*guest_port*/) {
        return std::make_unique<RecordingSniffer>(sniffer_state);
    });

    OpenGuestAdbPipe(/*pipe_id=*/1, "accept");
    bool accepted = false;
    auto host_sock = ConnectHostClient(&accepted);
    ASSERT_TRUE(accepted);

    SendHostData(host_sock, "EARLY_HOST_PACKET");
    ASSERT_OK_AND_ASSIGN(std::string ok_reply, GuestRead(1));
    EXPECT_EQ(ok_reply, "ok");

    // Handshake bytes ("accept", "ok") must not appear in sniffer output.
    {
        auto [to_guest, to_host] = read_sniffer();
        EXPECT_TRUE(to_guest.empty());
        EXPECT_TRUE(to_host.empty());
    }

    EXPECT_EQ(GuestWrite(1, "startGUEST_PACKET_1"), kPipeStatusOk);
    EXPECT_EQ(GuestWrite(1, "_GUEST_PACKET_2"), kPipeStatusOk);
    SendHostData(host_sock, "_LATE_HOST_PACKET");

    {
        auto [to_guest, to_host] = read_sniffer();
        EXPECT_EQ(to_guest, "EARLY_HOST_PACKET_LATE_HOST_PACKET");
        EXPECT_EQ(to_host, "GUEST_PACKET_1_GUEST_PACKET_2");
    }
}

TEST_F(AdbQemudPipePlugTest, SnapshotRestoreMarksPipesHupAndRenotifiesOnNewAccept) {
    // Pipe 1 is actively proxying; Pipe 2 is waiting in kWaitingForHostConnection.
    OpenGuestAdbPipe(/*pipe_id=*/1, "accept");
    bool accepted1 = false;
    auto host_sock1 = ConnectHostClient(&accepted1);
    ASSERT_TRUE(accepted1);
    ASSERT_OK_AND_ASSIGN(std::string ok1, GuestRead(1));
    EXPECT_EQ(ok1, "ok");
    EXPECT_EQ(GuestWrite(1, "start"), kPipeStatusOk);

    OpenGuestAdbPipe(/*pipe_id=*/2, "accept");
    EXPECT_EQ(NotifiedPorts(), std::vector<uint16_t>{5555});

    // Save and restore snapshot: AdbQemudPipePlug does not snapshot pipes, so
    // GoldfishPipeDevice marks both pipes HUP and closes their host sockets.
    archive::DequeArchive snap;
    ASSERT_OK(dev_->Save("snap", snap));
    ASSERT_OK(dev_->PreLoad("snap"));
    ASSERT_OK(dev_->Load("snap", snap));
    ASSERT_OK(dev_->PostLoad("snap"));
    FlushBothLoops();

    EXPECT_TRUE(host_sock1->IsClosed());
    EXPECT_TRUE((GuestPollOn(*dev_, mem_ptr_, 1) & kPipePollHup) != 0);
    EXPECT_TRUE((GuestPollOn(*dev_, mem_ptr_, 2) & kPipePollHup) != 0);

    // When guest adbd opens a new pipe after restore, the host ADB server is re-notified.
    OpenGuestAdbPipe(/*pipe_id=*/3, "accept");
    EXPECT_EQ(NotifiedPorts(), (std::vector<uint16_t>{5555, 5555}));

    bool accepted3 = false;
    auto host_sock3 = ConnectHostClient(&accepted3);
    ASSERT_TRUE(accepted3);
    ASSERT_OK_AND_ASSIGN(std::string ok3, GuestRead(3));
    EXPECT_EQ(ok3, "ok");
    EXPECT_EQ(GuestWrite(3, "start"), kPipeStatusOk);

    SendHostData(host_sock3, "post_restore_ping");
    ASSERT_OK_AND_ASSIGN(std::string rx3, GuestRead(3));
    EXPECT_EQ(rx3, "post_restore_ping");
}

TEST_F(AdbQemudPipePlugTest, ConcurrentPipeActivityAndServiceShutdown) {
    OpenGuestAdbPipe(/*pipe_id=*/1, "accept");
    bool accepted1 = false;
    auto host_sock1 = ConnectHostClient(&accepted1);
    ASSERT_TRUE(accepted1);
    ASSERT_OK_AND_ASSIGN(std::string ok1, GuestRead(1));
    EXPECT_EQ(ok1, "ok");
    EXPECT_EQ(GuestWrite(1, "start"), kPipeStatusOk);

    OpenGuestAdbPipe(/*pipe_id=*/2, "accept");

    std::atomic<bool> start_barrier{false};
    std::thread host_sender([this, &start_barrier, &host_sock1] {
        while (!start_barrier.load(std::memory_order_acquire)) {
        }
        for (int i = 0; i < 64; ++i) {
            client_loop_
                    ->Post([host_sock1] {
                        if (!host_sock1->IsClosed()) {
                            host_sock1->DeliverHostDataOnLoop("burst_pkt");
                        }
                    })
                    .IgnoreError();
        }
    });

    std::thread endpoint_reader([this, &start_barrier] {
        while (!start_barrier.load(std::memory_order_acquire)) {
        }
        for (int i = 0; i < 128; ++i) {
            (void)service_->bound_endpoint();
            (void)service_->listen_port();
        }
    });

    std::thread shutdown_caller([this, &start_barrier] {
        while (!start_barrier.load(std::memory_order_acquire)) {
        }
        service_->Shutdown();
    });

    start_barrier.store(true, std::memory_order_release);
    host_sender.join();
    endpoint_reader.join();
    shutdown_caller.join();

    FlushBothLoops();
    EXPECT_TRUE(host_sock1->IsClosed());
    EXPECT_TRUE((GuestPollOn(*dev_, mem_ptr_, 1) & kPipePollHup) != 0);
    EXPECT_TRUE((GuestPollOn(*dev_, mem_ptr_, 2) & kPipePollHup) != 0);
}

// Proxies the ADB authentication handshake between host adb and guest adbd.
class AdbQemudPipePlugAuthTest : public AdbQemudPipePlugTest {
  protected:
    // Pairs the waiting guest pipe `pipe_id` with a new host connection and
    // completes the "ok" / "start" handshake.
    void ConnectHostAndStart(int32_t pipe_id, std::shared_ptr<FakeAsyncSocket>* host_sock) {
        bool accepted = false;
        *host_sock = ConnectHostClient(&accepted);
        ASSERT_TRUE(accepted);
        ASSERT_OK_AND_ASSIGN(std::string ok_reply, GuestRead(pipe_id));
        ASSERT_EQ(ok_reply, "ok");
        ASSERT_EQ(GuestWrite(pipe_id, "start"), kPipeStatusOk);
    }

    const std::string host_cnxn_ = AdbPacket(adb::kAdbCnxn, 0x01000001, "host::features=shell_v2");
    const std::string guest_cnxn_ =
            AdbPacket(adb::kAdbCnxn, 0x01000001, "device::ro.debuggable=0;");
    const std::string token_ = AdbPacket(adb::kAdbAuth, kAdbAuthToken, std::string(20, 't'));
    const std::string signature_ =
            AdbPacket(adb::kAdbAuth, kAdbAuthSignature, std::string(256, 's'));
    const std::string public_key_ =
            AdbPacket(adb::kAdbAuth, kAdbAuthRsaPublicKey, std::string(717, 'k'));
};

TEST_F(AdbQemudPipePlugAuthTest, GuestAuthRetryAfterHostPublicKeyReconnectsHost) {
    OpenGuestAdbPipe(/*pipe_id=*/1, "accept");
    std::shared_ptr<FakeAsyncSocket> host_sock1;
    ASSERT_NO_FATAL_FAILURE(ConnectHostAndStart(1, &host_sock1));
    // Guest adbd opens its next pipe as soon as the previous one got "ok".
    OpenGuestAdbPipe(/*pipe_id=*/2, "accept");

    // adbd cannot read adb_keys yet: it rejects the host's signature and the
    // host falls back to its public key.
    SendHostData(host_sock1, host_cnxn_);
    EXPECT_EQ(GuestWrite(1, token_), kPipeStatusOk);
    SendHostData(host_sock1, signature_);
    EXPECT_EQ(GuestWrite(1, token_), kPipeStatusOk);
    SendHostData(host_sock1, public_key_);
    ASSERT_OK_AND_ASSIGN(std::string guest_rx1, GuestRead(1));
    EXPECT_EQ(guest_rx1, host_cnxn_ + signature_ + public_key_);
    EXPECT_EQ(host_sock1->SentData(), token_ + token_);
    EXPECT_FALSE(host_sock1->IsClosed());

    // The framework attached and adbd asks the host to authenticate again. The
    // host must not see that request: it would answer with its public key again.
    EXPECT_EQ(GuestWrite(1, token_), kPipeStatusOk);
    EXPECT_EQ(host_sock1->SentData(), token_ + token_);
    EXPECT_TRUE(host_sock1->IsClosed());
    EXPECT_TRUE((GuestPollOn(*dev_, mem_ptr_, 1) & kPipePollHup) != 0);

    // Host adb reconnects on its own (it is not notified again) and the new
    // connection is proxied through the waiting pipe.
    EXPECT_EQ(NotifiedPorts(), std::vector<uint16_t>{5555});
    std::shared_ptr<FakeAsyncSocket> host_sock2;
    ASSERT_NO_FATAL_FAILURE(ConnectHostAndStart(2, &host_sock2));
    SendHostData(host_sock2, host_cnxn_);
    EXPECT_EQ(GuestWrite(2, token_), kPipeStatusOk);
    SendHostData(host_sock2, signature_);
    EXPECT_EQ(GuestWrite(2, guest_cnxn_), kPipeStatusOk);
    ASSERT_OK_AND_ASSIGN(std::string guest_rx2, GuestRead(2));
    EXPECT_EQ(guest_rx2, host_cnxn_ + signature_);
    EXPECT_EQ(host_sock2->SentData(), token_ + guest_cnxn_);
    EXPECT_FALSE(host_sock2->IsClosed());
}

TEST_F(AdbQemudPipePlugAuthTest, GuestAuthRetryIsDetectedAcrossSplitAndCoalescedWrites) {
    OpenGuestAdbPipe(/*pipe_id=*/1, "accept");
    bool accepted = false;
    auto host_sock = ConnectHostClient(&accepted);
    ASSERT_TRUE(accepted);
    ASSERT_OK_AND_ASSIGN(std::string ok_reply, GuestRead(1));
    EXPECT_EQ(ok_reply, "ok");

    // Host bytes buffered before "start" and guest bytes that follow "start" in
    // the same write are part of the handshake too.
    SendHostData(host_sock, host_cnxn_);
    EXPECT_EQ(GuestWrite(1, "start" + token_), kPipeStatusOk);
    SendHostData(host_sock, signature_);
    EXPECT_EQ(GuestWrite(1, token_), kPipeStatusOk);
    EXPECT_EQ(host_sock->SentData(), token_ + token_);

    // The public key arrives in chunks that split its header and its payload.
    SendHostData(host_sock, std::string_view(public_key_).substr(0, 10));
    SendHostData(host_sock, std::string_view(public_key_).substr(10, 30));
    SendHostData(host_sock, std::string_view(public_key_).substr(40));
    ASSERT_OK_AND_ASSIGN(std::string guest_rx, GuestRead(1));
    EXPECT_EQ(guest_rx, host_cnxn_ + signature_ + public_key_);
    EXPECT_FALSE(host_sock->IsClosed());

    // adbd writes the packet header and its payload separately. The header alone
    // is forwarded; the payload that completes the request is not.
    constexpr size_t kHeaderSize = sizeof(adb::AMessage);
    EXPECT_EQ(GuestWrite(1, token_.substr(0, kHeaderSize)), kPipeStatusOk);
    EXPECT_FALSE(host_sock->IsClosed());
    EXPECT_EQ(GuestWrite(1, token_.substr(kHeaderSize)), kPipeStatusOk);
    EXPECT_EQ(host_sock->SentData(), token_ + token_ + token_.substr(0, kHeaderSize));
    EXPECT_TRUE(host_sock->IsClosed());
    EXPECT_TRUE((GuestPollOn(*dev_, mem_ptr_, 1) & kPipePollHup) != 0);
}

TEST_F(AdbQemudPipePlugAuthTest, GuestAuthRetryBeforeHostPublicKeyIsForwarded) {
    OpenGuestAdbPipe(/*pipe_id=*/1, "accept");
    std::shared_ptr<FakeAsyncSocket> host_sock;
    ASSERT_NO_FATAL_FAILURE(ConnectHostAndStart(1, &host_sock));

    // The host has two keys and adbd accepts the second one: every token is
    // answered with a signature, so the handshake needs no help.
    SendHostData(host_sock, host_cnxn_);
    EXPECT_EQ(GuestWrite(1, token_), kPipeStatusOk);
    SendHostData(host_sock, signature_);
    EXPECT_EQ(GuestWrite(1, token_), kPipeStatusOk);
    SendHostData(host_sock, signature_);
    EXPECT_EQ(GuestWrite(1, guest_cnxn_), kPipeStatusOk);

    EXPECT_EQ(host_sock->SentData(), token_ + token_ + guest_cnxn_);
    EXPECT_FALSE(host_sock->IsClosed());
}

TEST_F(AdbQemudPipePlugAuthTest, NoHostReconnectAfterGuestAcceptedHostPublicKey) {
    OpenGuestAdbPipe(/*pipe_id=*/1, "accept");
    std::shared_ptr<FakeAsyncSocket> host_sock;
    ASSERT_NO_FATAL_FAILURE(ConnectHostAndStart(1, &host_sock));

    // The host's key is unknown and the user allows it in the guest dialog.
    SendHostData(host_sock, host_cnxn_);
    EXPECT_EQ(GuestWrite(1, token_), kPipeStatusOk);
    SendHostData(host_sock, signature_);
    EXPECT_EQ(GuestWrite(1, token_), kPipeStatusOk);
    SendHostData(host_sock, public_key_);
    EXPECT_EQ(GuestWrite(1, guest_cnxn_), kPipeStatusOk);

    // Once the guest is connected nothing it sends counts as an authentication
    // retry, whatever it looks like.
    EXPECT_EQ(GuestWrite(1, token_), kPipeStatusOk);
    EXPECT_EQ(host_sock->SentData(), token_ + token_ + guest_cnxn_ + token_);
    EXPECT_FALSE(host_sock->IsClosed());
}

}  // namespace
}  // namespace goldfish::legacy
