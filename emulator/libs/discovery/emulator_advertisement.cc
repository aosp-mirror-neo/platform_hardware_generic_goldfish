// Copyright (C) 2020 The Android Open Source Project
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

#include "goldfish/discovery/emulator_advertisement.h"

#include <sys/stat.h>

#include <cstddef>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/log/check.h"
#include "absl/log/log.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/ascii.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_format.h"
#include "absl/strings/strip.h"
#include "absl/time/clock.h"
#include "absl/time/time.h"

#include "android/goldfish/ini_file.h"
#include "android/process/process.h"
#include "android/status/status_macros.h"
#include "goldfish/file/file.h"
#include "goldfish/file/file_atomic.h"
#include "goldfish/parsing/from_chars.h"

namespace goldfish::discovery {

namespace fs = std::filesystem;

using android::base::Process;
using android::goldfish::IniFile;
namespace file = android::base::file;

namespace {

constexpr std::string_view kDiscoveryPrefix = "pid_";
constexpr std::string_view kDiscoverySuffix = ".ini";
constexpr std::string_view kDiscoveryTempSuffix = ".ini.tmp";
constexpr std::string_view kDiscoveryStagingPrefix = ".ini.tmp.tmp.";
constexpr const char* kLocationFormat = "pid_%d.ini";

std::optional<android::base::Pid> CurrentPid() {
    if (const auto me = Process::Me()) {
        return me->pid();
    }
    return std::nullopt;
}

std::optional<android::base::Pid> ParsePositivePid(std::string_view digits) {
    const auto pid = goldfish::parsing::FromChars<android::base::Pid>(digits);
    return (pid && *pid > 0) ? pid : std::nullopt;
}

bool HasNonEmptyPrefixMatch(std::string_view value, std::string_view prefix) {
    return value.size() > prefix.size() && absl::StartsWith(value, prefix);
}

std::optional<std::string_view> ExtractDiscoveryFilePidDigits(std::string_view filename) {
    if (!absl::ConsumePrefix(&filename, kDiscoveryPrefix)) {
        return std::nullopt;
    }
    const size_t dot_ini = filename.find(kDiscoverySuffix);
    if (dot_ini == std::string_view::npos) {
        return std::nullopt;
    }
    // Accept finalized `pid_<pid>.ini`, atomic-write temp `pid_<pid>.ini.tmp`,
    // and POSIX CreatePrivateFileExclusive() staging `pid_<pid>.ini.tmp.tmp.XXXXXX`
    // so GC does not race with a live peer's Write().
    const std::string_view suffix = filename.substr(dot_ini);
    if (suffix != kDiscoverySuffix && suffix != kDiscoveryTempSuffix &&
        !HasNonEmptyPrefixMatch(suffix, kDiscoveryStagingPrefix)) {
        return std::nullopt;
    }
    return filename.substr(0, dot_ini);
}

absl::Status ValidateDiscoveryDirectory(const fs::path& discovery_directory) {
    if (discovery_directory.empty()) {
        return absl::InvalidArgumentError(
                "Emulator discovery directory must not be empty; pass a valid discovery "
                "directory.");
    }
    if (!file::is_dir(discovery_directory)) {
        return absl::NotFoundError(
                absl::StrCat("Emulator discovery directory '", discovery_directory.string(),
                             "' does not exist or is not a directory. Start an emulator or check "
                             "discovery directory permissions."));
    }
    return absl::OkStatus();
}

bool IsEmulatorProcess(std::string_view exe_path) {
    // Extract the executable filename across POSIX and Windows separators.
    if (const size_t sep = exe_path.find_last_of("/\\"); sep != std::string_view::npos) {
        exe_path.remove_prefix(sep + 1);
    }
    // Defense-in-depth for Linux /proc/<pid>/exe paths when an executable is
    // replaced on disk (Process::Exe() currently reads /proc/<pid>/cmdline).
    constexpr std::string_view kDeletedSuffix = " (deleted)";
    absl::ConsumeSuffix(&exe_path, kDeletedSuffix);

    std::string name = absl::AsciiStrToLower(exe_path);
    constexpr std::string_view kExeSuffix = ".exe";
    if (absl::EndsWith(name, kExeSuffix)) {
        name.resize(name.size() - kExeSuffix.size());
    }

    const bool matched = name == "emulator" || HasNonEmptyPrefixMatch(name, "emulator-") ||
                         HasNonEmptyPrefixMatch(name, "emulator64-") ||
                         HasNonEmptyPrefixMatch(name, "qemu-system-");
    VLOG(1) << "Executable '" << name << "' is " << (matched ? "" : "not ")
            << "an emulator process.";
    return matched;
}

// Checks whether `discovery_entry` belongs to a live emulator process.
// Expected entries in the discovery directory are either:
// - a discovery file: `pid_<pid>.ini` (or its in-flight `.tmp` / `.tmp.tmp.*` staging file)
// - a per-process JWK directory: `<pid>/`
bool IsPidAlive(fs::path /*my_file*/, fs::path discovery_entry) {
    const std::string entry_name = discovery_entry.filename().string();
    std::string_view pid_digits;
    if (file::is_file(discovery_entry)) {
        const std::optional<std::string_view> extracted = ExtractDiscoveryFilePidDigits(entry_name);
        if (!extracted) {
            // Not a discovery file..
            return false;
        }
        pid_digits = *extracted;
    } else if (file::is_dir(discovery_entry)) {
        // Per-process JWK directories are named `<pid>`, so the directory name
        // itself is expected to be a numeric PID.
        pid_digits = entry_name;
    } else {
        return false;
    }

    const std::optional<android::base::Pid> parsed_pid = ParsePositivePid(pid_digits);
    if (!parsed_pid) {
        return false;
    }
    const android::base::Pid pid = *parsed_pid;

    VLOG(1) << "Checking liveness of " << pid;
    if (const auto me = Process::Me()) {
        VLOG(1) << "I'm an emulator proc, my name is: " << me->Exe() << " (" << me->pid() << ")";
        // Maybe it is me, i'm alive!
        if (me->pid() == pid) {
            return true;
        }
    }

    auto proc = Process::FromPid(pid);
    if (!proc || !proc->IsAlive()) {
        // tsk tsk process is not alive.
        VLOG(1) << "pid: " << pid << " is not alive";
        return false;
    }

    auto name = proc->Exe();
    if (IsEmulatorProcess(name)) {
        // It's a qemu or emulator process.. Let's keep it alive.
        VLOG(1) << name << " is an emulator process, so the pid file is alive.";
        return true;
    }

    VLOG(1) << "No idea what " << name << " is.. you are dead.";
    return false;
}

}  // namespace

absl::StatusOr<std::vector<fs::path>> DiscoverRunningEmulators(
        const fs::path& discovery_directory, const LivenessChecker& liveness_checker) {
    VLOG(1) << "Scanning " << discovery_directory.string();
    RETURN_IF_ERROR(ValidateDiscoveryDirectory(discovery_directory));
    fs::path my_file;
    if (const auto pid = CurrentPid()) {
        my_file = discovery_directory / absl::StrFormat(kLocationFormat, *pid);
    }
    const auto is_alive = [&](const fs::path& mine, const fs::path& entry) {
        return liveness_checker ? liveness_checker(mine, entry) : IsPidAlive(mine, entry);
    };
    std::vector<fs::path> discovered;
    for (const fs::path& entry : file::scan_dir(discovery_directory)) {
        const bool is_ini_file =
                file::is_file(entry) && absl::EndsWith(entry.filename().string(), kDiscoverySuffix);
        if (is_ini_file && entry != my_file && is_alive(my_file, entry)) {
            discovered.push_back(entry);
        }
    }
    return discovered;
}

absl::StatusOr<fs::path> DiscoverEmulatorWithProperties(const EmulatorProperties& props,
                                                        const fs::path& discovery_directory,
                                                        const LivenessChecker& liveness_checker) {
    ASSIGN_OR_RETURN(const auto discovered,
                     DiscoverRunningEmulators(discovery_directory, liveness_checker));
    for (const fs::path& discovery_file : discovered) {
        IniFile ini(discovery_file);
        if (!ini.Read()) continue;

        bool match = true;
        for (const auto& [key, val] : props) {
            match = match && ini.HasKey(key) && ini.GetString(key, "") == val;
        }
        if (match) return discovery_file;
    }

    return absl::NotFoundError("No matching emulator found");
}

absl::StatusOr<std::unique_ptr<EmulatorAdvertisement>> EmulatorAdvertisement::Create(
        fs::path discovery_directory, LivenessChecker liveness_checker) {
    RETURN_IF_ERROR(ValidateDiscoveryDirectory(discovery_directory));
    const auto pid = CurrentPid();
    if (!pid) {
        return absl::InternalError(
                "Failed to determine current process ID for emulator advertisement.");
    }
    if (!liveness_checker) {
        liveness_checker = IsPidAlive;
    }
    fs::path location = discovery_directory / absl::StrFormat(kLocationFormat, *pid);
    fs::path pid_directory = discovery_directory / std::to_string(*pid);
    return std::make_unique<EmulatorAdvertisement>(Passkey{}, std::move(discovery_directory),
                                                   std::move(location), std::move(pid_directory),
                                                   std::move(liveness_checker));
}

EmulatorAdvertisement::EmulatorAdvertisement(Passkey, fs::path discovery_directory,
                                             fs::path location, fs::path pid_directory,
                                             LivenessChecker liveness_checker)
        : liveness_checker_(std::move(liveness_checker))
        , shared_directory_(std::move(discovery_directory))
        , location_(std::move(location))
        , pid_directory_(std::move(pid_directory)) {
    DCHECK(file::exists(shared_directory_));
}

EmulatorAdvertisement::~EmulatorAdvertisement() {
    Remove().IgnoreError();
    GarbageCollect();
}

int EmulatorAdvertisement::GarbageCollect() const {
    auto start = absl::Now();
    VLOG(1) << "Starting garbage collection of advertisement.";
    int collected = 0;
    for (const fs::path& entry : file::scan_dir(shared_directory_)) {
        VLOG(1) << "Checking: " << entry.string();
        if (!liveness_checker_(location_, entry)) {
            VLOG(1) << "Deleting " << entry.string();
            collected++;
            // Emulator is not running, or unreachable.
            if (file::is_file(entry)) {
                if (auto s = file::rm(entry); !s.ok()) {
                    LOG(WARNING) << "Unable to clean up stale emulator discovery file: '"
                                 << entry.string()
                                 << "'. Please consider removing it manually. Reason: " << s;
                }
            }
            if (file::is_dir(entry)) {
                if (auto s = file::rm_recursive(entry); !s.ok()) {
                    LOG(WARNING) << "Unable to clean up stale emulator discovery directory: '"
                                 << entry.string()
                                 << "'. Please consider removing it manually. Reason: " << s;
                }
            }
        }
    }
    auto duration = absl::Now() - start;
    VLOG(1) << "It took " << duration << "  to collect " << collected << " leftovers";
    return collected;
}

absl::Status EmulatorAdvertisement::Remove() const {
    auto status = file::rm(location_);
    if (file::is_dir(pid_directory_)) {
        VLOG(1) << "Deleting my pid dir " << pid_directory_.string();
        RETURN_IF_ERROR(file::rm_recursive(pid_directory_));
    }
    VLOG(1) << "Deleted " << location_.string() << ", status: " << status;
    return status;
}

absl::StatusOr<fs::path> EmulatorAdvertisement::CreateJwkDirectory(std::string_view token) const {
    fs::path jwk_dir = pid_directory_ / "jwks" / token;
    if (auto s = file::mkdir_recursive(jwk_dir, 0700); !s.ok()) {
        return absl::UnavailableError(
                absl::StrCat("Failed to create jwk directory ", jwk_dir.string(), " error: ", s));
    }
    return jwk_dir;
}

absl::Status EmulatorAdvertisement::Write(const EmulatorProperties& config) const {
    fs::path temp_file = location_;
    temp_file += ".tmp";
    std::string content;
    for (const auto& elem : config) {
        absl::StrAppend(&content, elem.first, "=", elem.second, "\n");
    }

    RETURN_IF_ERROR(file::CreatePrivateFileExclusive(temp_file, content));

    // Atomic swap to ensure the advertisement is always valid.
    if (auto s = file::mv_file(temp_file, location_); !s.ok()) {
        file::rm(temp_file).IgnoreError();
        return s;
    }

    LOG(WARNING) << "Advertising in discovery file: " << location_.string();
#ifndef _WIN32
    // Protect the discovery file from system cleanup (e.g., systemd-tmpfiles).
    // We must either:
    // 1. Update the access time (atime) at least every 6 hours.
    // 2. Set the 'sticky' bit (S_ISVTX) to signal cleanup scripts to ignore it.
    if (auto s = file::chmod(location_, S_IRUSR | S_ISVTX | S_IWUSR); !s.ok()) {
        LOG(WARNING) << "Emulator Visibility Warning: Failed to protect the "
                        "discovery file. The emulator may disappear from Android "
                        "Studio if system cleanup scripts delete it. Error: "
                     << s;
    }
#endif
    return absl::OkStatus();
}

}  // namespace goldfish::discovery
