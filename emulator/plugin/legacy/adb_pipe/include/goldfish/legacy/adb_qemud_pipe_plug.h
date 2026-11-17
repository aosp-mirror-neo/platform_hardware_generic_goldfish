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

#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

#include "absl/base/thread_annotations.h"
#include "absl/status/status.h"
#include "absl/strings/str_format.h"
#include "absl/synchronization/mutex.h"

#include "goldfish/async/async_socket.h"
#include "goldfish/async/event_loop.h"
#include "goldfish/devices/cable/cable.h"
#include "goldfish/devices/connector_registry.h"
#include "goldfish/devices/internal/hal_plug.h"
#include "goldfish/legacy/adb_qemud_service.h"

namespace goldfish::legacy {

// Implements the guest-side `pipe:qemud:adb:<port>` handshake (`"accept"` ->
// `"ok"` -> `"start"`) and raw bidirectional ADB packet proxy for legacy
// guest `/system/bin/adbd` (Android API 24-30).
//
// The proxy forwards ADB packets unchanged, with one exception: when the guest
// sends a new AUTH TOKEN after the host has sent its public key, the proxy
// closes the connection instead, so that host adb reconnects and signs again
// (b/586232443; see `AuthRetryDetector` in adb_qemud_pipe_plug.cc).
//
// All `HalPlug` and `AsyncSocket` callbacks execute on `service_->client_loop()`.
class AdbQemudPipePlug final : public devices::HalPlug,
                               public std::enable_shared_from_this<AdbQemudPipePlug> {
  private:
    struct Private {};

  public:
    enum class State : uint8_t {
        kWaitingForGuestAccept = 0,
        kWaitingForHostConnection = 1,
        kWaitingForGuestStart = 2,
        kProxyingData = 3,
        kClosed = 4,
    };

    static constexpr std::string_view kAcceptToken = "accept";
    static constexpr std::string_view kStartToken = "start";
    static constexpr std::string_view kReplyOk = "ok";
    static constexpr std::string_view kReplyKo = "ko";

    static uint16_t ParseAdbPort(std::string_view args, uint16_t default_port);

    static std::shared_ptr<AdbQemudPipePlug> Create(std::shared_ptr<AdbQemudService> service,
                                                    uint16_t guest_port);

    AdbQemudPipePlug(Private, std::shared_ptr<AdbQemudService> service, uint16_t guest_port);
    ~AdbQemudPipePlug() override;

    AdbQemudPipePlug(const AdbQemudPipePlug&) = delete;
    AdbQemudPipePlug& operator=(const AdbQemudPipePlug&) = delete;

    // HalPlug overrides (run on client_loop).
    void OnConnect() override ABSL_LOCKS_EXCLUDED(state_mu_);
    void OnReceive(std::string_view data) override ABSL_LOCKS_EXCLUDED(state_mu_);
    void OnClose() override ABSL_LOCKS_EXCLUDED(state_mu_);

    // Called on `client_loop` by `AdbQemudService::OnHostConnection` to pair an
    // incoming host TCP socket with this waiting guest pipe.
    bool BindHostSocket(std::shared_ptr<async::AsyncSocket> host_socket)
            ABSL_LOCKS_EXCLUDED(state_mu_);

    // Closes `host_socket_` on `client_loop` if open.
    void CloseHostSocket();

    State state() const ABSL_LOCKS_EXCLUDED(state_mu_) {
        absl::MutexLock lock(&state_mu_);
        return state_;
    }

    uint16_t guest_port() const ABSL_LOCKS_EXCLUDED(state_mu_) {
        absl::MutexLock lock(&state_mu_);
        return guest_port_;
    }

  protected:
    void AbslStringifyImpl(absl::FormatSink& s) const override ABSL_LOCKS_EXCLUDED(state_mu_) {
        absl::MutexLock lock(&state_mu_);
        absl::Format(&s, "[AdbQemudPipePlug port=%u state=%u]", guest_port_,
                     static_cast<uint8_t>(state_));
    }

  private:
    friend class AdbQemudService;

    // Defined in adb_qemud_pipe_plug.cc.
    class AuthRetryDetector;

    void SetState(State new_state) ABSL_LOCKS_EXCLUDED(state_mu_) {
        if (new_state == State::kClosed) {
            connected_ = false;
        }
        absl::MutexLock lock(&state_mu_);
        state_ = new_state;
    }

    void HandleControlBytes() ABSL_LOCKS_EXCLUDED(state_mu_);
    void OnHostRead(std::string_view data, absl::Status status) ABSL_LOCKS_EXCLUDED(state_mu_);
    void OnHostClosed() ABSL_LOCKS_EXCLUDED(state_mu_);
    void FlushPendingToGuest();

    // Proxy one chunk of ADB traffic in `State::kProxyingData`.
    void ForwardToGuest(std::string_view data);
    void ForwardToHost(std::string_view data) ABSL_LOCKS_EXCLUDED(state_mu_);

    const std::shared_ptr<AdbQemudService> service_;
    std::shared_ptr<async::AsyncSocket> host_socket_;
    std::unique_ptr<devices::cable::IDataSniffer> sniffer_;
    // Set while the guest has not finished authenticating the host connection.
    std::unique_ptr<AuthRetryDetector> auth_retry_detector_;
    std::string control_buffer_ ABSL_GUARDED_BY(state_mu_);
    std::string pending_to_guest_;
    uint16_t guest_port_ ABSL_GUARDED_BY(state_mu_) = AdbQemudService::kDefaultAdbPort;
    State state_ ABSL_GUARDED_BY(state_mu_) = State::kWaitingForGuestAccept;
    bool connected_ = false;
    mutable absl::Mutex state_mu_;
};

void RegisterAdbQemudService(devices::IConnectorRegistry* registry, async::EventLoop* client_loop,
                             async::EventLoop* qemu_loop, std::shared_ptr<AdbQemudService> service);

inline void RegisterAdbQemudService(devices::IConnectorRegistry& registry,
                                    async::EventLoop* client_loop, async::EventLoop* qemu_loop,
                                    std::shared_ptr<AdbQemudService> service) {
    RegisterAdbQemudService(&registry, client_loop, qemu_loop, std::move(service));
}

}  // namespace goldfish::legacy
