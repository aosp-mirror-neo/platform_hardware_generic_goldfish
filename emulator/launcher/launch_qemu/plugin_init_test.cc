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

#include "plugin_init.h"

#include <gtest/gtest.h>

#include <string>

#include "gmock/gmock.h"

#include "android/base/system.h"
#include "android/base/testing/test_system.h"
#include "android/cmdline_definitions.h"
#include "android/crashreport/crash_annotations.h"
#include "android/crashreport/crash_system.h"
#include "android/status/status_matcher_macros.h"
#include "fake_emulator.h"

namespace android::goldfish::test {

using ::testing::Contains;
using ::testing::IsEmpty;
using ::testing::IsSupersetOf;
using ::testing::Key;
using ::testing::Not;
using ::testing::Pair;

TEST(PluginInitTest, DefaultLoggingEnv) {
    base::TestSystem sys("");
    FakeEmulator emu;
    emu.emulator_paths().crashpad_handler_binary = "/default/bin/crashpad_handler";
    emu.emulator_paths().library_directory = "/default/lib/qemu";

    PluginInit dev;
    EXPECT_OK(dev.initialize(emu.config()));
    EXPECT_THAT(dev.getQemuParameters(emu.config()), IsEmpty());

    const auto env = dev.getQemuEnv(emu.config());
    EXPECT_THAT(env, IsSupersetOf({
                         Pair("AEMU_LOG_LEVEL", "1"),
                         Pair("AEMU_VLOG_LEVEL", ""),
                         Pair("AEMU_LOG_DETAILED", "false"),
                         Pair("AEMU_CRASHPAD_HANDLER", "/default/bin/crashpad_handler"),
                         Pair("ANDROID_EMULATOR_LIBRARY_DIR", "/default/lib/qemu"),
                     }));
    EXPECT_THAT(env, Not(Contains(Key("AEMU_VMODULE"))));
    EXPECT_THAT(env, Not(Contains(Key("ANDROID_EMU_WAIT_FOR_DEBUGGER"))));
    EXPECT_THAT(env,
                Not(Contains(Key(std::string(android::crashreport::kMetricsSessionIdEnvVar)))));
    EXPECT_THAT(env, Not(Contains(Key(std::string(android::crashreport::kCrashAvdSummaryEnvVar)))));
}

TEST(PluginInitTest, VerboseAndVmoduleLoggingEnv) {
    base::TestSystem sys("");
    char vlog_level[] = "4";
    char vmodule[] = "foo=2";
    AndroidOptions opts{
        .verbose = true,
        .V = vlog_level,
        .vmodule = vmodule,
        .wait_for_debugger = true,
        .debug_metrics = true,
    };
    FakeEmulator emu(opts);
    emu.emulator_paths().crashpad_handler_binary = "/default/bin/crashpad_handler";
    emu.emulator_paths().library_directory = "/default/lib/qemu";

    PluginInit dev;
    EXPECT_OK(dev.initialize(emu.config()));
    EXPECT_THAT(dev.getQemuEnv(emu.config()),
                IsSupersetOf({
                    Pair("AEMU_LOG_LEVEL", "0"),
                    Pair("AEMU_VLOG_LEVEL", "4"),
                    Pair("AEMU_VMODULE", "foo=2,metrics_reporter=5"),
                    Pair("AEMU_LOG_DETAILED", "true"),
                    Pair("ANDROID_EMU_WAIT_FOR_DEBUGGER", "1"),
                    Pair("AEMU_CRASHPAD_HANDLER", "/default/bin/crashpad_handler"),
                    Pair("ANDROID_EMULATOR_LIBRARY_DIR", "/default/lib/qemu"),
                }));
}

TEST(PluginInitTest, PassthroughVarsAndIgnoresExistingAemuLoggingEnv) {
    base::TestSystem sys("");
    sys.EnvSet("AEMU_LOG_LEVEL", "2");
    sys.EnvSet("AEMU_VLOG_LEVEL", "3");
    sys.EnvSet("AEMU_VMODULE", "bar=1");
    sys.EnvSet("AEMU_LOG_DETAILED", "true");
    sys.EnvSet("AEMU_NO_LOG_SINK", "1");
    sys.EnvSet("ANDROID_EMU_ENABLE_CRASH_REPORTING", "YES");
    sys.EnvSet("ANDROID_EMU_CRASH_REPORTING_DATABASE", "/tmp/crash-report.db");
    sys.EnvSet("ANDROID_EMU_PERFETTO_TRACE", "1");
    sys.EnvSet("ANDROID_TMP", "/tmp/android-custom");

    FakeEmulator emu;
    emu.emulator_paths().crashpad_handler_binary = "/path/to/crashpad_handler";
    emu.emulator_paths().library_directory = "/path/to/lib/qemu";

    PluginInit dev;
    EXPECT_OK(dev.initialize(emu.config()));
    const auto env = dev.getQemuEnv(emu.config());
    EXPECT_THAT(env, IsSupersetOf({
                         Pair("AEMU_LOG_LEVEL", "1"),
                         Pair("AEMU_VLOG_LEVEL", ""),
                         Pair("AEMU_LOG_DETAILED", "false"),
                         Pair("AEMU_NO_LOG_SINK", "1"),
                         Pair("ANDROID_EMU_ENABLE_CRASH_REPORTING", "YES"),
                         Pair("ANDROID_EMU_CRASH_REPORTING_DATABASE", "/tmp/crash-report.db"),
                         Pair("ANDROID_EMU_PERFETTO_TRACE", "1"),
                         Pair("AEMU_CRASHPAD_HANDLER", "/path/to/crashpad_handler"),
                         Pair("ANDROID_TMP", "/tmp/android-custom"),
                         Pair("ANDROID_EMULATOR_LIBRARY_DIR", "/path/to/lib/qemu"),
                     }));
    EXPECT_THAT(env, Not(Contains(Key("AEMU_VMODULE"))));
}

TEST(PluginInitTest, EmitsMetricsSessionAndSessionCrashAnnotationVarsToQemu) {
    base::TestSystem sys("");
    const android::crashreport::SessionCrashAnnotations annotations{
        .core_version = "10.2.0-aemu",
        .update_channel = "canary",
        .host_arch = "arm64",
        .cpu_brand = "Apple M4 Max",
        .host_env = "virt=1 vm=0 ci=0 container=0 cli=0 admin=0",
        .hypervisor = "HVF",
        .avd_summary =
                "api=37 abi=arm64-v8a arch=arm64 type=phone device=pixel_9 "
                "image=PLAY_STORE_KIND",
        .system_image_build =
                "sdk=37 build_id=CE2A flavor=sdk_gphone64_arm64-user "
                "fingerprint=google/sdk_gphone64_arm64/emu64a:17/CE2A/15505217:user",
        .gpu_mode = "host (renderer=host enabled=true)",
        .vulkan_icd = "moltenvk",
        .active_vulkan_gpu =
                "NVIDIA GeForce RTX 4080 (vendor=0x10de device=0x2704 type=2 "
                "driver=0x217 api=1.3.250 vram_mb=16384)",
        .host_gpus =
                "NVIDIA GeForce RTX 4080 (vendor=0x10de device=0x2704 type=2 "
                "driver=0x217 api=1.3.250 vram_mb=16384)",
    };
    FakeEmulator emu(
            MetricsConfig{
                .session_id = "d4b0f0a0-1234-5678-9abc-def012345678",
            },
            annotations);
    emu.emulator_paths().crashpad_handler_binary = "/path/to/crashpad_handler";
    emu.emulator_paths().library_directory = "/path/to/lib/qemu";

    PluginInit dev;
    EXPECT_OK(dev.initialize(emu.config()));
    const auto env = dev.getQemuEnv(emu.config());
    EXPECT_THAT(
            env,
            IsSupersetOf({
                Pair(std::string(android::crashreport::kMetricsSessionIdEnvVar),
                     std::string("d4b0f0a0-1234-5678-9abc-def012345678")),
                Pair(std::string(android::crashreport::kCrashCoreVersionEnvVar),
                     annotations.core_version),
                Pair(std::string(android::crashreport::kCrashUpdateChannelEnvVar),
                     annotations.update_channel),
                Pair(std::string(android::crashreport::kCrashHostArchEnvVar),
                     annotations.host_arch),
                Pair(std::string(android::crashreport::kCrashCpuBrandEnvVar),
                     annotations.cpu_brand),
                Pair(std::string(android::crashreport::kCrashHostEnvVar), annotations.host_env),
                Pair(std::string(android::crashreport::kCrashHypervisorEnvVar),
                     annotations.hypervisor),
                Pair(std::string(android::crashreport::kCrashAvdSummaryEnvVar),
                     annotations.avd_summary),
                Pair(std::string(android::crashreport::kCrashSystemImageBuildEnvVar),
                     annotations.system_image_build),
                Pair(std::string(android::crashreport::kCrashGpuModeEnvVar), annotations.gpu_mode),
                Pair(std::string(android::crashreport::kCrashVulkanIcdEnvVar),
                     annotations.vulkan_icd),
                Pair(std::string(android::crashreport::kCrashActiveGpuEnvVar),
                     annotations.active_vulkan_gpu),
                Pair(std::string(android::crashreport::kCrashHostGpusEnvVar),
                     annotations.host_gpus),
            }));
}

TEST(PluginInitTest, DerivesCrashDatabaseFromUserPathsTmpDirectoryUnlessOverridden) {
    if (!android::base::System::IsUtf8CodePage()) {
        GTEST_SKIP() << "Requires active UTF-8 code page for non-ASCII paths";
    }
    base::TestSystem sys("");
    sys.EnvSet("TMPDIR", "/host/tmpdir");
    sys.EnvSet("TEMP", "/host/temp");
    sys.EnvSet("TMP", "/host/tmp");
    FakeEmulator emu;
    emu.emulator_paths().crashpad_handler_binary = "/default/bin/crashpad_handler";
    emu.emulator_paths().library_directory = "/default/lib/qemu";
    emu.user_paths().tmp_directory = "/resolved/测试_🚀_é/tmp";

    PluginInit dev;
    EXPECT_OK(dev.initialize(emu.config()));
    const std::string expected_tmp = emu.user_paths().tmp_directory.string();
    const std::string expected_db =
            crashreport::CrashSystem::ResolveDatabaseDirectory(emu.user_paths().tmp_directory)
                    .string();
    EXPECT_THAT(dev.getQemuEnv(emu.config()),
                IsSupersetOf({
                    Pair("ANDROID_EMU_CRASH_REPORTING_DATABASE", expected_db),
                    Pair("TMPDIR", expected_tmp),
                    Pair("TEMP", expected_tmp),
                    Pair("TMP", expected_tmp),
                }));

    sys.EnvSet("ANDROID_EMU_CRASH_REPORTING_DATABASE", "/explicit/crash.db");
    EXPECT_THAT(dev.getQemuEnv(emu.config()),
                Contains(Pair("ANDROID_EMU_CRASH_REPORTING_DATABASE", "/explicit/crash.db")));
}

}  // namespace android::goldfish::test
