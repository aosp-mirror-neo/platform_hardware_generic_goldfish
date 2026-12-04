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
#include "emulator/crashreport/tool/formatter.h"

#include <cstdint>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <string>
#include <string_view>
#include <vector>

#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_format.h"
#include "absl/strings/str_split.h"
#include "absl/time/time.h"

#include "android/crashreport/crash_system.h"
#include "android/crashreport/crash_uploader.h"
#include "android/crashreport/log_sanitizer.h"
#include "processor/stackwalk_common.h"

namespace android {
namespace crashreport {
namespace {

constexpr std::string_view kAnsiDimGray = "\033[90m";
constexpr std::string_view kAnsiReset = "\033[0m";
constexpr std::string_view kRedactedMarker = "<redacted>";
constexpr size_t kSimpleAnnotationTupleSize = 4U;

std::string WrapFilteredSpan(std::string_view text, bool use_color) {
    if (use_color) {
        return absl::StrCat(kAnsiDimGray, text, kAnsiReset);
    }
    return absl::StrCat("[filtered on upload: ", text, "]");
}

std::string WrapNotice(std::string_view text, bool use_color) {
    if (use_color) {
        return absl::StrCat(kAnsiDimGray, text, kAnsiReset);
    }
    return std::string(text);
}

std::string FormatModulePathForDisplay(std::string_view path, bool use_color, bool* had_filtered) {
    const size_t sep = path.find_last_of("/\\");
    if (sep == std::string_view::npos || sep + 1U >= path.size()) {
        return std::string(path);
    }
    *had_filtered = true;
    return absl::StrCat(WrapFilteredSpan(path.substr(0, sep + 1U), use_color),
                        path.substr(sep + 1U));
}

std::string HighlightSingleLogLine(std::string_view raw_line, std::string_view sanitized_line,
                                   bool use_color, bool* had_filtered) {
    if (raw_line == sanitized_line) {
        return std::string(raw_line);
    }
    *had_filtered = true;
    if (absl::StrContains(raw_line, kRedactedMarker)) {
        return WrapFilteredSpan(raw_line, use_color);
    }

    const std::vector<std::string_view> anchors = absl::StrSplit(sanitized_line, kRedactedMarker);
    if (anchors.size() < 2U || !absl::StartsWith(raw_line, anchors.front()) ||
        !absl::EndsWith(raw_line, anchors.back())) {
        return WrapFilteredSpan(raw_line, use_color);
    }

    const size_t end_limit = raw_line.size() - anchors.back().size();
    if (anchors.front().size() > end_limit) {
        return WrapFilteredSpan(raw_line, use_color);
    }
    if (anchors.size() == 2U) {
        const std::string_view secret =
                raw_line.substr(anchors.front().size(), end_limit - anchors.front().size());
        return absl::StrCat(anchors.front(), WrapFilteredSpan(secret, use_color), anchors.back());
    }

    std::string out(anchors.front());
    size_t raw_cursor = anchors.front().size();
    for (size_t i = 1U; i + 1U < anchors.size(); ++i) {
        const std::string_view anchor = anchors[i];
        if (anchor.empty() || raw_cursor >= end_limit) {
            return WrapFilteredSpan(raw_line, use_color);
        }
        const size_t next_pos = raw_line.find(anchor, raw_cursor + 1U);
        if (next_pos == std::string_view::npos || next_pos + anchor.size() > end_limit) {
            return WrapFilteredSpan(raw_line, use_color);
        }
        absl::StrAppend(
                &out,
                WrapFilteredSpan(raw_line.substr(raw_cursor, next_pos - raw_cursor), use_color),
                anchor);
        raw_cursor = next_pos + anchor.size();
    }
    if (raw_cursor > end_limit) {
        return WrapFilteredSpan(raw_line, use_color);
    }
    absl::StrAppend(
            &out, WrapFilteredSpan(raw_line.substr(raw_cursor, end_limit - raw_cursor), use_color),
            anchors.back());
    return out;
}

std::string HighlightFilteredLogText(std::string_view raw, bool use_color, bool* had_filtered) {
    const std::string sanitized = SanitizeLogMessageForCrashAnnotation(raw);
    if (sanitized == raw) {
        return std::string(raw);
    }
    const std::vector<std::string_view> raw_lines = absl::StrSplit(raw, '\n');
    const std::vector<std::string_view> san_lines = absl::StrSplit(sanitized, '\n');
    if (raw_lines.size() != san_lines.size()) {
        *had_filtered = true;
        return WrapFilteredSpan(raw, use_color);
    }

    std::string out;
    out.reserve(raw.size() + 32U);
    for (size_t i = 0; i < raw_lines.size(); ++i) {
        if (i > 0) {
            out.push_back('\n');
        }
        absl::StrAppend(
                &out, HighlightSingleLogLine(raw_lines[i], san_lines[i], use_color, had_filtered));
    }
    return out;
}

std::string FormatKeyValueValue(std::string_view key, std::string_view value, bool use_color,
                                bool* had_filtered) {
    if (key == kUploadConsentAnnotation && !absl::EqualsIgnoreCase(value, "always") &&
        !absl::EqualsIgnoreCase(value, "ask")) {
        *had_filtered = true;
        return absl::StrCat(value, " ", WrapNotice("[never uploaded]", use_color));
    }
    // The uploader sanitizes every string annotation, whatever its name.
    return HighlightFilteredLogText(value, use_color, had_filtered);
}

void AppendIndentedMultiline(std::string_view key, std::string_view formatted_val,
                             std::string* body) {
    if (!absl::StrContains(formatted_val, '\n')) {
        absl::StrAppend(body, "    ", key, ": ", formatted_val, "\n");
        return;
    }
    absl::StrAppend(body, "    ", key, ":\n");
    for (std::string_view line : absl::StrSplit(formatted_val, '\n')) {
        if (!line.empty()) {
            absl::StrAppend(body, "      ", line, "\n");
        }
    }
}

}  // namespace

void Formatter::PrintReportList(const std::vector<ListedCrashReport>& reports) {
    for (const auto& entry : reports) {
        const auto& report = entry.report;
        absl::Time now_absl = absl::FromTimeT(report.creation_time);
        std::string formatted_time =
                absl::FormatTime("%Y-%m-%d %H:%M:%S %Z", now_absl, absl::LocalTimeZone());
        std::cout << formatted_time << " | " << report.file_path;
        if (report.uploaded) {
            std::cout << " (Uploaded: " << report.id << ")";
        } else if (entry.completed) {
            // Settled via SkipReportUpload() without uploading: derive state
            // directly from the database without parsing every local minidump.
            std::cout << " (Local - never uploaded)";
        } else {
            const auto params = CrashSystem::ReadMinidumpAnnotations(
                    std::filesystem::path(report.file_path.value()));
            const bool eligible = params.ok() && IsUploadEligible(*params);
            std::cout << (eligible ? " (Local)" : " (Local - never uploaded)");
        }
        std::cout << std::endl;
    }
}

std::string Formatter::FormatModuleAnnotationsForDisplay(const nlohmann::json& modules,
                                                         bool use_color) {
    if (modules.is_null() || !modules.is_array() || modules.empty()) {
        return "";
    }

    bool had_filtered = false;
    std::string body;
    for (const auto& mod : modules) {
        if (!mod.is_object()) {
            continue;
        }
        const std::string raw_name = mod.value("name", std::string("<unknown>"));
        const std::string display_name =
                FormatModulePathForDisplay(raw_name, use_color, &had_filtered);
        absl::StrAppend(&body, "\nModule: ", display_name);
        if (mod.contains("address") && mod["address"].is_number_unsigned()) {
            absl::StrAppend(&body, absl::StrFormat(" (0x%x)", mod["address"].get<uint64_t>()));
        }
        if (mod.contains("id") && mod["id"].is_string() && !mod["id"].get<std::string>().empty()) {
            absl::StrAppend(&body, " [id: ", mod["id"].get<std::string>(), "]");
        }
        body.push_back('\n');

        if (mod.contains("simple_annotations") && mod["simple_annotations"].is_array()) {
            body.append("  Simple annotations:\n");
            for (const auto& item : mod["simple_annotations"]) {
                if (item.is_array() && item.size() == kSimpleAnnotationTupleSize &&
                    item[1].is_string() && item[3].is_string()) {
                    const std::string key = item[1].get<std::string>();
                    const std::string val = item[3].get<std::string>();
                    AppendIndentedMultiline(
                            key, FormatKeyValueValue(key, val, use_color, &had_filtered), &body);
                }
            }
        }

        if (mod.contains("vectored_annotations") && mod["vectored_annotations"].is_array()) {
            body.append("  Vectored annotations (list_annotations):\n");
            for (const auto& entry : mod["vectored_annotations"]) {
                if (entry.is_string()) {
                    const std::string val = entry.get<std::string>();
                    absl::StrAppend(&body, "    - ",
                                    HighlightFilteredLogText(val, use_color, &had_filtered), "\n");
                }
            }
        }

        if (mod.contains("annotation_objects") && mod["annotation_objects"].is_array()) {
            body.append("  Annotation objects:\n");
            for (const auto& obj : mod["annotation_objects"]) {
                if (obj.is_object() && obj.contains("name") && obj["name"].is_string() &&
                    obj.contains("value") && obj["value"].is_string()) {
                    const std::string key = obj["name"].get<std::string>();
                    const std::string val = obj["value"].get<std::string>();
                    AppendIndentedMultiline(
                            key, FormatKeyValueValue(key, val, use_color, &had_filtered), &body);
                }
            }
        }
    }

    std::string header = "Module annotations:\n===================\n";
    if (had_filtered) {
        const std::string_view legend =
                use_color ? "Note: dim gray spans are kept locally for debugging and filtered out "
                            "on upload.\n"
                          : "Note: spans marked [filtered on upload: ...] are kept locally for "
                            "debugging and filtered out on upload.\n";
        absl::StrAppend(&header, WrapNotice(legend, use_color));
    }
    absl::StrAppend(&header, body);
    return header;
}

void Formatter::PrintMinidumpAnalysis(const google_breakpad::ProcessState& process_state,
                                      google_breakpad::BasicSourceLineResolver* resolver,
                                      const nlohmann::json& modules, bool machine_readable,
                                      bool output_stack_contents, bool use_color) {
    if (machine_readable) {
        PrintProcessStateMachineReadable(process_state);
        if (!modules.is_null()) {
            std::cout << "Module annotations:";
            std::cout << "===================";
            std::cout << std::setw(2) << modules;
        }
        return;
    }

    if (output_stack_contents) {
        std::cout << WrapNotice(
                "Note: local stack contents include initial process argv/environment frames that "
                "are trimmed on upload.\n",
                use_color);
    }
    PrintProcessState(process_state, output_stack_contents,
                      /*output_requesting_thread_only=*/false, resolver);

    if (!modules.is_null()) {
        std::cout << FormatModuleAnnotationsForDisplay(modules, use_color);
    }
}

}  // namespace crashreport
}  // namespace android
