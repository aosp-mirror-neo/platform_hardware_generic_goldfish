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
#include <chrono>
#include <filesystem>
#include <functional>
#include <string>
#include <string_view>
#include <thread>

#include "absl/base/thread_annotations.h"
#include "absl/synchronization/mutex.h"

#include "android/process/process.h"
#include "android/sockets/scoped_socket.h"

namespace goldfish::adb::testing {

// Generates a 2048-bit RSA private key in PEM format at `file` with 0600 permissions.
bool GenerateTestAdbPrivateKey(const std::filesystem::path& file);

// Creates an executable stub `adb` (or `adb.exe` on Windows) inside `dir` and returns its path.
std::filesystem::path CreateStubAdbExecutable(const std::filesystem::path& dir);

// RAII override for `android::base::Command::SetTestProcessFactory`.
class ScopedTestProcessFactory {
  public:
    using Handler = std::function<android::base::ProcessExitCode(
            const android::base::CommandArguments&, std::string* std_out, std::string* std_err)>;

    explicit ScopedTestProcessFactory(Handler handler);
    ~ScopedTestProcessFactory();

    ScopedTestProcessFactory(const ScopedTestProcessFactory&) = delete;
    ScopedTestProcessFactory& operator=(const ScopedTestProcessFactory&) = delete;
};

// RAII fake for `adb keygen <out>` invocations through `android::base::Command`.
class ScopedFakeAdbKeygen {
  public:
    explicit ScopedFakeAdbKeygen(
            std::chrono::milliseconds delay = std::chrono::milliseconds::zero());

    ScopedFakeAdbKeygen(const ScopedFakeAdbKeygen&) = delete;
    ScopedFakeAdbKeygen& operator=(const ScopedFakeAdbKeygen&) = delete;

    int invocations() const { return invocations_.load(std::memory_order_acquire); }
    android::base::CommandArguments last_args() const ABSL_LOCKS_EXCLUDED(mu_);

  private:
    std::atomic<int> invocations_{0};
    mutable absl::Mutex mu_;
    android::base::CommandArguments last_args_ ABSL_GUARDED_BY(mu_);
    ScopedTestProcessFactory factory_;
};

/**
 * @brief RAII override for the default port reported by `AdbHostServer::getDefaultClientPort()`.
 *
 * Lets tests exercise default-port code paths against a local fake instead of a real host ADB
 * server on port 5037.
 */
class ScopedDefaultAdbClientPort {
  public:
    /**
     * @brief Installs `port` as the default ADB client port until destruction.
     *
     * @param port Loopback TCP port to report from `AdbHostServer::getDefaultClientPort()`.
     */
    explicit ScopedDefaultAdbClientPort(int port);

    /// Restores the previous default ADB client port.
    ~ScopedDefaultAdbClientPort();

    ScopedDefaultAdbClientPort(const ScopedDefaultAdbClientPort&) = delete;
    ScopedDefaultAdbClientPort& operator=(const ScopedDefaultAdbClientPort&) = delete;

  private:
    const int previous_port_;  ///< Default ADB client port saved before this override.
};

/**
 * @brief Fake host ADB server listening on an ephemeral loopback port.
 *
 * Serves a single client by reading a `host:kill` request and sending `reply`. On Windows the
 * test binary must include `"android/base/testing/needs_winsock.h"`.
 */
class MockAdbKillServer {
  public:
    /// Wire form of the `"host:kill"` request sent by `AdbHostServer::killServer()`.
    static constexpr std::string_view kKillRequest = "0009host:kill";

    /// Wire reply sent by a host ADB server when it accepts a request.
    static constexpr std::string_view kOkayReply = "OKAY";

    /// Wire reply sent by a host ADB server when it refuses a request as busy.
    static constexpr std::string_view kBusyFailReply = "FAIL0004busy";

    /**
     * @brief Starts listening on an ephemeral IPv4 loopback port.
     *
     * @param reply Wire reply written back after receiving `kKillRequest`.
     */
    explicit MockAdbKillServer(std::string_view reply);

    /// Stops the listener thread and closes the listening socket.
    ~MockAdbKillServer();

    MockAdbKillServer(const MockAdbKillServer&) = delete;
    MockAdbKillServer& operator=(const MockAdbKillServer&) = delete;

    /**
     * @brief Reports whether the listening socket bound to a valid port.
     *
     * @return True when the listening socket is open and `Port()` is positive.
     */
    bool Valid() const { return listen_socket_.valid() && port_ > 0; }

    /**
     * @brief Returns the bound IPv4 loopback port.
     *
     * @return Bound port number, or `-1` if socket setup failed.
     */
    int Port() const { return port_; }

    /**
     * @brief Returns how many non-shutdown client connections have been accepted.
     *
     * @return Count of accepted client connections.
     */
    int ConnectionCount() const { return connection_count_.load(); }

    /**
     * @brief Stops the server and returns the request bytes received from the client.
     *
     * @return Received request payload, or an empty string if no client connected.
     */
    std::string ReceivedRequest();

    /// Unblocks the accept loop if needed and joins the server thread.
    void StopAndJoin();

  private:
    void Run();

    const std::string reply_;                    ///< Wire reply sent after reading a request.
    android::base::ScopedSocket listen_socket_;  ///< Ephemeral IPv4 loopback listening socket.
    int port_ = -1;                              ///< Bound port number, or `-1` if invalid.
    std::atomic<bool> shutting_down_{false};     ///< Set to true while tearing down the server.
    std::atomic<bool> handled_client_{false};    ///< Set to true once a real client connected.
    std::atomic<int> connection_count_{0};       ///< Number of real client connections accepted.
    std::string received_;                       ///< Request bytes read from the client socket.
    std::thread thread_;                         ///< Background thread accepting one client.
};

}  // namespace goldfish::adb::testing
