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

#pragma once
#include <chrono>
#include <string>
#include <string_view>

#include "absl/status/status.h"
#include "absl/status/statusor.h"

namespace goldfish::adb {

/**
 * @brief Utility class for interacting with the host ADB Server.
 */
struct AdbHostServer {
    /**
     * @brief Notify the host server that an emulator instance is listening for connections.
     *
     * @param adb_emulator_port The localhost TCP port the emulator is listening on.
     * @param adb_client_port The localhost TCP port the ADB server is listening on.
     * @return True on success, false on error.
     */
    static bool notify(int adb_emulator_port, int adb_client_port);

    /**
     * @brief Default ADB client port value.
     */
    static constexpr int kDefaultAdbClientPort = 5037;

    /**
     * @brief Name of the environment variable that overrides the ADB client port.
     */
    static constexpr std::string_view kClientPortEnvVar = "ANDROID_ADB_SERVER_PORT";

    /**
     * @brief Get the ADB client port used when `kClientPortEnvVar` is unset or empty.
     *
     * @return `kDefaultAdbClientPort`, unless a test replaced it with
     * `setDefaultClientPortForTesting()`.
     */
    static int getDefaultClientPort();

    /**
     * @brief Replace the port returned by `getDefaultClientPort()`.
     *
     * Only for tests, so that default-port code paths talk to a local fake instead of a real
     * ADB server on `kDefaultAdbClientPort`.
     *
     * @param port The port to report as the default ADB client port.
     * @return The previous default ADB client port, so the caller can restore it.
     */
    static int setDefaultClientPortForTesting(int port);

    /**
     * @brief Get the ADB client port to use for this emulator instance.
     *
     * @return The port named by `kClientPortEnvVar`, -1 if that value is not a port in the
     * 1..65535 range, or `getDefaultClientPort()` if the variable is unset or empty.
     */
    static int getClientPort();

    /**
     * @brief Run a shell command on an emulator instance via the local ADB server configured by
     * `getClientPort()`, waiting for the guest command stream to reach EOF (with a bounded
     * timeout) before closing the socket.
     *
     * @param shell_command The shell command to execute.
     * @param serial_number The optional serial number of the emulator (e.g. 5554 for emulator-5554,
     * or 0 for any).
     * @return absl::OkStatus() on success, absl::DeadlineExceededError if the guest stream does
     * not reach EOF before the timeout, or another error Status (e.g. absl::UnauthenticatedError
     * if unauthorized).
     */
    static absl::Status runShellCommand(const std::string& shell_command, int serial_number);

    /**
     * @brief Default upper bound for draining a legacy `shell:` stream to EOF before closing the
     * socket. Kept strictly below `EventLoop::kDefaultShutdownTimeout` (5s) so `~AdbShellRunner()`
     * cannot stall past shutdown.
     */
    static constexpr std::chrono::milliseconds kDefaultShellDrainTimeout =
            std::chrono::seconds(3);

    /**
     * @brief Run a shell command on an emulator instance via the local ADB server, waiting for the
     * guest command stream to reach EOF (up to `kDefaultShellDrainTimeout`) before closing the
     * socket.
     *
     * @param shell_command The shell command to execute.
     * @param serial_number The optional serial number of the emulator (e.g. 5554 for emulator-5554,
     * or 0 for any).
     * @param adb_client_port The localhost TCP port the ADB server is listening on.
     * @return absl::OkStatus() on success, absl::DeadlineExceededError if the guest stream does
     * not reach EOF before the timeout, or another error Status (e.g. absl::UnauthenticatedError
     * if unauthorized).
     */
    static absl::Status runShellCommand(const std::string& shell_command, int serial_number,
                                        int adb_client_port);

    /**
     * @brief Run a shell command on an emulator instance via the local ADB server, waiting for the
     * guest command stream to reach EOF (up to `drain_timeout`) before closing the socket.
     *
     * @param shell_command The shell command to execute.
     * @param serial_number The optional serial number of the emulator (e.g. 5554 for emulator-5554,
     * or 0 for any).
     * @param adb_client_port The localhost TCP port the ADB server is listening on.
     * @param drain_timeout Maximum time to wait for EOF on the shell stream after ADB returns OKAY.
     * @return absl::OkStatus() on success, absl::DeadlineExceededError if the guest stream does
     * not reach EOF before `drain_timeout`, or another error Status (e.g.
     * absl::UnauthenticatedError if unauthorized or an errno status on socket read failure).
     */
    static absl::Status runShellCommand(const std::string& shell_command, int serial_number,
                                        int adb_client_port,
                                        std::chrono::milliseconds drain_timeout);

    /**
     * @brief Get the ADB protocol version reported by the running daemon.
     *
     * @return The ADB protocol version, or an error status if unavailable.
     */
    static absl::StatusOr<int> getProtocolVersion();

    /**
     * @brief Request the running host ADB server configured by `getClientPort()` to terminate
     * ("host:kill").
     *
     * @return absl::OkStatus() if a running server accepted the kill request,
     *         absl::UnavailableError if no ADB server is listening,
     *         absl::InvalidArgumentError if `getClientPort()` is invalid,
     *         or another error status if the request failed.
     */
    static absl::Status killServer();

    /**
     * @brief Request the running host ADB server to terminate ("host:kill").
     *
     * @param adb_client_port The localhost TCP port the ADB server is listening on.
     * @return absl::OkStatus() if a running server accepted the kill request,
     *         absl::UnavailableError if no ADB server is listening on `adb_client_port`,
     *         absl::InvalidArgumentError if `adb_client_port` is invalid,
     *         or another error status if the request failed.
     */
    static absl::Status killServer(int adb_client_port);
};

}  // namespace goldfish::adb
