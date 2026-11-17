// Copyright (C) 2025 The Android Open Source Project
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
// http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS);
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#pragma once

#include <cstdint>
#include <filesystem>
#include <string>

#include "absl/status/status.h"
#include "absl/status/statusor.h"

#include "android/cmdline_option.h"
#include "goldfish/async/launch_config.h"

namespace goldfish::launcher::fishtank {

absl::StatusOr<::goldfish::async::LaunchConfig> LaunchConfig(
        const std::filesystem::path& fishtank_binary, const std::string& avd_name,
        int serial_number, const AndroidOptions& opts);

// Logs Fishtank process termination. Returns `OkStatus()` when
// `shutdown_in_progress` is true or Fishtank exited cleanly (`exit_status == 0`
// and `term_signal == 0`), or an `InternalError` describing the unexpected
// exit.
absl::Status CheckAndLogFishtankExit(int64_t exit_status, int term_signal,
                                     bool shutdown_in_progress);

}  // namespace goldfish::launcher::fishtank
