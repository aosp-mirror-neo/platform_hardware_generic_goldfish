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

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <vector>

#include "absl/base/thread_annotations.h"
#include "absl/synchronization/mutex.h"

#include "goldfish/async/async_socket.h"
#include "goldfish/async/async_socket_server.h"
#include "goldfish/async/event_loop.h"
#include "goldfish/devices/cable/cable.h"
#include "goldfish/network/endpoint.h"

namespace goldfish::legacy {

class AdbQemudPipePlug;

// Coordinates legacy `pipe:qemud:adb:<port>` guest pipes (Android API 24-30)
// with the host TCP listener on `localhost:<adb_port>` and the host ADB server
// on TCP port 5037.
//
// Threading contract:
// All state machine mutations (`RegisterWaitingPipe`, `UnregisterPipe`,
// `OnHostConnection`, `EnsureListeningOnClientLoop`, `ShutdownOnClientLoop`)
// execute on `client_loop_`.
class AdbQemudService {
  private:
    struct Private {};

  public:
    static constexpr uint16_t kDefaultAdbPort = 5555;

    using HostAdbNotifyFn = std::function<void(uint16_t adb_port)>;
    using ServerFactory = std::function<std::shared_ptr<async::AsyncSocketServer>(
            async::EventLoop* loop, const network::Endpoint& endpoint,
            async::AsyncSocketServer::ConnectCallback on_connect)>;
    using SnifferFactory = std::function<std::unique_ptr<devices::cable::IDataSniffer>(
            uint16_t host_port, uint16_t guest_port)>;

    static void DefaultHostAdbNotify(uint16_t adb_port);
    static std::shared_ptr<async::AsyncSocketServer> DefaultServerFactory(
            async::EventLoop* loop, const network::Endpoint& endpoint,
            async::AsyncSocketServer::ConnectCallback on_connect);

    static std::shared_ptr<AdbQemudService> Create(
            async::EventLoop* client_loop, uint16_t adb_port = kDefaultAdbPort,
            HostAdbNotifyFn host_adb_notify_fn = DefaultHostAdbNotify,
            ServerFactory server_factory = DefaultServerFactory);

    static std::shared_ptr<AdbQemudService> Create(
            async::EventLoop* client_loop, uint16_t adb_port, int serial_number, bool monitor_adb,
            HostAdbNotifyFn host_adb_notify_fn = DefaultHostAdbNotify,
            ServerFactory server_factory = DefaultServerFactory);

    AdbQemudService(Private, async::EventLoop* client_loop, uint16_t adb_port,
                    HostAdbNotifyFn host_adb_notify_fn, ServerFactory server_factory);

    AdbQemudService(Private, async::EventLoop* client_loop, uint16_t adb_port, int serial_number,
                    bool monitor_adb, HostAdbNotifyFn host_adb_notify_fn,
                    ServerFactory server_factory);

    ~AdbQemudService();

    AdbQemudService(const AdbQemudService&) = delete;
    AdbQemudService& operator=(const AdbQemudService&) = delete;

    // Registers a guest pipe that has completed the `"accept"` step and is
    // waiting in `State::kWaitingForHostConnection`. Lazily starts the host TCP
    // listener and notifies the host ADB server on first registration.
    // Must be called on `client_loop_`.
    void RegisterWaitingPipe(const std::shared_ptr<AdbQemudPipePlug>& plug)
            ABSL_LOCKS_EXCLUDED(endpoint_mu_);

    // Removes `plug` from `active_plugs_`.
    // Must be called on `client_loop_`.
    void UnregisterPipe(AdbQemudPipePlug* plug);

    // Closes the TCP listener and all active host sockets on `client_loop_`.
    // Safe to call from any thread (dispatches via `PostAndWait` if not on
    // `client_loop_`).
    void Shutdown();

    // Must be called on `client_loop_`.
    void ShutdownOnClientLoop();

    void SetSerialNumber(int serial_number) { serial_number_ = serial_number; }
    void SetMonitorAdb(bool monitor_adb) { monitor_adb_ = monitor_adb; }
    void SetSnifferFactory(SnifferFactory sniffer_factory) {
        sniffer_factory_ = std::move(sniffer_factory);
    }

    std::unique_ptr<devices::cable::IDataSniffer> CreateSniffer(uint16_t guest_port) const;

    async::EventLoop* client_loop() const { return client_loop_; }
    uint16_t adb_port() const { return adb_port_; }
    uint16_t listen_port() const { return listen_port_.load(std::memory_order_acquire); }

    std::optional<network::Endpoint> bound_endpoint() const ABSL_LOCKS_EXCLUDED(endpoint_mu_) {
        absl::MutexLock lock(&endpoint_mu_);
        return bound_endpoint_;
    }

    size_t WaitingPipeCountForTesting() const;

  private:
    bool OnHostConnection(std::shared_ptr<async::AsyncSocket> socket);
    bool EnsureListeningOnClientLoop(uint16_t fallback_port) ABSL_LOCKS_EXCLUDED(endpoint_mu_);
    void PruneExpiredPlugs();

    async::EventLoop* const client_loop_;
    HostAdbNotifyFn host_adb_notify_fn_;
    ServerFactory server_factory_;
    SnifferFactory sniffer_factory_;
    std::shared_ptr<async::AsyncSocketServer> server_;
    std::vector<std::weak_ptr<AdbQemudPipePlug>> active_plugs_;
    std::optional<network::Endpoint> bound_endpoint_ ABSL_GUARDED_BY(endpoint_mu_);
    int serial_number_ = 0;
    const uint16_t adb_port_;
    std::atomic<uint16_t> listen_port_{0};
    bool monitor_adb_ = false;
    bool notified_host_adb_ = false;
    bool shutting_down_ = false;
    mutable absl::Mutex endpoint_mu_;
};

}  // namespace goldfish::legacy
