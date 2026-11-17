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

#include <cstdint>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

#include "absl/log/check.h"
#include "absl/log/log.h"
#include "absl/status/status.h"
#include "absl/strings/numbers.h"
#include "absl/synchronization/mutex.h"

#include "goldfish/adb/adb_message_logger.h"
#include "goldfish/async/async_socket.h"
#include "goldfish/async/event_loop.h"
#include "goldfish/devices/connector_registry.h"
#include "goldfish/legacy/adb_qemud_service.h"

namespace goldfish::legacy {

namespace {

// `arg0` of an ADB AUTH packet (ADB_AUTH_* in packages/modules/adb/adb_auth.h).
constexpr uint32_t kAdbAuthToken = 1;
constexpr uint32_t kAdbAuthRsaPublicKey = 3;

}  // namespace

// Detects the authentication retry that leaves host adb `unauthorized` although
// its key is in the guest's adb_keys (b/586232443).
//
// A guest adbd that starts before /data is mounted cannot read adb_keys, so it
// rejects the host's signature and the host falls back to AUTH RSAPUBLICKEY.
// adbd cannot ask the user about that key before the framework attaches; once
// it does, adbd (API 24-29) sends a new AUTH TOKEN on the same connection. Host
// adb has no key left to try on this connection, so it answers with its public
// key again and the guest shows the "Allow USB debugging?" dialog. A new host
// connection starts over with a signature, which adbd can verify by then.
class AdbQemudPipePlug::AuthRetryDetector final : public adb::AdbPacketCallback {
  public:
    enum class Verdict : uint8_t {
        // The guest is still authenticating the host.
        kUndecided,
        // The guest left the AUTH phase, or the traffic is not ADB: stop watching.
        kAuthFinished,
        // The guest asked for authentication again after the host had sent its
        // public key: the host has to reconnect to be able to sign again.
        kReconnectHost,
    };

    AuthRetryDetector()
            : to_guest_(/*prefix=*/"", /*to_guest=*/true, /*verbose=*/false)
            , to_host_(/*prefix=*/"", /*to_guest=*/false, /*verbose=*/false) {
        to_guest_.SetCallback(this);
        to_host_.SetCallback(this);
    }

    AuthRetryDetector(const AuthRetryDetector&) = delete;
    AuthRetryDetector& operator=(const AuthRetryDetector&) = delete;

    Verdict ObserveToGuest(std::string_view data) {
        to_guest_.Observe(data.data(), data.size());
        return verdict_;
    }

    Verdict ObserveToHost(std::string_view data) {
        to_host_.Observe(data.data(), data.size());
        return verdict_;
    }

  private:
    void OnPacket(const adb::AMessage& message, const char* /*data*/, bool to_guest) override {
        if (verdict_ != Verdict::kUndecided) {
            return;
        }
        if (to_guest) {
            if (message.command == adb::kAdbAuth && message.arg0 == kAdbAuthRsaPublicKey) {
                host_sent_public_key_ = true;
            }
            return;
        }
        if (message.command != adb::kAdbAuth) {
            verdict_ = Verdict::kAuthFinished;
        } else if (message.arg0 == kAdbAuthToken && host_sent_public_key_) {
            verdict_ = Verdict::kReconnectHost;
        }
    }

    void OnOutOfSync(const std::string& /*reason*/, bool /*to_guest*/) override {
        if (verdict_ == Verdict::kUndecided) {
            verdict_ = Verdict::kAuthFinished;
        }
    }

    adb::AdbMessageLogger to_guest_;
    adb::AdbMessageLogger to_host_;
    bool host_sent_public_key_ = false;
    Verdict verdict_ = Verdict::kUndecided;
};

uint16_t AdbQemudPipePlug::ParseAdbPort(std::string_view args, uint16_t default_port) {
    if (args.empty()) {
        return default_port;
    }
    uint32_t parsed = 0;
    if (!absl::SimpleAtoi(args, &parsed) || parsed == 0 ||
        parsed > std::numeric_limits<uint16_t>::max()) {
        return default_port;
    }
    return static_cast<uint16_t>(parsed);
}

std::shared_ptr<AdbQemudPipePlug> AdbQemudPipePlug::Create(std::shared_ptr<AdbQemudService> service,
                                                           uint16_t guest_port) {
    return std::make_shared<AdbQemudPipePlug>(Private{}, std::move(service), guest_port);
}

AdbQemudPipePlug::AdbQemudPipePlug(Private, std::shared_ptr<AdbQemudService> service,
                                   uint16_t guest_port)
        : service_(std::move(service)), guest_port_(guest_port) {
    DCHECK(service_ != nullptr);
}

AdbQemudPipePlug::~AdbQemudPipePlug() {
    if (host_socket_ != nullptr) {
        auto socket = std::move(host_socket_);
        if (service_->client_loop()->IsOnLoopThread()) {
            socket->Close();
        } else {
            service_->client_loop()
                    ->Post([socket = std::move(socket)] { socket->Close(); })
                    .IgnoreError();
        }
    }
}

void AdbQemudPipePlug::OnConnect() {
    DCHECK(service_->client_loop()->IsOnLoopThread());
    connected_ = true;
    HandleControlBytes();
}

void AdbQemudPipePlug::OnReceive(std::string_view data) {
    DCHECK(service_->client_loop()->IsOnLoopThread());
    switch (state()) {
    case State::kClosed:
        DCHECK(!connected_);
        DCHECK(host_socket_ == nullptr);
        return;
    case State::kProxyingData:
        if (data.empty()) {
            return;
        }
        ForwardToHost(data);
        return;
    case State::kWaitingForGuestAccept:
    case State::kWaitingForHostConnection:
    case State::kWaitingForGuestStart:
        if (!data.empty()) {
            absl::MutexLock lock(&state_mu_);
            control_buffer_.append(data.data(), data.size());
        }
        if (connected_) {
            HandleControlBytes();
        }
        return;
    }
}

void AdbQemudPipePlug::OnClose() {
    DCHECK(service_->client_loop()->IsOnLoopThread());
    service_->UnregisterPipe(this);
    CloseHostSocket();
    connected_ = false;
    {
        absl::MutexLock lock(&state_mu_);
        control_buffer_.clear();
        state_ = State::kClosed;
    }
    pending_to_guest_.clear();
}

bool AdbQemudPipePlug::BindHostSocket(std::shared_ptr<async::AsyncSocket> host_socket) {
    DCHECK(service_->client_loop()->IsOnLoopThread());
    DCHECK(host_socket != nullptr);
    if (state() != State::kWaitingForHostConnection) {
        host_socket->SetOnReadCallbackNoFlowControl(
                [](std::string_view /*data*/, absl::Status /*status*/) {});
        host_socket->Close();
        return false;
    }

    host_socket_ = std::move(host_socket);
    std::weak_ptr<AdbQemudPipePlug> weak_self = weak_from_this();
    host_socket_->SetOnReadCallbackNoFlowControl(
            [weak_self](std::string_view data, absl::Status status) {
                if (auto self = weak_self.lock()) {
                    self->OnHostRead(data, std::move(status));
                }
            });
    host_socket_->SetOnCloseCallback([weak_self]() {
        if (auto self = weak_self.lock()) {
            self->OnHostClosed();
        }
    });

    SetState(State::kWaitingForGuestStart);
    Socket()->Send(kReplyOk);
    HandleControlBytes();
    return true;
}

void AdbQemudPipePlug::CloseHostSocket() {
    DCHECK(service_->client_loop()->IsOnLoopThread());
    if (host_socket_ != nullptr) {
        auto socket = std::move(host_socket_);
        socket->Close();
    }
}

void AdbQemudPipePlug::HandleControlBytes() {
    DCHECK(service_->client_loop()->IsOnLoopThread());
    switch (state()) {
    case State::kWaitingForGuestAccept: {
        bool has_accept = false;
        bool invalid_accept = false;
        {
            absl::MutexLock lock(&state_mu_);
            if (control_buffer_.size() < kAcceptToken.size()) {
                return;
            }
            if (std::string_view(control_buffer_).substr(0, kAcceptToken.size()) != kAcceptToken) {
                invalid_accept = true;
                control_buffer_.clear();
                state_ = State::kClosed;
            } else {
                control_buffer_.erase(0, kAcceptToken.size());
                state_ = State::kWaitingForHostConnection;
                has_accept = true;
            }
        }
        if (invalid_accept) {
            LOG(WARNING) << "AdbQemudPipePlug: expected 'accept' on port " << guest_port()
                         << "; replying 'ko'";
            connected_ = false;
            service_->UnregisterPipe(this);
            Socket()->Send(kReplyKo);
            Socket()->Close();
            return;
        }
        if (has_accept) {
            service_->RegisterWaitingPipe(shared_from_this());
        }
        return;
    }
    case State::kWaitingForGuestStart: {
        std::string trailing;
        bool invalid_start = false;
        {
            absl::MutexLock lock(&state_mu_);
            if (control_buffer_.size() < kStartToken.size()) {
                return;
            }
            if (std::string_view(control_buffer_).substr(0, kStartToken.size()) != kStartToken) {
                invalid_start = true;
                control_buffer_.clear();
                state_ = State::kClosed;
            } else {
                trailing = control_buffer_.substr(kStartToken.size());
                control_buffer_.clear();
                state_ = State::kProxyingData;
            }
        }
        if (invalid_start) {
            LOG(WARNING) << "AdbQemudPipePlug: expected 'start' on port " << guest_port()
                         << "; replying 'ko'";
            connected_ = false;
            service_->UnregisterPipe(this);
            CloseHostSocket();
            pending_to_guest_.clear();
            Socket()->Send(kReplyKo);
            Socket()->Close();
            return;
        }

        sniffer_ = service_->CreateSniffer(guest_port());
        auth_retry_detector_ = std::make_unique<AuthRetryDetector>();
        FlushPendingToGuest();
        if (!trailing.empty()) {
            ForwardToHost(trailing);
        }
        return;
    }
    case State::kWaitingForHostConnection:
    case State::kProxyingData:
    case State::kClosed:
        return;
    }
}

void AdbQemudPipePlug::OnHostRead(std::string_view data, absl::Status status) {
    DCHECK(service_->client_loop()->IsOnLoopThread());
    if (!status.ok()) {
        OnHostClosed();
        return;
    }
    if (data.empty()) {
        return;
    }

    switch (state()) {
    case State::kWaitingForGuestStart:
        pending_to_guest_.append(data.data(), data.size());
        return;
    case State::kProxyingData:
        FlushPendingToGuest();
        ForwardToGuest(data);
        return;
    case State::kWaitingForGuestAccept:
    case State::kWaitingForHostConnection:
    case State::kClosed:
        return;
    }
}

void AdbQemudPipePlug::OnHostClosed() {
    DCHECK(service_->client_loop()->IsOnLoopThread());
    switch (state()) {
    case State::kClosed:
        return;
    case State::kProxyingData:
        FlushPendingToGuest();
        break;
    case State::kWaitingForGuestAccept:
    case State::kWaitingForHostConnection:
    case State::kWaitingForGuestStart:
        break;
    }
    pending_to_guest_.clear();
    CloseHostSocket();
    service_->UnregisterPipe(this);
    SetState(State::kClosed);
    Socket()->Close();
}

void AdbQemudPipePlug::FlushPendingToGuest() {
    DCHECK(service_->client_loop()->IsOnLoopThread());
    if (pending_to_guest_.empty()) {
        return;
    }
    std::string pending = std::move(pending_to_guest_);
    pending_to_guest_.clear();
    ForwardToGuest(pending);
}

void AdbQemudPipePlug::ForwardToGuest(std::string_view data) {
    DCHECK(service_->client_loop()->IsOnLoopThread());
    if (auth_retry_detector_ &&
        auth_retry_detector_->ObserveToGuest(data) != AuthRetryDetector::Verdict::kUndecided) {
        auth_retry_detector_.reset();
    }
    if (sniffer_ != nullptr) {
        sniffer_->ToSocket(data.data(), data.size());
    }
    Socket()->Send(data);
}

void AdbQemudPipePlug::ForwardToHost(std::string_view data) {
    DCHECK(service_->client_loop()->IsOnLoopThread());
    if (auth_retry_detector_) {
        const AuthRetryDetector::Verdict verdict = auth_retry_detector_->ObserveToHost(data);
        if (verdict != AuthRetryDetector::Verdict::kUndecided) {
            auth_retry_detector_.reset();
        }
        if (verdict == AuthRetryDetector::Verdict::kReconnectHost) {
            // Withholding `data` keeps the host from answering this request with
            // its public key again. Closing both ends, as when the host
            // disconnects, makes host adb reconnect through the next waiting pipe.
            LOG(INFO) << "AdbQemudPipePlug: guest adbd on port " << guest_port()
                      << " sent AUTH TOKEN again after the host's AUTH RSAPUBLICKEY; closing "
                         "the connection so that host adb reconnects and signs instead of "
                         "resending its public key";
            OnHostClosed();
            return;
        }
    }
    if (sniffer_ != nullptr) {
        sniffer_->ToPlug(data.data(), data.size());
    }
    if (host_socket_ == nullptr || !host_socket_->Send(data.data(), data.size()).ok()) {
        CloseHostSocket();
        service_->UnregisterPipe(this);
        SetState(State::kClosed);
        Socket()->Close();
    }
}

void RegisterAdbQemudService(devices::IConnectorRegistry* registry, async::EventLoop* client_loop,
                             async::EventLoop* qemu_loop,
                             std::shared_ptr<AdbQemudService> service) {
    DCHECK(registry != nullptr);
    DCHECK(client_loop != nullptr);
    DCHECK(qemu_loop != nullptr);
    DCHECK(service != nullptr);

    registry->RegisterHalQemuDevice(
            "adb", client_loop, qemu_loop,
            [service = std::move(service)](
                    std::string_view args) -> std::shared_ptr<devices::HalPlug> {
                const uint16_t default_port = service->adb_port() != 0
                                                      ? service->adb_port()
                                                      : AdbQemudService::kDefaultAdbPort;
                const uint16_t guest_port = AdbQemudPipePlug::ParseAdbPort(args, default_port);
                return AdbQemudPipePlug::Create(service, guest_port);
            });
}

}  // namespace goldfish::legacy
