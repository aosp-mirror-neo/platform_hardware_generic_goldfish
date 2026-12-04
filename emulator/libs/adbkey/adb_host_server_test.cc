// Copyright 2016 The Android Open Source Project
//
// This software is licensed under the terms of the GNU General Public
// License version 2, as published by the Free Software Foundation, and
// may be copied, distributed, and modified under those terms.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License for more details.

#include "goldfish/adb/adb_host_server.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>
#include <thread>
#ifndef _WIN32
#include <sys/socket.h>
#endif

#include "absl/status/status.h"

#include "android/base/testing/needs_winsock.h"
#include "android/base/testing/test_system.h"
#include "test_input_buffer_socket_server_thread.h"

namespace goldfish::adb {

using android::base::TestSystem;

TEST(AdbHostServer, notify) {
    // Bind to random port to listen to
    android::base::TestInputBufferSocketServerThread serverThread;
    ASSERT_TRUE(serverThread.valid());

    const int emulatorPort = 7648;  // Don't use default (5554) here.
    int clientPort = serverThread.port();
    serverThread.start();

    // Send a message to the server thread.
    EXPECT_TRUE(AdbHostServer::notify(emulatorPort, clientPort));

    intptr_t buffer_size = serverThread.wait();

    // Verify message content.
    constexpr std::string_view kExpected = "0012host:emulator:7648";
    EXPECT_EQ(kExpected.size(), static_cast<size_t>(buffer_size));
    EXPECT_EQ(kExpected.size(), serverThread.view().size());
    EXPECT_STREQ(kExpected.data(), serverThread.view().data());
}

TEST(AdbHostServer, getClientPortDefault) {
    TestSystem testSystem("/bin");
    const int expected = AdbHostServer::kDefaultAdbClientPort;
    EXPECT_EQ(expected, AdbHostServer::getClientPort());
}

TEST(AdbHostServer, getClientPortWithEnvironmentOverride) {
    TestSystem testSystem("/bin");
    testSystem.EnvSet("ANDROID_ADB_SERVER_PORT", "1234");
    EXPECT_EQ(1234, AdbHostServer::getClientPort());
}

TEST(AdbHostServer, getClientPortWithInvalidEnvironmentOverride) {
    TestSystem testSystem("/bin");
    testSystem.EnvSet("ANDROID_ADB_SERVER_PORT", "-1000");
    EXPECT_EQ(-1, AdbHostServer::getClientPort());

    testSystem.EnvSet("ANDROID_ADB_SERVER_PORT", "65536");
    EXPECT_EQ(-1, AdbHostServer::getClientPort());
}

TEST(AdbHostServer, getClientPortFallsBackToDefaultClientPortSetForTesting) {
    TestSystem sys("");
    const int test_default_port = 4321;
    const int previous_port = AdbHostServer::setDefaultClientPortForTesting(test_default_port);
    EXPECT_EQ(AdbHostServer::kDefaultAdbClientPort, previous_port);
    EXPECT_EQ(test_default_port, AdbHostServer::getDefaultClientPort());
    EXPECT_EQ(test_default_port, AdbHostServer::getClientPort());

    // The environment variable still takes precedence over the default.
    sys.EnvSet("ANDROID_ADB_SERVER_PORT", "1234");
    EXPECT_EQ(1234, AdbHostServer::getClientPort());
    EXPECT_EQ(test_default_port, AdbHostServer::getDefaultClientPort());

    EXPECT_EQ(test_default_port, AdbHostServer::setDefaultClientPortForTesting(previous_port));
    EXPECT_EQ(AdbHostServer::kDefaultAdbClientPort, AdbHostServer::getDefaultClientPort());
}

namespace {

class MockAdbShellServerThread {
  public:
    MockAdbShellServerThread(bool transportOk = true, bool shellOk = true,
                             std::string transportFailReason = "", std::string shellFailReason = "")
            : mSocket(android::base::socketTcp4LoopbackServer(0))
            , mTransportOk(transportOk)
            , mShellOk(shellOk)
            , mTransportFailReason(std::move(transportFailReason))
            , mShellFailReason(std::move(shellFailReason)) {}

    ~MockAdbShellServerThread() { wait(); }

    void start() {
        mThread = std::thread([this]() { run(); });
    }

    void wait() {
        if (mThread.joinable()) {
            mThread.join();
        }
    }

    bool valid() const { return mSocket.valid(); }
    int port() const { return android::base::socketGetPort(mSocket.get()); }

    const std::string& transportReceived() const { return mTransportReceived; }
    const std::string& shellReceived() const { return mShellReceived; }

  private:
    static void sendFailResponse(int fd, std::string_view reason) {
        android::base::socketSendAll(fd, "FAIL", 4);
        if (!reason.empty()) {
            uint32_t len = static_cast<uint32_t>(std::min<size_t>(reason.size(), 0xFFFF));
            char lenBuf[5] = {};
            snprintf(lenBuf, sizeof(lenBuf), "%04x", len);
            android::base::socketSendAll(fd, lenBuf, 4);
            android::base::socketSendAll(fd, reason.data(), len);
        }
    }

    void run() {
        int fd = android::base::socketAcceptAny(mSocket.get());
        if (fd < 0) return;

        mTransportReceived = readProtocolMessage(fd);
        if (!mTransportOk) {
            sendFailResponse(fd, mTransportFailReason);
            android::base::socketClose(fd);
            return;
        }
        android::base::socketSendAll(fd, "OKAY", 4);

        mShellReceived = readProtocolMessage(fd);
        if (!mShellOk) {
            sendFailResponse(fd, mShellFailReason);
            android::base::socketClose(fd);
            return;
        }
        android::base::socketSendAll(fd, "OKAY", 4);

        android::base::socketClose(fd);
    }

    static std::string readProtocolMessage(int fd) {
        char lenBuf[4] = {0};
        size_t lenRead = 0;
        while (lenRead < 4) {
            ssize_t ret = android::base::socketRecv(fd, &lenBuf[lenRead], 4 - lenRead);
            if (ret <= 0) return "";
            lenRead += ret;
        }
        uint32_t len = 0;
        if (sscanf(std::string(lenBuf, 4).c_str(), "%04x", &len) != 1) return "";
        std::string payload(len, '\0');
        size_t bytesRead = 0;
        while (bytesRead < len) {
            ssize_t ret = android::base::socketRecv(fd, &payload[bytesRead], len - bytesRead);
            if (ret <= 0) break;
            bytesRead += ret;
        }
        payload.resize(bytesRead);
        return payload;
    }

    android::base::ScopedSocket mSocket;
    bool mTransportOk;
    bool mShellOk;
    std::string mTransportFailReason;
    std::string mShellFailReason;
    std::string mTransportReceived;
    std::string mShellReceived;
    std::thread mThread;
};

}  // namespace

TEST(AdbHostServer, runShellCommand_successWithSerial) {
    MockAdbShellServerThread server(/*transportOk=*/true, /*shellOk=*/true);
    ASSERT_TRUE(server.valid());
    server.start();

    EXPECT_TRUE(
            AdbHostServer::runShellCommand("cmd alarm set-time 1788360000000", 5554, server.port())
                    .ok());
    server.wait();

    EXPECT_EQ("host:transport:emulator-5554", server.transportReceived());
    EXPECT_EQ("shell:cmd alarm set-time 1788360000000", server.shellReceived());
}

TEST(AdbHostServer, runShellCommand_successAnySerial) {
    MockAdbShellServerThread server(/*transportOk=*/true, /*shellOk=*/true);
    ASSERT_TRUE(server.valid());
    server.start();

    EXPECT_TRUE(
            AdbHostServer::runShellCommand("settings put secure test 1", 0, server.port()).ok());
    server.wait();

    EXPECT_EQ("host:transport-any", server.transportReceived());
    EXPECT_EQ("shell:settings put secure test 1", server.shellReceived());
}

TEST(AdbHostServer, runShellCommand_defaultClientPort) {
    TestSystem testSystem("/bin");
    MockAdbShellServerThread server(/*transportOk=*/true, /*shellOk=*/true);
    ASSERT_TRUE(server.valid());
    testSystem.EnvSet("ANDROID_ADB_SERVER_PORT", std::to_string(server.port()));
    server.start();

    EXPECT_TRUE(AdbHostServer::runShellCommand("echo ok", /*serial_number=*/5554).ok());
    server.wait();

    EXPECT_EQ("host:transport:emulator-5554", server.transportReceived());
    EXPECT_EQ("shell:echo ok", server.shellReceived());
}

TEST(AdbHostServer, runShellCommand_transportFailure) {
    MockAdbShellServerThread server(/*transportOk=*/false, /*shellOk=*/true);
    ASSERT_TRUE(server.valid());
    server.start();

    EXPECT_FALSE(
            AdbHostServer::runShellCommand("cmd alarm set-time 1788360000000", 5554, server.port())
                    .ok());
    server.wait();
}

TEST(AdbHostServer, runShellCommand_shellFailure) {
    MockAdbShellServerThread server(/*transportOk=*/true, /*shellOk=*/false);
    ASSERT_TRUE(server.valid());
    server.start();

    EXPECT_FALSE(
            AdbHostServer::runShellCommand("cmd alarm set-time 1788360000000", 5554, server.port())
                    .ok());
    server.wait();
}

TEST(AdbHostServer, runShellCommand_connectionFailure) {
    EXPECT_FALSE(AdbHostServer::runShellCommand("cmd alarm set-time 1788360000000", 5554, -1).ok());
}

TEST(AdbHostServer, runShellCommand_unauthorizedTransport) {
    MockAdbShellServerThread server(
            /*transportOk=*/false, /*shellOk=*/true,
            /*transportFailReason=*/
            "device unauthorized.\nThis adb server's $ADB_VENDOR_KEYS is not set");
    ASSERT_TRUE(server.valid());
    server.start();

    absl::Status status =
            AdbHostServer::runShellCommand("cmd alarm set-time 1788360000000", 5554, server.port());
    server.wait();

    EXPECT_FALSE(status.ok());
    EXPECT_TRUE(absl::IsUnauthenticated(status));
    EXPECT_EQ(status.code(), absl::StatusCode::kUnauthenticated);
}

TEST(AdbHostServer, runShellCommand_unauthorizedShell) {
    MockAdbShellServerThread server(
            /*transportOk=*/true, /*shellOk=*/false,
            /*transportFailReason=*/"",
            /*shellFailReason=*/
            "device unauthorized.\nThis adb server's $ADB_VENDOR_KEYS is not set");
    ASSERT_TRUE(server.valid());
    server.start();

    absl::Status status =
            AdbHostServer::runShellCommand("cmd alarm set-time 1788360000000", 5554, server.port());
    server.wait();

    EXPECT_FALSE(status.ok());
    EXPECT_TRUE(absl::IsUnauthenticated(status));
    EXPECT_EQ(status.code(), absl::StatusCode::kUnauthenticated);
}

TEST(AdbHostServer, runShellCommand_unauthorizedAnySerial) {
    MockAdbShellServerThread server(
            /*transportOk=*/false, /*shellOk=*/true,
            /*transportFailReason=*/
            "device unauthorized.\nThis adb server's $ADB_VENDOR_KEYS is not set");
    ASSERT_TRUE(server.valid());
    server.start();

    absl::Status status =
            AdbHostServer::runShellCommand("cmd alarm set-time 1788360000000", 0, server.port());
    server.wait();

    EXPECT_FALSE(status.ok());
    EXPECT_TRUE(absl::IsUnauthenticated(status));
    EXPECT_EQ(status.code(), absl::StatusCode::kUnauthenticated);
}

TEST(AdbHostServer, runShellCommand_shellWithUnauthorizedStringDoesNotTriggerIsUnauthorized) {
    MockAdbShellServerThread server(/*transportOk=*/true, /*shellOk=*/false,
                                    /*transportFailReason=*/"",
                                    /*shellFailReason=*/"unknown command");
    ASSERT_TRUE(server.valid());
    server.start();

    absl::Status status = AdbHostServer::runShellCommand("echo unauthorized", 5554, server.port());
    server.wait();

    EXPECT_FALSE(status.ok());
    EXPECT_FALSE(absl::IsUnauthenticated(status));
    EXPECT_EQ(status.code(), absl::StatusCode::kInternal);
}

TEST(AdbHostServer, runShellCommand_emptyResponse) {
    android::base::ScopedSocket listenSocket(android::base::socketTcp4LoopbackServer(0));
    ASSERT_TRUE(listenSocket.valid());
    int port = android::base::socketGetPort(listenSocket.get());

    std::thread serverThread([fd = listenSocket.get()]() {
        int clientFd = android::base::socketAcceptAny(fd);
        if (clientFd >= 0) {
            android::base::socketClose(clientFd);
        }
    });

    absl::Status status = AdbHostServer::runShellCommand("test", 5554, port);
    if (serverThread.joinable()) {
        serverThread.join();
    }

    EXPECT_FALSE(status.ok());
    EXPECT_EQ(status.code(), absl::StatusCode::kUnavailable);
}

TEST(AdbHostServer, runShellCommand_waitsForEofBeforeClosing) {
    android::base::ScopedSocket listenSocket(android::base::socketTcp4LoopbackServer(0));
    ASSERT_TRUE(listenSocket.valid());
    int port = android::base::socketGetPort(listenSocket.get());

    std::atomic<bool> output_written{false};
    std::atomic<bool> peer_closed_early{false};
    std::thread serverThread([fd = listenSocket.get(), &output_written, &peer_closed_early]() {
        android::base::ScopedSocket client(android::base::socketAcceptAny(fd));
        if (!client.valid()) return;
        auto read_msg = [&]() {
            char len_buf[4] = {};
            if (!android::base::socketRecvAll(client.get(), len_buf, 4)) return std::string();
            uint32_t len = 0;
            if (sscanf(std::string(len_buf, 4).c_str(), "%04x", &len) != 1) return std::string();
            std::string payload(len, '\0');
            if (!android::base::socketRecvAll(client.get(), payload.data(), len)) {
                return std::string();
            }
            return payload;
        };
        if (read_msg().empty()) return;
        android::base::socketSendAll(client.get(), "OKAY", 4);
        if (read_msg().empty()) return;
        android::base::socketSendAll(client.get(), "OKAY", 4);

        // Hold the shell stream open briefly before writing output and closing.
        // If runShellCommand() closed the socket right after "OKAY", the client
        // would already have disconnected (delivering SIGHUP on a real guest).
        std::this_thread::sleep_for(std::chrono::milliseconds(60));
        android::base::socketSetNonBlocking(client.get());
        char probe = 0;
        if (android::base::socketRecv(client.get(), &probe, 1) == 0) {
            peer_closed_early.store(true);
        }
        android::base::socketSetBlocking(client.get());
        const char kOutput[] = "overlay enabled\n";
        if (android::base::socketSendAll(client.get(), kOutput, sizeof(kOutput) - 1)) {
            output_written.store(true);
        }
    });

    absl::Status status = AdbHostServer::runShellCommand("cmd overlay list", 5554, port);
    EXPECT_TRUE(status.ok()) << status;
    EXPECT_TRUE(output_written.load());
    EXPECT_FALSE(peer_closed_early.load());
    if (serverThread.joinable()) {
        serverThread.join();
    }
}

TEST(AdbHostServer, runShellCommand_drainTimeoutIdle) {
    android::base::ScopedSocket listenSocket(android::base::socketTcp4LoopbackServer(0));
    ASSERT_TRUE(listenSocket.valid());
    int port = android::base::socketGetPort(listenSocket.get());

    std::atomic<bool> release_server{false};
    std::thread serverThread([fd = listenSocket.get(), &release_server]() {
        android::base::ScopedSocket client(android::base::socketAcceptAny(fd));
        if (!client.valid()) return;
        auto read_msg = [&]() {
            char len_buf[4] = {};
            if (!android::base::socketRecvAll(client.get(), len_buf, 4)) return std::string();
            uint32_t len = 0;
            if (sscanf(std::string(len_buf, 4).c_str(), "%04x", &len) != 1) return std::string();
            std::string payload(len, '\0');
            if (!android::base::socketRecvAll(client.get(), payload.data(), len)) {
                return std::string();
            }
            return payload;
        };
        if (read_msg().empty()) return;
        android::base::socketSendAll(client.get(), "OKAY", 4);
        if (read_msg().empty()) return;
        android::base::socketSendAll(client.get(), "OKAY", 4);
        while (!release_server.load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    });

    absl::Status status = AdbHostServer::runShellCommand("sleep 60", 5554, port,
                                                         std::chrono::milliseconds(50));
    release_server.store(true);
    if (serverThread.joinable()) {
        serverThread.join();
    }

    EXPECT_EQ(status.code(), absl::StatusCode::kDeadlineExceeded) << status;
    EXPECT_NE(status.message().find("50ms"), std::string_view::npos) << status;
}

TEST(AdbHostServer, runShellCommand_drainTimeoutContinuousStream) {
    android::base::ScopedSocket listenSocket(android::base::socketTcp4LoopbackServer(0));
    ASSERT_TRUE(listenSocket.valid());
    int port = android::base::socketGetPort(listenSocket.get());

    std::atomic<bool> stop_streaming{false};
    std::thread serverThread([fd = listenSocket.get(), &stop_streaming]() {
        android::base::ScopedSocket client(android::base::socketAcceptAny(fd));
        if (!client.valid()) return;
        auto read_msg = [&]() {
            char len_buf[4] = {};
            if (!android::base::socketRecvAll(client.get(), len_buf, 4)) return std::string();
            uint32_t len = 0;
            if (sscanf(std::string(len_buf, 4).c_str(), "%04x", &len) != 1) return std::string();
            std::string payload(len, '\0');
            if (!android::base::socketRecvAll(client.get(), payload.data(), len)) {
                return std::string();
            }
            return payload;
        };
        if (read_msg().empty()) return;
        android::base::socketSendAll(client.get(), "OKAY", 4);
        if (read_msg().empty()) return;
        android::base::socketSendAll(client.get(), "OKAY", 4);
        const std::string chunk(256, 'x');
        while (!stop_streaming.load()) {
            if (!android::base::socketSendAll(client.get(), chunk.data(), chunk.size())) {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    });

    absl::Status status = AdbHostServer::runShellCommand("yes", 5554, port,
                                                         std::chrono::milliseconds(50));
    stop_streaming.store(true);
    if (serverThread.joinable()) {
        serverThread.join();
    }

    EXPECT_EQ(status.code(), absl::StatusCode::kDeadlineExceeded) << status;
    EXPECT_NE(status.message().find("50ms"), std::string_view::npos) << status;
}

#ifndef _WIN32
TEST(AdbHostServer, runShellCommand_drainRecvErrorReturnsNonOk) {
    android::base::ScopedSocket listenSocket(android::base::socketTcp4LoopbackServer(0));
    ASSERT_TRUE(listenSocket.valid());
    int port = android::base::socketGetPort(listenSocket.get());

    std::thread serverThread([fd = listenSocket.get()]() {
        android::base::ScopedSocket client(android::base::socketAcceptAny(fd));
        if (!client.valid()) return;
        auto read_msg = [&]() {
            char len_buf[4] = {};
            if (!android::base::socketRecvAll(client.get(), len_buf, 4)) return std::string();
            uint32_t len = 0;
            if (sscanf(std::string(len_buf, 4).c_str(), "%04x", &len) != 1) return std::string();
            std::string payload(len, '\0');
            if (!android::base::socketRecvAll(client.get(), payload.data(), len)) {
                return std::string();
            }
            return payload;
        };
        if (read_msg().empty()) return;
        android::base::socketSendAll(client.get(), "OKAY", 4);
        if (read_msg().empty()) return;
        android::base::socketSendAll(client.get(), "OKAY", 4);
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        // Force TCP RST so the client's drain socketRecv sees ECONNRESET.
        struct linger l{1, 0};
        setsockopt(client.get(), SOL_SOCKET, SO_LINGER, &l, sizeof(l));
    });

    absl::Status status = AdbHostServer::runShellCommand("cmd overlay list", 5554, port,
                                                         std::chrono::milliseconds(500));
    if (serverThread.joinable()) {
        serverThread.join();
    }

    EXPECT_FALSE(status.ok());
}
#endif

TEST(AdbHostServer, getProtocolVersion_success) {
    TestSystem testSystem("/bin");
    android::base::ScopedSocket listenSocket(android::base::socketTcp4LoopbackServer(0));
    ASSERT_TRUE(listenSocket.valid());
    int port = android::base::socketGetPort(listenSocket.get());
    testSystem.EnvSet("ANDROID_ADB_SERVER_PORT", std::to_string(port));

    std::thread serverThread([fd = listenSocket.get()]() {
        int clientFd = android::base::socketAcceptAny(fd);
        if (clientFd < 0) return;
        char req[16] = {};
        android::base::socketRecv(clientFd, req, 16);
        android::base::socketSendAll(clientFd, "OKAY", 4);
        android::base::socketSendAll(clientFd, "00040028", 8);
        android::base::socketClose(clientFd);
    });

    auto version = AdbHostServer::getProtocolVersion();
    if (serverThread.joinable()) {
        serverThread.join();
    }

    ASSERT_TRUE(version.ok());
    EXPECT_EQ(40, *version);
}

TEST(AdbHostServer, getProtocolVersion_daemonFail) {
    TestSystem testSystem("/bin");
    android::base::ScopedSocket listenSocket(android::base::socketTcp4LoopbackServer(0));
    ASSERT_TRUE(listenSocket.valid());
    int port = android::base::socketGetPort(listenSocket.get());
    testSystem.EnvSet("ANDROID_ADB_SERVER_PORT", std::to_string(port));

    std::thread serverThread([fd = listenSocket.get()]() {
        int clientFd = android::base::socketAcceptAny(fd);
        if (clientFd < 0) return;
        char req[16] = {};
        android::base::socketRecv(clientFd, req, 16);
        android::base::socketSendAll(clientFd, "FAIL", 4);
        android::base::socketSendAll(clientFd, "000cdaemon error", 16);
        android::base::socketClose(clientFd);
    });

    auto version = AdbHostServer::getProtocolVersion();
    if (serverThread.joinable()) {
        serverThread.join();
    }

    EXPECT_FALSE(version.ok());
    EXPECT_EQ(version.status().code(), absl::StatusCode::kInternal);
}

TEST(AdbHostServer, getProtocolVersion_malformedPayload) {
    TestSystem testSystem("/bin");
    android::base::ScopedSocket listenSocket(android::base::socketTcp4LoopbackServer(0));
    ASSERT_TRUE(listenSocket.valid());
    int port = android::base::socketGetPort(listenSocket.get());
    testSystem.EnvSet("ANDROID_ADB_SERVER_PORT", std::to_string(port));

    std::thread serverThread([fd = listenSocket.get()]() {
        int clientFd = android::base::socketAcceptAny(fd);
        if (clientFd < 0) return;
        char req[16] = {};
        android::base::socketRecv(clientFd, req, 16);
        android::base::socketSendAll(clientFd, "OKAY", 4);
        android::base::socketSendAll(clientFd, "0004zzzz", 8);
        android::base::socketClose(clientFd);
    });

    auto version = AdbHostServer::getProtocolVersion();
    if (serverThread.joinable()) {
        serverThread.join();
    }

    EXPECT_FALSE(version.ok());
    EXPECT_EQ(version.status().code(), absl::StatusCode::kInternal);
}

TEST(AdbHostServer, getProtocolVersion_connectionFailure) {
    TestSystem testSystem("/bin");
    testSystem.EnvSet("ANDROID_ADB_SERVER_PORT", "-1");

    auto version = AdbHostServer::getProtocolVersion();
    EXPECT_FALSE(version.ok());
    EXPECT_EQ(version.status().code(), absl::StatusCode::kUnavailable);
}

TEST(AdbHostServer, killServer_success) {
    constexpr std::string_view kExpectedKillWire = "0009host:kill";
    android::base::ScopedSocket listenSocket(android::base::socketTcp4LoopbackServer(0));
    ASSERT_TRUE(listenSocket.valid());
    const int port = android::base::socketGetPort(listenSocket.get());

    std::string received;
    std::thread serverThread([fd = listenSocket.get(), &received, kExpectedKillWire]() {
        const int clientFd = android::base::socketAcceptAny(fd);
        if (clientFd < 0) return;
        received.resize(kExpectedKillWire.size());
        if (android::base::socketRecvAll(clientFd, received.data(), received.size())) {
            android::base::socketSendAll(clientFd, "OKAY", 4);
        }
        android::base::socketClose(clientFd);
    });

    const absl::Status status = AdbHostServer::killServer(port);
    if (serverThread.joinable()) {
        serverThread.join();
    }

    EXPECT_TRUE(status.ok()) << status;
    EXPECT_EQ(kExpectedKillWire, received);
}

TEST(AdbHostServer, killServer_defaultClientPort) {
    constexpr std::string_view kExpectedKillWire = "0009host:kill";
    TestSystem testSystem("/bin");
    android::base::ScopedSocket listenSocket(android::base::socketTcp4LoopbackServer(0));
    ASSERT_TRUE(listenSocket.valid());
    const int port = android::base::socketGetPort(listenSocket.get());
    testSystem.EnvSet("ANDROID_ADB_SERVER_PORT", std::to_string(port));

    std::string received;
    std::thread serverThread([fd = listenSocket.get(), &received, kExpectedKillWire]() {
        const int clientFd = android::base::socketAcceptAny(fd);
        if (clientFd < 0) return;
        received.resize(kExpectedKillWire.size());
        if (android::base::socketRecvAll(clientFd, received.data(), received.size())) {
            android::base::socketSendAll(clientFd, "OKAY", 4);
        }
        android::base::socketClose(clientFd);
    });

    const absl::Status status = AdbHostServer::killServer();
    if (serverThread.joinable()) {
        serverThread.join();
    }

    EXPECT_TRUE(status.ok()) << status;
    EXPECT_EQ(kExpectedKillWire, received);
}

TEST(AdbHostServer, killServer_daemonFail) {
    constexpr std::string_view kExpectedKillWire = "0009host:kill";
    android::base::ScopedSocket listenSocket(android::base::socketTcp4LoopbackServer(0));
    ASSERT_TRUE(listenSocket.valid());
    const int port = android::base::socketGetPort(listenSocket.get());

    std::thread serverThread([fd = listenSocket.get(), kExpectedKillWire]() {
        const int clientFd = android::base::socketAcceptAny(fd);
        if (clientFd < 0) return;
        std::string req(kExpectedKillWire.size(), '\0');
        android::base::socketRecvAll(clientFd, req.data(), req.size());
        android::base::socketSendAll(clientFd, "FAIL", 4);
        android::base::socketSendAll(clientFd, "000cdenied error", 16);
        android::base::socketClose(clientFd);
    });

    const absl::Status status = AdbHostServer::killServer(port);
    if (serverThread.joinable()) {
        serverThread.join();
    }

    EXPECT_FALSE(status.ok());
    EXPECT_EQ(status.code(), absl::StatusCode::kInternal);
}

TEST(AdbHostServer, killServer_notRunning) {
    int closedPort = 0;
    {
        android::base::ScopedSocket listenSocket(android::base::socketTcp4LoopbackServer(0));
        ASSERT_TRUE(listenSocket.valid());
        closedPort = android::base::socketGetPort(listenSocket.get());
    }

    const absl::Status closedStatus = AdbHostServer::killServer(closedPort);
    EXPECT_FALSE(closedStatus.ok());
    EXPECT_EQ(closedStatus.code(), absl::StatusCode::kUnavailable);

    const absl::Status invalidPortStatus = AdbHostServer::killServer(-1);
    EXPECT_FALSE(invalidPortStatus.ok());
    EXPECT_EQ(invalidPortStatus.code(), absl::StatusCode::kInvalidArgument);
}

}  // namespace goldfish::adb
