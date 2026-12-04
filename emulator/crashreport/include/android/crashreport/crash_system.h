// Copyright (C) 2025 The Android Open Source Project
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

#include <cstddef>
#include <ctime>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"

namespace android::crashreport {

inline constexpr std::string_view kCrashpadHandlerEnvVar = "AEMU_CRASHPAD_HANDLER";
inline constexpr std::string_view kCrashDatabaseEnvVar = "ANDROID_EMU_CRASH_REPORTING_DATABASE";
inline constexpr std::string_view kEnableCrashReportingEnvVar =
        "ANDROID_EMU_ENABLE_CRASH_REPORTING";
inline constexpr std::string_view kMetricsSessionIdEnvVar = "AEMU_METRICS_SESSION_ID";
inline constexpr std::string_view kUploadConsentEnvVar = "AEMU_UPLOAD_CONSENT";

inline constexpr std::string_view kAnnotationProcessType = "process_type";
inline constexpr std::string_view kAnnotationSessionId = "session_id";

inline constexpr int kMaxCrashReportAgeDays = 7;
inline constexpr size_t kMaxCrashDatabaseSizeMiB = 64;

enum class Consent {
    // Defer upload and retain unuploaded local reports until expiration (unused
    // by the launcher until undecided Studio metrics consent maps to ASK).
    ASK,
    ALWAYS,  ///< Upload eligible local reports and remove uploaded entries.
    NEVER    ///< Retain local reports for debugging without uploading (pruned on expiration).
};

std::string_view ConsentToString(Consent consent);
std::optional<Consent> ParseConsent(std::string_view value);

enum class ProcessType {
    kUnknown,
    kLauncher,
    kQemu,
};

struct CrashReportInfo {
    std::string uuid;
    time_t creation_time = 0;
    ProcessType process_type = ProcessType::kUnknown;
    std::filesystem::path minidump_path;
};

class CrashSystem {
  public:
    struct Config {
        // Path to the `crashpad_handler` executable. Required when crash
        // reporting is enabled.
        std::filesystem::path handler_path;
        // Local Crashpad database directory. Required when crash reporting is
        // enabled; callers must create it beforehand (e.g. via
        // `android::base::file::EnsurePrivateDir()`).
        std::filesystem::path database_directory;
        // Optional process role recorded as the `process_type` Crashpad
        // annotation (`"launcher"` or `"qemu"`).
        ProcessType process_type = ProcessType::kUnknown;
        // Optional metrics session UUID recorded as the `session_id` Crashpad
        // annotation.
        std::string session_id;
        // Optional upload consent recorded as the `upload_consent` Crashpad
        // annotation (`"always"`, `"ask"`, or `"never"`).
        std::optional<Consent> upload_consent;

        // Builds a `Config` for child processes (such as QEMU or `:crash-me`)
        // whose `handler_path`, `database_directory`, `session_id`, and
        // `upload_consent` are passed via environment variables. Fails with
        // `FailedPreconditionError` when crash reporting is enabled and
        // `ANDROID_EMU_CRASH_REPORTING_DATABASE` is unset or empty.
        static absl::StatusOr<Config> FromEnv(ProcessType process_type = ProcessType::kUnknown);
    };

    virtual ~CrashSystem() = default;

    virtual bool Active() const = 0;

    /**
     * @brief Initializes out-of-process Crashpad crash reporting.
     *
     * Starts `config.handler_path`, validates that `config.database_directory`
     * already exists as a directory via `CheckDatabaseDirectory()`, and
     * attaches `process_type`, `session_id`, and `upload_consent` when present
     * in `config`.
     *
     * Crash reporting is enabled by default unless
     * `ANDROID_EMU_ENABLE_CRASH_REPORTING` is set to `"0"` or `"false"`.
     *
     * @return OK if crash reporting is active or intentionally disabled via
     *     `ANDROID_EMU_ENABLE_CRASH_REPORTING`, otherwise an error describing
     *     why initialization failed, for the caller to log (Crashpad's own
     *     logging is not shown on Windows).
     */
    virtual absl::Status Initialize(const Config& config) = 0;

    /**
     * @brief Inspects pending and completed local minidump reports and returns
     *     metadata keyed by their `session_id` annotation, or an empty map if
     *     crash reporting is not `Active()`.
     *
     * Call this before `UploadEntries()`, which deletes already-uploaded
     * reports and prunes expired local reports.
     */
    virtual absl::flat_hash_map<std::string, CrashReportInfo> GetReportsBySession() = 0;

    /**
     * @brief Records the current process's `upload_consent` Crashpad annotation
     *     and sets `AEMU_UPLOAD_CONSENT` in the environment for child processes.
     *
     * Automatically invoked by `Initialize()` when `config.upload_consent` is
     * populated; call explicitly before spawning child processes if consent is
     * resolved or updated after `Initialize()`.
     */
    virtual void SetUploadConsent(Consent consent) = 0;

    virtual void UploadEntries(Consent consent,
                               const absl::flat_hash_set<std::string>& retain_session_ids) = 0;

    // Resolves the local Crashpad database directory from
    // `ANDROID_EMU_CRASH_REPORTING_DATABASE`, `<temp_directory>/emu-dev-crash-<ver>.db`
    // when unset, or an empty path if both are empty.
    static std::filesystem::path ResolveDatabaseDirectory(
            const std::filesystem::path& temp_directory);

    // Verifies that `database_path` is a non-empty, existing non-symlink
    // directory without creating it, returning its absolute path.
    static absl::StatusOr<std::filesystem::path> CheckDatabaseDirectory(
            const std::filesystem::path& database_path);

    /**
     * @brief Reads key-value Crashpad annotations from a local minidump file.
     */
    static absl::StatusOr<absl::flat_hash_map<std::string, std::string>> ReadMinidumpAnnotations(
            const std::filesystem::path& minidump_path);

    // Creates an isolated `CrashSystem` instance (useful in unit tests).
    static std::unique_ptr<CrashSystem> Create();

    // Returns the process-wide `CrashSystem` singleton.
    static CrashSystem& Get();
};

}  // namespace android::crashreport
