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

#include "client/crash_report_database.h"
#include "util/net/http_headers.h"

namespace crashpad {
class HTTPBodyStream;
}  // namespace crashpad

namespace android::crashreport {
enum class UploadResult : std::uint8_t {
    kSuccess,
    kPermanentFailure,
    kRetry,
};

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
