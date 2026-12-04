// Copyright (C) 2026 The Android Open Source Project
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

namespace android::goldfish {

inline constexpr int64_t kMetricsCrashesNone = 0;
inline constexpr int64_t kMetricsCrashesConfirmed = 1;

struct ExitClassificationInput {
    int64_t exit_status = 0;
    int term_signal = 0;
    bool has_minidump = false;
};

// Maps signals unsupported or unsafe in libuv's Windows `uv_process_kill` (such
// as `SIGBREAK`, `SIGHUP`, and `SIGQUIT`, which can trigger a synchronous WER
// full-memory dump on Windows) to `SIGTERM` on Windows while preserving POSIX
// signal numbers unchanged.
int NormalizeKillSignalForChild(int signum);

// Returns false for clean and intentional RPC exits so callers can skip a
// synchronous Crashpad database scan on normal shutdowns.
bool ShouldCheckMinidumpForExit(int64_t exit_status, int term_signal);

bool IsConfirmedCrashExit(const ExitClassificationInput& input);

}  // namespace android::goldfish
