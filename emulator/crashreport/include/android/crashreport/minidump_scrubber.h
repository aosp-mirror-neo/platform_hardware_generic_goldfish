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

#include <string_view>

#include "util/file/file_reader.h"
#include "util/file/string_file.h"

namespace android::crashreport {

/**
 * @brief Environment variable controlling upload-time minidump PII scrubbing.
 */
inline constexpr std::string_view kScrubCrashPiiEnvVar = "ANDROID_EMU_SCRUB_CRASH_PII";

/**
 * @brief Returns whether upload-time minidump PII scrubbing is enabled.
 *
 * Defaults to `true`. Build infrastructure can disable filtering by setting
 * `ANDROID_EMU_SCRUB_CRASH_PII` (`kScrubCrashPiiEnvVar`) to `"0"`, `"false"`,
 * `"no"`, or `"off"`.
 */
bool ShouldScrubCrashPii();

/**
 * @brief Reads a Crashpad minidump from `reader` and writes a PII-scrubbed
 *     minidump into `sanitized_out`, rewound to offset `0`.
 *
 * Scrubs PII across minidump streams before upload:
 *   - Every string annotation (process and module simple annotations, string
 *     annotation objects, and module `list_annotations`), whatever its name,
 *     so a newly added log annotation cannot be uploaded unscrubbed. Binary
 *     annotations are not touched.
 *   - Loaded and unloaded module paths and CodeView/Misc debug record paths
 *     (stripped in-place to basenames),
 *   - POSIX main-thread stack `argv[]`, host `environ`, `auxv`, and `AT_EXECFN`
 *     tail above the root call frame,
 *   - Every MemoryListStream region not fully inside a thread stack or a loaded
 *     module image: register-pointed memory windows (which can land in guest
 *     RAM or host heap buffers) and Windows PEB/environment blocks are zeroed
 *     and removed.
 *
 * Out of scope by design: active stack frame bytes (all worker-thread stacks,
 * and the main-thread stack below the `argv`/`environ` trim offset) as well as
 * binary breadcrumb annotations are preserved intact so stack unwinding and
 * local frame diagnostics are not degraded.
 *
 * @param reader Source minidump reader.
 * @param sanitized_out In-memory destination file receiving the scrubbed `.dmp`.
 * @return `true` if `reader` contained a valid minidump and `sanitized_out` was
 *     populated; `false` on I/O error or malformed minidump header.
 */
bool ScrubMinidumpPii(crashpad::FileReaderInterface* reader, crashpad::StringFile* sanitized_out);

}  // namespace android::crashreport
