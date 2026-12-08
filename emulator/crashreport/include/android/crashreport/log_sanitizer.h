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

#include <span>
#include <string>
#include <string_view>
#include <vector>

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

/**
 * @brief Formats command-line arguments (`argv`) for Crashpad annotations while
 * redacting host filesystem paths, custom AVD/snapshot names, device/user IDs,
 * API keys, TLS credentials, proxy endpoints, QEMU comma-delimited option
 * values (including `,,`-escaped commas and spaces), and `-qemu` passthrough
 * arguments to `kRedactedPlaceholder`.
 *
 * Reduces `args[0]` to its executable basename so host installation paths are
 * never attached.
 *
 * @param args Raw command-line arguments (`argv[0..argc-1]`).
 * @return Space-joined sanitized command line, or `""` when @p args is empty.
 */
std::string SanitizeCommandLineForCrashAnnotation(std::span<const std::string_view> args);

/**
 * @brief Convenience overload accepting C-style `argc`/`argv` command-line
 * arguments.
 *
 * Reduces `argv[0]` to its executable basename (or `""` when `argv[0]` is
 * `nullptr`) and skips any `nullptr` entries in `argv[1..argc-1]`.
 *
 * @param argc Argument count; returns `""` if `argc <= 0`.
 * @param argv Argument array; returns `""` if `argv == nullptr`.
 * @return Space-joined sanitized command line, or `""` when empty or invalid.
 */
std::string SanitizeCommandLineForCrashAnnotation(int argc, const char* const* argv);

namespace internal {

/**
 * @brief Converts C-style `argc`/`argv` into a vector of `std::string_view`.
 *
 * Returns an empty vector when `argc <= 0` or `argv == nullptr`. Otherwise
 * preserves slot 0 for `argv[0]` (mapped to `""` when `nullptr`, so `argv[1]`
 * is never promoted into the executable-basename slot) and skips any `nullptr`
 * entries in `argv[1..argc-1]`.
 */
std::vector<std::string_view> ArgvToStringViews(int argc, const char* const* argv);

}  // namespace internal

}  // namespace android::crashreport
