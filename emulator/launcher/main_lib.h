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

#include <string>

namespace android::goldfish {

// Result returned by RunMain(). When `studio_fatal_message` is non-empty,
// callers (such as main()) must emit it via ExitWithStudioFatalMessage() so
// Android Studio's console parser surfaces the fatal error line.
struct MainResult {
    int exit_code = 0;
    std::string studio_fatal_message;
};

// Process-level launcher entrypoint. Expects `argc >= 1` with a
// null-terminated `argv` array (which may be compacted in place by
// android_parse_options()), called after absl::InitializeLog(). Configures
// process-wide logging and failure signal handlers; tests invoking it
// repeatedly in one process should suppress log-sink registration
// (AEMU_NO_LOG_SINK) and restore logging and signal handler state between
// calls, or run in separate processes.
MainResult RunMain(int argc, char** argv);

}  // namespace android::goldfish
