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
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "absl/log/log.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#ifdef _WIN32
#include "absl/strings/ascii.h"
#endif
#include "absl/strings/str_cat.h"
#ifdef _WIN32
#include "absl/strings/str_format.h"
#endif
#include "absl/strings/str_join.h"
#include "absl/strings/str_split.h"

#include "android/base/system.h"
#include "goldfish/async/launch_config.h"
#ifdef _WIN32
#include "goldfish/parsing/utf16.h"
#endif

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

std::string PathToUtf8(const std::filesystem::path& path) {
#ifdef _WIN32
    return ::goldfish::parsing::Utf16ToUtf8(path.u16string());
#else
    return path.native();
#endif
}

std::filesystem::path Utf8ToPath(std::string_view utf8) {
#ifdef _WIN32
    // Avoid std::filesystem::path(std::u8string_view), which throws under
    // MSVC STL on invalid UTF-8 and terminates when /EHs- is enabled.
    return std::filesystem::path(::goldfish::parsing::Utf8ToUtf16(utf8));
#else
    return std::filesystem::path(utf8);
#endif
}

std::string NormalizePathKey(const std::filesystem::path& path) {
    std::filesystem::path normalized = path.lexically_normal();
    if (normalized.filename().empty() && normalized.has_relative_path()) {
        normalized = normalized.parent_path();
    }
    std::string utf8 = PathToUtf8(normalized);
#ifdef _WIN32
    return absl::AsciiStrToLower(utf8);
#else
    return utf8;
#endif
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
            excluded_keys.insert(NormalizePathKey(dir));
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
        if (excluded_keys.contains(NormalizePathKey(Utf8ToPath(unquoted)))) {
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

::goldfish::async::LaunchConfig BuildLaunchConfig(const LaunchOptions& options,
                                                  std::vector<std::string> args) {
    absl::flat_hash_map<std::string, std::string> env = {
        {std::string(kEnvExtendedControls), std::string(kEnabledValue)},
    };
    if (!options.discovery_directory.empty()) {
        env.emplace(std::string(kEnvDiscoveryDir), PathToUtf8(options.discovery_directory));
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
    return ::goldfish::async::LaunchConfig{
        .exe_path = options.device_hub_binary,
        .args = std::move(args),
        .environment = std::move(env),
        .inherit_environment = true,
        .new_process_group = true,
        .stdio_mode = options.verbose ? ::goldfish::async::LaunchConfig::StdioMode::kInherit
                                      : ::goldfish::async::LaunchConfig::StdioMode::kNone,
        .redirect_stderr_to_stdout = true,
    };
}

}  // namespace

absl::StatusOr<::goldfish::async::LaunchConfig> BuildWindowedLaunchConfig(
        const LaunchOptions& options) {
    if (absl::Status status = ValidateLaunchInputs(options); !status.ok()) {
        return status;
    }

    std::vector<std::string> args = {
        std::string(kFlagEmulator),          std::string(kFlagProtocol),
        std::string(kDefaultProtocolV1),     std::string(kFlagEmulatorSerialPort),
        absl::StrCat(options.serial_number),
    };

    LOG(INFO) << "Launching Android Device Hub: " << PathToUtf8(options.device_hub_binary) << " "
              << absl::StrJoin(args, " ");
    return BuildLaunchConfig(options, std::move(args));
}

absl::StatusOr<::goldfish::async::LaunchConfig> BuildEmbeddedLaunchConfig(
        const LaunchOptions& options) {
    if (absl::Status status = ValidateLaunchInputs(options); !status.ok()) {
        return status;
    }

    std::vector<std::string> args = {
        std::string(kFlagEmulatorSerialPort),
        absl::StrCat(options.serial_number),
        std::string(kFlagConfig),
        std::string(kConfigAndroidStudioEmbedded),
        std::string(kFlagProtocol),
        std::string(kDefaultProtocolV1),
    };

    LOG(INFO) << "Launching embedded Android Device Hub helper: "
              << PathToUtf8(options.device_hub_binary) << " " << absl::StrJoin(args, " ");
    return BuildLaunchConfig(options, std::move(args));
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
