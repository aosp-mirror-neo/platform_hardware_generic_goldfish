// Copyright 2015 The Android Open Source Project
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
#include "android/goldfish/config_dirs.h"

#ifndef _WIN32
#include <unistd.h>
#endif

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include "absl/base/log_severity.h"
#include "absl/log/scoped_mock_log.h"
#include "absl/status/status_matchers.h"
#include "absl/strings/str_cat.h"

#include "android/base/system.h"
#include "android/base/testing/test_system.h"

using android::base::TestSystem;
using android::goldfish::ConfigDirs;
using ::testing::Not;

namespace fs = std::filesystem;

TEST(ConfigDirs, getUserDirectoryDefault) {
    TestSystem sys("bin", "myhome");
    const fs::path expected = fs::path("myhome") / ".android";
    EXPECT_THAT(ConfigDirs::GetUserDirectory(), testing::Eq(expected));
}

TEST(ConfigDirs, getUserDirectoryWithAndroidSdkHome) {
    TestSystem sys("bin", "myhome");
    sys.EnvSet("ANDROID_SDK_HOME", (sys.GetTempRoot()->Path() / "android-sdk").string());
    EXPECT_THAT(ConfigDirs::GetUserDirectory().string(), testing::EndsWith("android-sdk"));

    sys.GetTempRoot()->MakeSubDir(fs::path("android-sdk"));
    sys.GetTempRoot()->MakeSubDir(fs::path("android-sdk") / ".android");
    EXPECT_THAT(ConfigDirs::GetUserDirectory().string(),
                testing::EndsWith(fs::path("android-sdk/.android").make_preferred().string()));
}

TEST(ConfigDirs, getUserDirectoryWithAndroidSdkHomeAndPrefsRoot) {
    TestSystem sys("bin", "myhome");
    sys.EnvSet("ANDROID_SDK_HOME", (sys.GetTempRoot()->Path() / "android-sdk").string());
    sys.EnvSet("ANDROID_SDK_HOME", (sys.GetTempRoot()->Path() / "android-sdk-new").string());
    EXPECT_THAT(ConfigDirs::GetUserDirectory().string(), testing::EndsWith("android-sdk-new"));

    sys.GetTempRoot()->MakeSubDir(fs::path("android-sdk-new"));
    sys.GetTempRoot()->MakeSubDir(fs::path("android-sdk-new") / ".android");
    EXPECT_THAT(ConfigDirs::GetUserDirectory().string(),
                testing::EndsWith(fs::path("android-sdk-new/.android").make_preferred().string()));
}

TEST(ConfigDirs, getUserDirectoryWithAndroidEmulatorHome) {
    TestSystem sys("bin", "myhome");
    sys.EnvSet("ANDROID_EMULATOR_HOME",
               "android"
               "home");
    EXPECT_THAT(ConfigDirs::GetUserDirectory().string(), testing::EndsWith("androidhome"));
    EXPECT_THAT(ConfigDirs::GetSharedUserDirectory(), testing::Eq(fs::path("myhome") / ".android"));
}

TEST(ConfigDirs, getSharedUserDirectoryReturnsEmptyAndFallbackLogsWarningWithoutHome) {
    TestSystem sys("bin", "");
    const fs::path ascii_fallback = sys.GetTempRoot()->Path() / "fallback_tmp";
    sys.EnvSet("ANDROID_TMP", ascii_fallback.string());
    EXPECT_TRUE(ConfigDirs::GetSharedUserDirectory().empty());

    {
        absl::ScopedMockLog mock_log(absl::MockLogDefault::kIgnoreUnexpected);
        EXPECT_CALL(mock_log,
                    Log(absl::LogSeverity::kWarning, testing::_,
                        testing::AllOf(testing::HasSubstr("falling back to temporary directory"),
                                       testing::HasSubstr(ascii_fallback.string()))))
                .Times(2);
        mock_log.StartCapturingLogs();

        EXPECT_EQ(ConfigDirs::GetUserDirectory(), ascii_fallback);
        EXPECT_EQ(ConfigDirs::GetAvdRootDirectory(), ascii_fallback / "avd");

        mock_log.StopCapturingLogs();
    }

    if (!android::base::System::IsUtf8CodePage()) {
        GTEST_SKIP() << "Requires active UTF-8 code page for non-ASCII paths";
    }
    const fs::path fallback_dir = sys.GetTempRoot()->Path() / "fallback_测试_🚀_é";
    sys.EnvSet("ANDROID_TMP", fallback_dir.string());

    absl::ScopedMockLog mock_log(absl::MockLogDefault::kIgnoreUnexpected);
    EXPECT_CALL(mock_log,
                Log(absl::LogSeverity::kWarning, testing::_,
                    testing::AllOf(testing::HasSubstr("falling back to temporary directory"),
                                   testing::HasSubstr(fallback_dir.string()))))
            .Times(2);
    mock_log.StartCapturingLogs();

    EXPECT_EQ(ConfigDirs::GetUserDirectory(), fallback_dir);
    EXPECT_EQ(ConfigDirs::GetAvdRootDirectory(), fallback_dir / "avd");

    mock_log.StopCapturingLogs();
}

TEST(ConfigDirs, getNetsimDiscoveryDirectoryMatchesNetsimd) {
    TestSystem sys("bin", "myhome");
    // 1. TMPDIR overrides OS discovery root without appending an OS subdir.
    sys.EnvSet("TMPDIR", "/custom/tmpdir");
    sys.EnvSet("ANDROID_EMULATOR_DISCOVERY_DIR", "/ignored/discovery_dir");
    EXPECT_EQ(ConfigDirs::GetNetsimDiscoveryDirectory(), fs::path("/custom/tmpdir"));

    // 2. When TMPDIR is unset, matches netsimd (src/common/src/util/os_utils.rs)
    // and ignores ANDROID_EMULATOR_DISCOVERY_DIR.
    sys.EnvSet("TMPDIR", "");
#if defined(_WIN32)
    sys.EnvSet("LOCALAPPDATA", "C:/Users/Test/AppData/Local");
    EXPECT_EQ(ConfigDirs::GetNetsimDiscoveryDirectory(),
              fs::path("C:/Users/Test/AppData/Local") / "Temp");
    sys.EnvSet("LOCALAPPDATA", "");
    EXPECT_EQ(ConfigDirs::GetNetsimDiscoveryDirectory(), fs::path("/tmp") / "Temp");
#elif defined(__APPLE__)
    sys.EnvSet("HOME", "/Users/tester");
    EXPECT_EQ(ConfigDirs::GetNetsimDiscoveryDirectory(),
              fs::path("/Users/tester/Library/Caches/TemporaryItems"));
    sys.EnvSet("HOME", "");
    EXPECT_EQ(ConfigDirs::GetNetsimDiscoveryDirectory(),
              fs::path("/tmp/Library/Caches/TemporaryItems"));
#elif defined(__linux__)
    sys.EnvSet("XDG_RUNTIME_DIR", "/run/user/1000");
    EXPECT_EQ(ConfigDirs::GetNetsimDiscoveryDirectory(), fs::path("/run/user/1000"));
    sys.EnvSet("XDG_RUNTIME_DIR", "");
    EXPECT_EQ(ConfigDirs::GetNetsimDiscoveryDirectory(), fs::path("/tmp"));
#endif
}

TEST(ConfigDirs, getTempDirectoryHonorsAndroidTmpThenTestTmpdirThenPlatformDefault) {
    TestSystem sys("bin", "myhome");
    const fs::path base = sys.GetTempRoot()->Path();
    const fs::path ascii_android_tmp = base / "android_tmp_custom";
    const fs::path ascii_test_tmpdir = base / "test_tmpdir_custom";

    // 1. ANDROID_TMP takes highest precedence on all platforms (including Windows).
    sys.EnvSet("ANDROID_TMP", (ascii_android_tmp.string() + "/"));
    sys.EnvSet("TEST_TMPDIR", ascii_test_tmpdir.string());
    EXPECT_EQ(ConfigDirs::GetTempDirectory(), ascii_android_tmp);

    // 2. TEST_TMPDIR is used when ANDROID_TMP is unset, nesting under a private
    // "android-tmp" child because Bazel creates $TEST_TMPDIR with mode 0777.
    sys.EnvSet("ANDROID_TMP", "");
    EXPECT_EQ(ConfigDirs::GetTempDirectory(), ascii_test_tmpdir / "android-tmp");

    // 3. Platform per-user default when both ANDROID_TMP and TEST_TMPDIR are unset.
    sys.EnvSet("TEST_TMPDIR", "");
#ifdef _WIN32
    EXPECT_EQ(ConfigDirs::GetTempDirectory().filename(), fs::path("AndroidEmulator"));
#else
    sys.EnvSet("USER", "alice");
    EXPECT_EQ(ConfigDirs::GetTempDirectory(), fs::path("/tmp/android-alice"));

    // Unset or unsafe USER falls back to numeric geteuid() rather than shared "unknown".
    const std::string expected_uid_root =
            absl::StrCat("/tmp/android-", static_cast<unsigned int>(::geteuid()));
    sys.EnvSet("USER", "");
    EXPECT_EQ(ConfigDirs::GetTempDirectory(), fs::path(expected_uid_root));
    sys.EnvSet("USER", "../escape");
    EXPECT_EQ(ConfigDirs::GetTempDirectory(), fs::path(expected_uid_root));
#endif

    if (!android::base::System::IsUtf8CodePage()) {
        GTEST_SKIP() << "Requires active UTF-8 code page for non-ASCII paths";
    }
    const fs::path android_tmp = base / "android_tmp_测试_🚀_é";
    const fs::path test_tmpdir = base / "test_tmpdir_测试_🚀_é";
    sys.EnvSet("ANDROID_TMP", (android_tmp.string() + "/"));
    sys.EnvSet("TEST_TMPDIR", test_tmpdir.string());
    EXPECT_EQ(ConfigDirs::GetTempDirectory(), android_tmp);
    sys.EnvSet("ANDROID_TMP", "");
    EXPECT_EQ(ConfigDirs::GetTempDirectory(), test_tmpdir / "android-tmp");
}

TEST(ConfigDirs, getSdkRootDirectory) {
    TestSystem sys("", "myhome");
    ASSERT_TRUE(sys.GetTempRoot()->MakeSubDir(fs::path("Sdk")));
    ASSERT_TRUE(sys.GetTempRoot()->MakeSubDir(fs::path("Sdk") / "platform-tools"));
    ASSERT_TRUE(sys.GetTempRoot()->MakeSubDir(fs::path("Sdk") / "platforms"));

    fs::path launcher_dir = sys.GetTempRoot()->Path();

    sys.EnvSet("ANDROID_SDK_ROOT", (sys.GetTempRoot()->Path() / "Sdk").string());
    EXPECT_THAT(ConfigDirs::GetSdkRootDirectory(launcher_dir, true).string(),
                testing::EndsWith("Sdk"));

    sys.EnvSet("ANDROID_SDK_ROOT",
               absl::StrCat("\"", (sys.GetTempRoot()->Path() / "Sdk").string(), "\""));
    EXPECT_THAT(ConfigDirs::GetSdkRootDirectory(launcher_dir, true).string(),
                testing::EndsWith("Sdk"));

    sys.EnvSet("ANDROID_SDK_ROOT", "");
    EXPECT_THAT(ConfigDirs::GetSdkRootDirectory(launcher_dir, true).string(),
                Not(testing::EndsWith("Sdk")));

    ASSERT_TRUE(sys.GetTempRoot()->MakeSubDir(fs::path("Sdk2")));
    ASSERT_TRUE(sys.GetTempRoot()->MakeSubDir(fs::path("Sdk2") / "platform-tools"));
    ASSERT_TRUE(sys.GetTempRoot()->MakeSubDir(fs::path("Sdk2") / "platforms"));

    // ANDROID_HOME should take precedence over ANDROID_SDK_ROOT
    sys.EnvSet("ANDROID_HOME", (sys.GetTempRoot()->Path() / "Sdk2").string());
    EXPECT_THAT(ConfigDirs::GetSdkRootDirectory(launcher_dir, true).string(),
                testing::EndsWith("Sdk2"));

    // Bad ANDROID_HOME falls back to ANDROID_SDK_ROOT
    sys.EnvSet("ANDROID_HOME", (sys.GetTempRoot()->Path() / "bogus").string());
    sys.EnvSet("ANDROID_SDK_ROOT", (sys.GetTempRoot()->Path() / "Sdk").string());
    EXPECT_THAT(ConfigDirs::GetSdkRootDirectory(launcher_dir, true).string(),
                testing::EndsWith("Sdk"));
}

TEST(ConfigDirs, getAvdRootDirectory) {
    TestSystem sys("", "myhome");
    ASSERT_TRUE(sys.GetTempRoot()->MakeSubDir(fs::path("Area_1")));
    ASSERT_TRUE(sys.GetTempRoot()->MakeSubDir(fs::path("Area_1") / ".android"));
    ASSERT_TRUE(sys.GetTempRoot()->MakeSubDir(fs::path("Area_1") / ".android" / "avd"));
    ASSERT_TRUE(sys.GetTempRoot()->MakeSubDir(fs::path("Area_2")));
    ASSERT_TRUE(sys.GetTempRoot()->MakeSubDir(fs::path("Area_2") / ".android"));
    ASSERT_TRUE(sys.GetTempRoot()->MakeSubDir(fs::path("Area_2") / ".android" / "avd"));
    ASSERT_TRUE(sys.GetTempRoot()->MakeSubDir(fs::path("Area_3")));
    ASSERT_TRUE(sys.GetTempRoot()->MakeSubDir(fs::path("Area_3") / ".android"));
    ASSERT_TRUE(sys.GetTempRoot()->MakeSubDir(fs::path("Area_3") / ".android" / "avd"));
    ASSERT_TRUE(sys.GetTempRoot()->MakeSubDir(fs::path("Area_4")));
    ASSERT_TRUE(sys.GetTempRoot()->MakeSubDir(fs::path("Area_4") / ".android"));
    ASSERT_TRUE(sys.GetTempRoot()->MakeSubDir(fs::path("Area_4") / ".android" / "avd"));
    ASSERT_TRUE(sys.GetTempRoot()->MakeSubDir(fs::path("Area_5")));
    ASSERT_TRUE(sys.GetTempRoot()->MakeSubDir(fs::path("Area_5") / ".android"));
    ASSERT_TRUE(sys.GetTempRoot()->MakeSubDir(fs::path("Area_5") / ".android" / "avd"));
    ASSERT_TRUE(sys.GetTempRoot()->MakeSubDir(fs::path("Area_6")));
    ASSERT_TRUE(sys.GetTempRoot()->MakeSubDir(fs::path("Area_6") / ".android"));
    ASSERT_TRUE(sys.GetTempRoot()->MakeSubDir(fs::path("Area_6") / ".android" / "avd"));

    // Order of precedence is
    //   ANDROID_AVD_HOME
    //   ANDROID_PREFS_ROOT
    //   ANDROID_SDK_HOME
    //   TEMP_TSTDIR
    //   USER_HOME or HOME
    //   ANDROID_EMULATOR_HOME

    sys.EnvSet("ANDROID_AVD_HOME",
               (sys.GetTempRoot()->Path() / "Area_1/.android/avd").make_preferred().string());
    sys.EnvSet("ANDROID_PREFS_ROOT", (sys.GetTempRoot()->Path() / "Area_2").string());
    sys.EnvSet("ANDROID_SDK_HOME", (sys.GetTempRoot()->Path() / "Area_3").string());
    sys.EnvSet("TEST_TMPDIR", (sys.GetTempRoot()->Path() / "Area_4").string());
    sys.EnvSet("USER_HOME", (sys.GetTempRoot()->Path() / "Area_5").string());
    sys.EnvSet("ANDROID_EMULATOR_HOME",
               (sys.GetTempRoot()->Path() / "Area_6/.android").make_preferred().string());
    EXPECT_THAT(ConfigDirs::GetAvdRootDirectory().string(),
                testing::EndsWith(fs::path("Area_1/.android/avd").make_preferred().string()));

    sys.EnvSet("ANDROID_AVD_HOME", (sys.GetTempRoot()->Path() / "bogus").string());
    EXPECT_THAT(ConfigDirs::GetAvdRootDirectory().string(),
                testing::EndsWith(fs::path("Area_2/.android/avd").make_preferred().string()));

    sys.EnvSet("ANDROID_PREFS_ROOT", (sys.GetTempRoot()->Path() / "bogus").string());
    EXPECT_THAT(ConfigDirs::GetAvdRootDirectory().string(),
                testing::EndsWith(fs::path("Area_3/.android/avd").make_preferred().string()));

    sys.EnvSet("ANDROID_SDK_HOME", (sys.GetTempRoot()->Path() / "bogus").string());
    EXPECT_THAT(ConfigDirs::GetAvdRootDirectory().string(),
                testing::EndsWith(fs::path("Area_4/.android/avd").make_preferred().string()));

    sys.EnvSet("TEST_TMPDIR", (sys.GetTempRoot()->Path() / "bogus").string());
    EXPECT_THAT(ConfigDirs::GetAvdRootDirectory().string(),
                testing::EndsWith(fs::path("Area_5/.android/avd").make_preferred().string()));

    sys.EnvSet("USER_HOME", (sys.GetTempRoot()->Path() / "bogus").string());
    EXPECT_THAT(ConfigDirs::GetAvdRootDirectory().string(),
                testing::EndsWith(fs::path("Area_6/.android/avd").make_preferred().string()));
}
