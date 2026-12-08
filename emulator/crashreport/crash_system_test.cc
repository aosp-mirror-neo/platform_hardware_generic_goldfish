// Copyright (C) 2026 The Android Open Source Project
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

#include "android/crashreport/crash_system.h"

#include <cstddef>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "android/crashreport/crash_uploader.h"
#include "base/files/file_path.h"
#include "client/crash_report_database.h"
#include "emulator/crashreport/minidump_test_helpers.h"
#include "util/file/file_writer.h"
#include "util/misc/uuid.h"

// clang-format off
#include "emulator/crashreport/undef_crashpad_logging_macros.h"
// clang-format on

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include "absl/base/log_severity.h"
#include "absl/log/scoped_mock_log.h"
#include "absl/status/status.h"
#include "absl/status/status_matchers.h"
#include "absl/time/clock.h"
#include "absl/time/time.h"

#include "android/base/bazel_info.h"
#include "android/base/system.h"
#include "android/base/testing/test_system.h"
#include "android/base/testing/test_temp_dir.h"
#include "android/crashreport/crash_reporter.h"
#include "android/status/status_matcher_macros.h"
#include "goldfish/file/file.h"
#include "goldfish/file/private_dir.h"

namespace android::crashreport {
namespace {

namespace file = android::base::file;
namespace fs = std::filesystem;
using ::absl_testing::IsOk;
using ::absl_testing::StatusIs;
using ::android::base::TestSystem;
using ::android::base::TestTempDir;
using ::testing::_;
using ::testing::AllOf;
using ::testing::HasSubstr;
using ::testing::IsEmpty;

class DisabledCrashReportingSystem : public TestSystem {
  public:
    DisabledCrashReportingSystem() : TestSystem("") {}
    bool GetEnableCrashReporting() const override { return false; }
};

TEST(CrashSystemTest, CheckDatabaseDirectoryAcceptsExistingNonAsciiDirectory) {
    if (!android::base::System::IsUtf8CodePage()) {
        GTEST_SKIP() << "Requires active UTF-8 code page for non-ASCII paths";
    }
    TestTempDir temp_dir("crash_system_test");
    const fs::path database_path = temp_dir.Path() / "täst_中文_🚀" / "crash-report.db";
    ASSERT_OK(file::EnsurePrivateDir(database_path));

    ASSERT_OK_AND_ASSIGN(fs::path checked, CrashSystem::CheckDatabaseDirectory(database_path));
    EXPECT_TRUE(checked.is_absolute());
    EXPECT_TRUE(file::is_dir(checked));
}

TEST(CrashSystemTest, CheckDatabaseDirectoryRejectsEmptyOrMissingPathWithoutCreating) {
    TestTempDir temp_dir("crash_system_test");
    EXPECT_THAT(CrashSystem::CheckDatabaseDirectory(fs::path{}),
                StatusIs(absl::StatusCode::kInvalidArgument, HasSubstr(kCrashDatabaseEnvVar)));

    const fs::path missing_path = temp_dir.Path() / "missing_parent" / "crash-report.db";
    EXPECT_THAT(CrashSystem::CheckDatabaseDirectory(missing_path),
                StatusIs(absl::StatusCode::kNotFound,
                         AllOf(HasSubstr(missing_path.string()), HasSubstr("does not exist"))));
    EXPECT_FALSE(file::exists(missing_path));
    EXPECT_FALSE(file::exists(missing_path.parent_path()));
}

TEST(CrashSystemTest, CheckDatabaseDirectoryRejectsRegularFile) {
    TestTempDir temp_dir("crash_system_test");
    const fs::path database_path = temp_dir.Path() / "crash-report.db";
    ASSERT_TRUE(temp_dir.MakeSubFile("crash-report.db"));

    EXPECT_THAT(CrashSystem::CheckDatabaseDirectory(database_path),
                StatusIs(absl::StatusCode::kFailedPrecondition,
                         AllOf(HasSubstr(database_path.string()),
                               HasSubstr("exists but is not a directory"))));
    EXPECT_TRUE(file::is_file(database_path));
}

TEST(CrashSystemTest, CheckDatabaseDirectoryRejectsSymlink) {
    TestTempDir temp_dir("crash_system_symlink");
    const fs::path real_dir = temp_dir.Path() / "real_db";
    const fs::path link_dir = temp_dir.Path() / "link_db";
    ASSERT_OK(file::EnsurePrivateDir(real_dir));
    std::error_code ec;
    fs::create_directory_symlink(real_dir, link_dir, ec);
    if (ec) {
        GTEST_SKIP() << "Cannot create directory symlink: " << ec.message();
    }

    EXPECT_THAT(CrashSystem::CheckDatabaseDirectory(link_dir),
                StatusIs(absl::StatusCode::kFailedPrecondition, HasSubstr("symlink")));
    EXPECT_THAT(CrashSystem::CheckDatabaseDirectory(link_dir / ""),
                StatusIs(absl::StatusCode::kFailedPrecondition, HasSubstr("symlink")));
    EXPECT_THAT(CrashSystem::CheckDatabaseDirectory(link_dir / "."),
                StatusIs(absl::StatusCode::kFailedPrecondition, HasSubstr("symlink")));
}

TEST(CrashSystemTest, ResolveDatabaseDirectoryHonorsEnvAndEmptyTempDir) {
    TestSystem sys("");
    EXPECT_TRUE(CrashSystem::ResolveDatabaseDirectory(fs::path{}).empty());

    const fs::path ascii_temp = fs::path("/tmp/custom_tmp");
    const fs::path ascii_resolved = CrashSystem::ResolveDatabaseDirectory(ascii_temp);
    EXPECT_EQ(ascii_resolved.parent_path(), ascii_temp);
    EXPECT_THAT(ascii_resolved.filename().string(), ::testing::StartsWith("emu-dev-crash-"));

    sys.EnvSet(std::string(kCrashDatabaseEnvVar), "/explicit/crash.db");
    EXPECT_EQ(CrashSystem::ResolveDatabaseDirectory(ascii_temp), fs::path("/explicit/crash.db"));
    sys.EnvSet(std::string(kCrashDatabaseEnvVar), "");

    if (!android::base::System::IsUtf8CodePage()) {
        GTEST_SKIP() << "Requires active UTF-8 code page for non-ASCII paths";
    }
    const fs::path utf8_temp = fs::path("/tmp") / "täst_中文_🚀";
    const fs::path utf8_resolved = CrashSystem::ResolveDatabaseDirectory(utf8_temp);
    EXPECT_EQ(utf8_resolved.parent_path(), utf8_temp);
    EXPECT_THAT(utf8_resolved.filename().string(), ::testing::StartsWith("emu-dev-crash-"));
}

TEST(CrashSystemTest, ConfigFromEnvAllowsUnsetDatabaseWhenCrashReportingDisabled) {
    DisabledCrashReportingSystem sys;
    ASSERT_OK_AND_ASSIGN(const CrashSystem::Config config,
                         CrashSystem::Config::FromEnv(ProcessType::kQemu));
    EXPECT_TRUE(config.database_directory.empty());
    auto crash_system = CrashSystem::Create();
    EXPECT_OK(crash_system->Initialize(config));
    EXPECT_FALSE(crash_system->Active());
}

TEST(CrashSystemTest, ConfigFromEnvRequiresDatabaseEnvVarAndWarnsOnInvalidConsent) {
    TestSystem sys("");
    const fs::path ascii_or_latin_handler = fs::path("/sdk/Télévision/crashpad_handler");
    const fs::path ascii_or_latin_db = fs::path("/tmp/Télévision/crash.db");
    sys.EnvSet(std::string(kCrashpadHandlerEnvVar), ascii_or_latin_handler.string());
    EXPECT_THAT(CrashSystem::Config::FromEnv(ProcessType::kQemu),
                StatusIs(absl::StatusCode::kFailedPrecondition, HasSubstr(kCrashDatabaseEnvVar)));

    sys.EnvSet(std::string(kCrashDatabaseEnvVar), ascii_or_latin_db.string());
    sys.EnvSet(std::string(kMetricsSessionIdEnvVar), "11111111-2222-3333-4444-555555555555");

    {
        absl::ScopedMockLog mock_log(absl::MockLogDefault::kIgnoreUnexpected);
        EXPECT_CALL(mock_log, Log(absl::LogSeverity::kWarning, _, _)).Times(0);
        mock_log.StartCapturingLogs();

        ASSERT_OK_AND_ASSIGN(const CrashSystem::Config config,
                             CrashSystem::Config::FromEnv(ProcessType::kQemu));
        EXPECT_EQ(config.handler_path, ascii_or_latin_handler);
        EXPECT_EQ(config.database_directory, ascii_or_latin_db);
        EXPECT_EQ(config.process_type, ProcessType::kQemu);
        EXPECT_EQ(config.session_id, "11111111-2222-3333-4444-555555555555");
        EXPECT_EQ(config.upload_consent, std::nullopt);
    }

    sys.EnvSet(std::string(kUploadConsentEnvVar), "NEVER");
    ASSERT_OK_AND_ASSIGN(CrashSystem::Config never_cfg,
                         CrashSystem::Config::FromEnv(ProcessType::kQemu));
    EXPECT_EQ(never_cfg.upload_consent, Consent::NEVER);
    sys.EnvSet(std::string(kUploadConsentEnvVar), "always");
    ASSERT_OK_AND_ASSIGN(CrashSystem::Config always_cfg,
                         CrashSystem::Config::FromEnv(ProcessType::kQemu));
    EXPECT_EQ(always_cfg.upload_consent, Consent::ALWAYS);
    sys.EnvSet(std::string(kUploadConsentEnvVar), "Ask");
    ASSERT_OK_AND_ASSIGN(CrashSystem::Config ask_cfg,
                         CrashSystem::Config::FromEnv(ProcessType::kQemu));
    EXPECT_EQ(ask_cfg.upload_consent, Consent::ASK);

    // Garbled AEMU_UPLOAD_CONSENT logs a warning and returns std::nullopt (failing closed).
    sys.EnvSet(std::string(kUploadConsentEnvVar), "bogus_consent");
    {
        absl::ScopedMockLog mock_log(absl::MockLogDefault::kIgnoreUnexpected);
        EXPECT_CALL(mock_log, Log(absl::LogSeverity::kWarning, _,
                                  AllOf(HasSubstr(kUploadConsentEnvVar), HasSubstr("bogus_consent"),
                                        HasSubstr("'always', 'ask', or 'never'"))))
                .Times(1);
        mock_log.StartCapturingLogs();
        ASSERT_OK_AND_ASSIGN(CrashSystem::Config bogus_cfg,
                             CrashSystem::Config::FromEnv(ProcessType::kQemu));
        EXPECT_EQ(bogus_cfg.upload_consent, std::nullopt);
    }

    // Some Windows CI bots still run Windows Server 2019 (build 10.0.17763),
    // which ignores <activeCodePage>UTF-8</activeCodePage> and falls back to
    // CP1252 where wide CJK/emoji paths cannot convert via path::string().
    if (android::base::System::IsUtf8CodePage()) {
        const fs::path utf8_handler =
                fs::path("/sdk") / fs::path(std::u8string_view(u8"测试_🚀_é")) / "crashpad_handler";
        const fs::path utf8_db =
                fs::path("/tmp") / fs::path(std::u8string_view(u8"测试_🚀_é")) / "crash.db";
        sys.EnvSet(std::string(kCrashpadHandlerEnvVar), utf8_handler.string());
        sys.EnvSet(std::string(kCrashDatabaseEnvVar), utf8_db.string());
        sys.EnvSet(std::string(kUploadConsentEnvVar), "always");

        ASSERT_OK_AND_ASSIGN(const CrashSystem::Config config,
                             CrashSystem::Config::FromEnv(ProcessType::kQemu));
        EXPECT_EQ(config.handler_path, utf8_handler);
        EXPECT_EQ(config.database_directory, utf8_db);
    }
}

TEST(CrashSystemTest, InitializeReturnsNotFoundWhenHandlerPathIsEmpty) {
    TestSystem sys("");
    auto crash_system = CrashSystem::Create();

    EXPECT_THAT(crash_system->Initialize({.process_type = ProcessType::kLauncher}),
                StatusIs(absl::StatusCode::kNotFound, HasSubstr(kCrashpadHandlerEnvVar)));
    EXPECT_FALSE(crash_system->Active());
}

TEST(CrashSystemTest, ReadMinidumpAnnotationsReturnsErrorOnMissingOrInvalidFile) {
    TestTempDir temp_dir("crash_system_minidump_test");
    const fs::path missing_file = temp_dir.Path() / "missing.dmp";
    EXPECT_THAT(CrashSystem::ReadMinidumpAnnotations(missing_file),
                StatusIs(absl::StatusCode::kNotFound, HasSubstr(missing_file.string())));

    ASSERT_TRUE(temp_dir.MakeSubFile("corrupt.dmp"));
    const fs::path corrupt_file = temp_dir.Path() / "corrupt.dmp";
    EXPECT_THAT(CrashSystem::ReadMinidumpAnnotations(corrupt_file),
                StatusIs(absl::StatusCode::kDataLoss, HasSubstr(corrupt_file.string())));
}

TEST(CrashSystemTest, InitializeSucceedsInactiveWhenCrashReportingDisabled) {
    DisabledCrashReportingSystem sys;
    TestTempDir temp_dir("crash_system_disabled");
    const fs::path missing_db = temp_dir.Path() / "nonexistent_db";
    auto crash_system = CrashSystem::Create();

    EXPECT_THAT(crash_system->Initialize({
                    .database_directory = missing_db,
                    .process_type = ProcessType::kLauncher,
                    .session_id = "disabled-session",
                    .upload_consent = Consent::ALWAYS,
                }),
                IsOk());
    EXPECT_FALSE(crash_system->Active());
    EXPECT_EQ(CrashReporter::Get().GetAttachedData(kUploadConsentAnnotation), "always");
    EXPECT_EQ(sys.EnvGet(kUploadConsentEnvVar), "always");
    EXPECT_THAT(crash_system->GetReportsBySession(), IsEmpty());
}

TEST(CrashSystemTest, SetUploadConsentUpdatesAnnotationAndChildEnvWithoutUploadEntriesSideEffect) {
    TestSystem sys("");
    auto crash_system = CrashSystem::Create();

    crash_system->SetUploadConsent(Consent::NEVER);
    EXPECT_EQ(CrashReporter::Get().GetAttachedData(kUploadConsentAnnotation), "never");
    EXPECT_EQ(sys.EnvGet(kUploadConsentEnvVar), "never");

    // UploadEntries() has no hidden annotation/env side effect.
    crash_system->UploadEntries(Consent::ALWAYS, {});
    EXPECT_EQ(CrashReporter::Get().GetAttachedData(kUploadConsentAnnotation), "never");
    EXPECT_EQ(sys.EnvGet(kUploadConsentEnvVar), "never");

    crash_system->SetUploadConsent(Consent::ALWAYS);
    EXPECT_EQ(CrashReporter::Get().GetAttachedData(kUploadConsentAnnotation), "always");
    EXPECT_EQ(sys.EnvGet(kUploadConsentEnvVar), "always");
}

TEST(CrashSystemTest, UploadEntriesSettlesIneligibleDumpsProtectsActiveSessionsAndPrunesBySize) {
    if (!android::base::Bazel::InBazel()) {
        GTEST_SKIP() << "Requires Bazel runfiles for crashpad_handler";
    }
    TestSystem sys("");
    TestTempDir temp_dir("crash_system_upload_entries");
    const fs::path db_dir = temp_dir.Path() / "Télévision" / "crash.db";
    ASSERT_OK(file::EnsurePrivateDir(db_dir));
#ifdef _WIN32
    const fs::path handler_path(
            android::base::Bazel::RunfilesPath("crashpad+/handler/crashpad_handler.exe"));
#else
    const fs::path handler_path(
            android::base::Bazel::RunfilesPath("crashpad+/handler/crashpad_handler"));
#endif

    auto crash_system = CrashSystem::Create();
    ASSERT_OK(crash_system->Initialize({
        .handler_path = handler_path,
        .database_directory = db_dir,
        .process_type = ProcessType::kLauncher,
        .session_id = "launcher-session",
        .upload_consent = Consent::NEVER,
    }));
    ASSERT_TRUE(crash_system->Active());
    EXPECT_EQ(CrashReporter::Get().GetAttachedData(kUploadConsentAnnotation), "never");
    EXPECT_EQ(sys.EnvGet(kUploadConsentEnvVar), "never");

    constexpr size_t kSparseReportBytes =
            size_t{34} * 1024 * 1024;  // 34 MiB (> half of 64 MiB cap).
    crashpad::UUID retained_1;
    crashpad::UUID retained_2;
    crashpad::UUID older_never;
    crashpad::UUID newer_untagged;
    {
        auto db = crashpad::CrashReportDatabase::InitializeWithoutCreating(
                ::base::FilePath(db_dir.native()));
        ASSERT_NE(db, nullptr);
        // Two 34 MiB active-session reports = 68 MiB (> 64 MiB cap): protected_uuids must not
        // consume the 64 MiB retention budget.
        retained_1 = testing::AddSizedReportBytesToDatabase(
                db.get(),
                testing::BuildTestMinidumpBytes(
                        {{std::string(kAnnotationSessionId), "active-session-a"}}, {}),
                kSparseReportBytes);
        retained_2 = testing::AddSizedReportBytesToDatabase(
                db.get(),
                testing::BuildTestMinidumpBytes(
                        {{std::string(kAnnotationSessionId), "active-session-a"}}, {}),
                kSparseReportBytes);
        older_never = testing::AddSizedReportBytesToDatabase(
                db.get(),
                testing::BuildTestMinidumpBytes({},
                                                {{std::string(kUploadConsentAnnotation), "never"}}),
                kSparseReportBytes);
        // Ensure creation_time (whole seconds) strictly advances so PruneCrashReportDatabase
        // ranks newer_untagged ahead of older_never.
        absl::SleepFor(absl::Milliseconds(1100));
        newer_untagged = testing::AddSizedReportBytesToDatabase(
                db.get(), testing::BuildTestMinidumpBytes({{"prod", "AndroidEmulator"}}, {}),
                kSparseReportBytes);
    }

    // Even under Consent::ALWAYS, neither older_never nor newer_untagged (missing upload_consent)
    // is uploaded: both are settled into completed/ via SkipReportUpload, and size pruning evicts
    // older_never (34 + 34 = 68 MiB > 64 MiB) while sparing retained_1, retained_2, and
    // newer_untagged.
    crash_system->UploadEntries(Consent::ALWAYS, {"active-session-a"});
    {
        auto db = crashpad::CrashReportDatabase::InitializeWithoutCreating(
                ::base::FilePath(db_dir.native()));
        ASSERT_NE(db, nullptr);
        std::vector<crashpad::CrashReportDatabase::Report> pending;
        std::vector<crashpad::CrashReportDatabase::Report> completed;
        ASSERT_EQ(db->GetPendingReports(&pending), crashpad::CrashReportDatabase::kNoError);
        ASSERT_EQ(db->GetCompletedReports(&completed), crashpad::CrashReportDatabase::kNoError);
        EXPECT_EQ(pending.size(), 2U);
        ASSERT_EQ(completed.size(), 1U);
        EXPECT_EQ(completed[0].uuid, newer_untagged);
        EXPECT_FALSE(completed[0].uploaded);

        crashpad::CrashReportDatabase::Report r;
        EXPECT_EQ(db->LookUpCrashReport(retained_1, &r), crashpad::CrashReportDatabase::kNoError);
        EXPECT_EQ(db->LookUpCrashReport(retained_2, &r), crashpad::CrashReportDatabase::kNoError);
        EXPECT_EQ(db->LookUpCrashReport(older_never, &r),
                  crashpad::CrashReportDatabase::kReportNotFound);
    }

    // Unreadable/corrupt pending reports are also settled into completed/ without uploading.
    crashpad::UUID corrupt_report;
    {
        auto db = crashpad::CrashReportDatabase::InitializeWithoutCreating(
                ::base::FilePath(db_dir.native()));
        ASSERT_NE(db, nullptr);
        corrupt_report = testing::AddReportBytesToDatabase(db.get(), "corrupt-not-a-minidump");
    }

    crash_system->UploadEntries(Consent::ALWAYS, {"active-session-a"});
    {
        auto db = crashpad::CrashReportDatabase::InitializeWithoutCreating(
                ::base::FilePath(db_dir.native()));
        ASSERT_NE(db, nullptr);
        std::vector<crashpad::CrashReportDatabase::Report> pending;
        ASSERT_EQ(db->GetPendingReports(&pending), crashpad::CrashReportDatabase::kNoError);
        EXPECT_EQ(pending.size(), 2U);

        crashpad::CrashReportDatabase::Report r;
        ASSERT_EQ(db->LookUpCrashReport(corrupt_report, &r),
                  crashpad::CrashReportDatabase::kNoError);
        EXPECT_FALSE(r.uploaded);
        ASSERT_EQ(db->LookUpCrashReport(newer_untagged, &r),
                  crashpad::CrashReportDatabase::kNoError);
        EXPECT_FALSE(r.uploaded);
    }
}

}  // namespace
}  // namespace android::crashreport
