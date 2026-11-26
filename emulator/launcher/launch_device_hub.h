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
#include <vector>

#include "absl/status/status.h"
#include "absl/status/statusor.h"

#include "goldfish/async/launch_config.h"
#include "output_buffer.h"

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

struct LaunchOptions {
    std::filesystem::path device_hub_binary;
    int serial_number = 0;
    // Exact directory containing QEMU's `pid_<PID>.ini` discovery file
    // (`UserPaths::discovery_directory`). When non-empty, exported as
    // `ANDROID_EMULATOR_DISCOVERY_DIR` so Android Device Hub discovers this
    // emulator even when the launcher sets that variable to a parent directory
    // for `netsimd` on Linux (b/454403989).
    std::filesystem::path discovery_directory;
    // Emulator library directories (such as `lib` and `lib64`) to remove from
    // the inherited dynamic-linker search path (`LD_LIBRARY_PATH`,
    // `DYLD_LIBRARY_PATH`, or `PATH` on Windows) so Electron loads its own
    // bundled graphics libraries rather than the emulator's copies added via
    // `System::AddLibrarySearchDir()`.
    std::vector<std::filesystem::path> excluded_library_dirs;
    // When true, inherit launcher stdio so Device Hub startup diagnostics are
    // visible under `-verbose`.
    bool verbose = false;
    // Optional callback invoked on the event loop thread with raw stdout/stderr
    // chunks when `verbose` is false. Ignored when `verbose` is true.
    ::goldfish::async::LaunchConfig::OutputCallback output_callback;
};

// Builds the subprocess configuration for launching Android Device Hub in
// standalone windowed emulator mode.
absl::StatusOr<::goldfish::async::LaunchConfig> BuildWindowedLaunchConfig(
        const LaunchOptions& options);

// Builds the subprocess configuration for launching Android Device Hub as the
// hidden Extended Controls helper for an embedded Android Studio emulator
// (`-qt-hide-window`).
absl::StatusOr<::goldfish::async::LaunchConfig> BuildEmbeddedLaunchConfig(
        const LaunchOptions& options);

// Classifies and logs Android Device Hub process termination for a standalone
// windowed session, logging any captured `[android-device-hub]` output at
// `LOG(ERROR)` on unexpected exit.
ExitOutcome ClassifyWindowedExit(int64_t exit_status, int term_signal, bool shutdown_in_progress,
                                 const android::goldfish::OutputBuffer::Contents& output);

// Logs process termination for the embedded Android Studio Extended Controls
// helper without treating helper crashes or exits as fatal to the emulator,
// logging any captured `[android-device-hub]` output at `LOG(WARNING)` on
// unexpected exit.
void LogEmbeddedExit(int64_t exit_status, int term_signal, bool shutdown_in_progress,
                     const android::goldfish::OutputBuffer::Contents& output);

}  // namespace goldfish::launcher::device_hub
