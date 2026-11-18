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

#pragma once

#include <cstdint>
#include <filesystem>

#include "absl/status/status.h"
#include "absl/status/statusor.h"

#include "goldfish/async/launch_config.h"

namespace goldfish::launcher::device_hub {

enum class ExitDisposition {
    // Expected exit during launcher shutdown; nothing further to do.
    kIgnoredDuringShutdown,
    // Clean exit (`exit_status == 0 && term_signal == 0`) while the emulator
    // is running: user closed the standalone Android Device Hub window, so
    // shut down the emulator cleanly.
    kStopEmulatorCleanly,
    // Unexpected non-zero exit status or termination signal.
    kUnexpectedFailure,
};

struct ExitOutcome {
    ExitDisposition disposition;
    absl::Status status;
};

// Builds the subprocess configuration for launching Android Device Hub in
// standalone windowed emulator mode.
absl::StatusOr<::goldfish::async::LaunchConfig> BuildWindowedLaunchConfig(
        const std::filesystem::path& device_hub_binary, int serial_number);

// Builds the subprocess configuration for launching Android Device Hub as the
// hidden Extended Controls helper for an embedded Android Studio emulator
// (`-qt-hide-window`).
absl::StatusOr<::goldfish::async::LaunchConfig> BuildEmbeddedLaunchConfig(
        const std::filesystem::path& device_hub_binary, int serial_number);

// Classifies and logs Android Device Hub process termination for a standalone
// windowed session.
ExitOutcome ClassifyWindowedExit(int64_t exit_status, int term_signal, bool shutdown_in_progress);

// Logs process termination for the embedded Android Studio Extended Controls
// helper without treating helper crashes or exits as fatal to the emulator.
void LogEmbeddedExit(int64_t exit_status, int term_signal, bool shutdown_in_progress);

}  // namespace goldfish::launcher::device_hub
