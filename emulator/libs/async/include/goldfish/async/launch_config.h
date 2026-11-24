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

#include <filesystem>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include "absl/container/flat_hash_map.h"

namespace goldfish::async {

struct LaunchConfig {
    std::filesystem::path exe_path;

    std::vector<std::string> args;

    absl::flat_hash_map<std::string, std::string> environment;

    // When false (default), a non-empty `environment` completely replaces the
    // child process's environment, while an empty `environment` inherits the
    // parent environment unchanged.
    // When true, the child inherits the current process environment with every
    // entry in `environment` added or overriding the inherited value (matched
    // case-insensitively on Windows).
    bool inherit_environment = false;

    bool daemon = false;

    // If true, the child process is placed in a new process group.
    // This provides signal isolation, preventing terminal-generated signals (like SIGINT from
    // Ctrl+C) from being sent directly to the child process. It allows the parent process to
    // intercept the signal and manage the child's graceful shutdown (e.g., saving a snapshot before
    // exiting). In libuv, this translates to the UV_PROCESS_DETACHED flag.
    bool new_process_group = false;

    // Note that kInherit doesn't work on Windows with new_process_group=true.
    // kPipe defaults to std::cout and std::cerr unless pipe_*_path or
    // pipe_*_callback is set.
    enum class StdioMode {
        kNone,     // stdio redirected to /dev/null.
        kInherit,  // Inherit stdio from the parent.
        kPipe,     // Pipe stdout+stderr back to the parent and write to ostream / callback.
    };
    StdioMode stdio_mode = StdioMode::kNone;

    bool redirect_stderr_to_stdout = false;
    std::filesystem::path pipe_stdout_path;
    std::filesystem::path pipe_stderr_path;

    using OutputCallback = std::function<void(std::string_view)>;

    // Optional callbacks invoked on the event loop thread with raw output
    // chunks (not line-aligned) when stdio_mode == StdioMode::kPipe and the
    // corresponding pipe_*_path is empty. When redirect_stderr_to_stdout is
    // true and pipe_stderr_callback is unset, stderr is also routed to
    // pipe_stdout_callback.
    // Guaranteed not to be invoked once ExitCallback begins or after the
    // returned ManagedProcess is destroyed.
    OutputCallback pipe_stdout_callback;
    OutputCallback pipe_stderr_callback;
};

}  // namespace goldfish::async
