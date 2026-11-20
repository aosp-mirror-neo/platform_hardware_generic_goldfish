
// Copyright (C) 2022 The Android Open Source Project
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

#include <chrono>
#include <iostream>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "absl/flags/flag.h"
#include "absl/flags/parse.h"
#include "absl/time/time.h"

#include "uv.h"

using namespace std::chrono_literals;

ABSL_FLAG(absl::Duration, sleep, absl::Milliseconds(100), "Time to sleep before exiting");
ABSL_FLAG(int64_t, exit, 0, "The exit code to return");

ABSL_FLAG(std::string, msg_std_out, "", "Message to output on stdout");
ABSL_FLAG(std::string, msg_std_err, "", "Message to output on stderr");
ABSL_FLAG(std::vector<std::string>, print_env, {},
          "Comma-separated environment variable names to print to stdout as NAME=VALUE or "
          "NAME=<unset>");

namespace {

std::optional<std::string> ReadEnvVar(const std::string& name) {
    size_t size = 256;
    std::string value(size, '\0');
    int res = uv_os_getenv(name.c_str(), value.data(), &size);
    if (res == UV_ENOBUFS) {
        value.resize(size);
        res = uv_os_getenv(name.c_str(), value.data(), &size);
    }
    if (res != 0) {
        return std::nullopt;
    }
    value.resize(size);
    return value;
}

}  // namespace

int main(int argc, char** argv) {
    absl::ParseCommandLine(argc, argv);
    std::string msg = absl::GetFlag(FLAGS_msg_std_out);
    std::string err = absl::GetFlag(FLAGS_msg_std_err);
    std::vector<std::string> env_names = absl::GetFlag(FLAGS_print_env);

    if (!msg.empty()) {
        std::cout << msg;
        std::flush(std::cout);
    }

    for (const std::string& env_name : env_names) {
        const std::optional<std::string> val = ReadEnvVar(env_name);
        if (val.has_value()) {
            std::cout << env_name << "=" << *val << "\n";
        } else {
            std::cout << env_name << "=<unset>\n";
        }
    }
    if (!env_names.empty()) {
        std::flush(std::cout);
    }

    if (!err.empty()) {
        std::cerr << err;
        std::flush(std::cerr);
    }

    std::chrono::milliseconds time_in_ms = absl::ToChronoMilliseconds(absl::GetFlag(FLAGS_sleep));
    std::this_thread::sleep_for(time_in_ms);
    return absl::GetFlag(FLAGS_exit);
}
