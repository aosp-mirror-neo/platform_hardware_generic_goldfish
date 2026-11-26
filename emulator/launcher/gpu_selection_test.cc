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

#include <cstddef>
#include <cstdint>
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
#include "android/cpu/cpu_accelerator.h"
#include "android/goldfish/constants.h"
#include "android/goldfish/device_type.h"
#include "android/goldfish/feature_flags.h"
#include "android/goldfish/hardware_config.h"
#include "android/goldfish/mock_avd.h"
#include "android/status/status_matcher_macros.h"
#include "emulator/launcher/gpu_info.h"
#include "emulator/launcher/testing/gpu_test_helpers.h"
#include "goldfish/metrics/studio_stats_wrapper.h"
#include "goldfish/storage/storage_capacity.h"
#include "vulkan/vulkan.h"

namespace goldfish::gpu::test {

using ::absl::ScopedMockLog;
using ::android::base::operator""_GiB;
using ::android::base::operator""_MiB;
using ::android::base::StorageCapacity;
using ::android::goldfish::DeviceType;
using ::android::goldfish::FeatureFlags;
using ::android::goldfish::HardwareConfig;
using ::android::goldfish::kVirtioReadyApiLevel;
using ::android::goldfish::MockAvd;
using ::android::goldfish::SystemImagePaths;
using ::goldfish::gpu::testing::MakeTestVulkanGpu;
using ::goldfish::gpu::testing::PackNvidiaDriverVersion;
using ::goldfish::gpu::testing::SetVulkanDeviceName;
using ::testing::_;
using ::testing::AllOf;
using ::testing::ElementsAre;
using ::testing::HasSubstr;
using ::testing::IsEmpty;
using ::testing::NiceMock;
using ::testing::Not;
using ::testing::Optional;
using ::testing::Return;
using ::testing::ReturnRef;

namespace {

VulkanGpuDeviceInfo MakeGpuDevice(std::string_view name, uint32_t vendor_id, uint32_t device_id,
                                  VkPhysicalDeviceType device_type, uint32_t api_version,
                                  uint32_t driver_version, uint64_t memory_bytes,
                                  bool has_graphics_queue = true) {
    return MakeTestVulkanGpu({
        .name = name,
        .vendor_id = vendor_id,
        .device_id = device_id,
        .device_type = device_type,
        .api_version = api_version,
        .driver_version = driver_version,
        .vram = StorageCapacity(memory_bytes),
        .max_memory_allocation_count = 4096U,
        .has_graphics_queue = has_graphics_queue,
        .has_external_memory = false,
        .has_swapchain = false,
        .has_sampler_ycbcr_conversion = false,
    });
}

VulkanGpuDeviceInfo MakeCapableNvidiaDevice(uint32_t driver_major, uint32_t driver_minor) {
    return MakeTestVulkanGpu({
        .driver_version = PackNvidiaDriverVersion(driver_major, driver_minor),
        .max_memory_allocation_count = 4096U,
    });
}

VulkanGpuDeviceInfo MakeCapableNvidiaDevice() {
    return MakeCapableNvidiaDevice(553U, 35U);
}

}  // namespace

class GpuSelectionTest : public ::testing::Test {
  protected:
    void SetUp() override {
        ON_CALL(avd_, ApiLevel()).WillByDefault(Return(kVirtioReadyApiLevel));
        ON_CALL(avd_, Name()).WillByDefault(Return("Pixel_9_API_36"));
        ON_CALL(avd_, DeviceType()).WillByDefault(Return(DeviceType::kPhone));
        EXPECT_CALL(avd_, Hw()).WillRepeatedly(ReturnRef(hw_));
        EXPECT_CALL(avd_, GetSystemImagePaths()).WillRepeatedly(ReturnRef(system_image_paths_));
    }

    GpuSelection SelectGpuForDevices(std::string_view cli_gpu_mode,
                                     std::vector<VulkanGpuDeviceInfo> host_gpus) {
        return SelectGpuForDevices(cli_gpu_mode, std::move(host_gpus), DefaultIsAppleSilicon());
    }

    GpuSelection SelectGpuForDevices(std::string_view cli_gpu_mode,
                                     std::vector<VulkanGpuDeviceInfo> host_gpus,
                                     bool is_apple_silicon) {
        std::optional<VulkanGpuDeviceInfo> selected = SelectVulkanGpuDevice(host_gpus);
        return SelectGpu({
            .avd = avd_,
            .feature_flags = feature_flags_,
            .cli_gpu_mode = cli_gpu_mode,
            .host_gpus = std::move(host_gpus),
            .selected_host_gpu = std::move(selected),
            .is_apple_silicon = is_apple_silicon,
        });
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

    const GpuSelection selection = SelectGpu({
        .avd = avd_,
        .feature_flags = feature_flags_,
        .cli_gpu_mode = "host",
    });
    EXPECT_EQ(selection.requested_gpu_mode, "host");
    EXPECT_EQ(selection.emu_renderer, "host");
    EXPECT_TRUE(selection.UsesHostGpu());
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

    const GpuSelection selection = SelectGpuForDevices("host", std::move(host_gpus));

    EXPECT_EQ(selection.requested_gpu_mode, "host");
    EXPECT_EQ(selection.emu_renderer, "host");
    EXPECT_TRUE(selection.UsesHostGpu());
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

    ASSERT_TRUE(selection.selected_host_gpu.has_value());
    EXPECT_EQ(selection.selected_host_gpu->DeviceName(), "NVIDIA GeForce RTX 4080");
    EXPECT_EQ(selection.selected_host_gpu->device_local_memory_bytes, 17179869184ULL);
    ASSERT_TRUE(selection.active_vulkan_gpu.has_value());
    EXPECT_EQ(selection.active_vulkan_gpu->DeviceName(), "NVIDIA GeForce RTX 4080");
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

    sys_.EnvSet("ANDROID_EMU_VK_SELECT_GPU", "0");
    {
        const GpuSelection selection = SelectGpuForDevices("host", host_gpus);
        EXPECT_TRUE(selection.UsesHostGpu());
        ASSERT_TRUE(selection.selected_host_gpu.has_value());
        EXPECT_EQ(selection.selected_host_gpu->DeviceName(), "Intel(R) UHD Graphics");
        ASSERT_TRUE(selection.active_vulkan_gpu.has_value());
        EXPECT_EQ(selection.active_vulkan_gpu->DeviceName(), "Intel(R) UHD Graphics");
    }

    sys_.EnvSet("ANDROID_EMU_VK_SELECT_GPU", "uhd graphics");
    {
        const GpuSelection selection = SelectGpuForDevices("host", host_gpus);
        EXPECT_TRUE(selection.UsesHostGpu());
        ASSERT_TRUE(selection.selected_host_gpu.has_value());
        EXPECT_EQ(selection.selected_host_gpu->DeviceName(), "Intel(R) UHD Graphics");
        ASSERT_TRUE(selection.active_vulkan_gpu.has_value());
        EXPECT_EQ(selection.active_vulkan_gpu->DeviceName(), "Intel(R) UHD Graphics");
    }
}

TEST_F(GpuSelectionTest, SelectsLavapipeWithoutSoftwareProbingInSoftwareFallbackMode) {
    // MakeGpuDevice() leaves GuestAngle Vulkan capabilities false and passes an unpacked legacy
    // driver version, so auto mode rejects the host GPU and falls back to lavapipe.
    std::vector<VulkanGpuDeviceInfo> host_gpus = {
        MakeGpuDevice("NVIDIA GeForce RTX 4080", 0x10de, 0x2704,
                      VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU, VK_MAKE_API_VERSION(0, 1, 3, 250), 535,
                      17179869184ULL),
    };

    const GpuSelection selection = SelectGpuForDevices("", std::move(host_gpus));

    EXPECT_EQ(selection.requested_gpu_mode, "auto");
    EXPECT_EQ(selection.emu_renderer, "lavapipe");
    EXPECT_EQ(selection.vulkan_icd, "lavapipe");
    EXPECT_FALSE(selection.UsesHostGpu());

    ASSERT_EQ(selection.host_gpus.size(), 1U);
    EXPECT_EQ(selection.host_gpus[0].DeviceName(), "NVIDIA GeForce RTX 4080");
    ASSERT_TRUE(selection.selected_host_gpu.has_value());
    EXPECT_EQ(selection.selected_host_gpu->DeviceName(), "NVIDIA GeForce RTX 4080");
    EXPECT_FALSE(selection.active_vulkan_gpu.has_value());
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

    // ForceGpuHost overrides auto mode (even without a capable host GPU) to host mode.
    {
        FeatureFlags flags;
        flags.SetEnabledOverride(S::FORCE_GPU_HOST, true);
        const GpuSelection selection = SelectGpu({
            .avd = avd_,
            .feature_flags = flags,
        });
        EXPECT_EQ(selection.requested_gpu_mode, "host");
        EXPECT_EQ(selection.emu_renderer, "host");
        EXPECT_TRUE(selection.UsesHostGpu());
    }

    // Explicit -gpu host overrides ForceGpuSoftware feature flag.
    {
        FeatureFlags flags;
        flags.SetEnabledOverride(S::FORCE_GPU_SOFTWARE, true);
        const GpuSelection selection = SelectGpu({
            .avd = avd_,
            .feature_flags = flags,
            .cli_gpu_mode = "host",
        });
        EXPECT_EQ(selection.requested_gpu_mode, "host");
        EXPECT_EQ(selection.emu_renderer, "host");
        EXPECT_TRUE(selection.UsesHostGpu());
    }

    // ForceGpuSoftware overrides AVD hw.gpu.mode=host when no CLI -gpu is given.
    {
        hw_.hw_gpu_mode = "host";
        FeatureFlags flags;
        flags.SetEnabledOverride(S::FORCE_GPU_SOFTWARE, true);
        const GpuSelection selection = SelectGpu({
            .avd = avd_,
            .feature_flags = flags,
        });
        EXPECT_EQ(selection.requested_gpu_mode, "software");
        EXPECT_EQ(selection.emu_renderer, "lavapipe");
        EXPECT_EQ(selection.vulkan_icd, "lavapipe");
        EXPECT_FALSE(selection.UsesHostGpu());
        EXPECT_FALSE(selection.active_vulkan_gpu.has_value());
        hw_.hw_gpu_mode.clear();
    }

    // -gpu software/lavapipe/swiftshader/swangle override ForceGpuHost and select lavapipe.
    for (std::string_view mode : {"software", "lavapipe", "swiftshader", "swangle"}) {
        SCOPED_TRACE(mode);
        FeatureFlags flags;
        flags.SetEnabledOverride(S::FORCE_GPU_HOST, true);

        const GpuSelection selection = SelectGpu({
            .avd = avd_,
            .feature_flags = flags,
            .cli_gpu_mode = mode,
        });
        EXPECT_EQ(selection.requested_gpu_mode, "software");
        EXPECT_EQ(selection.emu_renderer, "lavapipe");
        EXPECT_EQ(selection.vulkan_icd, "lavapipe");
        EXPECT_FALSE(selection.UsesHostGpu());
        EXPECT_FALSE(selection.active_vulkan_gpu.has_value());
    }

    // -gpu auto overrides hw.gpu.mode=host when no ForceGpu* flag is set, but still honors
    // explicit ForceGpuHost/ForceGpuSoftware overrides.
    {
        hw_.hw_gpu_mode = "host";

        const FeatureFlags clean_flags;
        const GpuSelection auto_selection = SelectGpu({
            .avd = avd_,
            .feature_flags = clean_flags,
            .cli_gpu_mode = "auto",
        });
        EXPECT_EQ(auto_selection.requested_gpu_mode, "auto");
        EXPECT_EQ(auto_selection.emu_renderer, "lavapipe");
        EXPECT_EQ(auto_selection.vulkan_icd, "lavapipe");

        FeatureFlags forced_host_flags;
        forced_host_flags.SetEnabledOverride(S::FORCE_GPU_HOST, true);
        const GpuSelection forced_host_selection = SelectGpu({
            .avd = avd_,
            .feature_flags = forced_host_flags,
            .cli_gpu_mode = "auto",
        });
        EXPECT_EQ(forced_host_selection.requested_gpu_mode, "host");
        EXPECT_EQ(forced_host_selection.emu_renderer, "host");

        FeatureFlags forced_sw_flags;
        forced_sw_flags.SetEnabledOverride(S::FORCE_GPU_SOFTWARE, true);
        const GpuSelection forced_sw_selection = SelectGpu({
            .avd = avd_,
            .feature_flags = forced_sw_flags,
            .cli_gpu_mode = "auto",
        });
        EXPECT_EQ(forced_sw_selection.requested_gpu_mode, "software");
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

// Enforced `-gpu host` always selects the host GPU even below API 37 without Minigbm.
TEST_F(GpuSelectionTest, Api36HostGpuModeUsesHostGpu) {
    EXPECT_CALL(avd_, ApiLevel()).WillRepeatedly(Return(36));

    const VulkanGpuDeviceInfo gpu = MakeCapableNvidiaDevice();
    ScopedMockLog log(absl::MockLogDefault::kIgnoreUnexpected);
    EXPECT_CALL(log, Log(absl::LogSeverity::kWarning, _, _)).Times(0);
    log.StartCapturingLogs();
    const GpuSelection selection = SelectGpuForDevices("host", {gpu});
    log.StopCapturingLogs();

    EXPECT_EQ(selection.requested_gpu_mode, "host");
    EXPECT_EQ(selection.emu_renderer, "host");
    EXPECT_EQ(selection.vulkan_icd, GetHostVulkanIcd());
    EXPECT_TRUE(selection.UsesHostGpu());
    ASSERT_TRUE(selection.active_vulkan_gpu.has_value());
    EXPECT_EQ(selection.active_vulkan_gpu->DeviceName(), gpu.DeviceName());
}

TEST_F(GpuSelectionTest, Api36ForcedHostGpuModesUseHostGpuWhileAutoFallsBackToLavapipe) {
    using S = android_studio::EmulatorFeatureFlagState;
    EXPECT_CALL(avd_, ApiLevel()).WillRepeatedly(Return(36));

    // hw.gpu.mode=host from the AVD config.
    {
        hw_.hw_gpu_mode = "host";
        const GpuSelection selection = SelectGpu({
            .avd = avd_,
            .feature_flags = feature_flags_,
        });
        EXPECT_EQ(selection.requested_gpu_mode, "host");
        EXPECT_EQ(selection.emu_renderer, "host");
        EXPECT_EQ(selection.vulkan_icd, GetHostVulkanIcd());
        EXPECT_TRUE(selection.UsesHostGpu());
        hw_.hw_gpu_mode.clear();
    }

    // FORCE_GPU_HOST feature flag.
    {
        FeatureFlags flags;
        flags.SetEnabledOverride(S::FORCE_GPU_HOST, true);
        const GpuSelection selection = SelectGpu({
            .avd = avd_,
            .feature_flags = flags,
        });
        EXPECT_EQ(selection.requested_gpu_mode, "host");
        EXPECT_EQ(selection.emu_renderer, "host");
        EXPECT_EQ(selection.vulkan_icd, GetHostVulkanIcd());
        EXPECT_TRUE(selection.UsesHostGpu());
    }

    // Default (auto) mode without any -gpu option or flag, even with a capable host GPU.
    {
        sys_.SetOsType(::android::base::OsType::kLinux);
        const GpuSelection selection = SelectGpuForDevices("", {MakeCapableNvidiaDevice()});
        EXPECT_EQ(selection.emu_renderer, "lavapipe");
        EXPECT_EQ(selection.vulkan_icd, "lavapipe");
        EXPECT_FALSE(selection.UsesHostGpu());
    }
}

TEST_F(GpuSelectionTest, Api36WithMinigbmFeatureAllowsHostGpuInAutoMode) {
    using S = android_studio::EmulatorFeatureFlagState;
    sys_.SetOsType(::android::base::OsType::kLinux);
    EXPECT_CALL(avd_, ApiLevel()).WillRepeatedly(Return(36));
    feature_flags_.SetEnabledOverride(S::MINIGBM, true);

    const VulkanGpuDeviceInfo gpu = MakeCapableNvidiaDevice();
    ScopedMockLog log(absl::MockLogDefault::kIgnoreUnexpected);
    EXPECT_CALL(log, Log(absl::LogSeverity::kWarning, _, _)).Times(0);
    log.StartCapturingLogs();
    const GpuSelection selection = SelectGpuForDevices("auto", {gpu});
    log.StopCapturingLogs();

    EXPECT_EQ(selection.requested_gpu_mode, "auto");
    EXPECT_EQ(selection.emu_renderer, "host");
    EXPECT_TRUE(selection.UsesHostGpu());
    EXPECT_EQ(selection.vulkan_icd, GetHostVulkanIcd());
    ASSERT_TRUE(selection.active_vulkan_gpu.has_value());
    EXPECT_EQ(selection.active_vulkan_gpu->DeviceName(), gpu.DeviceName());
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

        FeatureFlags flags;
        EXPECT_FALSE(flags.IsEnabled(S::VULKAN_ALLOCATE_DEVICE_MEMORY_ONLY));
        EXPECT_FALSE(flags.IsEnabled(S::VULKAN_ALLOCATE_HOST_MEMORY));

        const std::optional<VulkanGpuDeviceInfo> selected_gpu = SelectVulkanGpuDevice(host_gpus);
        ASSERT_TRUE(selected_gpu.has_value());
        flags.ApplyGpuFeaturePatterns(ToHostGpuInfo(*selected_gpu));
        const GpuSelection selection = SelectGpu({
            .avd = avd_,
            .feature_flags = flags,
            .cli_gpu_mode = "host",
            .host_gpus = std::move(host_gpus),
            .selected_host_gpu = selected_gpu,
        });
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

        FeatureFlags flags;
        flags.SetEnabledOverride(S::VULKAN_ALLOCATE_HOST_MEMORY, false);

        const std::optional<VulkanGpuDeviceInfo> selected_gpu = SelectVulkanGpuDevice(host_gpus);
        ASSERT_TRUE(selected_gpu.has_value());
        flags.ApplyGpuFeaturePatterns(ToHostGpuInfo(*selected_gpu));
        const GpuSelection selection = SelectGpu({
            .avd = avd_,
            .feature_flags = flags,
            .cli_gpu_mode = "host",
            .host_gpus = std::move(host_gpus),
            .selected_host_gpu = selected_gpu,
        });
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
            FeatureFlags flags;

            flags.ApplyGpuFeaturePatterns(ToHostGpuInfo(host_gpus[0]));
            const GpuSelection selection = SelectGpu({
                .avd = avd_,
                .feature_flags = flags,
                .cli_gpu_mode = "host",
                .host_gpus = host_gpus,
                .selected_host_gpu = SelectVulkanGpuDevice(host_gpus),
            });
            ApplyVulkanMemoryWorkarounds(selection, avd_, flags);

            EXPECT_TRUE(flags.IsEnabled(S::VULKAN_ALLOCATE_HOST_MEMORY));
        }

        // WHPX: unaffected by b/382621412, so workaround must not apply.
        {
            ::android::SetCurrentCpuAcceleratorForTesting(::android::CPU_ACCELERATOR_WHPX,
                                                          ::android::ANDROID_CPU_ACCELERATION_READY,
                                                          "WHPX");
            FeatureFlags flags;

            flags.ApplyGpuFeaturePatterns(ToHostGpuInfo(host_gpus[0]));
            const GpuSelection selection = SelectGpu({
                .avd = avd_,
                .feature_flags = flags,
                .cli_gpu_mode = "host",
                .host_gpus = host_gpus,
                .selected_host_gpu = SelectVulkanGpuDevice(host_gpus),
            });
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

        const std::optional<VulkanGpuDeviceInfo> selected_gpu = SelectVulkanGpuDevice(host_gpus);
        ASSERT_TRUE(selected_gpu.has_value());
        flags.ApplyGpuFeaturePatterns(ToHostGpuInfo(*selected_gpu));
        const GpuSelection selection = SelectGpu({
            .avd = avd_,
            .feature_flags = flags,
            .host_gpus = host_gpus,
            .selected_host_gpu = selected_gpu,
        });
        ApplyVulkanMemoryWorkarounds(selection, avd_, flags);

        EXPECT_TRUE(flags.IsEnabled(S::FORCE_GPU_SOFTWARE));
        EXPECT_EQ(selection.requested_gpu_mode, "software");
        EXPECT_EQ(selection.emu_renderer, "lavapipe");
        EXPECT_EQ(selection.vulkan_icd, "lavapipe");
        EXPECT_FALSE(flags.IsEnabled(S::VULKAN_ALLOCATE_HOST_MEMORY));

        // Explicit `-gpu host` overrides the server GPU ForceGpuSoftware pattern.
        ApplyCliGpuModeOverrides("host", flags);
        const GpuSelection forced_host = SelectGpu({
            .avd = avd_,
            .feature_flags = flags,
            .cli_gpu_mode = "host",
            .host_gpus = host_gpus,
            .selected_host_gpu = selected_gpu,
        });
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

        FeatureFlags flags;

        const std::optional<VulkanGpuDeviceInfo> selected_gpu = SelectVulkanGpuDevice(host_gpus);
        ASSERT_TRUE(selected_gpu.has_value());
        flags.ApplyGpuFeaturePatterns(ToHostGpuInfo(*selected_gpu));
        const GpuSelection selection = SelectGpu({
            .avd = avd_,
            .feature_flags = flags,
            .cli_gpu_mode = "host",
            .host_gpus = std::move(host_gpus),
            .selected_host_gpu = selected_gpu,
        });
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
    VulkanGpuDeviceInfo mesa_llvmpipe = make_gpu(0x10005, VK_PHYSICAL_DEVICE_TYPE_OTHER);
    SetVulkanDeviceName(mesa_llvmpipe, "Mesa llvmpipe");

    struct Case {
        std::string_view name;
        OsType os = OsType::kWindows;
        std::string_view renderer = "host";
        std::optional<VulkanGpuDeviceInfo> selected_host_gpu;
        int api_level = kVirtioReadyApiLevel;
        bool minigbm = false;
        bool expected;
    };
    const Case cases[] = {
        {.name = "windows lavapipe", .renderer = "lavapipe", .expected = true},
        {.name = "windows lavapipe with probed cpu device",
         .renderer = "lavapipe",
         .selected_host_gpu = cpu,
         .expected = true},
        {.name = "windows lavapipe fallback with probed hardware gpu",
         .renderer = "lavapipe",
         .selected_host_gpu = nvidia,
         .expected = true},
        {.name = "windows host without selected gpu", .expected = true},
        {.name = "windows host cpu device", .selected_host_gpu = cpu, .expected = true},
        {.name = "windows host mesa llvmpipe",
         .selected_host_gpu = mesa_llvmpipe,
         .expected = true},
        {.name = "windows host amd", .selected_host_gpu = amd, .expected = false},
        {.name = "windows host nvidia", .selected_host_gpu = nvidia, .expected = false},
        {.name = "windows host intel", .selected_host_gpu = intel, .expected = false},
        {.name = "windows host unknown vendor", .selected_host_gpu = unknown, .expected = false},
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
            .selected_host_gpu = c.selected_host_gpu,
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

TEST_F(GpuSelectionTest, Api36AutoModeFallsBackToLavapipeWithWarning) {
    sys_.SetOsType(::android::base::OsType::kLinux);
    EXPECT_CALL(avd_, ApiLevel()).WillRepeatedly(Return(36));
    hw_.hw_gpu_mode = "auto";

    for (DeviceType device_type : {DeviceType::kPhone, DeviceType::kXr}) {
        ON_CALL(avd_, DeviceType()).WillByDefault(Return(device_type));
        for (std::string_view skip_checks : {"", "1"}) {
            SCOPED_TRACE(skip_checks);
            sys_.EnvSet("ANDROID_EMU_SKIP_GPU_CHECKS", std::string(skip_checks));
            ScopedMockLog log(absl::MockLogDefault::kIgnoreUnexpected);
            EXPECT_CALL(log,
                        Log(absl::LogSeverity::kWarning, _,
                            AllOf(HasSubstr("Host GPU rendering is not enabled in auto mode below "
                                            "API 37"),
                                  HasSubstr("falling back to software rendering"),
                                  HasSubstr("`-gpu software`"))))
                    .Times(1);
            log.StartCapturingLogs();
            const GpuSelection selection = SelectGpuForDevices("", {MakeCapableNvidiaDevice()});
            log.StopCapturingLogs();

            EXPECT_EQ(selection.requested_gpu_mode, "auto");
            EXPECT_EQ(selection.emu_renderer, "lavapipe");
            EXPECT_EQ(selection.vulkan_icd, "lavapipe");
            EXPECT_FALSE(selection.UsesHostGpu());
            EXPECT_FALSE(selection.active_vulkan_gpu.has_value());
        }
    }
    sys_.EnvSet("ANDROID_EMU_SKIP_GPU_CHECKS", "");
}

TEST_F(GpuSelectionTest, AutoModeSelectsHostGpuWhenDriverCapabilitiesPass) {
    sys_.SetOsType(::android::base::OsType::kLinux);
    hw_.hw_gpu_mode = "auto";

    const GpuSelection selection = SelectGpuForDevices("", {MakeCapableNvidiaDevice(553U, 35U)});
    EXPECT_EQ(selection.requested_gpu_mode, "auto");
    EXPECT_EQ(selection.emu_renderer, "host");
    EXPECT_TRUE(selection.UsesHostGpu());
    ASSERT_TRUE(selection.selected_host_gpu.has_value());
    EXPECT_EQ(selection.selected_host_gpu->DeviceName(), "NVIDIA GeForce RTX 4080");
    ASSERT_TRUE(selection.active_vulkan_gpu.has_value());
    EXPECT_EQ(selection.active_vulkan_gpu->DeviceName(), "NVIDIA GeForce RTX 4080");
}

TEST_F(GpuSelectionTest, AutoModeFallsBackToLavapipeWhenNvidiaDriverTooOld) {
    sys_.SetOsType(::android::base::OsType::kLinux);
    hw_.hw_gpu_mode = "auto";

    ScopedMockLog log(absl::MockLogDefault::kIgnoreUnexpected);
    EXPECT_CALL(log, Log(absl::LogSeverity::kWarning, _,
                         AllOf(HasSubstr("Falling back to software rendering:"),
                               HasSubstr("Minimum driver version required: `553.35.0`"),
                               HasSubstr("Update your GPU drivers"), HasSubstr("`-gpu software`"))))
            .Times(1);
    log.StartCapturingLogs();
    const GpuSelection selection = SelectGpuForDevices("", {MakeCapableNvidiaDevice(553U, 34U)});
    log.StopCapturingLogs();

    EXPECT_EQ(selection.requested_gpu_mode, "auto");
    EXPECT_EQ(selection.emu_renderer, "lavapipe");
    EXPECT_EQ(selection.vulkan_icd, "lavapipe");
    EXPECT_FALSE(selection.UsesHostGpu());
    ASSERT_TRUE(selection.selected_host_gpu.has_value());
    EXPECT_EQ(selection.selected_host_gpu->DeviceName(), "NVIDIA GeForce RTX 4080");
    EXPECT_FALSE(selection.active_vulkan_gpu.has_value());
}

TEST_F(GpuSelectionTest, AutoModeSelectsHostGpuForXrEvenWhenDriverCapabilitiesFail) {
    sys_.SetOsType(::android::base::OsType::kLinux);
    hw_.hw_gpu_mode = "auto";
    EXPECT_CALL(avd_, DeviceType()).WillRepeatedly(Return(DeviceType::kXr));
    const GpuSelection xr_selection = SelectGpuForDevices("", {MakeCapableNvidiaDevice(553U, 34U)});
    EXPECT_EQ(xr_selection.emu_renderer, "host");
    EXPECT_TRUE(xr_selection.UsesHostGpu());
    ASSERT_TRUE(xr_selection.selected_host_gpu.has_value());
    EXPECT_EQ(xr_selection.selected_host_gpu->DeviceName(), "NVIDIA GeForce RTX 4080");
    ASSERT_TRUE(xr_selection.active_vulkan_gpu.has_value());
    EXPECT_EQ(xr_selection.active_vulkan_gpu->DeviceName(), "NVIDIA GeForce RTX 4080");
}

TEST_F(GpuSelectionTest, AutoModeRejectsSoftwareHostDeviceAndSelectsLavapipe) {
    sys_.SetOsType(::android::base::OsType::kLinux);
    hw_.hw_gpu_mode = "auto";

    VulkanGpuDeviceInfo cpu_device = MakeCapableNvidiaDevice();
    SetVulkanDeviceName(cpu_device, "Software Adapter");
    cpu_device.properties.deviceType = VK_PHYSICAL_DEVICE_TYPE_CPU;

    VulkanGpuDeviceInfo llvmpipe_device = MakeCapableNvidiaDevice();
    SetVulkanDeviceName(llvmpipe_device, "Mesa llvmpipe (LLVM 15.0.7, 256 bits)");
    llvmpipe_device.properties.vendorID = 0x10005U;
    llvmpipe_device.properties.deviceType = VK_PHYSICAL_DEVICE_TYPE_OTHER;

    for (const VulkanGpuDeviceInfo& sw_dev : {cpu_device, llvmpipe_device}) {
        SCOPED_TRACE(std::string(sw_dev.DeviceName()));
        ScopedMockLog log(absl::MockLogDefault::kIgnoreUnexpected);
        EXPECT_CALL(log, Log(absl::LogSeverity::kWarning, _,
                             AllOf(HasSubstr("Falling back to software rendering:"),
                                   HasSubstr("software rasterizer"), HasSubstr("`-gpu software`"),
                                   Not(HasSubstr("Update your GPU drivers")))))
                .Times(1);
        log.StartCapturingLogs();
        const GpuSelection selection = SelectGpuForDevices("", {sw_dev});
        log.StopCapturingLogs();

        EXPECT_EQ(selection.emu_renderer, "lavapipe");
        EXPECT_FALSE(selection.UsesHostGpu());
        EXPECT_FALSE(selection.active_vulkan_gpu.has_value());
    }
}

TEST_F(GpuSelectionTest, AutoModeSkipGpuChecksBypassesDriverCheckButStillRequiresDeviceAndOs) {
    sys_.EnvSet("ANDROID_EMU_SKIP_GPU_CHECKS", "1");
    hw_.hw_gpu_mode = "auto";

    // Driver floor failure on Linux is bypassed when a host GPU is present.
    sys_.SetOsType(::android::base::OsType::kLinux);
    const GpuSelection old_driver_sel =
            SelectGpuForDevices("", {MakeCapableNvidiaDevice(553U, 34U)});
    EXPECT_EQ(old_driver_sel.emu_renderer, "host");
    EXPECT_TRUE(old_driver_sel.UsesHostGpu());

    // Empty host_gpus still falls back to lavapipe instead of trying to run host without a GPU.
    {
        ScopedMockLog log(absl::MockLogDefault::kIgnoreUnexpected);
        EXPECT_CALL(log, Log(absl::LogSeverity::kWarning, _,
                             HasSubstr("Could not detect a Vulkan-capable host GPU.")))
                .Times(1);
        log.StartCapturingLogs();
        const GpuSelection no_gpu_sel = SelectGpuForDevices("", {});
        log.StopCapturingLogs();
        EXPECT_EQ(no_gpu_sel.emu_renderer, "lavapipe");
        EXPECT_FALSE(no_gpu_sel.UsesHostGpu());
    }

    // Intel Mac still falls back to lavapipe even with ANDROID_EMU_SKIP_GPU_CHECKS=1.
    sys_.SetOsType(::android::base::OsType::kMac);
    {
        ScopedMockLog log(absl::MockLogDefault::kIgnoreUnexpected);
        EXPECT_CALL(log, Log(absl::LogSeverity::kWarning, _, HasSubstr("Intel Mac"))).Times(1);
        log.StartCapturingLogs();
        const GpuSelection intel_mac_sel =
                SelectGpuForDevices("", {MakeCapableNvidiaDevice()}, false);
        log.StopCapturingLogs();
        EXPECT_EQ(intel_mac_sel.emu_renderer, "lavapipe");
        EXPECT_FALSE(intel_mac_sel.UsesHostGpu());
    }

    sys_.EnvSet("ANDROID_EMU_SKIP_GPU_CHECKS", "");
}

TEST_F(GpuSelectionTest, AutoModeOnMacEvaluatesAppleSiliconCapabilitiesAndRejectsIntel) {
    sys_.SetOsType(::android::base::OsType::kMac);
    hw_.hw_gpu_mode = "auto";

    const VulkanGpuDeviceInfo apple_m4 = MakeTestVulkanGpu({
        .name = "Apple M4 Pro",
        .vendor_id = 0x106bU,
        .device_id = 0x0001U,
        .device_type = VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU,
        .api_version = VK_MAKE_API_VERSION(0, 1, 3, 290),
        .driver_version = VK_MAKE_API_VERSION(0, 1, 0, 0),
    });

    // Intel Mac always falls back to lavapipe with a warning.
    {
        ScopedMockLog log(absl::MockLogDefault::kIgnoreUnexpected);
        EXPECT_CALL(log, Log(absl::LogSeverity::kWarning, _,
                             AllOf(HasSubstr("Falling back to software rendering:"),
                                   HasSubstr("Intel Mac"), HasSubstr("`-gpu software`"))))
                .Times(1);
        log.StartCapturingLogs();
        const GpuSelection intel_sel = SelectGpuForDevices("", {apple_m4}, false);
        log.StopCapturingLogs();
        EXPECT_EQ(intel_sel.emu_renderer, "lavapipe");
        EXPECT_FALSE(intel_sel.UsesHostGpu());
    }

    // Apple Silicon with capable Vulkan 1.3 GPU selects host.
    const GpuSelection arm_sel = SelectGpuForDevices("", {apple_m4}, true);
    EXPECT_EQ(arm_sel.emu_renderer, "host");
    EXPECT_TRUE(arm_sel.UsesHostGpu());
    ASSERT_TRUE(arm_sel.active_vulkan_gpu.has_value());
    EXPECT_EQ(arm_sel.active_vulkan_gpu->DeviceName(), "Apple M4 Pro");

    // Apple Silicon reporting Vulkan 1.2 falls back to lavapipe.
    VulkanGpuDeviceInfo apple_vk12 = apple_m4;
    apple_vk12.properties.apiVersion = VK_MAKE_API_VERSION(0, 1, 2, 290);
    const GpuSelection vk12_sel = SelectGpuForDevices("", {apple_vk12}, true);
    EXPECT_EQ(vk12_sel.emu_renderer, "lavapipe");
    EXPECT_FALSE(vk12_sel.UsesHostGpu());

    // Compute-only probed GPU on Apple Silicon logs the missing-graphics-queue message, not the
    // KosmicKrisp no-GPU message.
    {
        VulkanGpuDeviceInfo compute_only = apple_m4;
        compute_only.has_graphics_queue_family = false;
        ScopedMockLog log(absl::MockLogDefault::kIgnoreUnexpected);
        EXPECT_CALL(
                log,
                Log(absl::LogSeverity::kWarning, _,
                    AllOf(HasSubstr("None of the 1 probed Vulkan GPU(s) expose a graphics queue."),
                          Not(HasSubstr("KosmicKrisp")))))
                .Times(1);
        log.StartCapturingLogs();
        const GpuSelection compute_sel = SelectGpuForDevices("", {compute_only}, true);
        log.StopCapturingLogs();
        EXPECT_EQ(compute_sel.emu_renderer, "lavapipe");
        EXPECT_FALSE(compute_sel.UsesHostGpu());
    }

#if defined(__APPLE__)
    // Empty host_gpus with default KosmicKrisp ICD surfaces the macOS 26 / Metal 4 warning
    // without recommending MoltenVK.
    {
        sys_.EnvSet("ANDROID_EMU_VK_SELECT_ICD", "");
        ScopedMockLog log(absl::MockLogDefault::kIgnoreUnexpected);
        EXPECT_CALL(log, Log(absl::LogSeverity::kWarning, _,
                             AllOf(HasSubstr("Falling back to software rendering:"),
                                   HasSubstr("KosmicKrisp"), HasSubstr("macOS 26 / Metal 4"),
                                   HasSubstr("Upgrade macOS"), HasSubstr("`-gpu software`"),
                                   Not(HasSubstr("moltenvk")))))
                .Times(1);
        log.StartCapturingLogs();
        const GpuSelection empty_sel = SelectGpuForDevices("", {}, true);
        log.StopCapturingLogs();
        EXPECT_EQ(empty_sel.emu_renderer, "lavapipe");
        EXPECT_FALSE(empty_sel.UsesHostGpu());
    }
#endif
}

TEST_F(GpuSelectionTest, AutoModeEnforcesVulkan13VramAndDeviceLimits) {
    sys_.SetOsType(::android::base::OsType::kLinux);
    hw_.hw_gpu_mode = "auto";

    // Vulkan 1.2 fails auto mode, while explicit -gpu host still selects host.
    VulkanGpuDeviceInfo amd_vk12 = MakeTestVulkanGpu({
        .name = "AMD Radeon RX 6800",
        .vendor_id = 0x1002U,
        .device_id = 0x73bfU,
        .api_version = VK_MAKE_API_VERSION(0, 1, 2, 290),
        .driver_version = VK_MAKE_API_VERSION(0, 24, 0, 0),
    });
    {
        ScopedMockLog log(absl::MockLogDefault::kIgnoreUnexpected);
        EXPECT_CALL(log, Log(absl::LogSeverity::kWarning, _,
                             AllOf(HasSubstr("Falling back to software rendering:"),
                                   HasSubstr("Minimum Vulkan API version required: `1.3.0`"),
                                   HasSubstr("Update your GPU drivers"))))
                .Times(1);
        log.StartCapturingLogs();
        EXPECT_FALSE(SelectGpuForDevices("", {amd_vk12}).UsesHostGpu());
        log.StopCapturingLogs();

        EXPECT_TRUE(SelectGpuForDevices("host", {amd_vk12}).UsesHostGpu());
    }

    // VRAM threshold: 1999 MiB fails with a non-driver-update warning; 2000 MiB passes.
    {
        VulkanGpuDeviceInfo low_vram = MakeCapableNvidiaDevice();
        low_vram.device_local_memory_bytes = (1999_MiB).Bytes();
        ScopedMockLog log(absl::MockLogDefault::kIgnoreUnexpected);
        EXPECT_CALL(log, Log(absl::LogSeverity::kWarning, _,
                             AllOf(HasSubstr("Falling back to software rendering:"),
                                   HasSubstr("1999 MiB"), HasSubstr("at least 2000 MiB"),
                                   Not(HasSubstr("Update your GPU drivers")))))
                .Times(1);
        log.StartCapturingLogs();
        EXPECT_FALSE(SelectGpuForDevices("", {low_vram}).UsesHostGpu());
        log.StopCapturingLogs();

        low_vram.device_local_memory_bytes = (2000_MiB).Bytes();
        EXPECT_TRUE(SelectGpuForDevices("", {low_vram}).UsesHostGpu());
    }

    // Representative device limit check: maxImageDimension2D below 4096 falls back to lavapipe.
    {
        VulkanGpuDeviceInfo low_limit = MakeCapableNvidiaDevice();
        low_limit.properties.limits.maxImageDimension2D = 2048U;
        ScopedMockLog log(absl::MockLogDefault::kIgnoreUnexpected);
        EXPECT_CALL(log,
                    Log(absl::LogSeverity::kWarning, _,
                        AllOf(HasSubstr("Falling back to software rendering:"),
                              HasSubstr("maxImageDimension2D = 2048"), HasSubstr("at least 4096"),
                              Not(HasSubstr("Update your GPU drivers")))))
                .Times(1);
        log.StartCapturingLogs();
        EXPECT_FALSE(SelectGpuForDevices("", {low_limit}).UsesHostGpu());
        log.StopCapturingLogs();

        low_limit.properties.limits.maxImageDimension2D = 4096U;
        EXPECT_TRUE(SelectGpuForDevices("", {low_limit}).UsesHostGpu());
    }

    // Missing swapchain fails auto mode when Vulkan composition is enabled, but passes when
    // disabled (-no-vulkan-composition).
    {
        VulkanGpuDeviceInfo no_swapchain = MakeCapableNvidiaDevice();
        no_swapchain.has_swapchain = false;
        EXPECT_FALSE(SelectGpuForDevices("", {no_swapchain}).UsesHostGpu());
        EXPECT_TRUE(SelectGpu({
                                  .avd = avd_,
                                  .feature_flags = feature_flags_,
                                  .vulkan_composition_enabled = false,
                                  .host_gpus = {no_swapchain},
                                  .selected_host_gpu = no_swapchain,
                              })
                            .UsesHostGpu());
    }

    // Compute-only devices report the probed count and fall back to lavapipe.
    {
        VulkanGpuDeviceInfo compute_only = MakeCapableNvidiaDevice();
        compute_only.has_graphics_queue_family = false;
        ScopedMockLog log(absl::MockLogDefault::kIgnoreUnexpected);
        EXPECT_CALL(log, Log(absl::LogSeverity::kWarning, _,
                             AllOf(HasSubstr("Falling back to software rendering:"),
                                   HasSubstr("None of the 2 probed Vulkan GPU(s) expose a graphics "
                                             "queue."))))
                .Times(1);
        log.StartCapturingLogs();
        EXPECT_FALSE(SelectGpuForDevices("", {compute_only, compute_only}).UsesHostGpu());
        log.StopCapturingLogs();
    }

    // Empty host_gpus logs the generic no-GPU warning with driver update advice.
    {
        ScopedMockLog log(absl::MockLogDefault::kIgnoreUnexpected);
        EXPECT_CALL(log,
                    Log(absl::LogSeverity::kWarning, _,
                        AllOf(HasSubstr("Falling back to software rendering:"),
                              HasSubstr("Could not detect a Vulkan-capable host GPU."),
                              HasSubstr("Update your GPU drivers"), HasSubstr("`-gpu software`"))))
                .Times(1);
        log.StartCapturingLogs();
        EXPECT_FALSE(SelectGpuForDevices("", {}).UsesHostGpu());
        log.StopCapturingLogs();
    }
}

TEST_F(GpuSelectionTest, AutoModeSkipsGuestAngleDriverFloorsWhenGuestAngleDisabled) {
    using S = android_studio::EmulatorFeatureFlagState;
    sys_.SetOsType(::android::base::OsType::kLinux);
    hw_.hw_gpu_mode = "auto";
    feature_flags_.SetEnabledOverride(S::GUEST_ANGLE, false);

    // Vulkan 1.3 GPU passes even with older NVIDIA driver and no GuestAngle extensions.
    VulkanGpuDeviceInfo legacy_vk13 = MakeCapableNvidiaDevice(535U, 0U);
    legacy_vk13.has_external_memory = false;
    legacy_vk13.has_swapchain = false;
    legacy_vk13.has_sampler_ycbcr_conversion = false;
    EXPECT_TRUE(SelectGpuForDevices("", {legacy_vk13}).UsesHostGpu());

    // Vulkan 1.2 still fails auto mode's min_vulkan_minor=3 floor.
    VulkanGpuDeviceInfo legacy_vk12 = legacy_vk13;
    legacy_vk12.properties.apiVersion = VK_MAKE_API_VERSION(0, 1, 2, 290);
    EXPECT_FALSE(SelectGpuForDevices("", {legacy_vk12}).UsesHostGpu());

    // Empty host_gpus still falls back to lavapipe.
    EXPECT_FALSE(SelectGpuForDevices("", {}).UsesHostGpu());
}

TEST_F(GpuSelectionTest, EvaluateHostVulkanDriverEnforcesCapabilitiesAndVendorDriverFloors) {
    const HostGpuRequirements explicit_reqs =
            HostGpuRequirements::ForExplicitHostMode(feature_flags_,
                                                     /*vulkan_composition_enabled=*/true);
    EXPECT_TRUE(explicit_reqs.guest_angle_enabled);
    EXPECT_TRUE(explicit_reqs.vulkan_swapchain_enabled);
    EXPECT_FALSE(explicit_reqs.reject_software_device);
    EXPECT_EQ(explicit_reqs.min_vulkan_minor, 0U);
    EXPECT_EQ(explicit_reqs.min_device_local_memory.Bytes(), 0ULL);

    // Capable NVIDIA >= 553.35 passes; 553.34 fails with formatted driver version floor.
    const HostGpuDriverEvaluation ok_nvidia =
            EvaluateHostVulkanDriver(MakeCapableNvidiaDevice(553U, 35U), "Pixel_9",
                                     ::android::base::OsType::kLinux, explicit_reqs);
    EXPECT_EQ(ok_nvidia.status, HostGpuDriverStatus::kSupported);
    EXPECT_EQ(ok_nvidia.vendor, GpuVendor::kNvidia);

    const HostGpuDriverEvaluation old_nvidia =
            EvaluateHostVulkanDriver(MakeCapableNvidiaDevice(553U, 34U), "Pixel_9",
                                     ::android::base::OsType::kLinux, explicit_reqs);
    EXPECT_EQ(old_nvidia.status, HostGpuDriverStatus::kUnsupportedDriverOrApi);
    EXPECT_THAT(old_nvidia.user_message, HasSubstr("Minimum driver version required: `553.35.0`"));

    // Windows AMD requires Vulkan >= 1.3.0; Windows Intel requires Vulkan >= 1.3.240.
    VulkanGpuDeviceInfo win_amd = MakeTestVulkanGpu({
        .name = "AMD Radeon RX 6800",
        .vendor_id = 0x1002U,
        .device_id = 0x73bfU,
        .api_version = VK_MAKE_API_VERSION(0, 1, 2, 290),
        .driver_version = VK_MAKE_API_VERSION(0, 24, 1, 0),
    });
    EXPECT_EQ(EvaluateHostVulkanDriver(win_amd, "Pixel_9", ::android::base::OsType::kWindows,
                                       explicit_reqs)
                      .status,
              HostGpuDriverStatus::kUnsupportedDriverOrApi);
    win_amd.properties.apiVersion = VK_MAKE_API_VERSION(0, 1, 3, 0);
    const HostGpuDriverEvaluation ok_amd = EvaluateHostVulkanDriver(
            win_amd, "Pixel_9", ::android::base::OsType::kWindows, explicit_reqs);
    EXPECT_EQ(ok_amd.status, HostGpuDriverStatus::kSupported);
    EXPECT_EQ(ok_amd.vendor, GpuVendor::kAmd);

    VulkanGpuDeviceInfo win_intel = MakeTestVulkanGpu({
        .name = "Intel(R) Arc(TM) A770",
        .vendor_id = 0x8086U,
        .device_id = 0x56a0U,
        .api_version = VK_MAKE_API_VERSION(0, 1, 3, 239),
        .driver_version = VK_MAKE_API_VERSION(0, 31, 0, 101),
    });
    EXPECT_EQ(EvaluateHostVulkanDriver(win_intel, "Pixel_9", ::android::base::OsType::kWindows,
                                       explicit_reqs)
                      .status,
              HostGpuDriverStatus::kUnsupportedDriverOrApi);
    win_intel.properties.apiVersion = VK_MAKE_API_VERSION(0, 1, 3, 240);
    const HostGpuDriverEvaluation ok_intel = EvaluateHostVulkanDriver(
            win_intel, "Pixel_9", ::android::base::OsType::kWindows, explicit_reqs);
    EXPECT_EQ(ok_intel.status, HostGpuDriverStatus::kSupported);
    EXPECT_EQ(ok_intel.vendor, GpuVendor::kIntel);

    // Higher min_vulkan_minor (e.g. 1.4.0) does not inherit Windows Intel's 1.3.240 patch floor.
    HostGpuRequirements vk14_reqs = explicit_reqs;
    vk14_reqs.min_vulkan_minor = 4U;
    win_intel.properties.apiVersion = VK_MAKE_API_VERSION(0, 1, 4, 0);
    EXPECT_EQ(EvaluateHostVulkanDriver(win_intel, "Pixel_9", ::android::base::OsType::kWindows,
                                       vk14_reqs)
                      .status,
              HostGpuDriverStatus::kSupported);

    // Linux AMD RADV VANGOGH is explicitly rejected without falsely blaming API or driver floors.
    const VulkanGpuDeviceInfo linux_vangogh = MakeTestVulkanGpu({
        .name = "AMD Custom GPU 0405 (RADV VANGOGH)",
        .vendor_id = 0x1002U,
        .device_id = 0x0405U,
        .device_type = VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU,
        .api_version = VK_MAKE_API_VERSION(0, 1, 3, 250),
        .driver_version = VK_MAKE_API_VERSION(0, 24, 1, 0),
    });
    const HostGpuDriverEvaluation vangogh_auto_eval = EvaluateHostVulkanDriver(
            linux_vangogh, "Pixel_9", ::android::base::OsType::kLinux,
            HostGpuRequirements::ForAutoMode(feature_flags_, /*vulkan_composition_enabled=*/true));
    EXPECT_EQ(vangogh_auto_eval.status, HostGpuDriverStatus::kUnsupportedDriverOrApi);
    EXPECT_THAT(vangogh_auto_eval.user_message,
                Not(HasSubstr("Minimum Vulkan API version required")));
    EXPECT_THAT(vangogh_auto_eval.user_message, Not(HasSubstr("Minimum driver version required")));

    // Missing extensions / features and -no-vulkan-composition / -feature -GuestAngle overrides.
    VulkanGpuDeviceInfo missing_caps = MakeCapableNvidiaDevice(553U, 35U);
    missing_caps.has_sampler_ycbcr_conversion = false;
    EXPECT_EQ(EvaluateHostVulkanDriver(missing_caps, "Pixel_9", ::android::base::OsType::kLinux,
                                       explicit_reqs)
                      .status,
              HostGpuDriverStatus::kMissingYcbcrConversion);

    missing_caps.has_swapchain = false;
    EXPECT_EQ(EvaluateHostVulkanDriver(missing_caps, "Pixel_9", ::android::base::OsType::kLinux,
                                       explicit_reqs)
                      .status,
              HostGpuDriverStatus::kMissingSwapchain);
    EXPECT_EQ(
            EvaluateHostVulkanDriver(missing_caps, "Pixel_9", ::android::base::OsType::kLinux,
                                     HostGpuRequirements::ForExplicitHostMode(
                                             feature_flags_, /*vulkan_composition_enabled=*/false))
                    .status,
            HostGpuDriverStatus::kMissingYcbcrConversion);

    missing_caps.has_external_memory = false;
    EXPECT_EQ(EvaluateHostVulkanDriver(missing_caps, "Pixel_9", ::android::base::OsType::kLinux,
                                       explicit_reqs)
                      .status,
              HostGpuDriverStatus::kMissingExternalMemory);

    ::android::goldfish::FeatureFlags no_guest_angle_flags = feature_flags_;
    no_guest_angle_flags.SetEnabledOverride(android_studio::EmulatorFeatureFlagState::GUEST_ANGLE,
                                            false);
    EXPECT_EQ(EvaluateHostVulkanDriver(
                      missing_caps, "Pixel_9", ::android::base::OsType::kLinux,
                      HostGpuRequirements::ForExplicitHostMode(no_guest_angle_flags,
                                                               /*vulkan_composition_enabled=*/true))
                      .status,
              HostGpuDriverStatus::kSupported);
}

TEST_F(GpuSelectionTest, EvaluateHostVulkanDriverEnforcesAutoModeRequirements) {
    const HostGpuRequirements auto_reqs =
            HostGpuRequirements::ForAutoMode(feature_flags_, /*vulkan_composition_enabled=*/true);
    const HostGpuRequirements explicit_reqs = HostGpuRequirements::ForExplicitHostMode(
            feature_flags_, /*vulkan_composition_enabled=*/true);

    // 1. Software rasterizers (CPU deviceType or llvmpipe name) are rejected in auto mode but
    // allowed in explicit host mode.
    {
        const VulkanGpuDeviceInfo host_llvmpipe = MakeTestVulkanGpu({
            .name = "llvmpipe (LLVM 21.1.8, 256 bits)",
            .vendor_id = 0x10005U,
            .device_type = VK_PHYSICAL_DEVICE_TYPE_CPU,
        });
        const HostGpuDriverEvaluation auto_eval = EvaluateHostVulkanDriver(
                host_llvmpipe, "Pixel_9", ::android::base::OsType::kLinux, auto_reqs);
        EXPECT_EQ(auto_eval.status, HostGpuDriverStatus::kSoftwareDevice);
        EXPECT_THAT(auto_eval.user_message, HasSubstr("software rasterizer."));
        EXPECT_EQ(EvaluateHostVulkanDriver(host_llvmpipe, "Pixel_9",
                                           ::android::base::OsType::kLinux, explicit_reqs)
                          .status,
                  HostGpuDriverStatus::kSupported);

        VulkanGpuDeviceInfo mesa_llvmpipe = host_llvmpipe;
        mesa_llvmpipe.properties.deviceType = VK_PHYSICAL_DEVICE_TYPE_OTHER;
        SetVulkanDeviceName(mesa_llvmpipe, "Mesa llvmpipe");
        EXPECT_EQ(EvaluateHostVulkanDriver(mesa_llvmpipe, "Pixel_9",
                                           ::android::base::OsType::kLinux, auto_reqs)
                          .status,
                  HostGpuDriverStatus::kSoftwareDevice);

        VulkanGpuDeviceInfo host_swiftshader = host_llvmpipe;
        SetVulkanDeviceName(host_swiftshader, "SwiftShader Device (Subzero)");
        EXPECT_EQ(EvaluateHostVulkanDriver(host_swiftshader, "Pixel_9",
                                           ::android::base::OsType::kLinux, auto_reqs)
                          .status,
                  HostGpuDriverStatus::kSoftwareDevice);
    }

    // 2. Auto mode enforces Vulkan 1.3.0 across all OSes/vendors, reporting only the failing
    // floor(s) — or both when both API and driver versions fail simultaneously.
    {
        const VulkanGpuDeviceInfo linux_amd_vk12 = MakeTestVulkanGpu({
            .name = "AMD Radeon RX 6800",
            .vendor_id = 0x1002U,
            .device_id = 0x73bfU,
            .api_version = VK_MAKE_API_VERSION(0, 1, 2, 290),
            .driver_version = VK_MAKE_API_VERSION(0, 24, 1, 0),
            .vram = 8_GiB,
        });

        const HostGpuDriverEvaluation vk12_eval = EvaluateHostVulkanDriver(
                linux_amd_vk12, "Pixel_9", ::android::base::OsType::kLinux, auto_reqs);
        EXPECT_EQ(vk12_eval.status, HostGpuDriverStatus::kUnsupportedDriverOrApi);
        EXPECT_THAT(vk12_eval.user_message,
                    HasSubstr("Minimum Vulkan API version required: `1.3.0`."));
        EXPECT_THAT(vk12_eval.user_message, Not(HasSubstr("Minimum driver version required")));
        EXPECT_EQ(EvaluateHostVulkanDriver(linux_amd_vk12, "Pixel_9",
                                           ::android::base::OsType::kLinux, explicit_reqs)
                          .status,
                  HostGpuDriverStatus::kSupported);

        const HostGpuDriverEvaluation old_nvidia =
                EvaluateHostVulkanDriver(MakeCapableNvidiaDevice(553U, 34U), "Pixel_9",
                                         ::android::base::OsType::kLinux, auto_reqs);
        EXPECT_EQ(old_nvidia.status, HostGpuDriverStatus::kUnsupportedDriverOrApi);
        EXPECT_THAT(old_nvidia.user_message,
                    HasSubstr("Minimum driver version required: `553.35.0`."));
        EXPECT_THAT(old_nvidia.user_message, Not(HasSubstr("Minimum Vulkan API version required")));

        VulkanGpuDeviceInfo old_nvidia_vk12 = MakeCapableNvidiaDevice(553U, 34U);
        old_nvidia_vk12.properties.apiVersion = VK_MAKE_API_VERSION(0, 1, 2, 250);
        const HostGpuDriverEvaluation both_too_old = EvaluateHostVulkanDriver(
                old_nvidia_vk12, "Pixel_9", ::android::base::OsType::kLinux, auto_reqs);
        EXPECT_EQ(both_too_old.status, HostGpuDriverStatus::kUnsupportedDriverOrApi);
        EXPECT_THAT(both_too_old.user_message,
                    AllOf(HasSubstr("Minimum Vulkan API version required: `1.3.0`."),
                          HasSubstr("Minimum driver version required: `553.35.0`.")));
    }

    // 3. Auto mode requires >= 2000 MiB device-local memory.
    {
        const VulkanGpuDeviceInfo low_vram = MakeTestVulkanGpu({.vram = 1999_MiB});
        const HostGpuDriverEvaluation low_eval = EvaluateHostVulkanDriver(
                low_vram, "Pixel_9", ::android::base::OsType::kLinux, auto_reqs);
        EXPECT_EQ(low_eval.status, HostGpuDriverStatus::kInsufficientMemory);
        EXPECT_THAT(low_eval.user_message,
                    HasSubstr("has 1999 MiB of device-local memory; at least 2000 MiB is "
                              "required."));

        const VulkanGpuDeviceInfo min_vram = MakeTestVulkanGpu({.vram = 2000_MiB});
        EXPECT_EQ(EvaluateHostVulkanDriver(min_vram, "Pixel_9", ::android::base::OsType::kLinux,
                                           auto_reqs)
                          .status,
                  HostGpuDriverStatus::kSupported);
    }

    // 4. Auto mode requires >= 4096 for image, framebuffer, and allocation limits (4095 fails,
    // 4096 passes).
    {
        struct LimitCase {
            std::string_view name;
            uint32_t VkPhysicalDeviceLimits::* field;
        };
        constexpr LimitCase kCases[] = {
            {"maxImageDimension2D", &VkPhysicalDeviceLimits::maxImageDimension2D},
            {"maxFramebufferWidth", &VkPhysicalDeviceLimits::maxFramebufferWidth},
            {"maxFramebufferHeight", &VkPhysicalDeviceLimits::maxFramebufferHeight},
            {"maxMemoryAllocationCount", &VkPhysicalDeviceLimits::maxMemoryAllocationCount},
        };
        for (const LimitCase& c : kCases) {
            SCOPED_TRACE(c.name);
            VulkanGpuDeviceInfo below = MakeCapableNvidiaDevice();
            below.properties.limits.*c.field = 4095U;
            const HostGpuDriverEvaluation eval = EvaluateHostVulkanDriver(
                    below, "Pixel_9", ::android::base::OsType::kLinux, auto_reqs);
            EXPECT_EQ(eval.status, HostGpuDriverStatus::kInsufficientDeviceLimits);
            EXPECT_THAT(eval.user_message, HasSubstr(std::string("reports ") + std::string(c.name) +
                                                     " = 4095; at least 4096 is required."));

            VulkanGpuDeviceInfo at_floor = MakeCapableNvidiaDevice();
            at_floor.properties.limits.*c.field = 4096U;
            EXPECT_EQ(EvaluateHostVulkanDriver(at_floor, "Pixel_9", ::android::base::OsType::kLinux,
                                               auto_reqs)
                              .status,
                      HostGpuDriverStatus::kSupported);
        }
    }

    // 5. With GuestAngle disabled, auto mode skips GuestAngle extension/driver checks but still
    // enforces software-device, min_vulkan_minor, VRAM, and device-limit checks.
    {
        FeatureFlags no_guest_angle = feature_flags_;
        no_guest_angle.SetEnabledOverride(android_studio::EmulatorFeatureFlagState::GUEST_ANGLE,
                                          false);
        const HostGpuRequirements no_angle_auto = HostGpuRequirements::ForAutoMode(
                no_guest_angle, /*vulkan_composition_enabled=*/true);

        VulkanGpuDeviceInfo legacy_gpu = MakeCapableNvidiaDevice(553U, 34U);
        legacy_gpu.has_external_memory = false;
        legacy_gpu.has_swapchain = false;
        legacy_gpu.has_sampler_ycbcr_conversion = false;
        EXPECT_EQ(EvaluateHostVulkanDriver(legacy_gpu, "Pixel_9", ::android::base::OsType::kLinux,
                                           no_angle_auto)
                          .status,
                  HostGpuDriverStatus::kSupported);

        VulkanGpuDeviceInfo legacy_vk12 = legacy_gpu;
        legacy_vk12.properties.apiVersion = VK_MAKE_API_VERSION(0, 1, 2, 250);
        EXPECT_EQ(EvaluateHostVulkanDriver(legacy_vk12, "Pixel_9", ::android::base::OsType::kLinux,
                                           no_angle_auto)
                          .status,
                  HostGpuDriverStatus::kUnsupportedDriverOrApi);

        legacy_gpu.device_local_memory_bytes = (1000_MiB).Bytes();
        EXPECT_EQ(EvaluateHostVulkanDriver(legacy_gpu, "Pixel_9", ::android::base::OsType::kLinux,
                                           no_angle_auto)
                          .status,
                  HostGpuDriverStatus::kInsufficientMemory);
    }

    // 6. ShouldSkipGpuChecks reads ANDROID_EMU_SKIP_GPU_CHECKS=1.
    EXPECT_FALSE(ShouldSkipGpuChecks());
    sys_.EnvSet("ANDROID_EMU_SKIP_GPU_CHECKS", "1");
    EXPECT_TRUE(ShouldSkipGpuChecks());
    sys_.EnvSet("ANDROID_EMU_SKIP_GPU_CHECKS", "");
}

}  // namespace goldfish::gpu::test
