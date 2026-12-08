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

#include "android/crashreport/crash_uploader.h"

#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "base/files/file_path.h"
#include "client/crash_report_database.h"
#include "emulator/crashreport/minidump_test_helpers.h"
#include "util/misc/uuid.h"
#include "util/net/http_body.h"

// clang-format off
#include "emulator/crashreport/undef_crashpad_logging_macros.h"
// clang-format on

#include <gtest/gtest.h>

#include "absl/strings/match.h"

#include "android/base/testing/test_system.h"
#include "android/base/testing/test_temp_dir.h"
#include "android/crashreport/minidump_scrubber.h"
#include "goldfish/file/file.h"

namespace android::crashreport {
namespace {

struct UploadCapture {
    int calls = 0;
    std::string last_url;
    size_t body_bytes = 0;
    std::string response_body = "remote-crash-id-42";
    bool should_succeed = true;
};

HttpUploadSender MakeFakeSender(UploadCapture* capture) {
    return [capture](std::string_view url, const crashpad::HTTPHeaders& /*headers*/,
                     crashpad::HTTPBodyStream* body_stream, std::string* response_body) {
        ++capture->calls;
        capture->last_url = std::string(url);
        capture->body_bytes = 0;
        uint8_t buf[4096];
        while (body_stream != nullptr) {
            const crashpad::FileOperationResult n = body_stream->GetBytesBuffer(buf, sizeof(buf));
            if (n <= 0) {
                break;
            }
            capture->body_bytes += static_cast<size_t>(n);
        }
        if (!capture->should_succeed) {
            return false;
        }
        if (response_body != nullptr) {
            *response_body = capture->response_body;
        }
        return true;
    };
}

TEST(CrashUploaderTest, FailsClosedOnInvalidMinidumpEvenWhenScrubbingDisabled) {
    android::base::TestSystem test_sys("");
    android::base::TestTempDir temp_dir("crash_uploader_test");
    const std::filesystem::path db_path = temp_dir.Path() / "crash.db";
    auto db = crashpad::CrashReportDatabase::Initialize(::base::FilePath(db_path));
    ASSERT_NE(db, nullptr);

    // 1. Default (scrubbing enabled): corrupt minidump fails closed without invoking sender.
    const crashpad::UUID bad_uuid =
            testing::AddReportBytesToDatabase(db.get(), "corrupt-minidump-bytes");
    crashpad::CrashReportDatabase::Report bad_report;
    ASSERT_EQ(db->LookUpCrashReport(bad_uuid, &bad_report),
              crashpad::CrashReportDatabase::kNoError);

    UploadCapture capture;
    EXPECT_EQ(ProcessPendingReport(db.get(), bad_report, MakeFakeSender(&capture)),
              UploadResult::kPermanentFailure);
    EXPECT_EQ(capture.calls, 0);

    crashpad::CrashReportDatabase::Report looked_up;
    ASSERT_EQ(db->LookUpCrashReport(bad_uuid, &looked_up), crashpad::CrashReportDatabase::kNoError);
    EXPECT_FALSE(looked_up.uploaded);

    // 2. Build infra override (ANDROID_EMU_SCRUB_CRASH_PII=0): unparseable dump still fails closed
    // because upload_consent eligibility cannot be verified.
    test_sys.EnvSet(std::string(kScrubCrashPiiEnvVar), "0");
    const crashpad::UUID raw_uuid =
            testing::AddReportBytesToDatabase(db.get(), "corrupt-minidump-bytes");
    crashpad::CrashReportDatabase::Report raw_report;
    ASSERT_EQ(db->LookUpCrashReport(raw_uuid, &raw_report),
              crashpad::CrashReportDatabase::kNoError);

    EXPECT_EQ(ProcessPendingReport(db.get(), raw_report, MakeFakeSender(&capture)),
              UploadResult::kPermanentFailure);
    EXPECT_EQ(capture.calls, 0);
    ASSERT_EQ(db->LookUpCrashReport(raw_uuid, &looked_up), crashpad::CrashReportDatabase::kNoError);
    EXPECT_FALSE(looked_up.uploaded);
}

TEST(CrashUploaderTest, UploadsScrubbedValidMinidumpWithEligibleConsentAndRecordsRemoteId) {
    android::base::TestSystem test_sys("");
    android::base::TestTempDir temp_dir("crash_uploader_valid_test");
    const std::filesystem::path db_path = temp_dir.Path() / "crash.db";
    auto db = crashpad::CrashReportDatabase::Initialize(::base::FilePath(db_path));
    ASSERT_NE(db, nullptr);

    const std::string always_minidump = testing::BuildTestMinidumpBytes(
            {{"prod", "AndroidEmulator"}, {"ver", "37.1.9"}},
            {{std::string(kUploadConsentAnnotation), "always"},
             {"kQemu", "Failed opening /Users/Jane Doe/.android/avd/Secret.avd"}});

    const crashpad::UUID uuid = testing::AddReportBytesToDatabase(db.get(), always_minidump);
    crashpad::CrashReportDatabase::Report pending_report;
    ASSERT_EQ(db->LookUpCrashReport(uuid, &pending_report),
              crashpad::CrashReportDatabase::kNoError);

    UploadCapture capture;
    EXPECT_EQ(ProcessPendingReport(db.get(), pending_report, MakeFakeSender(&capture)),
              UploadResult::kSuccess);
    EXPECT_EQ(capture.calls, 1);
    EXPECT_GT(capture.body_bytes, 0U);
    EXPECT_TRUE(absl::StrContains(capture.last_url, "product=AndroidEmulator"));

    crashpad::CrashReportDatabase::Report completed;
    ASSERT_EQ(db->LookUpCrashReport(uuid, &completed), crashpad::CrashReportDatabase::kNoError);
    EXPECT_TRUE(completed.uploaded);
    EXPECT_EQ(completed.id, "remote-crash-id-42");

    // Case-insensitive "ASK" is also allowlisted, including when scrubbing is disabled.
    test_sys.EnvSet(std::string(kScrubCrashPiiEnvVar), "0");
    const std::string ask_minidump =
            testing::BuildTestMinidumpBytes({{"prod", "AndroidEmulator"}, {"ver", "37.1.9"}},
                                            {{std::string(kUploadConsentAnnotation), "ASK"}});
    const crashpad::UUID ask_uuid = testing::AddReportBytesToDatabase(db.get(), ask_minidump);
    ASSERT_EQ(db->LookUpCrashReport(ask_uuid, &pending_report),
              crashpad::CrashReportDatabase::kNoError);
    EXPECT_EQ(ProcessPendingReport(db.get(), pending_report, MakeFakeSender(&capture)),
              UploadResult::kSuccess);
    EXPECT_EQ(capture.calls, 2);
}

TEST(CrashUploaderTest, BlocksUploadWhenUploadConsentMissingUnknownOrNever) {
    android::base::TestSystem test_sys("");
    android::base::TestTempDir temp_dir("crash_uploader_optout_test");
    const std::filesystem::path db_path = temp_dir.Path() / "crash.db";
    auto db = crashpad::CrashReportDatabase::Initialize(::base::FilePath(db_path));
    ASSERT_NE(db, nullptr);

    const std::vector<std::vector<std::pair<std::string, std::string>>> ineligible_cases = {
        {},  // Untagged minidump (missing upload_consent).
        {{std::string(kUploadConsentAnnotation), ""}},
        {{std::string(kUploadConsentAnnotation), "maybe"}},
        {{std::string(kUploadConsentAnnotation), "never"}},
    };

    UploadCapture capture;
    for (const auto& module_annotations : ineligible_cases) {
        const std::string raw_minidump = testing::BuildTestMinidumpBytes(
                {{"prod", "AndroidEmulator"}, {"ver", "37.1.9"}}, module_annotations);
        const crashpad::UUID uuid = testing::AddReportBytesToDatabase(db.get(), raw_minidump);
        crashpad::CrashReportDatabase::Report pending_report;
        ASSERT_EQ(db->LookUpCrashReport(uuid, &pending_report),
                  crashpad::CrashReportDatabase::kNoError);

        EXPECT_EQ(ProcessPendingReport(db.get(), pending_report, MakeFakeSender(&capture)),
                  UploadResult::kSkippedOptOut);
        EXPECT_EQ(capture.calls, 0);

        // Even when PII scrubbing is disabled (build infra), ineligible dumps stay blocked while
        // preserving the local minidump file in completed/ for local debugging.
        test_sys.EnvSet(std::string(kScrubCrashPiiEnvVar), "0");
        ASSERT_EQ(db->RequestUpload(uuid), crashpad::CrashReportDatabase::kNoError);
        ASSERT_EQ(db->LookUpCrashReport(uuid, &pending_report),
                  crashpad::CrashReportDatabase::kNoError);
        EXPECT_EQ(ProcessPendingReport(db.get(), pending_report, MakeFakeSender(&capture)),
                  UploadResult::kSkippedOptOut);
        EXPECT_EQ(capture.calls, 0);
        test_sys.EnvSet(std::string(kScrubCrashPiiEnvVar), "");

        crashpad::CrashReportDatabase::Report retained;
        ASSERT_EQ(db->LookUpCrashReport(uuid, &retained), crashpad::CrashReportDatabase::kNoError);
        EXPECT_FALSE(retained.uploaded);
        EXPECT_FALSE(retained.upload_explicitly_requested);
        EXPECT_TRUE(
                android::base::file::is_file(std::filesystem::path(retained.file_path.value())));
    }

    std::vector<crashpad::CrashReportDatabase::Report> pending;
    ASSERT_EQ(db->GetPendingReports(&pending), crashpad::CrashReportDatabase::kNoError);
    EXPECT_TRUE(pending.empty());
}

}  // namespace
}  // namespace android::crashreport
