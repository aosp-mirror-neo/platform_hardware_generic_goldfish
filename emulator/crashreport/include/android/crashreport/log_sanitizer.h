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
#include <string_view>

namespace android::crashreport {

/**
 * @brief Placeholder substituted for sensitive tokens in crash log strings.
 */
inline constexpr std::string_view kRedactedPlaceholder = "<redacted>";

/**
 * @brief Redacts user-identifiable tokens from crash log and breadcrumb text.
 *
 * Replaces host filesystem paths (including unquoted paths containing spaces or
 * non-ASCII characters), custom AVD and snapshot names (preserving
 * `default_boot`), sensitive CLI flag arguments, sensitive `key=value` device
 * properties (including QEMU `,,`-escaped commas and values containing plain
 * spaces), and credential-bearing URLs with `kRedactedPlaceholder`, while
 * preserving relative source `file:line` locations and technical diagnostic
 * text.
 *
 * @param message Raw diagnostic log text or multi-line breadcrumb buffer.
 * @return A copy of `message` with sensitive tokens replaced by `<redacted>`.
 */
std::string SanitizeLogMessageForCrashAnnotation(std::string_view message);

}  // namespace android::crashreport
