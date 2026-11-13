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

#include <gtest/gtest.h>

#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/strings/match.h"

#include "android/base/testing/test_system.h"
#include "android/base/testing/test_temp_dir.h"
#include "android/crashreport/minidump_scrubber.h"

// test_system.h pulls in absl/log/log.h, whose logging macros collide with
// Crashpad's mini_chromium/base/logging.h under -Werror,-Wmacro-redefined.
#undef LOG
#undef LOG_IF
#undef VLOG
#undef PLOG
#undef PLOG_IF
#undef DLOG
#undef DLOG_IF
#undef DVLOG

#include "base/files/file_path.h"
#include "client/annotation.h"
#include "client/crash_report_database.h"
#include "minidump/minidump_file_writer.h"
#include "snapshot/annotation_snapshot.h"
#include "snapshot/test/test_module_snapshot.h"
#include "snapshot/test/test_process_snapshot.h"
#include "snapshot/test/test_system_snapshot.h"
#include "util/file/file_writer.h"
#include "util/file/string_file.h"
#include "util/net/http_body.h"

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

crashpad::UUID AddReportBytesToDatabase(crashpad::CrashReportDatabase* db,
                                        std::string_view payload) {
    std::unique_ptr<crashpad::CrashReportDatabase::NewReport> new_report;
    EXPECT_EQ(db->PrepareNewCrashReport(&new_report), crashpad::CrashReportDatabase::kNoError);
    EXPECT_TRUE(new_report->Writer()->Write(payload.data(), payload.size()));
    crashpad::UUID uuid;
    EXPECT_EQ(db->FinishedWritingCrashReport(std::move(new_report), &uuid),
              crashpad::CrashReportDatabase::kNoError);
    return uuid;
}

TEST(CrashUploaderTest, FailsClosedOnInvalidMinidumpUnlessScrubbingDisabled) {
    android::base::TestSystem test_sys("");
    android::base::TestTempDir temp_dir("crash_uploader_test");
    const std::filesystem::path db_path = temp_dir.Path() / "crash.db";
    auto db = crashpad::CrashReportDatabase::Initialize(::base::FilePath(db_path));
    ASSERT_NE(db, nullptr);

    // 1. Default (scrubbing enabled): corrupt minidump fails closed without invoking sender.
    const crashpad::UUID bad_uuid = AddReportBytesToDatabase(db.get(), "corrupt-minidump-bytes");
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

    // 2. Build infra override (ANDROID_EMU_SCRUB_CRASH_PII=0): bypasses ScrubMinidumpPii.
    test_sys.EnvSet(std::string(kScrubCrashPiiEnvVar), "0");
    const crashpad::UUID raw_uuid = AddReportBytesToDatabase(db.get(), "corrupt-minidump-bytes");
    crashpad::CrashReportDatabase::Report raw_report;
    ASSERT_EQ(db->LookUpCrashReport(raw_uuid, &raw_report),
              crashpad::CrashReportDatabase::kNoError);

    EXPECT_EQ(ProcessPendingReport(db.get(), raw_report, MakeFakeSender(&capture)),
              UploadResult::kSuccess);
    EXPECT_EQ(capture.calls, 1);
    EXPECT_GT(capture.body_bytes, 0U);
}

TEST(CrashUploaderTest, UploadsScrubbedValidMinidumpAndRecordsRemoteId) {
    android::base::TestSystem test_sys("");
    android::base::TestTempDir temp_dir("crash_uploader_valid_test");
    const std::filesystem::path db_path = temp_dir.Path() / "crash.db";
    auto db = crashpad::CrashReportDatabase::Initialize(::base::FilePath(db_path));
    ASSERT_NE(db, nullptr);

    crashpad::test::TestProcessSnapshot process_snapshot;
    auto sys = std::make_unique<crashpad::test::TestSystemSnapshot>();
    sys->SetCPUArchitecture(crashpad::kCPUArchitectureX86_64);
    sys->SetOperatingSystem(crashpad::SystemSnapshot::kOperatingSystemLinux);
    process_snapshot.SetSystem(std::move(sys));
    process_snapshot.SetAnnotationsSimpleMap({
        {"prod", "AndroidEmulator"},
        {"ver", "37.1.9"},
    });

    auto mod = std::make_unique<crashpad::test::TestModuleSnapshot>();
    mod->SetName("qemu-system-x86_64");
    mod->SetAddressAndSize(0x400000ULL, 0x10000ULL);
    constexpr std::string_view kRawLog = "Failed opening /Users/Jane Doe/.android/avd/Secret.avd";
    mod->SetAnnotationObjects({
        crashpad::AnnotationSnapshot("kQemu",
                                     static_cast<uint16_t>(crashpad::Annotation::Type::kString),
                                     std::vector<uint8_t>(kRawLog.begin(), kRawLog.end())),
    });
    process_snapshot.AddModule(std::move(mod));

    crashpad::MinidumpFileWriter writer;
    writer.InitializeFromSnapshot(&process_snapshot);
    crashpad::StringFile raw_minidump;
    ASSERT_TRUE(writer.WriteEverything(&raw_minidump));

    const crashpad::UUID uuid = AddReportBytesToDatabase(db.get(), raw_minidump.string());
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
}

}  // namespace
}  // namespace android::crashreport
