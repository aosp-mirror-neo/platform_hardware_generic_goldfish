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

#include <cstddef>
#include <map>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "client/crash_report_database.h"
#include "util/misc/uuid.h"

namespace android::crashreport::testing {

// Builds a minimal valid x86_64 Linux Crashpad minidump populated with the
// given process-level simple annotations and module-level string annotations.
std::string BuildTestMinidumpBytes(
        const std::map<std::string, std::string>& process_annotations,
        const std::vector<std::pair<std::string, std::string>>& module_string_annotations);

// Writes `payload` as a pending crash report in `db` and returns its UUID.
crashpad::UUID AddReportBytesToDatabase(crashpad::CrashReportDatabase* db,
                                        std::string_view payload);

// Writes `payload` at offset 0 of a pending crash report in `db` and extends
// the sparse file to `total_size_bytes` when larger than `payload.size()`.
crashpad::UUID AddSizedReportBytesToDatabase(crashpad::CrashReportDatabase* db,
                                             std::string_view payload, size_t total_size_bytes);

}  // namespace android::crashreport::testing
