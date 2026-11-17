/* Copyright (C) 2023 The Android Open Source Project
**
** This software is licensed under the terms of the GNU General Public
** License version 2, as published by the Free Software Foundation, and
** may be copied, distributed, and modified under those terms.
**
** This program is distributed in the hope that it will be useful,
** but WITHOUT ANY WARRANTY; without even the implied warranty of
** MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
** GNU General Public License for more details.
*/
#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>

#include "absl/strings/match.h"

#include "client/crash_report_database.h"
#include "util/net/http_headers.h"

namespace crashpad {
class HTTPBodyStream;
}  // namespace crashpad

namespace android::crashreport {

// Crashpad annotation recording the session's crash upload consent ("always",
// "ask", or "never"). Only reports explicitly tagged "always" or "ask" are
// eligible for upload; reports tagged "never" or missing a recognized consent
// tag stay local.
inline constexpr std::string_view kUploadConsentAnnotation = "upload_consent";

// Returns whether minidump annotations carry an explicit upload-eligible
// consent value ("always" or "ask", case-insensitive). Missing, empty, "never",
// or unrecognized values fail closed and are not eligible for upload.
template <typename AnnotationMap>
bool IsUploadEligible(const AnnotationMap& annotations) {
    const auto it = annotations.find(std::string(kUploadConsentAnnotation));
    if (it == annotations.end()) {
        return false;
    }
    return absl::EqualsIgnoreCase(it->second, "always") ||
           absl::EqualsIgnoreCase(it->second, "ask");
}

enum class UploadResult : std::uint8_t {
    kSuccess,
    kPermanentFailure,
    kRetry,
    kSkippedOptOut,
};

constexpr std::string_view UploadResultToString(UploadResult result) {
    switch (result) {
    case UploadResult::kSuccess:
        return "success";
    case UploadResult::kPermanentFailure:
        return "permanent failure (unreadable or invalid minidump)";
    case UploadResult::kRetry:
        return "transient upload failure (network or server error)";
    case UploadResult::kSkippedOptOut:
        return "skipped (minidump is not eligible for upload)";
    }
    return "unknown upload error";
}

using HttpUploadSender =
        std::function<bool(std::string_view url, const crashpad::HTTPHeaders& headers,
                           crashpad::HTTPBodyStream* body_stream, std::string* response_body)>;

// Pushes the given report to the crashpad server.
// You should re-read the report upon success, as you should
// have a remote id.
UploadResult ProcessPendingReport(crashpad::CrashReportDatabase* database,
                                  const crashpad::CrashReportDatabase::Report& report);

// Same as above, but hands the HTTP request to `upload_sender` instead of
// sending it, so tests can capture the upload.
UploadResult ProcessPendingReport(crashpad::CrashReportDatabase* database,
                                  const crashpad::CrashReportDatabase::Report& report,
                                  HttpUploadSender upload_sender);
}  // namespace android::crashreport
