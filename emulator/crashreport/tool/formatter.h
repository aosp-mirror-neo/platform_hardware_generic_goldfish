// Copyright 2025 The Android Open Source Project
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
#include <vector>

#include "client/crash_report_database.h"
#include "emulator/crashreport/tool/crash_report_manager.h"
#include "google_breakpad/processor/basic_source_line_resolver.h"
#include "google_breakpad/processor/process_state.h"
#include "nlohmann/json.hpp"

namespace android {
namespace crashreport {

class Formatter {
  public:
    Formatter() = default;
    ~Formatter() = default;

    void PrintReportList(const std::vector<ListedCrashReport>& reports);
    void PrintMinidumpAnalysis(const google_breakpad::ProcessState& process_state,
                               google_breakpad::BasicSourceLineResolver* resolver,
                               const nlohmann::json& modules, bool machine_readable,
                               bool output_stack_contents, bool use_color);

    /**
     * @brief Formats extracted module annotations for local human-readable
     *     inspection while flagging PII spans that are filtered out on upload.
     *
     * Full local values remain visible for local debugging: filtered spans are
     * rendered in dim gray ANSI (`\033[90m...\033[0m`) when `use_color` is true,
     * or wrapped in `[filtered on upload: ...]` when `use_color` is false.
     */
    static std::string FormatModuleAnnotationsForDisplay(const nlohmann::json& modules,
                                                         bool use_color);
};

}  // namespace crashreport
}  // namespace android
