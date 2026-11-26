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

#include "emulator/launcher/gpu_selection.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/base/log_severity.h"
#include "absl/log/scoped_mock_log.h"

#include "android/base/system.h"
#include "android/base/testing/test_system.h"
#include "android/base/testing/test_temp_dir.h"
#include "android/cmdline_definitions.h"
#include "android/cpu/cpu_accelerator.h"
#include "android/goldfish/constants.h"
#include "android/goldfish/device_type.h"
#include "android/goldfish/feature_flags.h"
#include "android/goldfish/hardware_config.h"
#include "android/goldfish/mock_avd.h"
#include "android/status/status_matcher_macros.h"
#include "emulator/launcher/gpu_info.h"
#include "goldfish/metrics/studio_stats_wrapper.h"
#include "vulkan/vulkan.h"

namespace goldfish::gpu::test {

using ::absl::ScopedMockLog;
using ::android::goldfish::DeviceType;
using ::android::goldfish::FeatureFlags;
using ::android::goldfish::HardwareConfig;
using ::android::goldfish::kVirtioReadyApiLevel;
using ::android::goldfish::MockAvd;
using ::android::goldfish::SystemImagePaths;
using ::testing::_;
using ::testing::AllOf;
using ::testing::ElementsAre;
using ::testing::HasSubstr;
using ::testing::IsEmpty;
using ::testing::NiceMock;
using ::testing::Optional;
using ::testing::Return;
using ::testing::ReturnRef;

namespace {

VulkanGpuDeviceInfo MakeGpuDevice(std::string_view name, uint32_t vendor_id, uint32_t device_id,
                                  VkPhysicalDeviceType device_type, uint32_t api_version,
                                  uint32_t driver_version, uint64_t memory_bytes,
                                  bool has_graphics_queue = true) {
    VulkanGpuDeviceInfo dev{};
    dev.properties.apiVersion = api_version;
    dev.properties.driverVersion = driver_version;
    dev.properties.vendorID = vendor_id;
    dev.properties.deviceID = device_id;
    dev.properties.deviceType = device_type;
    const size_t copy_len = std::min(name.size(), sizeof(dev.properties.deviceName) - 1);
    std::memcpy(dev.properties.deviceName, name.data(), copy_len);
    dev.properties.deviceName[copy_len] = '\0';
    dev.device_local_memory_bytes = memory_bytes;
    dev.has_graphics_queue_family = has_graphics_queue;
    return dev;
}

VulkanGpuDeviceInfo MakeCapableNvidiaDevice(uint32_t driver_major = 553U,
                                            uint32_t driver_minor = 35U) {
    const uint32_t packed_nvidia_driver =
            ((driver_major & 0x3ffU) << 22) | ((driver_minor & 0xffU) << 14);
    VulkanGpuDeviceInfo dev = MakeGpuDevice(
            "NVIDIA GeForce RTX 4080", 0x10deU, 0x2704U, VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU,
            VK_MAKE_API_VERSION(0, 1, 3, 250), packed_nvidia_driver, 17179869184ULL, true);
    dev.has_external_memory = true;
    dev.has_swapchain = true;
    dev.has_sampler_ycbcr_conversion = true;
    return dev;
}

}  // namespace

class GpuSelectionTest : public ::testing::Test {
  protected:
    void SetUp() override {
        ON_CALL(avd_, ApiLevel()).WillByDefault(Return(kVirtioReadyApiLevel));
        ON_CALL(avd_, Name()).WillByDefault(Return("Pixel_9_API_36"));
        ON_CALL(avd_, GetDeviceType()).WillByDefault(Return(DeviceType::kPhone));
        EXPECT_CALL(avd_, Hw()).WillRepeatedly(ReturnRef(hw_));
        EXPECT_CALL(avd_, GetSystemImagePaths()).WillRepeatedly(ReturnRef(system_image_paths_));
    }

    ::android::base::TestSystem sys_{""};
    NiceMock<MockAvd> avd_;
    SystemImagePaths system_image_paths_;
    HardwareConfig hw_;
    FeatureFlags feature_flags_{FeatureFlags::CreateForTesting({
        android_studio::EmulatorFeatureFlagState::GUEST_ANGLE,
    })};
};

#if defined(__APPLE__)
TEST_F(GpuSelectionTest, MacOsMoltenVkSelection) {
    sys_.EnvSet("ANDROID_EMU_VK_SELECT_ICD", "moltenvk");
    char gpu_mode[] = "host";
    AndroidOptions opts{.gpu = gpu_mode};

    const GpuSelection selection = SelectGpu(avd_, opts, feature_flags_, {}, std::nullopt);
    EXPECT_EQ(selection.chosen_gpu_mode, "host");
    EXPECT_EQ(selection.emu_renderer, "host");
    EXPECT_EQ(selection.vulkan_icd, "moltenvk");
}
#endif

TEST_F(GpuSelectionTest, SelectVulkanGpuDeviceHandlesEmptyAndSingleDevices) {
    EXPECT_FALSE(SelectVulkanGpuDevice({}).has_value());

    const VulkanGpuDeviceInfo compute_only = MakeGpuDevice(
            "Compute Only Accelerator", 0x10de, 0x1234, VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU,
            VK_MAKE_API_VERSION(0, 1, 3, 0), 535, 8589934592ULL, /*has_graphics_queue=*/false);
    EXPECT_FALSE(SelectVulkanGpuDevice(std::vector<VulkanGpuDeviceInfo>{compute_only}).has_value());

    const VulkanGpuDeviceInfo llvmpipe = MakeGpuDevice(
            "llvmpipe (LLVM 21.1.8, 256 bits)", 0x10005, 0x0, VK_PHYSICAL_DEVICE_TYPE_CPU,
            VK_MAKE_API_VERSION(0, 1, 4, 305), 1, 0ULL, /*has_graphics_queue=*/true);
    sys_.EnvSet("ANDROID_EMU_VK_SELECT_GPU", "nonexistent");
    const std::optional<VulkanGpuDeviceInfo> selected =
            SelectVulkanGpuDevice(std::vector<VulkanGpuDeviceInfo>{llvmpipe});
    ASSERT_TRUE(selected.has_value());
    EXPECT_EQ(selected->DeviceName(), "llvmpipe (LLVM 21.1.8, 256 bits)");
}

TEST_F(GpuSelectionTest, SelectsBestGpuInHostMode) {
    std::vector<VulkanGpuDeviceInfo> host_gpus = {
        MakeGpuDevice("Intel(R) UHD Graphics", 0x8086, 0x3e92,
                      VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU, VK_MAKE_API_VERSION(0, 1, 2, 0), 100,
                      4294967296ULL),
        MakeGpuDevice("NVIDIA GeForce RTX 4080", 0x10de, 0x2704,
                      VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU, VK_MAKE_API_VERSION(0, 1, 3, 250), 535,
                      17179869184ULL),
    };

    char gpu_mode[] = "host";
    AndroidOptions opts{.gpu = gpu_mode};
    const std::optional<VulkanGpuDeviceInfo> probed_gpu = SelectVulkanGpuDevice(host_gpus);
    const GpuSelection selection =
            SelectGpu(avd_, opts, feature_flags_, std::move(host_gpus), probed_gpu);

    EXPECT_EQ(selection.chosen_gpu_mode, "host");
    EXPECT_EQ(selection.emu_renderer, "host");
#if defined(__APPLE__)
    EXPECT_EQ(selection.vulkan_icd, "kosmickrisp");
#else
    EXPECT_EQ(selection.vulkan_icd, "");
#endif

    ASSERT_EQ(selection.host_gpus.size(), 2U);
    EXPECT_EQ(selection.host_gpus[0].DeviceName(), "Intel(R) UHD Graphics");
    EXPECT_EQ(selection.host_gpus[0].device_local_memory_bytes, 4294967296ULL);
    EXPECT_EQ(selection.host_gpus[1].DeviceName(), "NVIDIA GeForce RTX 4080");
    EXPECT_EQ(selection.host_gpus[1].device_local_memory_bytes, 17179869184ULL);

    ASSERT_TRUE(selection.selected_gpu.has_value());
    EXPECT_EQ(selection.selected_gpu->DeviceName(), "NVIDIA GeForce RTX 4080");
    EXPECT_EQ(selection.selected_gpu->device_local_memory_bytes, 17179869184ULL);
}

TEST_F(GpuSelectionTest, SelectGpuRespectsEnvVarOverrideByIndexAndName) {
    const std::vector<VulkanGpuDeviceInfo> host_gpus = {
        MakeGpuDevice("Intel(R) UHD Graphics", 0x8086, 0x3e92,
                      VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU, VK_MAKE_API_VERSION(0, 1, 2, 0), 100,
                      4294967296ULL),
        MakeGpuDevice("NVIDIA GeForce RTX 4080", 0x10de, 0x2704,
                      VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU, VK_MAKE_API_VERSION(0, 1, 3, 250), 535,
                      17179869184ULL),
    };

    char gpu_mode[] = "host";
    AndroidOptions opts{.gpu = gpu_mode};

    sys_.EnvSet("ANDROID_EMU_VK_SELECT_GPU", "0");
    {
        const GpuSelection selection =
                SelectGpu(avd_, opts, feature_flags_, host_gpus, SelectVulkanGpuDevice(host_gpus));
        ASSERT_TRUE(selection.selected_gpu.has_value());
        EXPECT_EQ(selection.selected_gpu->DeviceName(), "Intel(R) UHD Graphics");
    }

    sys_.EnvSet("ANDROID_EMU_VK_SELECT_GPU", "uhd graphics");
    {
        const GpuSelection selection =
                SelectGpu(avd_, opts, feature_flags_, host_gpus, SelectVulkanGpuDevice(host_gpus));
        ASSERT_TRUE(selection.selected_gpu.has_value());
        EXPECT_EQ(selection.selected_gpu->DeviceName(), "Intel(R) UHD Graphics");
    }
}

TEST_F(GpuSelectionTest, SelectsLavapipeWithoutSoftwareProbingInDefaultSoftwareMode) {
    std::vector<VulkanGpuDeviceInfo> host_gpus = {
        MakeGpuDevice("NVIDIA GeForce RTX 4080", 0x10de, 0x2704,
                      VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU, VK_MAKE_API_VERSION(0, 1, 3, 250), 535,
                      17179869184ULL),
    };

    AndroidOptions opts{};
    const std::optional<VulkanGpuDeviceInfo> probed_gpu = SelectVulkanGpuDevice(host_gpus);
    const GpuSelection selection =
            SelectGpu(avd_, opts, feature_flags_, std::move(host_gpus), probed_gpu);

    EXPECT_EQ(selection.chosen_gpu_mode, "auto");
    EXPECT_EQ(selection.emu_renderer, "lavapipe");
    EXPECT_EQ(selection.vulkan_icd, "lavapipe");

    ASSERT_EQ(selection.host_gpus.size(), 1U);
    EXPECT_EQ(selection.host_gpus[0].DeviceName(), "NVIDIA GeForce RTX 4080");
    ASSERT_TRUE(selection.probed_host_gpu.has_value());
    EXPECT_EQ(selection.probed_host_gpu->DeviceName(), "NVIDIA GeForce RTX 4080");
    EXPECT_FALSE(selection.selected_gpu.has_value());
}

TEST_F(GpuSelectionTest, ParseGpuModeRecognizesAllSupportedModesAndAliases) {
    EXPECT_THAT(ParseGpuMode(""), Optional(RequestedGpuMode::kAuto));
    EXPECT_THAT(ParseGpuMode("auto"), Optional(RequestedGpuMode::kAuto));
    EXPECT_THAT(ParseGpuMode("host"), Optional(RequestedGpuMode::kHost));

    for (std::string_view mode : {"software", "lavapipe", "swiftshader", "swiftshader_indirect",
                                  "swangle", "swangle_indirect", "guest", "off"}) {
        SCOPED_TRACE(mode);
        EXPECT_THAT(ParseGpuMode(mode), Optional(RequestedGpuMode::kSoftware));
    }

    EXPECT_EQ(ParseGpuMode("unknown_mode"), std::nullopt);
    EXPECT_EQ(ParseGpuMode("angle"), std::nullopt);
}

TEST_F(GpuSelectionTest, ResolveRequestedGpuModePrecedence) {
    using S = android_studio::EmulatorFeatureFlagState;

    // 1. Default with nothing set -> kAuto.
    EXPECT_EQ(ResolveRequestedGpuMode("", "", FeatureFlags{}), RequestedGpuMode::kAuto);

    // 2. AVD hw.gpu.mode applies when no CLI -gpu or ForceGpu* flag is set.
    EXPECT_EQ(ResolveRequestedGpuMode("", "host", FeatureFlags{}), RequestedGpuMode::kHost);
    EXPECT_EQ(ResolveRequestedGpuMode("", "software", FeatureFlags{}), RequestedGpuMode::kSoftware);
    EXPECT_EQ(ResolveRequestedGpuMode("", "auto", FeatureFlags{}), RequestedGpuMode::kAuto);
    {
        ScopedMockLog log(absl::MockLogDefault::kIgnoreUnexpected);
        EXPECT_CALL(log, Log(absl::LogSeverity::kWarning, _,
                             AllOf(HasSubstr("Unknown AVD hw.gpu.mode 'bogus'"),
                                   HasSubstr("falling back to auto"),
                                   HasSubstr("Supported modes: auto, host, software."))));
        log.StartCapturingLogs();
        EXPECT_EQ(ResolveRequestedGpuMode("", "bogus", FeatureFlags{}), RequestedGpuMode::kAuto);
        log.StopCapturingLogs();
    }

    // 3. Active ForceGpuSoftware beats hw.gpu.mode=host (and ties conservatively with
    //    ForceGpuHost when ResolveRequestedGpuMode is called directly without reconciliation);
    //    ForceGpuHost beats hw.gpu.mode=software/auto.
    {
        const FeatureFlags server_sw = FeatureFlags::CreateForTesting({S::FORCE_GPU_SOFTWARE});
        EXPECT_EQ(ResolveRequestedGpuMode("", "host", server_sw), RequestedGpuMode::kSoftware);

        const FeatureFlags server_both =
                FeatureFlags::CreateForTesting({S::FORCE_GPU_HOST, S::FORCE_GPU_SOFTWARE});
        EXPECT_EQ(ResolveRequestedGpuMode("", "host", server_both), RequestedGpuMode::kSoftware);

        const FeatureFlags server_host = FeatureFlags::CreateForTesting({S::FORCE_GPU_HOST});
        EXPECT_EQ(ResolveRequestedGpuMode("", "software", server_host), RequestedGpuMode::kHost);
    }

    // 4. Disabling server ForceGpuSoftware lets hw.gpu.mode or -gpu auto apply.
    {
        FeatureFlags user_disable_server_sw =
                FeatureFlags::CreateForTesting({S::FORCE_GPU_SOFTWARE});
        user_disable_server_sw.SetEnabledOverride(S::FORCE_GPU_SOFTWARE, false);
        EXPECT_EQ(ResolveRequestedGpuMode("", "auto", user_disable_server_sw),
                  RequestedGpuMode::kAuto);
        EXPECT_EQ(ResolveRequestedGpuMode("auto", "host", user_disable_server_sw),
                  RequestedGpuMode::kAuto);
    }

    // 5. Explicit non-auto CLI -gpu takes highest precedence; explicit -gpu auto (and unknown
    //    -gpu modes falling back to auto) override AVD hw.gpu.mode while respecting ForceGpu*.
    {
        EXPECT_EQ(ResolveRequestedGpuMode("auto", "host", FeatureFlags{}), RequestedGpuMode::kAuto);
        EXPECT_EQ(ResolveRequestedGpuMode("auto", "software", FeatureFlags{}),
                  RequestedGpuMode::kAuto);
        EXPECT_EQ(ResolveRequestedGpuMode("unknown_mode", "host", FeatureFlags{}),
                  RequestedGpuMode::kAuto);

        const FeatureFlags server_sw = FeatureFlags::CreateForTesting({S::FORCE_GPU_SOFTWARE});
        EXPECT_EQ(ResolveRequestedGpuMode("host", "software", server_sw), RequestedGpuMode::kHost);
        EXPECT_EQ(ResolveRequestedGpuMode("auto", "host", server_sw), RequestedGpuMode::kSoftware);

        const FeatureFlags server_host = FeatureFlags::CreateForTesting({S::FORCE_GPU_HOST});
        EXPECT_EQ(ResolveRequestedGpuMode("auto", "software", server_host),
                  RequestedGpuMode::kHost);

        FeatureFlags forced_sw = FeatureFlags::CreateForTesting({S::FORCE_GPU_SOFTWARE});
        forced_sw.SetEnabledOverride(S::FORCE_GPU_SOFTWARE, true);
        EXPECT_EQ(ResolveRequestedGpuMode("host", "software", forced_sw), RequestedGpuMode::kHost);
        EXPECT_EQ(ResolveRequestedGpuMode("auto", "host", forced_sw), RequestedGpuMode::kSoftware);

        FeatureFlags forced_host = FeatureFlags::CreateForTesting({S::FORCE_GPU_HOST});
        forced_host.SetEnabledOverride(S::FORCE_GPU_HOST, true);
        EXPECT_EQ(ResolveRequestedGpuMode("auto", "software", forced_host),
                  RequestedGpuMode::kHost);
        EXPECT_EQ(ResolveRequestedGpuMode("lavapipe", "host", forced_host),
                  RequestedGpuMode::kSoftware);
        EXPECT_EQ(ResolveRequestedGpuMode("unknown_mode", "host", forced_host),
                  RequestedGpuMode::kHost);
    }
}

TEST_F(GpuSelectionTest, ApplyCliGpuModeOverridesSetsFlagsAndPreservesBaseline) {
    using S = android_studio::EmulatorFeatureFlagState;

    // Empty -gpu is a no-op when at most one ForceGpu* flag is enabled.
    {
        FeatureFlags flags = FeatureFlags::CreateForTesting({S::FORCE_GPU_SOFTWARE});
        ApplyCliGpuModeOverrides("", flags);
        EXPECT_TRUE(flags.IsEnabled(S::FORCE_GPU_SOFTWARE));
        EXPECT_FALSE(flags.IsOverridden(S::FORCE_GPU_SOFTWARE));
    }

    // Reconciles simultaneous ForceGpuHost + ForceGpuSoftware so at most one stays active:
    // explicit user override beats server pattern, user host beats user software, and server
    // ForceGpuSoftware (denylist) beats server ForceGpuHost without adding disabled overrides.
    {
        FeatureFlags user_host_vs_server_sw =
                FeatureFlags::CreateForTesting({S::FORCE_GPU_SOFTWARE});
        user_host_vs_server_sw.SetEnabledOverride(S::FORCE_GPU_HOST, true);
        ApplyCliGpuModeOverrides("", user_host_vs_server_sw);
        EXPECT_TRUE(user_host_vs_server_sw.IsEnabled(S::FORCE_GPU_HOST));
        EXPECT_FALSE(user_host_vs_server_sw.IsEnabled(S::FORCE_GPU_SOFTWARE));
        EXPECT_EQ(ResolveRequestedGpuMode("", "auto", user_host_vs_server_sw),
                  RequestedGpuMode::kHost);

        FeatureFlags user_sw_vs_server_host = FeatureFlags::CreateForTesting({S::FORCE_GPU_HOST});
        user_sw_vs_server_host.SetEnabledOverride(S::FORCE_GPU_SOFTWARE, true);
        ApplyCliGpuModeOverrides("", user_sw_vs_server_host);
        EXPECT_FALSE(user_sw_vs_server_host.IsEnabled(S::FORCE_GPU_HOST));
        EXPECT_TRUE(user_sw_vs_server_host.IsEnabled(S::FORCE_GPU_SOFTWARE));
        EXPECT_EQ(ResolveRequestedGpuMode("", "host", user_sw_vs_server_host),
                  RequestedGpuMode::kSoftware);

        FeatureFlags user_both;
        user_both.SetEnabledOverride(S::FORCE_GPU_HOST, true);
        user_both.SetEnabledOverride(S::FORCE_GPU_SOFTWARE, true);
        ApplyCliGpuModeOverrides("auto", user_both);
        EXPECT_TRUE(user_both.IsEnabled(S::FORCE_GPU_HOST));
        EXPECT_FALSE(user_both.IsEnabled(S::FORCE_GPU_SOFTWARE));
        EXPECT_EQ(ResolveRequestedGpuMode("auto", "software", user_both), RequestedGpuMode::kHost);

        FeatureFlags server_both =
                FeatureFlags::CreateForTesting({S::FORCE_GPU_HOST, S::FORCE_GPU_SOFTWARE});
        ApplyCliGpuModeOverrides("", server_both);
        EXPECT_FALSE(server_both.IsEnabled(S::FORCE_GPU_HOST));
        EXPECT_TRUE(server_both.IsEnabled(S::FORCE_GPU_SOFTWARE));
        EXPECT_THAT(server_both.GetDisabledOverride(), IsEmpty());
        EXPECT_EQ(ResolveRequestedGpuMode("", "host", server_both), RequestedGpuMode::kSoftware);
    }

    // -gpu host enables ForceGpuHost; leaves ForceGpuSoftware untouched when not enabled.
    {
        FeatureFlags flags;
        ApplyCliGpuModeOverrides("host", flags);
        EXPECT_TRUE(flags.IsEnabled(S::FORCE_GPU_HOST));
        EXPECT_TRUE(flags.IsOverridden(S::FORCE_GPU_HOST));
        EXPECT_FALSE(flags.IsEnabled(S::FORCE_GPU_SOFTWARE));
        EXPECT_FALSE(flags.IsOverridden(S::FORCE_GPU_SOFTWARE));
        EXPECT_THAT(flags.GetEnabledOverride(), ElementsAre(S::FORCE_GPU_HOST));
        EXPECT_THAT(flags.GetDisabledOverride(), IsEmpty());
    }

    // -gpu host overriding server ForceGpuSoftware preserves baseline_val and disables the
    // conflict.
    {
        FeatureFlags flags = FeatureFlags::CreateForTesting({S::FORCE_GPU_SOFTWARE});
        ApplyCliGpuModeOverrides("host", flags);
        EXPECT_TRUE(flags.IsEnabled(S::FORCE_GPU_HOST));
        EXPECT_FALSE(flags.IsEnabled(S::FORCE_GPU_SOFTWARE));
        EXPECT_THAT(flags.GetEnabledNonOverride(), ElementsAre(S::FORCE_GPU_SOFTWARE));
        EXPECT_THAT(flags.GetEnabledOverride(), ElementsAre(S::FORCE_GPU_HOST));
        EXPECT_THAT(flags.GetDisabledOverride(), ElementsAre(S::FORCE_GPU_SOFTWARE));
        EXPECT_THAT(flags.GetEnabled(), ElementsAre(S::FORCE_GPU_HOST));
    }

    // All accepted software modes set ForceGpuSoftware without emitting an unknown-mode warning.
    for (std::string_view mode : {"software", "lavapipe", "swiftshader", "swiftshader_indirect",
                                  "swangle", "swangle_indirect", "guest", "off"}) {
        SCOPED_TRACE(mode);
        ScopedMockLog log(absl::MockLogDefault::kIgnoreUnexpected);
        EXPECT_CALL(log, Log(absl::LogSeverity::kWarning, _, HasSubstr("Unknown -gpu mode")))
                .Times(0);
        log.StartCapturingLogs();
        FeatureFlags flags = FeatureFlags::CreateForTesting({S::FORCE_GPU_HOST});
        ApplyCliGpuModeOverrides(mode, flags);
        log.StopCapturingLogs();

        EXPECT_TRUE(flags.IsEnabled(S::FORCE_GPU_SOFTWARE));
        EXPECT_TRUE(flags.IsOverridden(S::FORCE_GPU_SOFTWARE));
        EXPECT_FALSE(flags.IsEnabled(S::FORCE_GPU_HOST));
        EXPECT_TRUE(flags.IsOverridden(S::FORCE_GPU_HOST));
    }

    // -gpu auto preserves both server patterns and explicit ForceGpu* overrides (including when
    // both a user override and server denylist enable ForceGpuSoftware).
    {
        FeatureFlags clean_flags;
        ApplyCliGpuModeOverrides("auto", clean_flags);
        EXPECT_THAT(clean_flags.GetEnabledOverride(), IsEmpty());
        EXPECT_THAT(clean_flags.GetDisabledOverride(), IsEmpty());

        FeatureFlags server_denylist = FeatureFlags::CreateForTesting({S::FORCE_GPU_SOFTWARE});
        ApplyCliGpuModeOverrides("auto", server_denylist);
        EXPECT_TRUE(server_denylist.IsEnabled(S::FORCE_GPU_SOFTWARE));
        EXPECT_FALSE(server_denylist.IsOverridden(S::FORCE_GPU_SOFTWARE));
        EXPECT_THAT(server_denylist.GetDisabledOverride(), IsEmpty());

        FeatureFlags server_and_user_sw = FeatureFlags::CreateForTesting({S::FORCE_GPU_SOFTWARE});
        server_and_user_sw.SetEnabledOverride(S::FORCE_GPU_SOFTWARE, true);
        ApplyCliGpuModeOverrides("auto", server_and_user_sw);
        EXPECT_TRUE(server_and_user_sw.IsEnabled(S::FORCE_GPU_SOFTWARE));
        EXPECT_TRUE(server_and_user_sw.IsOverridden(S::FORCE_GPU_SOFTWARE));
        EXPECT_THAT(server_and_user_sw.GetEnabledNonOverride(), ElementsAre(S::FORCE_GPU_SOFTWARE));
        EXPECT_THAT(server_and_user_sw.GetEnabledOverride(), ElementsAre(S::FORCE_GPU_SOFTWARE));
        EXPECT_THAT(server_and_user_sw.GetDisabledOverride(), IsEmpty());

        FeatureFlags forced_host = FeatureFlags::CreateForTesting({S::FORCE_GPU_HOST});
        forced_host.SetEnabledOverride(S::FORCE_GPU_HOST, true);
        ApplyCliGpuModeOverrides("auto", forced_host);
        EXPECT_TRUE(forced_host.IsEnabled(S::FORCE_GPU_HOST));
        EXPECT_TRUE(forced_host.IsOverridden(S::FORCE_GPU_HOST));
        EXPECT_THAT(forced_host.GetDisabledOverride(), IsEmpty());
    }

    // Unknown -gpu mode logs a warning and falls back to auto (without forcing software).
    {
        ScopedMockLog log(absl::MockLogDefault::kIgnoreUnexpected);
        EXPECT_CALL(log, Log(absl::LogSeverity::kWarning, _,
                             AllOf(HasSubstr("Unknown -gpu mode 'unknown_mode'"),
                                   HasSubstr("falling back to auto"),
                                   HasSubstr("Supported modes: auto, host, software."))));
        log.StartCapturingLogs();
        FeatureFlags flags;
        ApplyCliGpuModeOverrides("unknown_mode", flags);
        log.StopCapturingLogs();

        EXPECT_FALSE(flags.IsEnabled(S::FORCE_GPU_SOFTWARE));
        EXPECT_FALSE(flags.IsOverridden(S::FORCE_GPU_SOFTWARE));
        EXPECT_FALSE(flags.IsEnabled(S::FORCE_GPU_HOST));
    }
}

TEST_F(GpuSelectionTest, ApplyMinigbmVulkanSnapshotsDefault) {
    using S = android_studio::EmulatorFeatureFlagState;

    // Without Minigbm, VulkanSnapshots stays off (or stays on if already enabled).
    {
        FeatureFlags flags;
        ApplyMinigbmVulkanSnapshotsDefault(flags);
        EXPECT_FALSE(flags.IsEnabled(S::VULKAN_SNAPSHOTS));

        FeatureFlags pre_enabled = FeatureFlags::CreateForTesting({S::VULKAN_SNAPSHOTS});
        ApplyMinigbmVulkanSnapshotsDefault(pre_enabled);
        EXPECT_TRUE(pre_enabled.IsEnabled(S::VULKAN_SNAPSHOTS));
    }

    // With Minigbm enabled, VulkanSnapshots defaults on without marking overridden.
    {
        FeatureFlags flags = FeatureFlags::CreateForTesting({S::MINIGBM});
        ApplyMinigbmVulkanSnapshotsDefault(flags);
        EXPECT_TRUE(flags.IsEnabled(S::VULKAN_SNAPSHOTS));
        EXPECT_FALSE(flags.IsOverridden(S::VULKAN_SNAPSHOTS));
    }

    // Explicit -VulkanSnapshots override stays off even when Minigbm is enabled.
    {
        FeatureFlags flags = FeatureFlags::CreateForTesting({S::MINIGBM});
        flags.SetEnabledOverride(S::VULKAN_SNAPSHOTS, false);
        ApplyMinigbmVulkanSnapshotsDefault(flags);
        EXPECT_FALSE(flags.IsEnabled(S::VULKAN_SNAPSHOTS));
        EXPECT_TRUE(flags.IsOverridden(S::VULKAN_SNAPSHOTS));
    }
}

TEST_F(GpuSelectionTest, ForceGpuModeFeatureFlags) {
    using S = android_studio::EmulatorFeatureFlagState;

    // ForceGpuHost overrides default auto (lavapipe) mode to host mode.
    {
        FeatureFlags flags;
        flags.SetEnabledOverride(S::FORCE_GPU_HOST, true);
        AndroidOptions opts{};
        const GpuSelection selection = SelectGpu(avd_, opts, flags, {}, std::nullopt);
        EXPECT_EQ(selection.chosen_gpu_mode, "host");
        EXPECT_EQ(selection.emu_renderer, "host");
    }

    // Explicit -gpu host overrides ForceGpuSoftware feature flag.
    {
        char gpu_mode[] = "host";
        AndroidOptions opts{.gpu = gpu_mode};
        FeatureFlags flags;
        flags.SetEnabledOverride(S::FORCE_GPU_SOFTWARE, true);
        const GpuSelection selection = SelectGpu(avd_, opts, flags, {}, std::nullopt);
        EXPECT_EQ(selection.chosen_gpu_mode, "host");
        EXPECT_EQ(selection.emu_renderer, "host");
    }

    // ForceGpuSoftware overrides AVD hw.gpu.mode=host when no CLI -gpu is given.
    {
        hw_.hw_gpu_mode = "host";
        AndroidOptions opts{};
        FeatureFlags flags;
        flags.SetEnabledOverride(S::FORCE_GPU_SOFTWARE, true);
        const GpuSelection selection = SelectGpu(avd_, opts, flags, {}, std::nullopt);
        EXPECT_EQ(selection.chosen_gpu_mode, "software");
        EXPECT_EQ(selection.emu_renderer, "lavapipe");
        EXPECT_EQ(selection.vulkan_icd, "lavapipe");
        EXPECT_FALSE(selection.selected_gpu.has_value());
        hw_.hw_gpu_mode.clear();
    }

    // -gpu software/lavapipe/swiftshader/swangle override ForceGpuHost and select lavapipe.
    for (std::string_view mode : {"software", "lavapipe", "swiftshader", "swangle"}) {
        SCOPED_TRACE(mode);
        std::string mode_storage(mode);
        AndroidOptions opts{.gpu = mode_storage.data()};
        FeatureFlags flags;
        flags.SetEnabledOverride(S::FORCE_GPU_HOST, true);

        const GpuSelection selection = SelectGpu(avd_, opts, flags, {}, std::nullopt);
        EXPECT_EQ(selection.chosen_gpu_mode, "software");
        EXPECT_EQ(selection.emu_renderer, "lavapipe");
        EXPECT_EQ(selection.vulkan_icd, "lavapipe");
        EXPECT_FALSE(selection.selected_gpu.has_value());
    }

    // -gpu auto overrides hw.gpu.mode=host when no ForceGpu* flag is set, but still honors
    // explicit ForceGpuHost/ForceGpuSoftware overrides.
    {
        hw_.hw_gpu_mode = "host";
        char gpu_mode[] = "auto";
        AndroidOptions opts{.gpu = gpu_mode};

        const GpuSelection auto_selection = SelectGpu(avd_, opts, FeatureFlags{}, {}, std::nullopt);
        EXPECT_EQ(auto_selection.chosen_gpu_mode, "auto");
        EXPECT_EQ(auto_selection.emu_renderer, "lavapipe");
        EXPECT_EQ(auto_selection.vulkan_icd, "lavapipe");

        FeatureFlags forced_host_flags;
        forced_host_flags.SetEnabledOverride(S::FORCE_GPU_HOST, true);
        const GpuSelection forced_host_selection =
                SelectGpu(avd_, opts, forced_host_flags, {}, std::nullopt);
        EXPECT_EQ(forced_host_selection.chosen_gpu_mode, "host");
        EXPECT_EQ(forced_host_selection.emu_renderer, "host");

        FeatureFlags forced_sw_flags;
        forced_sw_flags.SetEnabledOverride(S::FORCE_GPU_SOFTWARE, true);
        const GpuSelection forced_sw_selection =
                SelectGpu(avd_, opts, forced_sw_flags, {}, std::nullopt);
        EXPECT_EQ(forced_sw_selection.chosen_gpu_mode, "software");
        EXPECT_EQ(forced_sw_selection.emu_renderer, "lavapipe");
        hw_.hw_gpu_mode.clear();
    }

    // Retired legacy GPU flags have no effect in qemu-next.
    for (auto legacy : {S::FORCE_LAVAPIPE, S::FORCE_SWIFTSHADER, S::FORCE_ANGLE,
                        S::FORCE_LAVAPIPE_FOR_SOFTWARE_RENDERING}) {
        FeatureFlags flags;
        flags.SetEnabledOverride(legacy, true);
        EXPECT_FALSE(flags.IsEnabled(legacy));
    }
}

// Host GPU is not available on the goldfish_pipe (API < 37) path yet: -gpu host
// falls back to lavapipe with a warning, never to SwiftShader (b/570473107).
TEST_F(GpuSelectionTest, Api36HostGpuModeFallsBackToLavapipeWithWarning) {
    EXPECT_CALL(avd_, ApiLevel()).WillRepeatedly(Return(36));

    char gpu_mode[] = "host";
    AndroidOptions opts{.gpu = gpu_mode};

    ScopedMockLog log(absl::MockLogDefault::kIgnoreUnexpected);
    EXPECT_CALL(log, Log(absl::LogSeverity::kWarning, _,
                         AllOf(HasSubstr("Host GPU rendering is not available below API 37"),
                               HasSubstr("'host'"), HasSubstr("lavapipe"))));
    log.StartCapturingLogs();
    const GpuSelection selection = SelectGpu(avd_, opts, feature_flags_, {}, std::nullopt);
    log.StopCapturingLogs();

    EXPECT_EQ(selection.chosen_gpu_mode, "host");
    EXPECT_EQ(selection.emu_renderer, "lavapipe");
    EXPECT_EQ(selection.vulkan_icd, "lavapipe");
    EXPECT_FALSE(selection.selected_gpu.has_value());
}

TEST_F(GpuSelectionTest, Api36DefaultAndForcedHostGpuModesFallBackToLavapipe) {
    using S = android_studio::EmulatorFeatureFlagState;
    EXPECT_CALL(avd_, ApiLevel()).WillRepeatedly(Return(36));

    // hw.gpu.mode=host from the AVD config.
    {
        hw_.hw_gpu_mode = "host";
        AndroidOptions opts{};
        const GpuSelection selection = SelectGpu(avd_, opts, feature_flags_, {}, std::nullopt);
        EXPECT_EQ(selection.emu_renderer, "lavapipe");
        EXPECT_EQ(selection.vulkan_icd, "lavapipe");
        hw_.hw_gpu_mode.clear();
    }

    // FORCE_GPU_HOST feature flag.
    {
        FeatureFlags flags;
        flags.SetEnabledOverride(S::FORCE_GPU_HOST, true);
        AndroidOptions opts{};
        const GpuSelection selection = SelectGpu(avd_, opts, flags, {}, std::nullopt);
        EXPECT_EQ(selection.emu_renderer, "lavapipe");
        EXPECT_EQ(selection.vulkan_icd, "lavapipe");
    }

    // Default (auto) mode without any -gpu option or flag, even with a capable host GPU.
    {
        sys_.SetOsType(::android::base::OsType::kLinux);
        AndroidOptions opts{};
        const VulkanGpuDeviceInfo nvidia = MakeCapableNvidiaDevice();
        const GpuSelection selection = SelectGpu(avd_, opts, feature_flags_, {nvidia}, nvidia);
        EXPECT_EQ(selection.emu_renderer, "lavapipe");
        EXPECT_EQ(selection.vulkan_icd, "lavapipe");
    }
}

TEST_F(GpuSelectionTest, Api36WithMinigbmFeatureAllowsHostGpu) {
    using S = android_studio::EmulatorFeatureFlagState;
    EXPECT_CALL(avd_, ApiLevel()).WillRepeatedly(Return(36));

    FeatureFlags flags;
    flags.SetEnabledOverride(S::MINIGBM, true);

    char gpu_mode[] = "host";
    AndroidOptions opts{.gpu = gpu_mode};
    const GpuSelection selection = SelectGpu(avd_, opts, flags, {}, std::nullopt);
    EXPECT_EQ(selection.chosen_gpu_mode, "host");
    EXPECT_EQ(selection.emu_renderer, "host");
    EXPECT_EQ(selection.vulkan_icd, GetHostVulkanIcd());
}

TEST_F(GpuSelectionTest, VendorSpecificVulkanMemoryWorkaroundsAndGpuPatterns) {
    using S = android_studio::EmulatorFeatureFlagState;

    // 1. Linux + AMD GPU in host mode enables both VULKAN_ALLOCATE_DEVICE_MEMORY_ONLY and
    // VULKAN_ALLOCATE_HOST_MEMORY when not overridden.
    {
        sys_.SetOsType(::android::base::OsType::kLinux);
        std::vector<VulkanGpuDeviceInfo> host_gpus = {
            MakeGpuDevice("AMD Radeon RX 6800", 0x1002, 0x73bf,
                          VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU, VK_MAKE_API_VERSION(0, 1, 3, 0), 1,
                          17179869184ULL),
        };

        char gpu_mode[] = "host";
        AndroidOptions opts{.gpu = gpu_mode};
        FeatureFlags flags;
        EXPECT_FALSE(flags.IsEnabled(S::VULKAN_ALLOCATE_DEVICE_MEMORY_ONLY));
        EXPECT_FALSE(flags.IsEnabled(S::VULKAN_ALLOCATE_HOST_MEMORY));

        const std::optional<VulkanGpuDeviceInfo> probed_gpu = SelectVulkanGpuDevice(host_gpus);
        ASSERT_TRUE(probed_gpu.has_value());
        flags.ApplyGpuFeaturePatterns(ToHostGpuInfo(*probed_gpu));
        const GpuSelection selection =
                SelectGpu(avd_, opts, flags, std::move(host_gpus), probed_gpu);
        ApplyVulkanMemoryWorkarounds(selection, avd_, flags);

        EXPECT_TRUE(flags.IsEnabled(S::VULKAN_ALLOCATE_DEVICE_MEMORY_ONLY));
        EXPECT_TRUE(flags.IsEnabled(S::VULKAN_ALLOCATE_HOST_MEMORY));
    }

    // 2. User override (-VulkanAllocateHostMemory) prevents the vendor workaround from enabling it.
    {
        sys_.SetOsType(::android::base::OsType::kLinux);
        std::vector<VulkanGpuDeviceInfo> host_gpus = {
            MakeGpuDevice("Intel(R) UHD Graphics", 0x8086, 0x3e92,
                          VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU, VK_MAKE_API_VERSION(0, 1, 3, 0),
                          1, 4294967296ULL),
        };

        char gpu_mode[] = "host";
        AndroidOptions opts{.gpu = gpu_mode};
        FeatureFlags flags;
        flags.SetEnabledOverride(S::VULKAN_ALLOCATE_HOST_MEMORY, false);

        const std::optional<VulkanGpuDeviceInfo> probed_gpu = SelectVulkanGpuDevice(host_gpus);
        ASSERT_TRUE(probed_gpu.has_value());
        flags.ApplyGpuFeaturePatterns(ToHostGpuInfo(*probed_gpu));
        const GpuSelection selection =
                SelectGpu(avd_, opts, flags, std::move(host_gpus), probed_gpu);
        ApplyVulkanMemoryWorkarounds(selection, avd_, flags);

        EXPECT_FALSE(flags.IsEnabled(S::VULKAN_ALLOCATE_DEVICE_MEMORY_ONLY));
        EXPECT_FALSE(flags.IsEnabled(S::VULKAN_ALLOCATE_HOST_MEMORY));
    }

    // 3. Windows + NVIDIA enables VULKAN_ALLOCATE_HOST_MEMORY under AEHD, but not under WHPX.
    {
        sys_.SetOsType(::android::base::OsType::kWindows);
        const std::vector<VulkanGpuDeviceInfo> host_gpus = {
            MakeGpuDevice("NVIDIA GeForce RTX 4080", 0x10de, 0x2704,
                          VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU, VK_MAKE_API_VERSION(0, 1, 3, 0), 1,
                          17179869184ULL),
        };
        const auto prev_accel = ::android::GetCurrentCpuAccelerator();

        // AEHD: workaround applies.
        {
            ::android::SetCurrentCpuAcceleratorForTesting(::android::CPU_ACCELERATOR_AEHD,
                                                          ::android::ANDROID_CPU_ACCELERATION_READY,
                                                          "AEHD");
            char gpu_mode[] = "host";
            AndroidOptions opts{.gpu = gpu_mode};
            FeatureFlags flags;

            flags.ApplyGpuFeaturePatterns(ToHostGpuInfo(host_gpus[0]));
            const GpuSelection selection =
                    SelectGpu(avd_, opts, flags, host_gpus, SelectVulkanGpuDevice(host_gpus));
            ApplyVulkanMemoryWorkarounds(selection, avd_, flags);

            EXPECT_TRUE(flags.IsEnabled(S::VULKAN_ALLOCATE_HOST_MEMORY));
        }

        // WHPX: unaffected by b/382621412, so workaround must not apply.
        {
            ::android::SetCurrentCpuAcceleratorForTesting(::android::CPU_ACCELERATOR_WHPX,
                                                          ::android::ANDROID_CPU_ACCELERATION_READY,
                                                          "WHPX");
            char gpu_mode[] = "host";
            AndroidOptions opts{.gpu = gpu_mode};
            FeatureFlags flags;

            flags.ApplyGpuFeaturePatterns(ToHostGpuInfo(host_gpus[0]));
            const GpuSelection selection =
                    SelectGpu(avd_, opts, flags, host_gpus, SelectVulkanGpuDevice(host_gpus));
            ApplyVulkanMemoryWorkarounds(selection, avd_, flags);

            EXPECT_FALSE(flags.IsEnabled(S::VULKAN_ALLOCATE_HOST_MEMORY));
        }

        ::android::ResetCurrentCpuAccelerator(prev_accel);
    }

    // 4. GPU-dependent server pattern enabling ForceGpuSoftware overrides hw.gpu.mode=host and
    // skips host-GPU memory workarounds, while explicit `-gpu host` wins over the server pattern.
    {
        sys_.SetOsType(::android::base::OsType::kLinux);
        ::android::base::TestTempDir temp_dir("gpu_selection_patterns");
        const std::filesystem::path patterns_file = temp_dir.Path() / "gpu_patterns.protobuf";
        {
            std::ofstream out(patterns_file, std::ios::trunc);
            out << R"pb(
                pattern {
                  hwconfig { hostgpuinfo { make: "0x8086" device_id: "0x0412" } }
                  featureaction { feature: ForceGpuSoftware enable: true }
                })pb";
        }
        std::vector<VulkanGpuDeviceInfo> host_gpus = {
            MakeGpuDevice("Intel HD Graphics 4600", 0x8086, 0x0412,
                          VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU, VK_MAKE_API_VERSION(0, 1, 2, 0),
                          1, 2147483648ULL),
        };
        ASSERT_OK_AND_ASSIGN(FeatureFlags flags,
                             FeatureFlags::Create({.default_patterns_path = patterns_file}));
        hw_.hw_gpu_mode = "host";
        EXPECT_FALSE(flags.IsEnabled(S::FORCE_GPU_SOFTWARE));

        const std::optional<VulkanGpuDeviceInfo> probed_gpu = SelectVulkanGpuDevice(host_gpus);
        ASSERT_TRUE(probed_gpu.has_value());
        flags.ApplyGpuFeaturePatterns(ToHostGpuInfo(*probed_gpu));
        const GpuSelection selection =
                SelectGpu(avd_, AndroidOptions{}, flags, host_gpus, probed_gpu);
        ApplyVulkanMemoryWorkarounds(selection, avd_, flags);

        EXPECT_TRUE(flags.IsEnabled(S::FORCE_GPU_SOFTWARE));
        EXPECT_EQ(selection.chosen_gpu_mode, "software");
        EXPECT_EQ(selection.emu_renderer, "lavapipe");
        EXPECT_EQ(selection.vulkan_icd, "lavapipe");
        EXPECT_FALSE(flags.IsEnabled(S::VULKAN_ALLOCATE_HOST_MEMORY));

        // Explicit `-gpu host` overrides the server GPU ForceGpuSoftware pattern.
        char host_mode[] = "host";
        AndroidOptions host_opts{.gpu = host_mode};
        ApplyCliGpuModeOverrides(host_opts.gpu, flags);
        const GpuSelection forced_host = SelectGpu(avd_, host_opts, flags, host_gpus, probed_gpu);
        EXPECT_FALSE(flags.IsEnabled(S::FORCE_GPU_SOFTWARE));
        EXPECT_TRUE(flags.IsEnabled(S::FORCE_GPU_HOST));
        EXPECT_EQ(forced_host.emu_renderer, "host");
        hw_.hw_gpu_mode.clear();
    }

    // 5. Windows + AMD GPU in host mode enables VULKAN_ALLOCATE_DEVICE_MEMORY_ONLY but not
    // VULKAN_ALLOCATE_HOST_MEMORY.
    {
        sys_.SetOsType(::android::base::OsType::kWindows);
        std::vector<VulkanGpuDeviceInfo> host_gpus = {
            MakeGpuDevice("AMD Radeon RX 6800", 0x1002, 0x73bf,
                          VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU, VK_MAKE_API_VERSION(0, 1, 3, 0), 1,
                          17179869184ULL),
        };

        char gpu_mode[] = "host";
        AndroidOptions opts{.gpu = gpu_mode};
        FeatureFlags flags;

        const std::optional<VulkanGpuDeviceInfo> probed_gpu = SelectVulkanGpuDevice(host_gpus);
        ASSERT_TRUE(probed_gpu.has_value());
        flags.ApplyGpuFeaturePatterns(ToHostGpuInfo(*probed_gpu));
        const GpuSelection selection =
                SelectGpu(avd_, opts, flags, std::move(host_gpus), probed_gpu);
        ApplyVulkanMemoryWorkarounds(selection, avd_, flags);

        EXPECT_EQ(selection.emu_renderer, "host");
        EXPECT_TRUE(flags.IsEnabled(S::VULKAN_ALLOCATE_DEVICE_MEMORY_ONLY));
        EXPECT_FALSE(flags.IsEnabled(S::VULKAN_ALLOCATE_HOST_MEMORY));
    }
}

TEST_F(GpuSelectionTest, VulkanAllocateHostMemoryForAlignmentOnWindowsVirtioGpu) {
    using ::android::base::OsType;
    const auto make_gpu = [](uint32_t vendor_id, VkPhysicalDeviceType type) {
        return MakeGpuDevice("GPU", vendor_id, 0x1, type, VK_MAKE_API_VERSION(0, 1, 3, 0), 1,
                             8589934592ULL);
    };
    const VulkanGpuDeviceInfo amd = make_gpu(0x1002, VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU);
    const VulkanGpuDeviceInfo nvidia = make_gpu(0x10de, VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU);
    const VulkanGpuDeviceInfo intel = make_gpu(0x8086, VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU);
    const VulkanGpuDeviceInfo unknown = make_gpu(0x1234, VK_PHYSICAL_DEVICE_TYPE_OTHER);
    const VulkanGpuDeviceInfo cpu = make_gpu(0x10005, VK_PHYSICAL_DEVICE_TYPE_CPU);

    struct Case {
        std::string_view name;
        OsType os = OsType::kWindows;
        std::string_view renderer = "host";
        std::optional<VulkanGpuDeviceInfo> selected_gpu;
        int api_level = kVirtioReadyApiLevel;
        bool minigbm = false;
        bool expected;
    };
    const Case cases[] = {
        {.name = "windows lavapipe", .renderer = "lavapipe", .expected = true},
        {.name = "windows lavapipe with probed cpu device",
         .renderer = "lavapipe",
         .selected_gpu = cpu,
         .expected = true},
        {.name = "windows host without selected gpu", .expected = true},
        {.name = "windows host cpu device", .selected_gpu = cpu, .expected = true},
        {.name = "windows host amd", .selected_gpu = amd, .expected = false},
        {.name = "windows host nvidia", .selected_gpu = nvidia, .expected = false},
        {.name = "windows host intel", .selected_gpu = intel, .expected = false},
        {.name = "windows host unknown vendor", .selected_gpu = unknown, .expected = false},
        {.name = "windows lavapipe legacy goldfish_pipe",
         .renderer = "lavapipe",
         .api_level = kVirtioReadyApiLevel - 1,
         .expected = false},
        {.name = "windows host legacy goldfish_pipe",
         .api_level = kVirtioReadyApiLevel - 1,
         .expected = false},
        {.name = "windows lavapipe virtio-gpu through minigbm",
         .renderer = "lavapipe",
         .api_level = kVirtioReadyApiLevel - 1,
         .minigbm = true,
         .expected = true},
        {.name = "linux lavapipe", .os = OsType::kLinux, .renderer = "lavapipe", .expected = false},
        {.name = "linux host without selected gpu", .os = OsType::kLinux, .expected = false},
        {.name = "mac lavapipe", .os = OsType::kMac, .renderer = "lavapipe", .expected = false},
        {.name = "mac host without selected gpu", .os = OsType::kMac, .expected = false},
    };
    // Keeps the Windows + NVIDIA + AEHD vendor rule out of the picture.
    const auto prev_accel = ::android::GetCurrentCpuAccelerator();
    ::android::SetCurrentCpuAcceleratorForTesting(
            ::android::CPU_ACCELERATOR_WHPX, ::android::ANDROID_CPU_ACCELERATION_READY, "WHPX");
    for (const Case& c : cases) {
        SCOPED_TRACE(c.name);
        sys_.SetOsType(c.os);
        const GpuSelection selection = {
            .emu_renderer = std::string(c.renderer),
            .selected_gpu = c.selected_gpu,
        };
        EXPECT_CALL(avd_, ApiLevel()).WillRepeatedly(Return(c.api_level));
        FeatureFlags flags;
        flags.SetEnabledOverride(android_studio::EmulatorFeatureFlagState::MINIGBM, c.minigbm);
        EXPECT_EQ(NeedsVulkanAllocateHostMemoryForAlignment(selection, avd_, flags), c.expected);

        // ApplyVulkanMemoryWorkarounds applies the decision, unless the user overrode the flag.
        // (The vendor rules do not enable it for these devices on Windows with WHPX.)
        using S = android_studio::EmulatorFeatureFlagState;
        ApplyVulkanMemoryWorkarounds(selection, avd_, flags);
        EXPECT_EQ(flags.IsEnabled(S::VULKAN_ALLOCATE_HOST_MEMORY), c.expected);

        FeatureFlags user_off;
        user_off.SetEnabledOverride(S::MINIGBM, c.minigbm);
        user_off.SetEnabledOverride(S::VULKAN_ALLOCATE_HOST_MEMORY, false);
        ApplyVulkanMemoryWorkarounds(selection, avd_, user_off);
        EXPECT_FALSE(user_off.IsEnabled(S::VULKAN_ALLOCATE_HOST_MEMORY));

        FeatureFlags user_on;
        user_on.SetEnabledOverride(S::MINIGBM, c.minigbm);
        user_on.SetEnabledOverride(S::VULKAN_ALLOCATE_HOST_MEMORY, true);
        ApplyVulkanMemoryWorkarounds(selection, avd_, user_on);
        EXPECT_TRUE(user_on.IsEnabled(S::VULKAN_ALLOCATE_HOST_MEMORY));
    }
    ::android::ResetCurrentCpuAccelerator(prev_accel);
}

TEST_F(GpuSelectionTest, AutoModeSelectsHostGpuForXrAndKeepsLavapipeForNonXr) {
    sys_.SetOsType(::android::base::OsType::kLinux);
    hw_.hw_gpu_mode = "auto";

    AndroidOptions opts{};
    EXPECT_CALL(avd_, GetDeviceType()).WillRepeatedly(Return(DeviceType::kPhone));
    const VulkanGpuDeviceInfo phone_gpu = MakeCapableNvidiaDevice(553U, 35U);
    const GpuSelection phone_selection =
            SelectGpu(avd_, opts, feature_flags_, {phone_gpu}, phone_gpu);
    EXPECT_EQ(phone_selection.emu_renderer, "lavapipe");
    EXPECT_EQ(phone_selection.vulkan_icd, "lavapipe");
    ASSERT_TRUE(phone_selection.probed_host_gpu.has_value());
    EXPECT_EQ(phone_selection.probed_host_gpu->DeviceName(), "NVIDIA GeForce RTX 4080");
    EXPECT_FALSE(phone_selection.selected_gpu.has_value());

    EXPECT_CALL(avd_, GetDeviceType()).WillRepeatedly(Return(DeviceType::kXr));
    const VulkanGpuDeviceInfo xr_gpu = MakeCapableNvidiaDevice(553U, 34U);
    const GpuSelection xr_selection = SelectGpu(avd_, opts, feature_flags_, {xr_gpu}, xr_gpu);
    EXPECT_EQ(xr_selection.emu_renderer, "host");
    ASSERT_TRUE(xr_selection.probed_host_gpu.has_value());
    EXPECT_EQ(xr_selection.probed_host_gpu->DeviceName(), "NVIDIA GeForce RTX 4080");
    ASSERT_TRUE(xr_selection.selected_gpu.has_value());
    EXPECT_EQ(xr_selection.selected_gpu->DeviceName(), "NVIDIA GeForce RTX 4080");
}

TEST_F(GpuSelectionTest, EvaluateHostVulkanDriverEnforcesCapabilitiesAndVendorDriverFloors) {
    AndroidOptions default_opts{};
    const HostVulkanDriverEvalOptions eval_opts =
            MakeHostVulkanDriverEvalOptions(default_opts, feature_flags_);
    EXPECT_TRUE(eval_opts.guest_angle_enabled);
    EXPECT_TRUE(eval_opts.vulkan_swapchain_enabled);

    // Capable NVIDIA >= 553.35 passes; 553.34 fails with formatted driver version floor.
    EXPECT_EQ(EvaluateHostVulkanDriver(MakeCapableNvidiaDevice(553U, 35U), "Pixel_9",
                                       ::android::base::OsType::kLinux, eval_opts)
                      .status,
              HostGpuDriverStatus::kSupported);
    const HostGpuDriverEvaluation old_nvidia =
            EvaluateHostVulkanDriver(MakeCapableNvidiaDevice(553U, 34U), "Pixel_9",
                                     ::android::base::OsType::kLinux, eval_opts);
    EXPECT_EQ(old_nvidia.status, HostGpuDriverStatus::kUnsupportedDriverOrApi);
    EXPECT_THAT(old_nvidia.user_message, HasSubstr("Minimum driver version required: `553.35.0`"));

    // Windows AMD requires Vulkan >= 1.3.0; Windows Intel requires Vulkan >= 1.3.240.
    VulkanGpuDeviceInfo win_amd =
            MakeGpuDevice("AMD Radeon RX 6800", 0x1002U, 0x73bfU,
                          VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU, VK_MAKE_API_VERSION(0, 1, 2, 290),
                          VK_MAKE_API_VERSION(0, 24, 1, 0), 17179869184ULL, true);
    win_amd.has_external_memory = true;
    win_amd.has_swapchain = true;
    win_amd.has_sampler_ycbcr_conversion = true;
    EXPECT_EQ(EvaluateHostVulkanDriver(win_amd, "Pixel_9", ::android::base::OsType::kWindows,
                                       eval_opts)
                      .status,
              HostGpuDriverStatus::kUnsupportedDriverOrApi);
    win_amd.properties.apiVersion = VK_MAKE_API_VERSION(0, 1, 3, 0);
    EXPECT_EQ(EvaluateHostVulkanDriver(win_amd, "Pixel_9", ::android::base::OsType::kWindows,
                                       eval_opts)
                      .status,
              HostGpuDriverStatus::kSupported);

    VulkanGpuDeviceInfo win_intel =
            MakeGpuDevice("Intel(R) Arc(TM) A770", 0x8086U, 0x56a0U,
                          VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU, VK_MAKE_API_VERSION(0, 1, 3, 239),
                          VK_MAKE_API_VERSION(0, 31, 0, 101), 17179869184ULL, true);
    win_intel.has_external_memory = true;
    win_intel.has_swapchain = true;
    win_intel.has_sampler_ycbcr_conversion = true;
    EXPECT_EQ(EvaluateHostVulkanDriver(win_intel, "Pixel_9", ::android::base::OsType::kWindows,
                                       eval_opts)
                      .status,
              HostGpuDriverStatus::kUnsupportedDriverOrApi);
    win_intel.properties.apiVersion = VK_MAKE_API_VERSION(0, 1, 3, 240);
    EXPECT_EQ(EvaluateHostVulkanDriver(win_intel, "Pixel_9", ::android::base::OsType::kWindows,
                                       eval_opts)
                      .status,
              HostGpuDriverStatus::kSupported);

    // Linux AMD RADV VANGOGH is explicitly rejected.
    VulkanGpuDeviceInfo linux_vangogh =
            MakeGpuDevice("AMD Custom GPU 0405 (RADV VANGOGH)", 0x1002U, 0x0405U,
                          VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU, VK_MAKE_API_VERSION(0, 1, 3, 250),
                          VK_MAKE_API_VERSION(0, 24, 1, 0), 17179869184ULL, true);
    linux_vangogh.has_external_memory = true;
    linux_vangogh.has_swapchain = true;
    linux_vangogh.has_sampler_ycbcr_conversion = true;
    EXPECT_EQ(EvaluateHostVulkanDriver(linux_vangogh, "Pixel_9", ::android::base::OsType::kLinux,
                                       eval_opts)
                      .status,
              HostGpuDriverStatus::kUnsupportedDriverOrApi);

    // Missing extensions / features and -no-vulkan-composition / -feature -GuestAngle overrides.
    VulkanGpuDeviceInfo missing_caps = MakeCapableNvidiaDevice(553U, 35U);
    missing_caps.has_sampler_ycbcr_conversion = false;
    EXPECT_EQ(EvaluateHostVulkanDriver(missing_caps, "Pixel_9", ::android::base::OsType::kLinux,
                                       eval_opts)
                      .status,
              HostGpuDriverStatus::kMissingYcbcrConversion);

    missing_caps.has_swapchain = false;
    EXPECT_EQ(EvaluateHostVulkanDriver(missing_caps, "Pixel_9", ::android::base::OsType::kLinux,
                                       eval_opts)
                      .status,
              HostGpuDriverStatus::kMissingSwapchain);
    AndroidOptions no_vk_comp_opts{.no_vulkan_composition = true};
    EXPECT_EQ(EvaluateHostVulkanDriver(
                      missing_caps, "Pixel_9", ::android::base::OsType::kLinux,
                      MakeHostVulkanDriverEvalOptions(no_vk_comp_opts, feature_flags_))
                      .status,
              HostGpuDriverStatus::kMissingYcbcrConversion);

    missing_caps.has_external_memory = false;
    EXPECT_EQ(EvaluateHostVulkanDriver(missing_caps, "Pixel_9", ::android::base::OsType::kLinux,
                                       eval_opts)
                      .status,
              HostGpuDriverStatus::kMissingExternalMemory);

    ::android::goldfish::FeatureFlags no_guest_angle_flags = feature_flags_;
    no_guest_angle_flags.SetEnabledOverride(android_studio::EmulatorFeatureFlagState::GUEST_ANGLE,
                                            false);
    EXPECT_EQ(EvaluateHostVulkanDriver(
                      missing_caps, "Pixel_9", ::android::base::OsType::kLinux,
                      MakeHostVulkanDriverEvalOptions(default_opts, no_guest_angle_flags))
                      .status,
              HostGpuDriverStatus::kSupported);
}

}  // namespace goldfish::gpu::test
