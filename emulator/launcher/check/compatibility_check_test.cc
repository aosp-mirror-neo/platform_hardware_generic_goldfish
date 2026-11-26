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

#include "emulator/launcher/check/compatibility_check.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <cstdint>
#include <iostream>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/cleanup/cleanup.h"
#include "absl/status/status.h"
#include "absl/status/status_matchers.h"
#include "absl/synchronization/mutex.h"
#include "absl/time/clock.h"
#include "absl/time/time.h"

#include "android/base/studio_log_sink.h"
#include "android/base/system.h"
#include "android/base/testing/test_system.h"
#include "android/cmdline_definitions.h"
#include "android/goldfish/device_type.h"
#include "android/goldfish/feature_flags.h"
#include "android/goldfish/mock_avd.h"
#include "android/status/status_matcher_macros.h"
#include "emulator/launcher/check/checks_internal.h"
#include "emulator/launcher/gpu_info.h"
#include "emulator/launcher/gpu_selection.h"
#include "emulator/launcher/testing/gpu_test_helpers.h"
#include "goldfish/metrics/metrics_reporter.h"
#include "goldfish/metrics/studio_stats_wrapper.h"
#include "goldfish/metrics/testing/fake_metrics_writer.h"
#include "goldfish/storage/storage_capacity.h"

namespace android::goldfish {
namespace {

using ::absl_testing::StatusIs;
using ::android::base::operator""_MiB;
using ::testing::HasSubstr;
using ::testing::IsEmpty;
using ::testing::NiceMock;
using ::testing::Return;

using CompatInfo = android_studio::EmulatorCompatibilityInfo;
using ::goldfish::gpu::VulkanGpuDeviceInfo;
using ::goldfish::gpu::testing::MakeTestVulkanGpu;
using ::goldfish::gpu::testing::PackNvidiaDriverVersion;
using ::goldfish::metrics::testing::FakeMetricsWriter;

VulkanGpuDeviceInfo MakeGpuInfo(std::string_view name, uint32_t vendor_id, uint32_t api_version,
                                uint32_t driver_version, uint64_t vram_mib = 8192ULL,
                                uint32_t max_allocs = 8192U) {
    return MakeTestVulkanGpu({
        .name = name,
        .vendor_id = vendor_id,
        .api_version = api_version,
        .driver_version = driver_version,
        .vram = vram_mib * 1_MiB,
        .max_memory_allocation_count = max_allocs,
    });
}

class DelayedMetricsWriter : public FakeMetricsWriter {
  public:
    explicit DelayedMetricsWriter(absl::Duration write_delay) : write_delay_(write_delay) {}

    void Write(::goldfish::metrics::MetricsEvent event) override {
        absl::SleepFor(write_delay_);
        FakeMetricsWriter::Write(std::move(event));
    }

  private:
    absl::Duration write_delay_;
};

class CompatibilityCheckTest : public ::testing::Test {
  protected:
    CompatibilityCheckTest()
            : sys_("")
            , feature_flags_(FeatureFlags::CreateForTesting({
                  android_studio::EmulatorFeatureFlagState::GUEST_ANGLE,
              })) {
        sys_.SetOsType(android::base::OsType::kLinux);
        sys_.SetCpuCoreCount(8);
        ON_CALL(avd_, Name()).WillByDefault(Return("Pixel_9_API_36"));
        ON_CALL(avd_, GetDeviceType()).WillByDefault(Return(DeviceType::kPhone));
        ON_CALL(avd_, ApiLevel()).WillByDefault(Return(36));
        ON_CALL(avd_, Arch()).WillByDefault(Return(Avd::CpuArchitecture::kArm));
    }

    CompatibilityContext DefaultContext() const {
        return {
            .avd = avd_,
            .opts = opts_,
            .feature_flags = feature_flags_,
            .gpu_selection = {.emu_renderer = "lavapipe"},
            .host = HostEnvironmentProbes::Default(),
        };
    }

    android::base::TestSystem sys_;
    NiceMock<MockAvd> avd_;
    AndroidOptions opts_{};
    FeatureFlags feature_flags_;
};

TEST_F(CompatibilityCheckTest, HealthySystemProducesNoIssues) {
    auto ctx = DefaultContext();
    EXPECT_THAT(EvaluateAvdCompatibility(ctx), IsEmpty());
}

TEST_F(CompatibilityCheckTest, HardwareGpuCheckSoftwareVsXrAndMacOs) {
    // Skip env var emits GPU_CHECK_SKIP warning.
    {
        sys_.EnvSet("ANDROID_EMU_SKIP_GPU_CHECKS", "1");
        const auto issues = internal::CheckHardwareGpu(DefaultContext());
        sys_.EnvSet("ANDROID_EMU_SKIP_GPU_CHECKS", "");
        ASSERT_EQ(issues.size(), 1U);
        EXPECT_EQ(issues[0].severity, CompatibilitySeverity::kWarning);
        EXPECT_EQ(issues[0].check, CompatInfo::AVD_COMPATIBILITY_CHECK_GPU_CHECK_SKIP);
    }

    // Non-XR AVD running lavapipe (including auto fallback) emits no compatibility issue.
    {
        auto ctx = DefaultContext();
        ctx.gpu_selection.emu_renderer = "lavapipe";
        EXPECT_THAT(internal::CheckHardwareGpu(ctx), IsEmpty());
    }

    // XR AVD forced onto lavapipe fails with GPU_CHECK_DISABLED.
    {
        ON_CALL(avd_, GetDeviceType()).WillByDefault(Return(DeviceType::kXr));
        auto ctx = DefaultContext();
        ctx.gpu_selection.emu_renderer = "lavapipe";
        const auto issues = internal::CheckHardwareGpu(ctx);
        ASSERT_EQ(issues.size(), 1U);
        EXPECT_EQ(issues[0].severity, CompatibilitySeverity::kError);
        EXPECT_EQ(issues[0].check, CompatInfo::AVD_COMPATIBILITY_CHECK_GPU_CHECK_DISABLED);
    }

    // Mac Intel on XR fails; Apple Silicon on XR succeeds.
    {
        sys_.SetOsType(android::base::OsType::kMac);
        ON_CALL(avd_, GetDeviceType()).WillByDefault(Return(DeviceType::kXr));
        auto ctx = DefaultContext();
        ctx.gpu_selection.emu_renderer = "host";
        ctx.host.is_apple_silicon = false;
        const auto issues = internal::CheckHardwareGpu(ctx);
        ASSERT_EQ(issues.size(), 1U);
        EXPECT_EQ(issues[0].severity, CompatibilitySeverity::kError);
        EXPECT_EQ(issues[0].metrics_details, "MacIntel on Xr");

        ctx.host.is_apple_silicon = true;
        EXPECT_THAT(internal::CheckHardwareGpu(ctx), IsEmpty());
    }
}

TEST_F(CompatibilityCheckTest, HardwareGpuCheckVulkanExtensionsAndDriverThresholds) {
    sys_.SetOsType(android::base::OsType::kWindows);

    // Disabling GuestAngle skips Vulkan capability checks even without a probed host GPU.
    {
        FeatureFlags no_angle_flags = feature_flags_;
        no_angle_flags.SetEnabledOverride(android_studio::EmulatorFeatureFlagState::GUEST_ANGLE,
                                          false);
        auto ctx = DefaultContext();
        CompatibilityContext custom_ctx{
            .avd = avd_,
            .opts = opts_,
            .feature_flags = no_angle_flags,
            .gpu_selection = {.emu_renderer = "host", .selected_host_gpu = std::nullopt},
            .host = ctx.host,
        };
        EXPECT_THAT(internal::CheckHardwareGpu(custom_ctx), IsEmpty());
    }

    // Missing host GPU -> NO_VULKAN error.
    {
        auto ctx = DefaultContext();
        ctx.gpu_selection.emu_renderer = "host";
        ctx.gpu_selection.selected_host_gpu = std::nullopt;
        const auto issues = internal::CheckHardwareGpu(ctx);
        ASSERT_EQ(issues.size(), 1U);
        EXPECT_EQ(issues[0].severity, CompatibilitySeverity::kError);
        EXPECT_EQ(issues[0].check, CompatInfo::AVD_COMPATIBILITY_CHECK_GPU_CHECK_NO_VULKAN);
    }

    // Missing external memory, swapchain (unless -no-vulkan-composition), and YCbCr conversion.
    {
        auto ctx = DefaultContext();
        ctx.gpu_selection.emu_renderer = "host";
        auto gpu = MakeGpuInfo("NVIDIA RTX 4080", 0x10deU, VK_MAKE_API_VERSION(0, 1, 3, 250),
                               PackNvidiaDriverVersion(553U, 35U));
        gpu.has_external_memory = false;
        ctx.gpu_selection.selected_host_gpu = gpu;
        auto issues = internal::CheckHardwareGpu(ctx);
        ASSERT_EQ(issues.size(), 1U);
        EXPECT_THAT(issues[0].user_message, HasSubstr("external memory"));

        gpu.has_external_memory = true;
        gpu.has_swapchain = false;
        ctx.gpu_selection.selected_host_gpu = gpu;
        issues = internal::CheckHardwareGpu(ctx);
        ASSERT_EQ(issues.size(), 1U);
        EXPECT_THAT(issues[0].user_message, HasSubstr("VulkanNativeSwapchain"));

        AndroidOptions no_vk_comp_opts = opts_;
        no_vk_comp_opts.no_vulkan_composition = true;
        CompatibilityContext no_vk_comp_ctx{
            .avd = avd_,
            .opts = no_vk_comp_opts,
            .feature_flags = feature_flags_,
            .gpu_selection = {.emu_renderer = "host", .selected_host_gpu = gpu},
            .host = ctx.host,
        };
        EXPECT_THAT(internal::CheckHardwareGpu(no_vk_comp_ctx), IsEmpty());

        gpu.has_swapchain = true;
        gpu.has_sampler_ycbcr_conversion = false;
        ctx.gpu_selection.selected_host_gpu = gpu;
        issues = internal::CheckHardwareGpu(ctx);
        ASSERT_EQ(issues.size(), 1U);
        EXPECT_THAT(issues[0].user_message, HasSubstr("YCbCr"));
    }

    // NVIDIA 553.34 fails, 553.35 passes.
    {
        auto ctx = DefaultContext();
        ctx.gpu_selection.emu_renderer = "host";
        ctx.gpu_selection.selected_host_gpu =
                MakeGpuInfo("RTX 4080", 0x10deU, VK_MAKE_API_VERSION(0, 1, 3, 250),
                            PackNvidiaDriverVersion(553U, 34U));
        const auto issues = internal::CheckHardwareGpu(ctx);
        ASSERT_EQ(issues.size(), 1U);
        EXPECT_EQ(issues[0].severity, CompatibilitySeverity::kError);
        EXPECT_EQ(issues[0].check,
                  CompatInfo::AVD_COMPATIBILITY_CHECK_GPU_CHECK_UNSUPPORTED_VULKAN_VERSION);
        EXPECT_THAT(issues[0].user_message, HasSubstr("553.35.0"));

        ctx.gpu_selection.selected_host_gpu =
                MakeGpuInfo("RTX 4080", 0x10deU, VK_MAKE_API_VERSION(0, 1, 3, 250),
                            PackNvidiaDriverVersion(553U, 35U));
        EXPECT_THAT(internal::CheckHardwareGpu(ctx), IsEmpty());
    }

    // Windows AMD Vulkan < 1.3.0 fails, >= 1.3.0 passes.
    {
        auto ctx = DefaultContext();
        ctx.gpu_selection.emu_renderer = "host";
        ctx.gpu_selection.selected_host_gpu =
                MakeGpuInfo("Radeon RX 7800", 0x1002U, VK_MAKE_API_VERSION(0, 1, 2, 250),
                            VK_MAKE_API_VERSION(0, 24, 1, 0));
        EXPECT_EQ(internal::CheckHardwareGpu(ctx).size(), 1U);

        ctx.gpu_selection.selected_host_gpu =
                MakeGpuInfo("Radeon RX 7800", 0x1002U, VK_MAKE_API_VERSION(0, 1, 3, 0),
                            VK_MAKE_API_VERSION(0, 24, 1, 0));
        EXPECT_THAT(internal::CheckHardwareGpu(ctx), IsEmpty());
    }

    // Windows Intel Vulkan < 1.3.240 fails, >= 1.3.240 passes.
    {
        auto ctx = DefaultContext();
        ctx.gpu_selection.emu_renderer = "host";
        ctx.gpu_selection.selected_host_gpu =
                MakeGpuInfo("Arc A770", 0x8086U, VK_MAKE_API_VERSION(0, 1, 3, 239),
                            VK_MAKE_API_VERSION(0, 31, 0, 101));
        EXPECT_EQ(internal::CheckHardwareGpu(ctx).size(), 1U);

        ctx.gpu_selection.selected_host_gpu =
                MakeGpuInfo("Arc A770", 0x8086U, VK_MAKE_API_VERSION(0, 1, 3, 240),
                            VK_MAKE_API_VERSION(0, 31, 0, 101));
        EXPECT_THAT(internal::CheckHardwareGpu(ctx), IsEmpty());
    }

    // Linux RADV VANGOGH fails.
    {
        sys_.SetOsType(android::base::OsType::kLinux);
        auto ctx = DefaultContext();
        ctx.gpu_selection.emu_renderer = "host";
        ctx.gpu_selection.selected_host_gpu =
                MakeGpuInfo("AMD Custom GPU 0405 (RADV VANGOGH)", 0x1002U,
                            VK_MAKE_API_VERSION(0, 1, 3, 250), VK_MAKE_API_VERSION(0, 24, 0, 0));
        const auto issues = internal::CheckHardwareGpu(ctx);
        ASSERT_EQ(issues.size(), 1U);
        EXPECT_EQ(issues[0].severity, CompatibilitySeverity::kError);
    }
}

TEST_F(CompatibilityCheckTest, HardwareGpuCheckXrVramVendorAndMaxAllocations) {
    sys_.SetOsType(android::base::OsType::kLinux);

    // Non-XR phone warns when maxMemoryAllocationCount < 4096.
    {
        ON_CALL(avd_, GetDeviceType()).WillByDefault(Return(DeviceType::kPhone));
        auto ctx = DefaultContext();
        ctx.gpu_selection.emu_renderer = "host";
        ctx.gpu_selection.selected_host_gpu =
                MakeGpuInfo("NVIDIA RTX 4080", 0x10deU, VK_MAKE_API_VERSION(0, 1, 3, 250),
                            PackNvidiaDriverVersion(553U, 35U), /*vram_mib=*/8192ULL,
                            /*max_allocs=*/2048U);
        const auto issues = internal::CheckHardwareGpu(ctx);
        ASSERT_EQ(issues.size(), 1U);
        EXPECT_EQ(issues[0].severity, CompatibilitySeverity::kWarning);
        EXPECT_THAT(issues[0].user_message, HasSubstr("suggested: 4096"));
    }

    ON_CALL(avd_, GetDeviceType()).WillByDefault(Return(DeviceType::kXr));

    // NVIDIA XR VRAM: < 2000 MiB Error, < 4000 MiB Warning.
    {
        auto ctx = DefaultContext();
        ctx.gpu_selection.emu_renderer = "host";
        ctx.gpu_selection.selected_host_gpu =
                MakeGpuInfo("NVIDIA RTX 4080", 0x10deU, VK_MAKE_API_VERSION(0, 1, 3, 250),
                            PackNvidiaDriverVersion(553U, 35U), /*vram_mib=*/1500ULL,
                            /*max_allocs=*/4096U);
        auto issues = internal::CheckHardwareGpu(ctx);
        ASSERT_EQ(issues.size(), 1U);
        EXPECT_EQ(issues[0].severity, CompatibilitySeverity::kError);
        EXPECT_THAT(issues[0].user_message, HasSubstr("minimum required: 2000 MB"));

        ctx.gpu_selection.selected_host_gpu =
                MakeGpuInfo("NVIDIA RTX 4080", 0x10deU, VK_MAKE_API_VERSION(0, 1, 3, 250),
                            PackNvidiaDriverVersion(553U, 35U), /*vram_mib=*/3000ULL,
                            /*max_allocs=*/4096U);
        issues = internal::CheckHardwareGpu(ctx);
        ASSERT_EQ(issues.size(), 1U);
        EXPECT_EQ(issues[0].severity, CompatibilitySeverity::kWarning);
        EXPECT_THAT(issues[0].user_message, HasSubstr("below the suggested level (4000 MB)"));
    }

    // AMD XR VRAM: < 4000 MiB Error, < 8000 MiB Warning, + maxMemoryAllocationCount < 8192 Warning.
    {
        auto ctx = DefaultContext();
        ctx.gpu_selection.emu_renderer = "host";
        ctx.gpu_selection.selected_host_gpu = MakeGpuInfo(
                "AMD Radeon RX 6600", 0x1002U, VK_MAKE_API_VERSION(0, 1, 3, 250),
                VK_MAKE_API_VERSION(0, 24, 0, 0), /*vram_mib=*/3500ULL, /*max_allocs=*/8192U);
        auto issues = internal::CheckHardwareGpu(ctx);
        ASSERT_EQ(issues.size(), 1U);
        EXPECT_EQ(issues[0].severity, CompatibilitySeverity::kError);
        EXPECT_EQ(issues[0].check,
                  CompatInfo::AVD_COMPATIBILITY_CHECK_GPU_CHECK_INSUFFICIENT_MEMORY);

        ctx.gpu_selection.selected_host_gpu = MakeGpuInfo(
                "AMD Radeon RX 6600", 0x1002U, VK_MAKE_API_VERSION(0, 1, 3, 250),
                VK_MAKE_API_VERSION(0, 24, 0, 0), /*vram_mib=*/6000ULL, /*max_allocs=*/4096U);
        issues = internal::CheckHardwareGpu(ctx);
        ASSERT_EQ(issues.size(), 2U);
        EXPECT_EQ(issues[0].severity, CompatibilitySeverity::kWarning);
        EXPECT_THAT(issues[0].user_message, HasSubstr("below the suggested level (8000 MB)"));
        EXPECT_EQ(issues[1].severity, CompatibilitySeverity::kWarning);
        EXPECT_THAT(issues[1].user_message, HasSubstr("suggested: 8192"));
    }

    // Intel on XR emits unsupported vendor warning.
    {
        auto ctx = DefaultContext();
        ctx.gpu_selection.emu_renderer = "host";
        ctx.gpu_selection.selected_host_gpu = MakeGpuInfo(
                "Intel Arc A770", 0x8086U, VK_MAKE_API_VERSION(0, 1, 3, 250),
                VK_MAKE_API_VERSION(0, 24, 0, 0), /*vram_mib=*/16000ULL, /*max_allocs=*/8192U);
        const auto issues = internal::CheckHardwareGpu(ctx);
        ASSERT_EQ(issues.size(), 1U);
        EXPECT_EQ(issues[0].severity, CompatibilitySeverity::kWarning);
        EXPECT_THAT(issues[0].user_message, HasSubstr("not fully supported yet"));
    }
}

TEST_F(CompatibilityCheckTest, ConstructCompatibilityIssueStringJoinsAndTruncates) {
    const std::vector<CompatibilityIssue> issues = {
        {.severity = CompatibilitySeverity::kWarning, .user_message = "First warning."},
        {.severity = CompatibilitySeverity::kError, .user_message = "Only error"},
        {.severity = CompatibilitySeverity::kWarning, .user_message = "Second warning"},
        {.severity = CompatibilitySeverity::kWarning, .user_message = "Third warning"},
    };
    EXPECT_EQ(ConstructCompatibilityIssueString(issues, CompatibilitySeverity::kError),
              "Only error.");
    EXPECT_EQ(ConstructCompatibilityIssueString(issues, CompatibilitySeverity::kWarning),
              "First warning, Second warning, and more.");
    EXPECT_EQ(ConstructCompatibilityIssueString({}, CompatibilitySeverity::kError), "");
}

TEST_F(CompatibilityCheckTest,
       ReportCompatibilityIssuesEmitsStudioWarningAndFlushesMetricsOnError) {
    // 1. Warning path emits USER_WARNING | to StudioLogSink and returns OK.
    {
        std::ostringstream captured_studio_log;
        android::base::SetStudioLogStreamForTesting(&captured_studio_log);
        const auto restore_studio_log =
                absl::MakeCleanup([] { android::base::SetStudioLogStreamForTesting(&std::cout); });
        ::goldfish::metrics::MetricsReporter reporter;
        auto writer = std::make_unique<FakeMetricsWriter>();
        auto* writer_ptr = writer.get();
        reporter.SetWriter(std::move(writer));

        const std::vector<CompatibilityIssue> warnings = {{
            .severity = CompatibilitySeverity::kWarning,
            .check = CompatInfo::AVD_COMPATIBILITY_CHECK_SYSTEM_CORE,
            .user_message = "Low CPU core count",
            .metrics_details = "Cores: 2",
        }};
        EXPECT_OK(ReportCompatibilityIssues(warnings, reporter));
        reporter.Flush();

        EXPECT_THAT(captured_studio_log.str(), HasSubstr("USER_WARNING | Low CPU core count."));
        const absl::MutexLock lock(writer_ptr->mutex);
        ASSERT_EQ(writer_ptr->events.size(), 1U);
        EXPECT_EQ(writer_ptr->events[0].emulator_details().emu_compat_info().status(),
                  CompatInfo::AVD_COMPATIBILITY_STATUS_WARNING);
        EXPECT_EQ(writer_ptr->events[0].emulator_details().emu_compat_info().check(),
                  CompatInfo::AVD_COMPATIBILITY_CHECK_SYSTEM_CORE);
        EXPECT_EQ(writer_ptr->events[0].emulator_details().emu_compat_info().details(), "Cores: 2");
    }

    // 2. Error path synchronously flushes MetricsReporter BEFORE returning FailedPreconditionError,
    // even when MetricsWriter has a 25ms write latency.
    {
        ::goldfish::metrics::MetricsReporter reporter;
        auto writer = std::make_unique<DelayedMetricsWriter>(absl::Milliseconds(25));
        auto* writer_ptr = writer.get();
        reporter.SetWriter(std::move(writer));

        const std::vector<CompatibilityIssue> errors = {
            {
                .severity = CompatibilitySeverity::kWarning,
                .check = CompatInfo::AVD_COMPATIBILITY_CHECK_SYSTEM_CORE,
                .user_message = "Low CPU core count",
                .metrics_details = "Cores: 2",
            },
            {
                .severity = CompatibilitySeverity::kError,
                .check = CompatInfo::AVD_COMPATIBILITY_CHECK_INSUFFICIENT_DISK_SPACE,
                .user_message = "Your device does not have enough disk space to run avd: `Pixel`",
                .metrics_details = "1048576",
            },
        };
        const absl::Status status = ReportCompatibilityIssues(errors, reporter);
        EXPECT_THAT(status, StatusIs(absl::StatusCode::kFailedPrecondition,
                                     "Your device does not have enough disk space to run avd: "
                                     "`Pixel`."));

        // Must already be written before ReportCompatibilityIssues returned (without extra
        // Flush()).
        const absl::MutexLock lock(writer_ptr->mutex);
        ASSERT_EQ(writer_ptr->events.size(), 2U);
        EXPECT_EQ(writer_ptr->events[1].emulator_details().emu_compat_info().status(),
                  CompatInfo::AVD_COMPATIBILITY_STATUS_ERROR);
        EXPECT_EQ(writer_ptr->events[1].emulator_details().emu_compat_info().check(),
                  CompatInfo::AVD_COMPATIBILITY_CHECK_INSUFFICIENT_DISK_SPACE);
    }
}

}  // namespace
}  // namespace android::goldfish
