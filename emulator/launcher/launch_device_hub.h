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

#include "absl/status/statusor.h"

#include "goldfish/async/launch_config.h"
#include "output_buffer.h"

namespace goldfish::launcher::device_hub {

struct LaunchOptions {
    std::filesystem::path android_cli_binary;
    // Optional Android SDK root passed via root `--sdk <path>`.
    std::filesystem::path sdk_directory;
    // Exact directory containing QEMU's `pid_<PID>.ini` discovery file
    // (`UserPaths::discovery_directory`). When non-empty, exported as
    // `ANDROID_EMULATOR_DISCOVERY_DIR` so Android Device Hub discovers this
    // emulator even when the launcher sets that variable to a parent directory
    // for `netsimd` on Linux (b/454403989).
    std::filesystem::path discovery_directory;
    // Emulator library directories (such as `lib` and `lib64`) to remove from
    // the inherited dynamic-linker search path (`LD_LIBRARY_PATH`,
    // `DYLD_LIBRARY_PATH`, or `PATH` on Windows) so Android CLI and Electron
    // load their own bundled libraries rather than the emulator's copies added
    // via `System::AddLibrarySearchDir()`.
    std::vector<std::filesystem::path> excluded_library_dirs;
    // When true, pass `--no-metrics` to Android CLI so telemetry matches the
    // emulator's metrics consent settings.
    bool disable_metrics = false;
    // When true, inherit launcher stdio so Android CLI startup and first-run
    // download diagnostics are visible under `-verbose`.
    bool verbose = false;
    // Optional callback invoked on the event loop thread with raw stdout/stderr
    // chunks when `verbose` is false. Ignored when `verbose` is true.
    ::goldfish::async::LaunchConfig::OutputCallback output_callback;
};

// Builds the subprocess configuration for launching Android Device Hub via
// `android device hub`.
absl::StatusOr<::goldfish::async::LaunchConfig> BuildLaunchConfig(const LaunchOptions& options);

// Logs completion of the detached `android device hub` launcher subprocess
// without treating either exit 0 (hand-off complete) or non-zero failures
// (e.g. offline first run) as fatal to QEMU.
void LogLaunchExit(int64_t exit_status, int term_signal, bool shutdown_in_progress,
                   const std::filesystem::path& android_cli_binary,
                   const android::goldfish::OutputBuffer::Contents& output);

}  // namespace goldfish::launcher::device_hub
