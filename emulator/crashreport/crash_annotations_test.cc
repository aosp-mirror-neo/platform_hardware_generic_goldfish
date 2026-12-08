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

#include "android/crashreport/crash_annotations.h"

#include <gtest/gtest.h>

#include <string>

#include "absl/container/flat_hash_map.h"
#include "gmock/gmock.h"

#include "android/base/testing/test_system.h"
#include "android/crashreport/crash_reporter.h"

namespace android::crashreport {
namespace {

using ::testing::IsEmpty;

TEST(CrashAnnotationsTest, RoundTripsSessionAnnotationsThroughEnvAndCrashReporter) {
    android::base::TestSystem sys("");
    const SessionCrashAnnotations source{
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
                "Apple M4 Max (vendor=0x106b device=0x0000 type=1 driver=0x271b "
                "api=1.2.296 vram_mb=36864)",
        .host_gpus =
                "Apple M4 Max (vendor=0x106b device=0x0000 type=1 driver=0x271b "
                "api=1.2.296 vram_mb=36864)",
    };

    absl::flat_hash_map<std::string, std::string> env;
    source.InsertIntoEnv(env);
    for (const auto& [key, val] : env) {
        sys.EnvSet(key, val);
    }

    const SessionCrashAnnotations decoded = SessionCrashAnnotations::FromEnv();
    EXPECT_EQ(decoded, source);

    auto& reporter = CrashReporter::Get();
    decoded.AttachToCrashReporter(reporter);
    EXPECT_EQ(reporter.GetAttachedData(kAnnotationCoreVersion), source.core_version);
    EXPECT_EQ(reporter.GetAttachedData(kAnnotationUpdateChannel), source.update_channel);
    EXPECT_EQ(reporter.GetAttachedData(kAnnotationHostArch), source.host_arch);
    EXPECT_EQ(reporter.GetAttachedData(kAnnotationCpuBrand), source.cpu_brand);
    EXPECT_EQ(reporter.GetAttachedData(kAnnotationHostEnv), source.host_env);
    EXPECT_EQ(reporter.GetAttachedData(kAnnotationHypervisor), source.hypervisor);
    EXPECT_EQ(reporter.GetAttachedData(kAnnotationAvdSummary), source.avd_summary);
    EXPECT_EQ(reporter.GetAttachedData(kAnnotationSystemImageBuild), source.system_image_build);
    EXPECT_EQ(reporter.GetAttachedData(kAnnotationGpuMode), source.gpu_mode);
    EXPECT_EQ(reporter.GetAttachedData(kAnnotationVulkanIcd), source.vulkan_icd);
    EXPECT_EQ(reporter.GetAttachedData(kAnnotationActiveVulkanGpu), source.active_vulkan_gpu);
    EXPECT_EQ(reporter.GetAttachedData(kAnnotationHostGpus), source.host_gpus);
}

TEST(CrashAnnotationsTest, OmitsEmptyFieldsAndFallsBackToAndroidEmuVkIcd) {
    android::base::TestSystem sys("");
    const SessionCrashAnnotations empty;
    absl::flat_hash_map<std::string, std::string> env;
    empty.InsertIntoEnv(env);
    EXPECT_THAT(env, IsEmpty());
    EXPECT_EQ(SessionCrashAnnotations::FromEnv(), empty);

    sys.EnvSet("ANDROID_EMU_VK_ICD", "lavapipe");
    EXPECT_EQ(SessionCrashAnnotations::FromEnv().vulkan_icd, "lavapipe");

    sys.EnvSet(std::string(kCrashVulkanIcdEnvVar), "host_default");
    EXPECT_EQ(SessionCrashAnnotations::FromEnv().vulkan_icd, "host_default");
}

TEST(CrashAnnotationsTest, FormatsSharedVulkanAndSnapshotAnnotations) {
    EXPECT_EQ(FormatVulkanIcdForCrashAnnotation(""), "host_default");
    EXPECT_EQ(FormatVulkanIcdForCrashAnnotation("lavapipe"), "lavapipe");

    EXPECT_EQ(FormatSnapshotsForCrashAnnotation({
                  .enabled = true,
                  .snapshot_version = 42,
                  .quickboot = false,
              }),
              "enabled=1 quickboot=0 snapshot_version=42");
    EXPECT_EQ(FormatSnapshotsForCrashAnnotation({
                  .enabled = true,
                  .snapshot_version = 42,
                  .last_op = "load",
                  .last_op_ok = false,
                  .config_mismatch = true,
              }),
              "enabled=1 snapshot_version=42 last_op=load ok=0 mismatch=1");
    EXPECT_EQ(FormatSnapshotsForCrashAnnotation({
                  .enabled = true,
                  .snapshot_version = 42,
                  .last_op = "save",
                  .last_op_ok = true,
              }),
              "enabled=1 snapshot_version=42 last_op=save ok=1");
}

TEST(CrashAnnotationsTest, RedactsUnrecognizedVulkanIcdValues) {
    EXPECT_EQ(FormatVulkanIcdForCrashAnnotation("host_default"), "host_default");
    EXPECT_EQ(FormatVulkanIcdForCrashAnnotation("lavapipe"), "lavapipe");
    EXPECT_EQ(FormatVulkanIcdForCrashAnnotation("kosmickrisp"), "kosmickrisp");
    EXPECT_EQ(FormatVulkanIcdForCrashAnnotation("moltenvk"), "moltenvk");
    EXPECT_EQ(FormatVulkanIcdForCrashAnnotation("swiftshader"), "swiftshader");
    EXPECT_EQ(FormatVulkanIcdForCrashAnnotation("/home/alice/custom_icd.json"), "custom");
    EXPECT_EQ(FormatVulkanIcdForCrashAnnotation("C:\\Users\\alice\\icd.json"), "custom");
    EXPECT_EQ(FormatVulkanIcdForCrashAnnotation("Users/alice/icd.json"), "custom");
    EXPECT_EQ(FormatVulkanIcdForCrashAnnotation("alice_icd.json"), "custom");
    EXPECT_EQ(FormatVulkanIcdForCrashAnnotation("/tmp/测试_icd.json"), "custom");

    android::base::TestSystem sys("");
    sys.EnvSet("ANDROID_EMU_VK_ICD", "/Users/alice/custom_icd.json");
    EXPECT_EQ(SessionCrashAnnotations::FromEnv().vulkan_icd, "custom");

    sys.EnvSet(std::string(kCrashVulkanIcdEnvVar), "alice_override_icd.json");
    EXPECT_EQ(SessionCrashAnnotations::FromEnv().vulkan_icd, "custom");
}

}  // namespace
}  // namespace android::crashreport
