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

#ifdef _WIN32
#include <algorithm>
#endif
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/base/log_severity.h"
#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "absl/log/log.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/ascii.h"
#include "absl/strings/str_cat.h"
#ifdef _WIN32
#include "absl/strings/str_format.h"
#endif
#include "absl/strings/str_join.h"
#include "absl/strings/str_split.h"
#include "absl/strings/strip.h"

#include "android/base/system.h"
#include "goldfish/async/launch_config.h"
#include "output_buffer.h"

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
constexpr std::string_view kEnvDiscoveryDir = "ANDROID_EMULATOR_DISCOVERY_DIR";
constexpr std::string_view kEnabledValue = "1";
#ifdef _WIN32
constexpr char kPathListSeparator = ';';
#else
constexpr char kPathListSeparator = ':';
#endif

// Normalize search-path entries directly as UTF-8 strings rather than via
// `std::filesystem::path(std::string_view)`: MSVC STL's narrow path constructor
// passes `MB_ERR_INVALID_CHARS` and aborts under `/EHs-` if a caller's `PATH`
// contains malformed non-UTF-8 bytes.
std::string NormalizePathKey(std::string_view path) {
    std::string key(path);
#ifdef _WIN32
    std::replace(key.begin(), key.end(), '/', '\\');
    while (key.size() > 1 && key.back() == '\\' && !(key.size() == 3 && key[1] == ':')) {
        key.pop_back();
    }
    absl::AsciiStrToLower(&key);
#else
    while (key.size() > 1 && key.back() == '/') {
        key.pop_back();
    }
#endif
    return key;
}

std::optional<std::string> FilterLibrarySearchPath(
        std::string_view current_value, const std::vector<std::filesystem::path>& excluded_dirs) {
    if (current_value.empty() || excluded_dirs.empty()) {
        return std::nullopt;
    }

    absl::flat_hash_set<std::string> excluded_keys;
    excluded_keys.reserve(excluded_dirs.size());
    for (const std::filesystem::path& dir : excluded_dirs) {
        if (!dir.empty()) {
            excluded_keys.insert(NormalizePathKey(dir.lexically_normal().string()));
        }
    }
    if (excluded_keys.empty()) {
        return std::nullopt;
    }

    std::vector<std::string_view> kept;
    bool removed_any = false;
    for (std::string_view entry :
         absl::StrSplit(current_value, kPathListSeparator, absl::SkipEmpty())) {
        std::string_view unquoted = entry;
#ifdef _WIN32
        if (unquoted.size() >= 2 && unquoted.front() == '"' && unquoted.back() == '"') {
            unquoted = unquoted.substr(1, unquoted.size() - 2);
        }
#endif
        if (excluded_keys.contains(NormalizePathKey(unquoted))) {
            removed_any = true;
            continue;
        }
        kept.push_back(entry);
    }
    if (!removed_any) {
        return std::nullopt;
    }
    const std::string separator(1, kPathListSeparator);
    return absl::StrJoin(kept, separator);
}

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

std::string FormatUnexpectedTermination(int64_t exit_status, int term_signal) {
    const std::string formatted_status = FormatExitStatus(exit_status);
    if (term_signal != 0) {
        return absl::StrCat("terminated unexpectedly with signal ", term_signal, " (exit status ",
                            formatted_status, ")");
    }
    return absl::StrCat("exited unexpectedly with status ", formatted_status);
}

void LogDeviceHubFailure(absl::LogSeverity severity, std::string_view failure_msg,
                         const android::goldfish::OutputBuffer::Contents& output) {
    const std::string_view trimmed = absl::StripTrailingAsciiWhitespace(output.text);
    if (trimmed.empty()) {
        LOG(LEVEL(severity)) << failure_msg;
        return;
    }

    LOG(LEVEL(severity)) << failure_msg << " Android Device Hub output:";
    if (output.truncated) {
        LOG(LEVEL(severity)) << "[android-device-hub] ... (earlier output truncated) ...";
    }
    for (std::string_view line : absl::StrSplit(trimmed, '\n')) {
        LOG(LEVEL(severity)) << "[android-device-hub] " << absl::StripSuffix(line, "\r");
    }
}

absl::Status ValidateLaunchInputs(const LaunchOptions& options) {
    if (options.device_hub_binary.empty()) {
        return absl::InvalidArgumentError(
                "Cannot launch Android Device Hub: executable path is empty. Ensure "
                "'android-device-hub' is packaged under the emulator directory or pass "
                "'-no-window'.");
    }
    if (options.serial_number < kMinTcpPort || options.serial_number > kMaxTcpPort) {
        return absl::InvalidArgumentError(
                absl::StrCat("Cannot launch Android Device Hub: emulator console serial port ",
                             options.serial_number, " must be between ", kMinTcpPort, " and ",
                             kMaxTcpPort, "."));
    }
    return absl::OkStatus();
}

absl::StatusOr<::goldfish::async::LaunchConfig> BuildLaunchConfig(const LaunchOptions& options,
                                                                  std::string_view description,
                                                                  std::vector<std::string> args) {
    if (absl::Status status = ValidateLaunchInputs(options); !status.ok()) {
        return status;
    }

    LOG(INFO) << "Launching " << description << ": " << options.device_hub_binary.string() << " "
              << absl::StrJoin(args, " ");

    absl::flat_hash_map<std::string, std::string> env = {
        {std::string(kEnvExtendedControls), std::string(kEnabledValue)},
    };
    if (!options.discovery_directory.empty()) {
        env.emplace(std::string(kEnvDiscoveryDir), options.discovery_directory.string());
    }
    if (!options.excluded_library_dirs.empty()) {
        const char* lib_search_var = android::base::System::k_library_search_list_env_var_name;
        const std::string current_search_path =
                android::base::System::Get()->EnvGet(lib_search_var);
        if (std::optional<std::string> filtered =
                    FilterLibrarySearchPath(current_search_path, options.excluded_library_dirs);
            filtered.has_value()) {
            env.emplace(lib_search_var, *std::move(filtered));
        }
    }

    using StdioMode = ::goldfish::async::LaunchConfig::StdioMode;
    StdioMode stdio_mode = StdioMode::kNone;
    ::goldfish::async::LaunchConfig::OutputCallback pipe_stdout_callback;
    if (options.verbose) {
        stdio_mode = StdioMode::kInherit;
    } else if (options.output_callback != nullptr) {
        stdio_mode = StdioMode::kPipe;
        pipe_stdout_callback = options.output_callback;
    }

    return ::goldfish::async::LaunchConfig{
        .exe_path = options.device_hub_binary,
        .args = std::move(args),
        .environment = std::move(env),
        .inherit_environment = true,
        .new_process_group = true,
        .stdio_mode = stdio_mode,
        .redirect_stderr_to_stdout = true,
        .pipe_stdout_callback = std::move(pipe_stdout_callback),
    };
}

}  // namespace

absl::StatusOr<::goldfish::async::LaunchConfig> BuildWindowedLaunchConfig(
        const LaunchOptions& options) {
    return BuildLaunchConfig(options, "Android Device Hub",
                             {
                                 std::string(kFlagEmulator),
                                 std::string(kFlagProtocol),
                                 std::string(kDefaultProtocolV1),
                                 std::string(kFlagEmulatorSerialPort),
                                 absl::StrCat(options.serial_number),
                             });
}

absl::StatusOr<::goldfish::async::LaunchConfig> BuildEmbeddedLaunchConfig(
        const LaunchOptions& options) {
    return BuildLaunchConfig(options, "embedded Android Device Hub helper",
                             {
                                 std::string(kFlagEmulatorSerialPort),
                                 absl::StrCat(options.serial_number),
                                 std::string(kFlagConfig),
                                 std::string(kConfigAndroidStudioEmbedded),
                                 std::string(kFlagProtocol),
                                 std::string(kDefaultProtocolV1),
                             });
}

ExitOutcome ClassifyWindowedExit(int64_t exit_status, int term_signal, bool shutdown_in_progress,
                                 const android::goldfish::OutputBuffer::Contents& output) {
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

    const std::string failure_msg = absl::StrCat(
            "Android Device Hub UI process ", FormatUnexpectedTermination(exit_status, term_signal),
            ". Re-run with '-verbose' to inspect startup logs, or pass '-no-window' to run "
            "headless.");
    LogDeviceHubFailure(absl::LogSeverity::kError, failure_msg, output);
    return {.disposition = ExitDisposition::kUnexpectedFailure,
            .status = absl::InternalError(failure_msg)};
}

void LogEmbeddedExit(int64_t exit_status, int term_signal, bool shutdown_in_progress,
                     const android::goldfish::OutputBuffer::Contents& output) {
    if (shutdown_in_progress) {
        VLOG(1) << "Embedded Android Device Hub helper exited during shutdown (status "
                << exit_status << ", signal " << term_signal << ")";
        return;
    }

    if (exit_status == 0 && term_signal == 0) {
        LOG(INFO) << "Embedded Android Device Hub helper exited cleanly.";
        return;
    }

    const std::string failure_msg = absl::StrCat(
            "Embedded Android Device Hub helper ",
            FormatUnexpectedTermination(exit_status, term_signal),
            "; emulator continues running, and Extended Controls will remain unavailable until "
            "the helper restarts. Re-run with '-verbose' to inspect startup logs.");
    LogDeviceHubFailure(absl::LogSeverity::kWarning, failure_msg, output);
}

}  // namespace goldfish::launcher::device_hub
