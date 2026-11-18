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

#include "launch_device_hub.h"

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/log/log.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#ifdef _WIN32
#include "absl/strings/str_format.h"
#endif
#include "absl/strings/str_join.h"

#include "goldfish/async/launch_config.h"

namespace goldfish::launcher::device_hub {
namespace {

constexpr int kMinTcpPort = 1;
constexpr int kMaxTcpPort = 65535;
constexpr std::string_view kFlagEmulator = "--emulator";
constexpr std::string_view kFlagConfig = "--config";
constexpr std::string_view kConfigAndroidStudioEmbedded = "android-studio-embedded";
constexpr std::string_view kFlagProtocol = "--protocol";
constexpr std::string_view kDefaultProtocolV1 = "v1";
constexpr std::string_view kFlagEmulatorSerialPort = "--emulator-serial-port";
constexpr std::string_view kEnvExtendedControls = "AEMU_EXTENDED_CONTROLS";
constexpr std::string_view kEnabledValue = "1";

std::string FormatExitStatus(int64_t exit_status) {
#ifdef _WIN32
    // Windows NTSTATUS / exception exit codes (e.g. STATUS_DLL_NOT_FOUND =
    // 0xC0000135) have bit 31 set on the 32-bit process exit code and are much
    // easier to diagnose in hex alongside decimal.
    const auto code32 = static_cast<uint32_t>(exit_status);
    if ((exit_status >= 0x80000000LL && exit_status <= 0xFFFFFFFFLL) ||
        (exit_status >= -0x80000000LL && exit_status < -255 && (code32 & 0x80000000U) != 0U)) {
        return absl::StrFormat("%d (0x%08X)", exit_status, code32);
    }
#endif
    return absl::StrCat(exit_status);
}

absl::Status ValidateLaunchInputs(const std::filesystem::path& device_hub_binary,
                                  int serial_number) {
    if (device_hub_binary.empty()) {
        return absl::InvalidArgumentError(
                "Cannot launch Android Device Hub: executable path is empty. Ensure "
                "'android-device-hub' is packaged under the emulator directory or pass "
                "'-no-window'.");
    }
    if (serial_number < kMinTcpPort || serial_number > kMaxTcpPort) {
        return absl::InvalidArgumentError(absl::StrCat(
                "Cannot launch Android Device Hub: emulator console serial port ", serial_number,
                " must be between ", kMinTcpPort, " and ", kMaxTcpPort, "."));
    }
    return absl::OkStatus();
}

}  // namespace

absl::StatusOr<::goldfish::async::LaunchConfig> BuildWindowedLaunchConfig(
        const std::filesystem::path& device_hub_binary, int serial_number) {
    if (absl::Status status = ValidateLaunchInputs(device_hub_binary, serial_number);
        !status.ok()) {
        return status;
    }

    std::vector<std::string> args = {
        std::string(kFlagEmulator),
        std::string(kFlagProtocol),
        std::string(kDefaultProtocolV1),
        std::string(kFlagEmulatorSerialPort),
        absl::StrCat(serial_number),
    };

    LOG(INFO) << "Launching Android Device Hub: " << device_hub_binary.string() << " "
              << absl::StrJoin(args, " ");
    return ::goldfish::async::LaunchConfig{
        .exe_path = device_hub_binary,
        .args = std::move(args),
        .environment = {{std::string(kEnvExtendedControls), std::string(kEnabledValue)}},
        .new_process_group = true,
        .stdio_mode = ::goldfish::async::LaunchConfig::StdioMode::kNone,
        .redirect_stderr_to_stdout = true,
    };
}

absl::StatusOr<::goldfish::async::LaunchConfig> BuildEmbeddedLaunchConfig(
        const std::filesystem::path& device_hub_binary, int serial_number) {
    if (absl::Status status = ValidateLaunchInputs(device_hub_binary, serial_number);
        !status.ok()) {
        return status;
    }

    std::vector<std::string> args = {
        std::string(kFlagEmulatorSerialPort),
        absl::StrCat(serial_number),
        std::string(kFlagConfig),
        std::string(kConfigAndroidStudioEmbedded),
        std::string(kFlagProtocol),
        std::string(kDefaultProtocolV1),
    };

    LOG(INFO) << "Launching embedded Android Device Hub helper: " << device_hub_binary.string()
              << " " << absl::StrJoin(args, " ");
    return ::goldfish::async::LaunchConfig{
        .exe_path = device_hub_binary,
        .args = std::move(args),
        .environment = {{std::string(kEnvExtendedControls), std::string(kEnabledValue)}},
        .new_process_group = true,
        .stdio_mode = ::goldfish::async::LaunchConfig::StdioMode::kNone,
        .redirect_stderr_to_stdout = true,
    };
}

ExitOutcome ClassifyWindowedExit(int64_t exit_status, int term_signal, bool shutdown_in_progress) {
    if (shutdown_in_progress) {
        VLOG(1) << "Android Device Hub exited during shutdown (status " << exit_status
                << ", signal " << term_signal << ")";
        return {.disposition = ExitDisposition::kIgnoredDuringShutdown,
                .status = absl::OkStatus()};
    }

    if (exit_status == 0 && term_signal == 0) {
        LOG(INFO) << "Android Device Hub window closed; shutting down emulator.";
        return {.disposition = ExitDisposition::kStopEmulatorCleanly,
                .status = absl::OkStatus()};
    }

    const std::string formatted_status = FormatExitStatus(exit_status);
    const std::string failure_msg =
            term_signal != 0
                    ? absl::StrCat("Android Device Hub UI process terminated unexpectedly with "
                                   "signal ",
                                   term_signal, " (exit status ", formatted_status,
                                   "). Re-run with '-verbose' to inspect startup logs, or pass "
                                   "'-no-window' to run headless.")
                    : absl::StrCat("Android Device Hub UI process exited unexpectedly with status ",
                                   formatted_status,
                                   ". Re-run with '-verbose' to inspect startup logs, or pass "
                                   "'-no-window' to run headless.");
    LOG(ERROR) << failure_msg;
    return {.disposition = ExitDisposition::kUnexpectedFailure,
            .status = absl::InternalError(failure_msg)};
}

void LogEmbeddedExit(int64_t exit_status, int term_signal, bool shutdown_in_progress) {
    if (shutdown_in_progress) {
        VLOG(1) << "Embedded Android Device Hub helper exited during shutdown (status "
                << exit_status << ", signal " << term_signal << ")";
        return;
    }

    if (exit_status == 0 && term_signal == 0) {
        LOG(INFO) << "Embedded Android Device Hub helper exited cleanly.";
        return;
    }

    const std::string formatted_status = FormatExitStatus(exit_status);
    if (term_signal != 0) {
        LOG(WARNING) << "Embedded Android Device Hub helper terminated unexpectedly with signal "
                     << term_signal << " (exit status " << formatted_status
                     << "); emulator continues running, and Extended Controls will remain "
                        "unavailable until the helper restarts. Re-run with '-verbose' to inspect "
                        "startup logs.";
        return;
    }
    LOG(WARNING) << "Embedded Android Device Hub helper exited unexpectedly with status "
                 << formatted_status
                 << "; emulator continues running, and Extended Controls will remain unavailable "
                    "until the helper restarts. Re-run with '-verbose' to inspect startup logs.";
}

}  // namespace goldfish::launcher::device_hub
