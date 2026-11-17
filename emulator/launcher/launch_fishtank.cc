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

#include "launch_fishtank.h"

#include <cstdint>
#include <filesystem>
#include <string>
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

#include "android/cmdline_option.h"
#include "goldfish/async/launch_config.h"

namespace goldfish::launcher::fishtank {
namespace {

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

}  // namespace

absl::StatusOr<::goldfish::async::LaunchConfig> LaunchConfig(
        const std::filesystem::path& fishtank_binary, const std::string& avd_name,
        int serial_number, const AndroidOptions& opts) {
    std::vector<std::string> args;
    // Don't pass avd_name when it's an android build.
    if (avd_name != "<build>") {
        args.push_back(absl::StrCat("@", avd_name));
    }
    args.push_back("-fishtank");
    args.push_back(absl::StrCat(serial_number));
    args.push_back("-verbose");
    if (opts.qt_hide_window) {
        args.push_back("-qt-hide-window");
    }

    LOG(INFO) << "Fishtank launch command: " << fishtank_binary << " " << absl::StrJoin(args, " ");
    return ::goldfish::async::LaunchConfig{
        .exe_path = fishtank_binary,
        .args = std::move(args),
        .new_process_group = true,
        .stdio_mode = opts.fishtank_stdout ? ::goldfish::async::LaunchConfig::StdioMode::kInherit
                                           : ::goldfish::async::LaunchConfig::StdioMode::kNone,
        .redirect_stderr_to_stdout = true,
    };
}

absl::Status CheckAndLogFishtankExit(int64_t exit_status, int term_signal,
                                     bool shutdown_in_progress) {
    if (shutdown_in_progress || (exit_status == 0 && term_signal == 0)) {
        VLOG(1) << "Fishtank exited with status " << exit_status << ", signal " << term_signal;
        return absl::OkStatus();
    }

    const std::string formatted_status = FormatExitStatus(exit_status);
    const std::string failure_msg =
            term_signal != 0 ? absl::StrCat("Fishtank (UI) terminated unexpectedly with signal ",
                                            term_signal, " (exit status ", formatted_status, ")")
                             : absl::StrCat("Fishtank (UI) exited unexpectedly with status ",
                                            formatted_status);
    LOG(ERROR) << failure_msg;
    return absl::InternalError(failure_msg);
}

}  // namespace goldfish::launcher::fishtank
