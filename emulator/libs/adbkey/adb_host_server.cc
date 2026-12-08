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

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>
#include <thread>

#include "absl/log/log.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/numbers.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_format.h"
#include "absl/strings/strip.h"

#include "android/base/system.h"
#include "android/sockets/scoped_socket.h"
#include "android/status/status_macros.h"

namespace goldfish::adb {

using android::base::ScopedSocket;
using android::base::System;

// Port `getClientPort()` falls back to. Only tests replace it, through
// `setDefaultClientPortForTesting()`.
static std::atomic<int> g_default_client_port{AdbHostServer::kDefaultAdbClientPort};

static ScopedSocket ConnectToAdbServer(int adb_client_port) {
    ScopedSocket socket(android::base::socketTcp4LoopbackClient(adb_client_port));
    if (!socket.valid()) {
        socket.reset(android::base::socketTcp6LoopbackClient(adb_client_port));
    }
    return socket;
}

// Sends a message to the ADB server on the socket file descriptor.
// The message will be formatted according to the ADB protocol
static bool SendMessage(int fd, const std::string& message) {
    // A client sends a request using the following format:
    //
    // 1. A 4-byte hexadecimal string giving the length of the payload
    // 2. Followed by the payload itself.
    auto wireformat = absl::StrFormat("%04x%s", static_cast<uint32_t>(message.size()), message);
    return android::base::socketSendAll(fd, wireformat.c_str(), wireformat.size());
}

// Reads a response from the ADB server on the socket file descriptor.
// At most bytes_to_read will be read, the return string will be resized
// to the number of bytes that have been read, and errno will be set.
static std::string ReadResponse(int fd, int bytes_to_read) {
    std::string buffer(bytes_to_read, '\0');
    unsigned int bytes_read = 0;
    while (bytes_to_read > 0) {
        auto ret = android::base::socketRecv(fd, buffer.data() + bytes_read, bytes_to_read);

        if (ret < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
            continue;
        }

        if (ret <= 0) {
            break;
        }

        bytes_to_read -= ret;
        bytes_read += ret;
    }
    buffer.resize(bytes_read);
    return buffer;
}

// Reads a protocol string from ADB
static absl::StatusOr<std::string> ReadProtocolString(int fd) {
    std::string length_hex = ReadResponse(fd, 4);
    if (length_hex.empty()) {
        return absl::UnavailableError("no response from ADB server");
    }
    uint32_t bytes_to_read = 0;
    if (length_hex.size() != 4 || !absl::SimpleHexAtoi(length_hex, &bytes_to_read)) {
        return absl::InvalidArgumentError(absl::StrCat(
                "adb protocol fault (couldn't read status length: '", length_hex, "')"));
    }

    std::string payload = ReadResponse(fd, static_cast<int>(bytes_to_read));
    if (payload.size() != bytes_to_read) {
        return absl::InvalidArgumentError(
                absl::StrCat("adb protocol fault (couldn't read status message: expected ",
                             bytes_to_read, " bytes, read ", payload.size(), ")"));
    }

    return payload;
}

static bool IsUnauthorizedMessage(std::string_view msg) {
    return msg.find("unauthorized") != std::string_view::npos;
}

// Reads status response from ADB ("OKAY" or "FAIL" + error message) and returns
// absl::OkStatus() on OKAY, absl::UnauthenticatedError on auth mismatch, or an error Status.
static absl::Status ReadAdbStatus(int fd, std::string_view request_name, int serial_number = 0) {
    auto response = ReadResponse(fd, 4);
    if (response == "OKAY") {
        return absl::OkStatus();
    }
    if (response.empty()) {
        return absl::UnavailableError("no response from ADB server");
    }
    if (response.size() != 4) {
        return absl::InvalidArgumentError(
                absl::StrCat("adb protocol fault (couldn't read status: expected 4 bytes, got ",
                             response.size(), ": '", response, "')"));
    }
    std::string error_msg;
    if (response == "FAIL") {
        if (auto msg = ReadProtocolString(fd); msg.ok()) {
            error_msg = std::string(absl::StripTrailingAsciiWhitespace(*msg));
        }
    }
    absl::Status status =
            IsUnauthorizedMessage(error_msg)
                    ? absl::UnauthenticatedError(error_msg)
                    : absl::InternalError(absl::StrCat(
                              request_name, " rejected with ", response,
                              (!error_msg.empty() ? absl::StrCat(": ", error_msg) : "")));
    if (absl::IsUnauthenticated(status)) {
        LOG(WARNING) << "ADB host server reported device unauthorized for "
                     << (serial_number > 0 ? absl::StrCat("emulator-", serial_number) : "device")
                     << ": " << error_msg
                     << " (ADB authentication mismatch between host keys and guest image).";
    } else {
        VLOG(1) << request_name << " rejected with " << response
                << (!error_msg.empty() ? absl::StrCat(": ", error_msg) : "");
    }
    return status;
}

absl::StatusOr<int> AdbHostServer::getProtocolVersion() {
    int port = AdbHostServer::getClientPort();

    // Okay. let's see if we can connect to this adb server.
    ScopedSocket fd = ConnectToAdbServer(port);
    if (!fd.valid()) {
        LOG(ERROR) << "Unable to connect to adb daemon on port: " << port;
        return absl::UnavailableError(
                absl::StrCat("unable to connect to adb daemon on port: ", port));
    }

    // And ask it for its protocol version.
    if (!SendMessage(fd.get(), "host:version")) {
        return absl::InternalError("failed to send host:version request");
    }

    android::base::socketSetNonBlocking(fd.get());

    // The server should answer a request with one of the following:
    //
    // 1. For success, the 4-byte "OKAY" string
    // 2. For failure, the 4-byte "FAIL" string, followed by a
    //    4-byte hex length, followed by a string giving the reason for failure.
    RETURN_IF_ERROR(ReadAdbStatus(fd.get(), "host:version request"));

    // for 'host:version', a 4-byte hex string corresponding to the server's
    // internal version number
    ASSIGN_OR_RETURN(auto version_result, ReadProtocolString(fd.get()));
    uint32_t version = 0;
    if (!absl::SimpleHexAtoi(version_result, &version)) {
        android::base::socketSetBlocking(fd.get());
        return absl::InternalError("failed to read protocol version from adb server");
    }

    android::base::socketSetBlocking(fd.get());
    return version;
}

bool AdbHostServer::notify(int adb_emulator_port, int adb_client_port) {
    // First connect to ADB server.
    ScopedSocket socket = ConnectToAdbServer(adb_client_port);

    if (!socket.valid()) {
        // This can happen frequently when there is no ADB Server running
        // on the host, so don't complain with a warning or error message.
        return false;
    }
    // Send the special message
    auto message = absl::StrFormat("host:emulator:%d", adb_emulator_port);
    return SendMessage(socket.get(), message);
}

absl::Status AdbHostServer::runShellCommand(const std::string& shell_command, int serial_number) {
    return runShellCommand(shell_command, serial_number, getClientPort());
}

absl::Status AdbHostServer::runShellCommand(const std::string& shell_command, int serial_number,
                                            int adb_client_port) {
    return runShellCommand(shell_command, serial_number, adb_client_port,
                           kDefaultShellDrainTimeout);
}

absl::Status AdbHostServer::runShellCommand(const std::string& shell_command, int serial_number,
                                            int adb_client_port,
                                            std::chrono::milliseconds drain_timeout) {
    ScopedSocket socket = ConnectToAdbServer(adb_client_port);
    if (!socket.valid()) {
        VLOG(1) << "runShellCommand: failed to connect to ADB server on port " << adb_client_port;
        return absl::UnavailableError(
                absl::StrCat("failed to connect to ADB server on port ", adb_client_port));
    }

    std::string transport = (serial_number > 0)
                                    ? absl::StrFormat("host:transport:emulator-%d", serial_number)
                                    : std::string("host:transport-any");

    if (!SendMessage(socket.get(), transport)) {
        VLOG(1) << "runShellCommand: failed to send transport request: " << transport;
        return absl::InternalError(absl::StrCat("failed to send transport request: ", transport));
    }

    RETURN_IF_ERROR(ReadAdbStatus(socket.get(), "transport request", serial_number));

    auto shell = absl::StrFormat("shell:%s", shell_command);
    if (!SendMessage(socket.get(), shell)) {
        VLOG(1) << "runShellCommand: failed to send shell command: " << shell_command;
        return absl::InternalError(absl::StrCat("failed to send shell command: ", shell_command));
    }

    RETURN_IF_ERROR(ReadAdbStatus(socket.get(), "shell command", serial_number));

    // Keep the legacy `shell:` socket open until the guest command finishes
    // (EOF). Closing immediately after "OKAY" causes adbd to tear down the
    // shell PTY and deliver SIGHUP, killing multi-command pipelines mid-flight.
    constexpr auto kShellDrainPollInterval = std::chrono::milliseconds(10);
    android::base::socketSetNonBlocking(socket.get());
    char buf[512];
    const auto deadline = std::chrono::steady_clock::now() + drain_timeout;
    while (true) {
        const ssize_t ret = android::base::socketRecv(socket.get(), buf, sizeof(buf));
        if (ret == 0) {
            return absl::OkStatus();
        }
        if (ret < 0) {
            const int err = errno;
            if (err == EINTR) {
                if (std::chrono::steady_clock::now() >= deadline) {
                    break;
                }
                continue;
            }
            if (err != EAGAIN && err != EWOULDBLOCK) {
                VLOG(1) << "runShellCommand: socketRecv failed while draining shell output: "
                        << std::strerror(err);
                return absl::ErrnoToStatus(
                        err, absl::StrCat("failed while draining guest shell output for: ",
                                          shell_command));
            }
            if (std::chrono::steady_clock::now() >= deadline) {
                break;
            }
            std::this_thread::sleep_for(kShellDrainPollInterval);
            continue;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            break;
        }
    }
    VLOG(1) << "runShellCommand: timed out after " << drain_timeout.count()
            << "ms waiting for EOF: " << shell_command;
    return absl::DeadlineExceededError(absl::StrCat("timed out after ", drain_timeout.count(),
                                                    "ms waiting for guest shell command to "
                                                    "complete: ",
                                                    shell_command));
}

absl::Status AdbHostServer::killServer() {
    return killServer(getClientPort());
}

absl::Status AdbHostServer::killServer(int adb_client_port) {
    if (adb_client_port <= 0) {
        return absl::InvalidArgumentError(
                absl::StrCat("invalid adb daemon port: ", adb_client_port));
    }

    ScopedSocket socket = ConnectToAdbServer(adb_client_port);
    if (!socket.valid()) {
        VLOG(1) << "killServer: no ADB server listening on port " << adb_client_port;
        return absl::UnavailableError(
                absl::StrCat("unable to connect to adb daemon on port: ", adb_client_port));
    }

    if (!SendMessage(socket.get(), "host:kill")) {
        return absl::InternalError("failed to send host:kill request");
    }

    RETURN_IF_ERROR(ReadAdbStatus(socket.get(), "host:kill request"));

    // Wait briefly for the daemon to close its end of the socket on exit so
    // the listening port is released before callers or external tools reconnect.
    constexpr int kEofPollAttempts = 50;
    constexpr auto kEofPollInterval = std::chrono::milliseconds(10);
    android::base::socketSetNonBlocking(socket.get());
    char ch = 0;
    for (int i = 0; i < kEofPollAttempts; ++i) {
        const ssize_t ret = android::base::socketRecv(socket.get(), &ch, 1);
        if (ret == 0 || (ret < 0 && errno != EAGAIN && errno != EWOULDBLOCK)) {
            break;
        }
        std::this_thread::sleep_for(kEofPollInterval);
    }

    return absl::OkStatus();
}

int AdbHostServer::getDefaultClientPort() {
    return g_default_client_port.load();
}

int AdbHostServer::setDefaultClientPortForTesting(int port) {
    return g_default_client_port.exchange(port);
}

int AdbHostServer::getClientPort() {
    int client_port = getDefaultClientPort();
    std::string env = System::Get()->EnvGet(kClientPortEnvVar);
    if (!env.empty()) {
        long port = strtol(env.c_str(), nullptr, 0);
        if (port <= 0 || port >= 65536) {
            LOG(ERROR) << "Env. var " << kClientPortEnvVar << " must be a number "
                       << "in 1..65535 range. Got " << port;
            return -1;
        }
        client_port = static_cast<int>(port);
    }
    return client_port;
}

}  // namespace goldfish::adb
