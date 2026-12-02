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

#ifndef _WIN32
#include <unistd.h>

#include <cerrno>
#include <csignal>
#include <cstring>
#include <iostream>
#endif

#include "absl/debugging/symbolize.h"
#include "absl/log/initialize.h"

#include "android/base/studio_log_sink.h"
#include "android/base/system.h"
#include "main_lib.h"

int main(int argc, char** argv) {
#ifndef _WIN32
    signal(SIGPIPE, SIG_IGN);
    if (android::base::System::GetEnvironmentVariable("ANDROID_CLI") == "1") {
        if (setsid() == -1 && errno != EPERM) {
            std::cerr << "emulator-launcher: Warning: setsid() failed: " << std::strerror(errno)
                      << ".\n"
                      << "emulator-launcher: Failed to detach from parent Process Group (PGID).\n"
                      << "emulator-launcher: If running inside a CLI tool like gemini-cli, the "
                         "emulator may be terminated unexpectedly when the launcher exits.\n";
        }
    }
#endif
    absl::InitializeSymbolizer(argv[0]);

    absl::InitializeLog();

    const android::goldfish::MainResult result = android::goldfish::RunMain(argc, argv);
    if (!result.studio_fatal_message.empty()) {
        android::base::ExitWithStudioFatalMessage(result.studio_fatal_message);
    }
    return result.exit_code;
}
