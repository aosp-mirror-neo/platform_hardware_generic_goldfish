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

#include "emulator/launcher/launcher_crash_annotations.h"

#include <gtest/gtest.h>

#include <string>

#include "absl/container/flat_hash_map.h"
#include "gmock/gmock.h"

#include "android/base/testing/test_system.h"
#include "android/crashreport/crash_annotations.h"
#include "android/crashreport/crash_reporter.h"
#include "android/goldfish/device_type.h"
#include "android/goldfish/feature_flags.h"
#include "android/goldfish/hardware_config.h"
#include "emulator/launcher/gpu_info.h"
#include "emulator/launcher/gpu_selection.h"
#include "emulator/launcher/host_info.h"
#include "emulator/launcher/testing/gpu_test_helpers.h"
#include "goldfish/storage/storage_capacity.h"
#include "mock_avd.h"
#include "studio_stats.pb.h"
#include "vulkan/vulkan.h"

namespace android::goldfish {
namespace {

using ::android::base::operator""_GiB;
using ::goldfish::gpu::GpuSelection;
using ::goldfish::gpu::VulkanGpuDeviceInfo;
using ::goldfish::gpu::testing::MakeTestVulkanGpu;
using ::testing::HasSubstr;
using ::testing::IsEmpty;
using ::testing::NiceMock;
using ::testing::Not;
using ::testing::Return;
using ::testing::ReturnRef;

TEST(LauncherCrashAnnotationsTest, FormatsDeviceTypesAndUpdateChannels) {
    EXPECT_EQ(FormatDeviceTypeForCrashAnnotation(DeviceType::kPhone), "phone");
    EXPECT_EQ(FormatDeviceTypeForCrashAnnotation(DeviceType::kTv), "tv");
    EXPECT_EQ(FormatDeviceTypeForCrashAnnotation(DeviceType::kWear), "wear");
    EXPECT_EQ(FormatDeviceTypeForCrashAnnotation(DeviceType::kAndroidAuto), "automotive");
    EXPECT_EQ(FormatDeviceTypeForCrashAnnotation(DeviceType::kDesktop), "desktop");
    EXPECT_EQ(FormatDeviceTypeForCrashAnnotation(DeviceType::kXr), "xr");
    EXPECT_EQ(FormatDeviceTypeForCrashAnnotation(DeviceType::kGlasses), "glasses");
    EXPECT_EQ(FormatDeviceTypeForCrashAnnotation(DeviceType::kUnknown), "unknown");
    EXPECT_EQ(FormatDeviceTypeForCrashAnnotation(static_cast<DeviceType>(999)), "unknown");

    using ::goldfish::metrics::studio::UpdateChannel;
    EXPECT_EQ(FormatUpdateChannelForCrashAnnotation(UpdateChannel::kStable), "stable");
    EXPECT_EQ(FormatUpdateChannelForCrashAnnotation(UpdateChannel::kBeta), "beta");
    EXPECT_EQ(FormatUpdateChannelForCrashAnnotation(UpdateChannel::kDev), "dev");
    EXPECT_EQ(FormatUpdateChannelForCrashAnnotation(UpdateChannel::kCanary), "canary");
    EXPECT_EQ(FormatUpdateChannelForCrashAnnotation(UpdateChannel::kUnknown), "unknown");
}

TEST(LauncherCrashAnnotationsTest, PopulatesAndRoundTripsAllSessionFieldsWithoutAvdName) {
    android::base::TestSystem sys("");
    NiceMock<MockAvd> avd;
    HardwareConfig hw;
    hw.hw_cpu_arch = "arm64";
    hw.hw_device_name = "pixel_9";
    hw.hw_gpu_mode = "auto";
    hw.hw_gpu_enabled = true;
    hw.avd_name = "SecretUserAvd";
    EXPECT_CALL(avd, Hw()).WillRepeatedly(ReturnRef(hw));
    EXPECT_CALL(avd, ApiLevel()).WillRepeatedly(Return(37));
    EXPECT_CALL(avd, Abi()).WillRepeatedly(Return("arm64-v8a"));
    EXPECT_CALL(avd, DeviceType()).WillRepeatedly(Return(DeviceType::kPhone));
    EXPECT_CALL(avd, ImageKind())
            .WillRepeatedly(Return(android_studio::EmulatorAvdInfo::PLAY_STORE_KIND));
    EXPECT_CALL(avd, BuildSdk()).WillRepeatedly(Return("37"));
    EXPECT_CALL(avd, BuildId()).WillRepeatedly(Return("CE2A"));
    EXPECT_CALL(avd, BuildFlavor()).WillRepeatedly(Return("sdk_gphone64_arm64-user"));
    EXPECT_CALL(avd, BuildFingerprint())
            .WillRepeatedly(Return("google/sdk_gphone64_arm64/emu64a:17/CE2A/15505217:user"));

    const VulkanGpuDeviceInfo gpu = MakeTestVulkanGpu({
        .name = "NVIDIA GeForce RTX 4090",
        .vendor_id = 0x10deU,
        .device_id = 0x2684U,
        .device_type = VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU,
        .api_version = VK_MAKE_API_VERSION(0, 1, 3, 277),
        .driver_version = 0x8a920000U,
        .vram = 24_GiB,
    });

    GpuSelection gpu_selection{
        .requested_gpu_mode = "auto",
        .emu_renderer = "host",
        .vulkan_icd = "",
        .host_gpus = {gpu},
        .selected_host_gpu = gpu,
        .active_vulkan_gpu = gpu,
    };

    android::crashreport::SessionCrashAnnotations annotations;
    PopulateHostCrashAnnotations(annotations);
    PopulateAvdAndGpuCrashAnnotations(annotations, avd, gpu_selection);

    EXPECT_THAT(annotations.core_version, Not(IsEmpty()));
    EXPECT_EQ(annotations.host_arch, GetHostCpuArch());
    const HostInfo queried = QueryHostInfo();
    EXPECT_THAT(annotations.host_env, HasSubstr(queried.virt_support ? "virt=1" : "virt=0"));
    EXPECT_THAT(annotations.host_env, HasSubstr(queried.running_in_vm ? "vm=1" : "vm=0"));
    EXPECT_THAT(annotations.host_env, HasSubstr("ci="));

    FeatureFlags feature_flags = FeatureFlags::CreateForTesting({});
    android_studio::AndroidStudioEvent event;
    FillEmulatorHostEvent(event, avd, feature_flags, 1234, 5678, true, false, GpuSelection{});
    EXPECT_EQ(annotations.cpu_brand, event.emulator_host().cpu_brandname());

    EXPECT_EQ(annotations.avd_summary,
              "api=37 abi=arm64-v8a arch=arm64 type=phone device=pixel_9 image=PLAY_STORE_KIND");
    EXPECT_THAT(annotations.avd_summary, Not(HasSubstr("SecretUserAvd")));
    EXPECT_EQ(annotations.system_image_build,
              "sdk=37 build_id=CE2A flavor=sdk_gphone64_arm64-user "
              "fingerprint=google/sdk_gphone64_arm64/emu64a:17/CE2A/15505217:user");
    EXPECT_EQ(annotations.gpu_mode, "auto (renderer=host enabled=true)");
    EXPECT_EQ(annotations.vulkan_icd, "host_default");
    EXPECT_EQ(annotations.active_vulkan_gpu,
              "NVIDIA GeForce RTX 4090 (vendor=0x10de device=0x2684 type=2 driver=0x8a920000 "
              "api=1.3.277 vram_mb=24576)");
    EXPECT_EQ(annotations.host_gpus, annotations.active_vulkan_gpu);

    // Verify Launcher -> Env -> Plugin -> Crashpad round-trip preserves identical values.
    absl::flat_hash_map<std::string, std::string> qemu_env;
    annotations.InsertIntoEnv(qemu_env);
    for (const auto& [k, v] : qemu_env) {
        sys.EnvSet(k, v);
    }
    const auto plugin_annotations = android::crashreport::SessionCrashAnnotations::FromEnv();
    EXPECT_EQ(plugin_annotations, annotations);

    auto& reporter = android::crashreport::CrashReporter::Get();
    plugin_annotations.AttachToCrashReporter(reporter);
    EXPECT_EQ(reporter.GetAttachedData(android::crashreport::kAnnotationAvdSummary),
              annotations.avd_summary);
    EXPECT_EQ(reporter.GetAttachedData(android::crashreport::kAnnotationGpuMode),
              annotations.gpu_mode);
    EXPECT_EQ(reporter.GetAttachedData(android::crashreport::kAnnotationActiveVulkanGpu),
              annotations.active_vulkan_gpu);
}

TEST(LauncherCrashAnnotationsTest, GpuModeFallsBackToAvdConfigWhenGpuSelectionIsEmpty) {
    MockAvd avd;
    HardwareConfig hw;
    hw.hw_device_name.clear();
    hw.hw_cpu_arch = "x86_64";
    hw.hw_gpu_mode.clear();
    hw.hw_gpu_enabled = false;
    EXPECT_CALL(avd, Hw()).WillRepeatedly(ReturnRef(hw));
    EXPECT_CALL(avd, ApiLevel()).WillRepeatedly(Return(36));
    EXPECT_CALL(avd, Abi()).WillRepeatedly(Return("x86_64"));
    EXPECT_CALL(avd, DeviceType()).WillRepeatedly(Return(DeviceType::kTv));
    EXPECT_CALL(avd, ImageKind()).WillRepeatedly(Return(android_studio::EmulatorAvdInfo::AOSP_ATD));

    EXPECT_EQ(FormatGpuModeForCrashAnnotation(avd, GpuSelection{}), "auto (enabled=false)");
    EXPECT_EQ(FormatAvdSummaryForCrashAnnotation(avd),
              "api=36 abi=x86_64 arch=x86_64 type=tv device=unknown image=AOSP_ATD");

    // Allowlisted hardware profiles with spaces normalize spaces to '_' so tokens stay
    // space-delimited, while user-defined Custom Hardware Profile names map to "custom".
    hw.hw_device_name = "7.6in Foldable";
    EXPECT_EQ(FormatAvdSummaryForCrashAnnotation(avd),
              "api=36 abi=x86_64 arch=x86_64 type=tv device=7.6in_Foldable image=AOSP_ATD");

    hw.hw_device_name = "Alice's Custom Hardware Profile";
    const std::string custom_summary = FormatAvdSummaryForCrashAnnotation(avd);
    EXPECT_EQ(custom_summary, "api=36 abi=x86_64 arch=x86_64 type=tv device=custom image=AOSP_ATD");
    EXPECT_THAT(custom_summary, Not(HasSubstr("Alice")));
}

TEST(LauncherCrashAnnotationsTest, RedactsUnrecognizedGpuModeValues) {
    MockAvd avd;
    HardwareConfig hw;
    hw.hw_gpu_mode = "/Users/alice/secret_gpu";
    hw.hw_gpu_enabled = true;
    EXPECT_CALL(avd, Hw()).WillRepeatedly(ReturnRef(hw));

    for (const std::string& known : {"auto", "host", "software", "lavapipe", "angle_indirect",
                                     "swiftshader_indirect", "guest", "off"}) {
        EXPECT_EQ(FormatGpuModeForCrashAnnotation(avd, GpuSelection{.requested_gpu_mode = known,
                                                                    .emu_renderer = "lavapipe"}),
                  known + " (renderer=lavapipe enabled=true)");
    }

    const GpuSelection custom_selection{
        .requested_gpu_mode = "alice_custom_mode",
        .emu_renderer = "lavapipe",
    };
    const std::string formatted = FormatGpuModeForCrashAnnotation(avd, custom_selection);
    EXPECT_EQ(formatted, "custom (renderer=lavapipe enabled=true)");
    EXPECT_THAT(formatted, Not(HasSubstr("alice")));

    const std::string fallback_formatted = FormatGpuModeForCrashAnnotation(avd, GpuSelection{});
    EXPECT_EQ(fallback_formatted, "custom (enabled=true)");
    EXPECT_THAT(fallback_formatted, Not(HasSubstr("alice")));

    hw.hw_gpu_mode = "测试_gpu";
    EXPECT_EQ(FormatGpuModeForCrashAnnotation(avd, GpuSelection{}), "custom (enabled=true)");
}

}  // namespace
}  // namespace android::goldfish
