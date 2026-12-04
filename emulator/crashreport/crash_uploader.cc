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

#include "android/crashreport/crash_uploader.h"

#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

#include "base/strings/stringprintf.h"
#include "client/crash_report_database.h"
#include "handler/minidump_to_upload_parameters.h"
#include "snapshot/minidump/process_snapshot_minidump.h"
#include "util/file/file_reader.h"
#include "util/file/string_file.h"
#include "util/misc/metrics.h"
#include "util/misc/uuid.h"
#include "util/net/http_body_gzip.h"
#include "util/net/http_headers.h"
#include "util/net/http_multipart_builder.h"
#include "util/net/http_transport.h"
#include "util/net/url.h"

#ifdef __APPLE__
#include "handler/mac/file_limit_annotation.h"
#endif

// clang-format off
#include "emulator/crashreport/undef_crashpad_logging_macros.h"
// clang-format on

#include "absl/log/check.h"
#include "absl/log/log.h"
#include "absl/strings/match.h"

#include "android/crashreport/minidump_scrubber.h"

using ::android::crashreport::UploadResult;
using crashpad::CrashReportDatabase;
using crashpad::FileOffset;
using crashpad::FileReader;
using crashpad::HTTPHeaders;
using crashpad::HTTPMultipartBuilder;
using crashpad::HTTPTransport;
using crashpad::ProcessSnapshotMinidump;

#ifndef CRASHURL
#error "You must define CRASHURL to be the URL you want to upload crash reports to."
#endif
namespace android::crashreport {

namespace {

UploadResult UploadReport(const CrashReportDatabase::UploadReport* report,
                          std::string* response_body, const HttpUploadSender& upload_sender) {
    std::map<std::string, std::string> parameters;

    FileReader* reader = report->Reader();
    const FileOffset start_offset = reader->SeekGet();
    if (start_offset < 0) {
        LOG(WARNING) << "Failed to query initial file offset for crash report "
                     << report->uuid.ToString() << "; skipping upload.";
        return UploadResult::kPermanentFailure;
    }

    crashpad::FileReaderInterface* upload_reader = reader;
    FileOffset upload_start_offset = start_offset;
    crashpad::StringFile sanitized_minidump;
    if (ShouldScrubCrashPii()) {
        if (!ScrubMinidumpPii(reader, &sanitized_minidump)) {
            LOG(WARNING) << "Failed to scrub PII from minidump " << report->uuid.ToString()
                         << " (unreadable or invalid minidump header); skipping upload.";
            return UploadResult::kPermanentFailure;
        }
        upload_reader = &sanitized_minidump;
        upload_start_offset = 0;
    }

    // Fail closed if the minidump snapshot cannot be parsed—even when
    // ANDROID_EMU_SCRUB_CRASH_PII=0—so an unparseable dump without verified
    // upload_consent eligibility is never uploaded.
    ProcessSnapshotMinidump minidump_process_snapshot;
    if (!minidump_process_snapshot.Initialize(upload_reader)) {
        LOG(WARNING) << "Failed to parse minidump snapshot for crash report "
                     << report->uuid.ToString()
                     << "; skipping upload because upload_consent eligibility cannot be verified.";
        return UploadResult::kPermanentFailure;
    }
    parameters = BreakpadHTTPFormParametersFromMinidump(&minidump_process_snapshot);
    if (!IsUploadEligible(parameters)) {
        const auto it = parameters.find(std::string(kUploadConsentAnnotation));
        const std::string_view tag =
                it == parameters.end() ? "<missing>" : std::string_view(it->second);
        LOG(INFO) << "Skipping upload of crash report " << report->uuid.ToString()
                  << ": minidump upload_consent is '" << tag << "' (expected 'always' or 'ask').";
        return UploadResult::kSkippedOptOut;
    }

    if (!upload_reader->SeekSet(upload_start_offset)) {
        LOG(WARNING) << "Failed to rewind crash report " << report->uuid.ToString() << " to offset "
                     << upload_start_offset << " before building upload request; skipping upload.";
        return UploadResult::kPermanentFailure;
    }

    HTTPMultipartBuilder http_multipart_builder;
    http_multipart_builder.SetGzipEnabled(true);

    static constexpr char kMinidumpKey[] = "upload_file_minidump";

    for (const auto& kv : parameters) {
        if (kv.first == kMinidumpKey) {
            LOG(WARNING) << "reserved key " << kv.first << ", discarding value " << kv.second;
        } else {
            http_multipart_builder.SetFormData(kv.first, kv.second);
        }
    }

    for (const auto& it : report->GetAttachments()) {
        http_multipart_builder.SetFileAttachment(it.first, it.first, it.second,
                                                 "application/octet-stream");
    }

    http_multipart_builder.SetFileAttachment(kMinidumpKey, report->uuid.ToString() + ".dmp",
                                             upload_reader, "application/octet-stream");

    HTTPHeaders content_headers;
    http_multipart_builder.PopulateContentHeaders(&content_headers);
    std::unique_ptr<crashpad::HTTPBodyStream> body_stream = http_multipart_builder.GetBodyStream();

    std::string url = CRASHURL;
    // Add parameters to the URL which identify the client to the server.
    static constexpr struct {
        const char* key;
        const char* url_field_name;
    } kURLParameterMappings[] = {
        {.key = "prod", .url_field_name = "product"},
        {.key = "ver", .url_field_name = "version"},
        {.key = "guid", .url_field_name = "guid"},
    };

    for (const auto& parameter_mapping : kURLParameterMappings) {
        const auto it = parameters.find(parameter_mapping.key);
        if (it != parameters.end()) {
            url.append(::base::StringPrintf("%c%s=%s", !absl::StrContains(url, '?') ? '?' : '&',
                                            parameter_mapping.url_field_name,
                                            crashpad::URLEncode(it->second).c_str()));
        }
    }

    if (upload_sender) {
        return upload_sender(url, content_headers, body_stream.get(), response_body)
                       ? UploadResult::kSuccess
                       : UploadResult::kRetry;
    }

    std::unique_ptr<HTTPTransport> http_transport(HTTPTransport::Create());
    if (!http_transport) {
        return UploadResult::kPermanentFailure;
    }
    for (const auto& content_header : content_headers) {
        http_transport->SetHeader(content_header.first, content_header.second);
    }
    http_transport->SetBodyStream(std::move(body_stream));
    // TODO(mark): The timeout should be configurable by the client.
    const double timeout_seconds = 60;
    http_transport->SetTimeout(timeout_seconds);
    http_transport->SetURL(url);

    if (!http_transport->ExecuteSynchronously(response_body)) {
        return UploadResult::kRetry;
    }

    // printf("Transported %s to %s\n", report->uuid.ToString().c_str(),
    //        url.c_str());
    return UploadResult::kSuccess;
}

}  // namespace

UploadResult ProcessPendingReport(CrashReportDatabase* database,
                                  const CrashReportDatabase::Report& report,
                                  HttpUploadSender upload_sender) {
#ifdef __APPLE__
    crashpad::RecordFileLimitAnnotation();
#endif

    std::unique_ptr<const CrashReportDatabase::UploadReport> upload_report;
    const CrashReportDatabase::OperationStatus status =
            database->GetReportForUploading(report.uuid, &upload_report);
    if (status != CrashReportDatabase::kNoError) {
        LOG(WARNING) << "Failed to open crash report " << report.uuid.ToString()
                     << " for uploading (database OperationStatus=" << static_cast<int>(status)
                     << ").";
        return UploadResult::kPermanentFailure;
    }

    std::string response_body;
    const UploadResult upload_result =
            UploadReport(upload_report.get(), &response_body, upload_sender);

    switch (upload_result) {
    case UploadResult::kSuccess:
        database->RecordUploadComplete(std::move(upload_report), response_body);
        break;
    case UploadResult::kPermanentFailure:
        upload_report.reset();
        database->SkipReportUpload(report.uuid,
                                   crashpad::Metrics::CrashSkippedReason::kPrepareForUploadFailed);
        break;
    case UploadResult::kSkippedOptOut:
        upload_report.reset();
        database->SkipReportUpload(report.uuid,
                                   crashpad::Metrics::CrashSkippedReason::kUploadsDisabled);
        break;
    case UploadResult::kRetry:
        upload_report.reset();

        // TODO(mark): Deal with retries properly: don’t call
        // SkipReportUpload() if the result was kRetry and the report
        // hasn’t already been retried too many times.
        database->SkipReportUpload(report.uuid,
                                   crashpad::Metrics::CrashSkippedReason::kUploadFailed);
        break;
    }

    return upload_result;
}

UploadResult ProcessPendingReport(CrashReportDatabase* database,
                                  const CrashReportDatabase::Report& report) {
    return ProcessPendingReport(database, report, /*upload_sender=*/nullptr);
}
}  // namespace android::crashreport