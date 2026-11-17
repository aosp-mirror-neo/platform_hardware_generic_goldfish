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
     * @brief Get the ADB client port to use for this emulator instance.
     *
     * @return The ADB client port.
     */
    static int getClientPort();

    /**
     * @brief Run a shell command on an emulator instance via the local ADB server configured by
     * `getClientPort()`.
     *
     * @param shell_command The shell command to execute.
     * @param serial_number The optional serial number of the emulator (e.g. 5554 for emulator-5554,
     * or 0 for any).
     * @return absl::OkStatus() on success, or an error Status (e.g. absl::UnauthenticatedError if
     * unauthorized).
     */
    static absl::Status runShellCommand(const std::string& shell_command, int serial_number);

    /**
     * @brief Run a shell command on an emulator instance via the local ADB server.
     *
     * @param shell_command The shell command to execute.
     * @param serial_number The optional serial number of the emulator (e.g. 5554 for emulator-5554,
     * or 0 for any).
     * @param adb_client_port The localhost TCP port the ADB server is listening on.
     * @return absl::OkStatus() on success, or an error Status (e.g. absl::UnauthenticatedError if
     * unauthorized).
     */
    static absl::Status runShellCommand(const std::string& shell_command, int serial_number,
                                        int adb_client_port);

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
