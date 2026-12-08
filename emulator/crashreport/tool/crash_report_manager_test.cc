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

#include "emulator/crashreport/tool/crash_report_manager.h"

#include <filesystem>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

#include "base/files/file_path.h"
#include "client/crash_report_database.h"
#include "client/settings.h"
#include "emulator/crashreport/minidump_test_helpers.h"
#include "emulator/crashreport/tool/formatter.h"
#include "util/misc/uuid.h"

// clang-format off
#include "emulator/crashreport/undef_crashpad_logging_macros.h"
// clang-format on

#include <gtest/gtest.h>

#include "absl/strings/match.h"

#include "android/base/testing/test_system.h"
#include "android/base/testing/test_temp_dir.h"
#include "android/crashreport/crash_system.h"
#include "android/crashreport/crash_uploader.h"

namespace android::crashreport {
namespace {

TEST(CrashReportManagerTest, InitializeFailsWithoutCreatingMissingDatabaseDirectory) {
    android::base::TestSystem test_sys("");
    android::base::TestTempDir temp_dir("crash_report_manager_missing_test");
    const std::filesystem::path missing_db = temp_dir.Path() / "missing" / "crash.db";
    test_sys.EnvSet(std::string(kCrashDatabaseEnvVar), missing_db.string());

    CrashReportManager manager;
    EXPECT_FALSE(manager.Initialize());
    EXPECT_FALSE(std::filesystem::exists(missing_db));
    EXPECT_FALSE(std::filesystem::exists(missing_db.parent_path()));
}

TEST(CrashReportManagerTest, UploadSettlesNeverAndUntaggedReportsAndListUsesDatabaseState) {
    android::base::TestSystem test_sys("");
    android::base::TestTempDir temp_dir("crash_report_manager_test");
    ASSERT_TRUE(temp_dir.MakeSubDir("Télévision"));
    const std::filesystem::path db_path = temp_dir.Path() / "Télévision" / "crash.db";
    test_sys.EnvSet(std::string(kCrashDatabaseEnvVar), db_path.string());

    auto db = crashpad::CrashReportDatabase::Initialize(::base::FilePath(db_path.native()));
    ASSERT_NE(db, nullptr);
    db->GetSettings()->SetUploadsEnabled(false);

    CrashReportManager manager;
    ASSERT_TRUE(manager.Initialize());

    const crashpad::UUID never_uuid = testing::AddReportBytesToDatabase(
            db.get(),
            testing::BuildTestMinidumpBytes({{"prod", "AndroidEmulator"}, {"ver", "37.1.9"}},
                                            {{std::string(kUploadConsentAnnotation), "never"}}));
    const crashpad::UUID untagged_uuid = testing::AddReportBytesToDatabase(
            db.get(),
            testing::BuildTestMinidumpBytes({{"prod", "AndroidEmulator"}, {"ver", "37.1.9"}}, {}));

    ASSERT_TRUE(manager.UploadCrashReports());

    // ProcessPendingReport() settles both ineligible reports into completed/ with uploaded=false
    // and upload_explicitly_requested=false, leaving pending/ empty and uploads_enabled=false.
    std::vector<crashpad::CrashReportDatabase::Report> pending;
    std::vector<crashpad::CrashReportDatabase::Report> completed;
    ASSERT_EQ(db->GetPendingReports(&pending), crashpad::CrashReportDatabase::kNoError);
    ASSERT_EQ(db->GetCompletedReports(&completed), crashpad::CrashReportDatabase::kNoError);
    EXPECT_TRUE(pending.empty());
    ASSERT_EQ(completed.size(), 2U);
    for (const auto& report : completed) {
        EXPECT_FALSE(report.uploaded);
        EXPECT_FALSE(report.upload_explicitly_requested);
    }

    bool uploads_enabled = true;
    ASSERT_TRUE(db->GetSettings()->GetUploadsEnabled(&uploads_enabled));
    EXPECT_FALSE(uploads_enabled);

    // Add a fresh pending eligible report and verify PrintReportList distinguishes settled
    // local-only reports (from DB state) from pending upload-eligible reports.
    const crashpad::UUID always_uuid = testing::AddReportBytesToDatabase(
            db.get(),
            testing::BuildTestMinidumpBytes({{"prod", "AndroidEmulator"}, {"ver", "37.1.9"}},
                                            {{std::string(kUploadConsentAnnotation), "always"}}));

    const std::vector<ListedCrashReport> listed = manager.GetListedReports();
    ASSERT_EQ(listed.size(), 3U);

    std::ostringstream captured_out;
    std::streambuf* old_cout = std::cout.rdbuf(captured_out.rdbuf());
    Formatter formatter;
    formatter.PrintReportList(listed);
    std::cout.rdbuf(old_cout);

    const std::string output = captured_out.str();
    EXPECT_TRUE(absl::StrContains(output, never_uuid.ToString()));
    EXPECT_TRUE(absl::StrContains(output, untagged_uuid.ToString()));
    EXPECT_TRUE(absl::StrContains(output, always_uuid.ToString()));
    EXPECT_TRUE(absl::StrContains(output, "(Local - never uploaded)"));
    EXPECT_TRUE(absl::StrContains(output, "(Local)\n"));
}

}  // namespace
}  // namespace android::crashreport
