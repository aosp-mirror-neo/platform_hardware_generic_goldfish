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

#include "prelaunch.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "absl/status/status.h"
#include "absl/synchronization/mutex.h"
#include "absl/time/time.h"

#include "android/base/system.h"
#include "android/base/testing/test_system.h"
#include "android/base/testing/test_temp_dir.h"
#include "android/cmdline_definitions.h"
#include "android/goldfish/constants.h"
#include "android/goldfish/device_type.h"
#include "android/goldfish/feature_flags.h"
#include "android/goldfish/hardware_config.h"
#include "android/goldfish/mock_avd.h"
#include "android/status/status_matcher_macros.h"
#include "avd_session_lock.h"
#include "emulator/launcher/gpu_info.h"
#include "emulator/launcher/gpu_selection.h"
#include "emulator/launcher/testing/gpu_test_helpers.h"
#include "goldfish/file/file.h"
#include "goldfish/file/file_atomic.h"
#include "goldfish/metrics/metrics_reporter.h"
#include "goldfish/metrics/studio_stats_wrapper.h"
#include "goldfish/metrics/testing/fake_metrics_writer.h"
#include "goldfish/storage/storage_capacity.h"
#include "vulkan/vulkan.h"

namespace android::goldfish {
namespace {

using ::android::base::operator""_GiB;
using ::android::base::StorageCapacity;
using ::goldfish::gpu::testing::MakeTestVulkanGpu;
using ::goldfish::gpu::testing::PackNvidiaDriverVersion;
using ::goldfish::metrics::testing::FakeMetricsWriter;
using ::testing::_;
using ::testing::HasSubstr;
using ::testing::IsEmpty;
using ::testing::NiceMock;
using ::testing::Return;
using ::testing::ReturnRef;

class PrelaunchTest : public ::testing::Test {
  protected:
    PrelaunchTest()
            : sys_("")
            , temp_dir_("prelaunch_test")
            , feature_flags_(FeatureFlags::CreateForTesting({
                  android_studio::EmulatorFeatureFlagState::GUEST_ANGLE,
              })) {
        sys_.SetOsType(android::base::OsType::kLinux);
        sys_.SetCpuCoreCount(8);

        avd_base_dir_ = temp_dir_.path / "base_avd";

        ON_CALL(avd_, Name()).WillByDefault(Return("Pixel_9_API_36"));
        ON_CALL(avd_, DeviceType()).WillByDefault(Return(DeviceType::kPhone));
        ON_CALL(avd_, ApiLevel()).WillByDefault(Return(kVirtioReadyApiLevel));
        ON_CALL(avd_, Arch()).WillByDefault(Return(Avd::CpuArchitecture::kArm));
        ON_CALL(avd_, Hw()).WillByDefault(ReturnRef(hw_));
        ON_CALL(avd_, GetContentPath()).WillByDefault(Return(avd_base_dir_));
        ON_CALL(avd_, SetLastRunQemuVersion(_)).WillByDefault(Return(absl::OkStatus()));

        auto writer = std::make_unique<FakeMetricsWriter>();
        metrics_writer_ = writer.get();
        reporter_.SetWriter(std::move(writer));
    }

    void SetUp() override { ASSERT_OK(android::base::file::mkdir_recursive(avd_base_dir_, 0755)); }

    static GpuSelectorFn FakeLavapipeGpuSelector(bool* called_out = nullptr) {
        return [called_out](::goldfish::gpu::GpuSelectionInputs) -> ::goldfish::gpu::GpuSelection {
            if (called_out != nullptr) {
                *called_out = true;
            }
            return {
                .requested_gpu_mode = "auto",
                .emu_renderer = "lavapipe",
                .vulkan_icd = "lavapipe",
            };
        };
    }

    android::base::TestSystem sys_;
    android::base::TestTempDir temp_dir_;
    std::filesystem::path avd_base_dir_;
    HardwareConfig hw_{};
    NiceMock<MockAvd> avd_;
    FeatureFlags feature_flags_;
    ::goldfish::metrics::MetricsReporter reporter_;
    FakeMetricsWriter* metrics_writer_ = nullptr;
};

TEST_F(PrelaunchTest, CheckSnapshotLoadableReturnsEarlyZeroWithoutLockingOrMutatingAvd) {
    char snap_name[] = "default_boot";
    AndroidOptions opts{};
    opts.check_snapshot_loadable = snap_name;

    bool gpu_selected = false;
    EXPECT_CALL(avd_, PrepareWritableState(_)).Times(0);

    const PrelaunchResult result = PreparePrelaunchSession({
        .avd = avd_,
        .opts = opts,
        .feature_flags = feature_flags_,
        .reporter = reporter_,
        .select_gpu_fn = FakeLavapipeGpuSelector(&gpu_selected),
    });

    ASSERT_TRUE(std::holds_alternative<PrelaunchExit>(result));
    const auto& exit = std::get<PrelaunchExit>(result);
    EXPECT_EQ(exit.exit_code, 0);
    EXPECT_TRUE(exit.studio_fatal_message.empty());
    EXPECT_FALSE(gpu_selected);
    EXPECT_FALSE(android::base::file::exists(avd_base_dir_ / "hardware-qemu.ini.lock"));
    EXPECT_FALSE(android::base::file::exists(avd_base_dir_ / "multiinstance.lock"));
}

TEST_F(PrelaunchTest, ContendedSessionLockAbortsBeforePrepareWritableState) {
    ASSERT_OK_AND_ASSIGN(AvdSessionLock held_lock,
                         AvdSessionLock::Acquire(avd_base_dir_, "Pixel_9_API_36"));

    AndroidOptions opts{};
    opts.wipe_data = true;

    EXPECT_CALL(avd_, PrepareWritableState(_)).Times(0);

    const PrelaunchResult result = PreparePrelaunchSession({
        .avd = avd_,
        .opts = opts,
        .feature_flags = feature_flags_,
        .reporter = reporter_,
        .lock_options =
                {
                    .hardware_ini_lock_timeout = absl::Milliseconds(10),
                    .multi_instance_lock_timeout = absl::Milliseconds(10),
                },
        .select_gpu_fn = FakeLavapipeGpuSelector(),
    });

    ASSERT_TRUE(std::holds_alternative<PrelaunchExit>(result));
    const auto& exit = std::get<PrelaunchExit>(result);
    EXPECT_EQ(exit.exit_code, 1);
    EXPECT_THAT(exit.studio_fatal_message, HasSubstr("already running in writable mode"));
}

TEST_F(PrelaunchTest, PreparesWritableAndDatadirSessions) {
    // 1. Default writable launch locks base AVD dir and prepares state.
    {
        AvdWritableOptions observed_writable_opts;
        EXPECT_CALL(avd_, PrepareWritableState(_))
                .WillOnce([&observed_writable_opts](const AvdWritableOptions& o) {
                    observed_writable_opts = o;
                    return absl::OkStatus();
                });

        AndroidOptions opts{};
        PrelaunchResult result = PreparePrelaunchSession({
            .avd = avd_,
            .opts = opts,
            .feature_flags = feature_flags_,
            .reporter = reporter_,
        });

        ASSERT_TRUE(std::holds_alternative<PrelaunchSession>(result));
        const auto& session = std::get<PrelaunchSession>(result);
        EXPECT_FALSE(observed_writable_opts.wipe_data);
        EXPECT_EQ(session.gpu_selection.emu_renderer, "lavapipe");
    }

    // 2. -datadir override (loaded as Avd::GetContentPath() with a non-ASCII path) locks the
    // override directory and forwards -wipe-data.
    {
        const std::filesystem::path datadir = temp_dir_.path / "datadir_测试_🚀_é";
        ASSERT_OK(android::base::file::mkdir_recursive(datadir, 0755));
        ON_CALL(avd_, GetContentPath()).WillByDefault(Return(datadir));

        AvdWritableOptions observed_writable_opts;
        EXPECT_CALL(avd_, PrepareWritableState(_))
                .WillOnce([&observed_writable_opts](const AvdWritableOptions& o) {
                    observed_writable_opts = o;
                    return absl::OkStatus();
                });

        AndroidOptions opts{};
        opts.wipe_data = true;
        PrelaunchResult result = PreparePrelaunchSession({
            .avd = avd_,
            .opts = opts,
            .feature_flags = feature_flags_,
            .reporter = reporter_,
        });

        ASSERT_TRUE(std::holds_alternative<PrelaunchSession>(result));
        EXPECT_TRUE(observed_writable_opts.wipe_data);
        EXPECT_TRUE(android::base::file::exists(datadir / "hardware-qemu.ini.lock"));

        ON_CALL(avd_, GetContentPath()).WillByDefault(Return(avd_base_dir_));
    }
}

TEST_F(PrelaunchTest, ProceedsAndRecordsCompatibleQemuVersionWithoutCheckingLastRunVersion) {
    EXPECT_CALL(avd_, GetLastRunQemuVersion()).Times(0);

    // 1. Without -wipe-data, prelaunch succeeds and records kCompatibleQemuVersion even without
    // reading a previously recorded QEMU version.
    {
        EXPECT_CALL(avd_, PrepareWritableState(_)).WillOnce(Return(absl::OkStatus()));
        EXPECT_CALL(avd_, SetLastRunQemuVersion(kCompatibleQemuVersion))
                .WillOnce(Return(absl::OkStatus()));

        AndroidOptions opts{};
        const PrelaunchResult result = PreparePrelaunchSession({
            .avd = avd_,
            .opts = opts,
            .feature_flags = feature_flags_,
            .reporter = reporter_,
            .select_gpu_fn = FakeLavapipeGpuSelector(),
        });

        ASSERT_TRUE(std::holds_alternative<PrelaunchSession>(result));
    }

    // 2. With -wipe-data, prelaunch wipes data and records kCompatibleQemuVersion.
    {
        EXPECT_CALL(avd_, PrepareWritableState(_)).WillOnce(Return(absl::OkStatus()));
        EXPECT_CALL(avd_, SetLastRunQemuVersion(kCompatibleQemuVersion))
                .WillOnce(Return(absl::OkStatus()));

        AndroidOptions opts{};
        opts.wipe_data = true;
        PrelaunchResult result = PreparePrelaunchSession({
            .avd = avd_,
            .opts = opts,
            .feature_flags = feature_flags_,
            .reporter = reporter_,
        });

        ASSERT_TRUE(std::holds_alternative<PrelaunchSession>(result));
    }
}

TEST_F(PrelaunchTest, ForwardsHostGpusAndAppliesVulkanMemoryWorkarounds) {
    using S = android_studio::EmulatorFeatureFlagState;
    ASSERT_FALSE(feature_flags_.IsEnabled(S::VULKAN_ALLOCATE_DEVICE_MEMORY_ONLY));
    ASSERT_FALSE(feature_flags_.IsEnabled(S::VULKAN_ALLOCATE_HOST_MEMORY));
    EXPECT_CALL(avd_, PrepareWritableState(_)).WillOnce(Return(absl::OkStatus()));

    const ::goldfish::gpu::VulkanGpuDeviceInfo amd_gpu = MakeTestVulkanGpu({
        .name = "AMD Radeon RX 6800",
        .vendor_id = 0x1002U,
        .device_id = 0x73bfU,
        .device_type = VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU,
        .api_version = VK_MAKE_API_VERSION(0, 1, 3, 0),
        .driver_version = VK_MAKE_API_VERSION(0, 24, 0, 0),
    });

    hw_.hw_gpu_mode = "auto";
    AndroidOptions opts{};
    PrelaunchResult result = PreparePrelaunchSession({
        .avd = avd_,
        .opts = opts,
        .feature_flags = feature_flags_,
        .reporter = reporter_,
        .host_gpus = {amd_gpu},
    });

    ASSERT_TRUE(std::holds_alternative<PrelaunchSession>(result));
    const auto& session = std::get<PrelaunchSession>(result);
    EXPECT_EQ(session.gpu_selection.requested_gpu_mode, "auto");
    EXPECT_EQ(session.gpu_selection.emu_renderer, "host");
    EXPECT_TRUE(session.gpu_selection.UsesHostGpu());
    ASSERT_TRUE(session.gpu_selection.selected_host_gpu.has_value());
    EXPECT_EQ(session.gpu_selection.selected_host_gpu->DeviceName(), "AMD Radeon RX 6800");
    ASSERT_TRUE(session.gpu_selection.active_vulkan_gpu.has_value());
    EXPECT_EQ(session.gpu_selection.active_vulkan_gpu->DeviceName(), "AMD Radeon RX 6800");
    EXPECT_TRUE(feature_flags_.IsEnabled(S::VULKAN_ALLOCATE_DEVICE_MEMORY_ONLY));
    EXPECT_TRUE(feature_flags_.IsEnabled(S::VULKAN_ALLOCATE_HOST_MEMORY));
}

TEST_F(PrelaunchTest, EnablesVulkanAllocateHostMemoryForSoftwareRendererOnWindowsVirtioGpu) {
    using S = android_studio::EmulatorFeatureFlagState;
    using ::android::base::OsType;

    const ::goldfish::gpu::VulkanGpuDeviceInfo amd_gpu = MakeTestVulkanGpu({
        .name = "AMD Radeon RX 6800",
        .vendor_id = 0x1002U,
        .device_type = VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU,
        .api_version = VK_MAKE_API_VERSION(0, 1, 3, 0),
        .driver_version = VK_MAKE_API_VERSION(0, 24, 0, 0),
    });
    const ::goldfish::gpu::VulkanGpuDeviceInfo cpu_gpu = MakeTestVulkanGpu({
        .name = "llvmpipe",
        .vendor_id = 0x10005U,
        .device_type = VK_PHYSICAL_DEVICE_TYPE_CPU,
        .api_version = VK_MAKE_API_VERSION(0, 1, 3, 0),
        .driver_version = VK_MAKE_API_VERSION(0, 24, 0, 0),
    });

    struct Case {
        std::string_view name;
        OsType os = OsType::kWindows;
        // The GPU selection the launcher made.
        std::string_view renderer = "lavapipe";
        std::optional<::goldfish::gpu::VulkanGpuDeviceInfo> selected_host_gpu;
        int api_level = kVirtioReadyApiLevel;
        std::optional<bool> minigbm_override;
        std::optional<bool> user_override;
        bool expected;
    };
    const Case cases[] = {
        {.name = "windows lavapipe", .expected = true},
        {.name = "windows lavapipe, user override off", .user_override = false, .expected = false},
        {.name = "windows lavapipe, user override on", .user_override = true, .expected = true},
        {.name = "windows host without selected gpu", .renderer = "host", .expected = true},
        {.name = "windows host cpu device",
         .renderer = "host",
         .selected_host_gpu = cpu_gpu,
         .expected = true},
        {.name = "windows host cpu device, user override off",
         .renderer = "host",
         .selected_host_gpu = cpu_gpu,
         .user_override = false,
         .expected = false},
        {.name = "windows host amd",
         .renderer = "host",
         .selected_host_gpu = amd_gpu,
         .expected = false},
        {.name = "windows host amd, user override on",
         .renderer = "host",
         .selected_host_gpu = amd_gpu,
         .user_override = true,
         .expected = true},
        {.name = "windows lavapipe legacy goldfish_pipe",
         .api_level = kVirtioReadyApiLevel - 1,
         .expected = false},
        {.name = "windows lavapipe legacy goldfish_pipe, user override on",
         .api_level = kVirtioReadyApiLevel - 1,
         .user_override = true,
         .expected = true},
        {.name = "windows lavapipe virtio-gpu through minigbm",
         .api_level = kVirtioReadyApiLevel - 1,
         .minigbm_override = true,
         .expected = true},
        {.name = "linux lavapipe", .os = OsType::kLinux, .expected = false},
        {.name = "linux host without selected gpu",
         .os = OsType::kLinux,
         .renderer = "host",
         .expected = false},
        {.name = "linux host amd",
         .os = OsType::kLinux,
         .renderer = "host",
         .selected_host_gpu = amd_gpu,
         .expected = true},
        {.name = "mac lavapipe", .os = OsType::kMac, .expected = false},
    };

    for (const Case& c : cases) {
        SCOPED_TRACE(c.name);
        sys_.SetOsType(c.os);
        // The host renderer without any probed device is a launch error (CheckHardwareGpu)
        // unless the GPU checks are skipped; it still has to get the alignment rule then.
        const bool no_device = c.renderer == "host" && !c.selected_host_gpu.has_value();
        sys_.EnvSet("ANDROID_EMU_SKIP_GPU_CHECKS", no_device ? "1" : "");
        ON_CALL(avd_, ApiLevel()).WillByDefault(Return(c.api_level));
        EXPECT_CALL(avd_, PrepareWritableState(_)).WillOnce(Return(absl::OkStatus()));

        FeatureFlags flags = FeatureFlags::CreateForTesting({S::GUEST_ANGLE});
        if (c.minigbm_override.has_value()) {
            flags.SetEnabledOverride(S::MINIGBM, *c.minigbm_override);
        }
        if (c.user_override.has_value()) {
            flags.SetEnabledOverride(S::VULKAN_ALLOCATE_HOST_MEMORY, *c.user_override);
        }

        AndroidOptions opts{};
        PrelaunchResult result = PreparePrelaunchSession({
            .avd = avd_,
            .opts = opts,
            .feature_flags = flags,
            .reporter = reporter_,
            .select_gpu_fn =
                    [&c](::goldfish::gpu::GpuSelectionInputs) -> ::goldfish::gpu::GpuSelection {
                return {
                    .requested_gpu_mode = std::string(c.renderer),
                    .emu_renderer = std::string(c.renderer),
                    .vulkan_icd = c.renderer == "lavapipe" ? "lavapipe" : "",
                    .selected_host_gpu = c.selected_host_gpu,
                    .active_vulkan_gpu = c.selected_host_gpu,
                };
            },
        });

        ASSERT_TRUE(std::holds_alternative<PrelaunchSession>(result));
        EXPECT_EQ(flags.IsEnabled(S::VULKAN_ALLOCATE_HOST_MEMORY), c.expected);
    }
}

TEST_F(PrelaunchTest, PreAppliedFeatureFlagsPropagateToSelectorAndCompatibilityChecks) {
    using S = android_studio::EmulatorFeatureFlagState;
    feature_flags_.SetEnabledOverride(S::GUEST_ANGLE, false);
    EXPECT_CALL(avd_, PrepareWritableState(_)).WillOnce(Return(absl::OkStatus()));

    bool observed_guest_angle = true;
    AndroidOptions opts{};
    PrelaunchResult result = PreparePrelaunchSession({
        .avd = avd_,
        .opts = opts,
        .feature_flags = feature_flags_,
        .reporter = reporter_,
        .select_gpu_fn = [&observed_guest_angle](::goldfish::gpu::GpuSelectionInputs inputs)
                -> ::goldfish::gpu::GpuSelection {
            observed_guest_angle = inputs.feature_flags.IsEnabled(S::GUEST_ANGLE);
            // Host renderer without active_host_gpu fails CheckHardwareGpu unless GUEST_ANGLE is
            // already disabled on feature_flags before EvaluateAvdCompatibility runs.
            return {
                .requested_gpu_mode = "host",
                .emu_renderer = "host",
                .vulkan_icd = "host",
            };
        },
    });

    ASSERT_TRUE(std::holds_alternative<PrelaunchSession>(result));
    EXPECT_FALSE(observed_guest_angle);
}

TEST_F(PrelaunchTest, ReadOnlySessionAllowsConcurrentLocksAndSkipsWritingQemuVersion) {
    EXPECT_CALL(avd_, GetLastRunQemuVersion()).Times(0);
    EXPECT_CALL(avd_, SetLastRunQemuVersion(_)).Times(0);

    AvdWritableOptions observed_opts1;
    AvdWritableOptions observed_opts2;
    EXPECT_CALL(avd_, PrepareWritableState(_))
            .WillOnce([&observed_opts1](const AvdWritableOptions& o) {
                observed_opts1 = o;
                return absl::OkStatus();
            })
            .WillOnce([&observed_opts2](const AvdWritableOptions& o) {
                observed_opts2 = o;
                return absl::OkStatus();
            });

    AndroidOptions opts{};
    opts.read_only = true;
    PrelaunchResult r1 = PreparePrelaunchSession({
        .avd = avd_,
        .opts = opts,
        .feature_flags = feature_flags_,
        .reporter = reporter_,
        .select_gpu_fn = FakeLavapipeGpuSelector(),
    });
    PrelaunchResult r2 = PreparePrelaunchSession({
        .avd = avd_,
        .opts = opts,
        .feature_flags = feature_flags_,
        .reporter = reporter_,
        .select_gpu_fn = FakeLavapipeGpuSelector(),
    });

    ASSERT_TRUE(std::holds_alternative<PrelaunchSession>(r1));
    ASSERT_TRUE(std::holds_alternative<PrelaunchSession>(r2));
    EXPECT_TRUE(observed_opts1.read_only);
    EXPECT_TRUE(observed_opts2.read_only);
    EXPECT_FALSE(android::base::file::exists(avd_base_dir_ / "hardware-qemu.ini.lock"));
}

TEST_F(PrelaunchTest, RejectsReadOnlyCombinedWithWipeDataBeforeProbingLockingOrMutating) {
    EXPECT_CALL(avd_, GetLastRunQemuVersion()).Times(0);
    EXPECT_CALL(avd_, PrepareWritableState(_)).Times(0);
    EXPECT_CALL(avd_, SetLastRunQemuVersion(_)).Times(0);

    int gpu_selector_calls = 0;
    AndroidOptions opts{};
    opts.read_only = true;
    opts.wipe_data = true;

    PrelaunchResult result = PreparePrelaunchSession({
        .avd = avd_,
        .opts = opts,
        .feature_flags = feature_flags_,
        .reporter = reporter_,
        .select_gpu_fn = [&gpu_selector_calls](::goldfish::gpu::GpuSelectionInputs)
                -> ::goldfish::gpu::GpuSelection {
            ++gpu_selector_calls;
            return {};
        },
    });

    ASSERT_TRUE(std::holds_alternative<PrelaunchExit>(result));
    const auto& exit_res = std::get<PrelaunchExit>(result);
    EXPECT_EQ(exit_res.exit_code, 1);
    EXPECT_TRUE(exit_res.studio_fatal_message.empty());
    EXPECT_EQ(gpu_selector_calls, 0);
    EXPECT_FALSE(android::base::file::exists(avd_base_dir_ / "hardware-qemu.ini.lock"));
    EXPECT_FALSE(android::base::file::exists(avd_base_dir_ / "multiinstance.lock"));
}

TEST_F(PrelaunchTest, AppliesSelectedHostGpuFeaturePatternsBeforeSelectingGpu) {
    using S = android_studio::EmulatorFeatureFlagState;
    EXPECT_CALL(avd_, PrepareWritableState(_)).WillRepeatedly(Return(absl::OkStatus()));

    constexpr std::string_view kGpuPatternsProto = R"pb(
        pattern {
          hwconfig { hostgpuinfo { make: "0x8086" device_id: "0x0412" } }
          hwconfig { hostgpuinfo { make: "1414" device_id: "008c" } }
          featureaction { feature: ForceGpuSoftware enable: true }
        })pb";
    const std::filesystem::path patterns_file = temp_dir_.path / "gpu_patterns.protobuf";
    ASSERT_OK(android::base::file::CreatePrivateFileExclusive(patterns_file, kGpuPatternsProto));

    const ::goldfish::gpu::VulkanGpuDeviceInfo basic_render = MakeTestVulkanGpu({
        .name = "Microsoft Direct3D12 (Microsoft Basic Render Driver)",
        .vendor_id = 0x1414U,
        .device_id = 0x008cU,
        .device_type = VK_PHYSICAL_DEVICE_TYPE_CPU,
        .api_version = VK_MAKE_API_VERSION(0, 1, 2, 0),
        .driver_version = 1U,
        .vram = StorageCapacity(0ULL),
    });
    const ::goldfish::gpu::VulkanGpuDeviceInfo nvidia_gpu = MakeTestVulkanGpu({
        .name = "NVIDIA RTX Spark",
        .vendor_id = 0x10deU,
        .device_id = 0x2900U,
        .device_type = VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU,
        .api_version = VK_MAKE_API_VERSION(0, 1, 3, 280),
        .driver_version = PackNvidiaDriverVersion(560U, 94U),
    });

    sys_.SetOsType(android::base::OsType::kWindows);
    hw_.hw_gpu_mode = "host";
    AndroidOptions opts{};
    opts.read_only = true;

    // 1. Unselected fallback adapters (Windows Microsoft Basic Render Driver, 1414:008c)
    // enumerated alongside a preferred discrete GPU must not trigger ForceGpuSoftware.
    {
        ASSERT_OK_AND_ASSIGN(FeatureFlags dual_flags,
                             FeatureFlags::Create({.default_patterns_path = patterns_file}));
        dual_flags.SetEnabledOverride(S::GUEST_ANGLE, true);

        PrelaunchResult dual_result = PreparePrelaunchSession({
            .avd = avd_,
            .opts = opts,
            .feature_flags = dual_flags,
            .reporter = reporter_,
            .host_gpus = {basic_render, nvidia_gpu},
        });

        ASSERT_TRUE(std::holds_alternative<PrelaunchSession>(dual_result));
        const auto& dual_session = std::get<PrelaunchSession>(dual_result);
        EXPECT_FALSE(dual_flags.IsEnabled(S::FORCE_GPU_SOFTWARE));
        EXPECT_EQ(dual_session.gpu_selection.requested_gpu_mode, "host");
        EXPECT_EQ(dual_session.gpu_selection.emu_renderer, "host");
        EXPECT_TRUE(dual_session.gpu_selection.UsesHostGpu());
        ASSERT_TRUE(dual_session.gpu_selection.selected_host_gpu.has_value());
        EXPECT_EQ(dual_session.gpu_selection.selected_host_gpu->DeviceName(), "NVIDIA RTX Spark");
        ASSERT_TRUE(dual_session.gpu_selection.active_vulkan_gpu.has_value());
        EXPECT_EQ(dual_session.gpu_selection.active_vulkan_gpu->DeviceName(), "NVIDIA RTX Spark");
    }

    // 2. Explicitly selecting the 1414:008c adapter via ANDROID_EMU_VK_SELECT_GPU applies its
    // matching ForceGpuSoftware pattern before SelectGpu runs (overriding hw.gpu.mode=host),
    // unless explicit `-gpu host` or `-feature ForceGpuHost` overrides it.
    {
        ASSERT_OK_AND_ASSIGN(FeatureFlags forced_adapter_flags,
                             FeatureFlags::Create({.default_patterns_path = patterns_file}));
        forced_adapter_flags.SetEnabledOverride(S::GUEST_ANGLE, true);
        sys_.EnvSet("ANDROID_EMU_VK_SELECT_GPU", "0");

        PrelaunchResult forced_result = PreparePrelaunchSession({
            .avd = avd_,
            .opts = opts,
            .feature_flags = forced_adapter_flags,
            .reporter = reporter_,
            .host_gpus = {basic_render, nvidia_gpu},
        });

        ASSERT_TRUE(std::holds_alternative<PrelaunchSession>(forced_result));
        const auto& forced_session = std::get<PrelaunchSession>(forced_result);
        EXPECT_TRUE(forced_adapter_flags.IsEnabled(S::FORCE_GPU_SOFTWARE));
        EXPECT_EQ(forced_session.gpu_selection.requested_gpu_mode, "software");
        EXPECT_EQ(forced_session.gpu_selection.emu_renderer, "lavapipe");

        // Explicit `-gpu host` overrides the server ForceGpuSoftware pattern while preserving
        // server attempted baseline reporting.
        ASSERT_OK_AND_ASSIGN(FeatureFlags cli_host_flags,
                             FeatureFlags::Create({.default_patterns_path = patterns_file}));
        cli_host_flags.SetEnabledOverride(S::GUEST_ANGLE, true);
        char gpu_host[] = "host";
        AndroidOptions cli_host_opts = opts;
        cli_host_opts.gpu = gpu_host;
        PrelaunchResult cli_host_result = PreparePrelaunchSession({
            .avd = avd_,
            .opts = cli_host_opts,
            .feature_flags = cli_host_flags,
            .reporter = reporter_,
            .host_gpus = {basic_render, nvidia_gpu},
        });
        ASSERT_TRUE(std::holds_alternative<PrelaunchSession>(cli_host_result));
        EXPECT_TRUE(cli_host_flags.IsEnabled(S::FORCE_GPU_HOST));
        EXPECT_FALSE(cli_host_flags.IsEnabled(S::FORCE_GPU_SOFTWARE));
        EXPECT_THAT(cli_host_flags.GetEnabledNonOverride(),
                    ::testing::Contains(S::FORCE_GPU_SOFTWARE));
        EXPECT_EQ(std::get<PrelaunchSession>(cli_host_result).gpu_selection.emu_renderer, "host");

        // Explicit `-feature ForceGpuHost` override also wins over server ForceGpuSoftware
        // and leaves at most one ForceGpu* flag active.
        forced_adapter_flags.SetEnabledOverride(S::FORCE_GPU_HOST, true);
        PrelaunchResult forced_host_result = PreparePrelaunchSession({
            .avd = avd_,
            .opts = opts,
            .feature_flags = forced_adapter_flags,
            .reporter = reporter_,
            .host_gpus = {basic_render, nvidia_gpu},
        });
        ASSERT_TRUE(std::holds_alternative<PrelaunchSession>(forced_host_result));
        EXPECT_TRUE(forced_adapter_flags.IsEnabled(S::FORCE_GPU_HOST));
        EXPECT_FALSE(forced_adapter_flags.IsEnabled(S::FORCE_GPU_SOFTWARE));
        EXPECT_EQ(std::get<PrelaunchSession>(forced_host_result).gpu_selection.emu_renderer,
                  "host");
        sys_.EnvSet("ANDROID_EMU_VK_SELECT_GPU", "");
    }

    // 3. Compute-only or empty device lists do not match GPU-constrained patterns.
    {
        ::goldfish::gpu::VulkanGpuDeviceInfo compute_only_basic_render = basic_render;
        compute_only_basic_render.has_graphics_queue_family = false;
        ASSERT_OK_AND_ASSIGN(FeatureFlags compute_only_flags,
                             FeatureFlags::Create({.default_patterns_path = patterns_file}));
        hw_.hw_gpu_mode.clear();
        AndroidOptions auto_opts{};
        auto_opts.read_only = true;

        PrelaunchResult compute_only_result = PreparePrelaunchSession({
            .avd = avd_,
            .opts = auto_opts,
            .feature_flags = compute_only_flags,
            .reporter = reporter_,
            .host_gpus = {compute_only_basic_render},
        });
        ASSERT_TRUE(std::holds_alternative<PrelaunchSession>(compute_only_result));
        EXPECT_FALSE(compute_only_flags.IsEnabled(S::FORCE_GPU_SOFTWARE));

        PrelaunchResult empty_result = PreparePrelaunchSession({
            .avd = avd_,
            .opts = auto_opts,
            .feature_flags = compute_only_flags,
            .reporter = reporter_,
            .host_gpus = {},
        });
        ASSERT_TRUE(std::holds_alternative<PrelaunchSession>(empty_result));
        EXPECT_FALSE(compute_only_flags.IsEnabled(S::FORCE_GPU_SOFTWARE));
    }

    // 4. A capable host GPU matched by a legacy ForceSwiftshader=true server denylist pattern
    // still falls back to lavapipe in both default auto mode and explicit `-gpu auto` (via the
    // temporary ForceGpuSoftware shim) without polluting disabled_overrides.
    {
        const std::filesystem::path legacy_denylist = temp_dir_.path / "legacy_denylist.protobuf";
        ASSERT_OK(android::base::file::CreatePrivateFileExclusive(legacy_denylist, R"pb(
            pattern {
              hwconfig { hostgpuinfo { make: "10de" device_id: "2900" } }
              featureaction { feature: ForceSwiftshader enable: true }
            })pb"));

        for (std::string_view cli_gpu : {"", "auto"}) {
            SCOPED_TRACE(cli_gpu);
            ASSERT_OK_AND_ASSIGN(FeatureFlags denylisted_flags,
                                 FeatureFlags::Create({.default_patterns_path = legacy_denylist}));
            denylisted_flags.SetEnabledOverride(S::GUEST_ANGLE, true);

            hw_.hw_gpu_mode = "auto";
            std::string gpu_arg(cli_gpu);
            AndroidOptions auto_opts{};
            auto_opts.read_only = true;
            if (!gpu_arg.empty()) {
                auto_opts.gpu = gpu_arg.data();
            }

            PrelaunchResult denylisted_result = PreparePrelaunchSession({
                .avd = avd_,
                .opts = auto_opts,
                .feature_flags = denylisted_flags,
                .reporter = reporter_,
                .host_gpus = {nvidia_gpu},
            });
            ASSERT_TRUE(std::holds_alternative<PrelaunchSession>(denylisted_result));
            const auto& session = std::get<PrelaunchSession>(denylisted_result);
            EXPECT_TRUE(denylisted_flags.IsEnabled(S::FORCE_GPU_SOFTWARE));
            EXPECT_THAT(denylisted_flags.GetDisabledOverride(), IsEmpty());
            EXPECT_EQ(session.gpu_selection.requested_gpu_mode, "software");
            EXPECT_FALSE(session.gpu_selection.UsesHostGpu());
            EXPECT_EQ(session.gpu_selection.emu_renderer, "lavapipe");
        }
    }
}

TEST_F(PrelaunchTest, ForwardsAppleSiliconProbeToAutoModeGpuSelection) {
    EXPECT_CALL(avd_, PrepareWritableState(_)).WillRepeatedly(Return(absl::OkStatus()));
    sys_.SetOsType(android::base::OsType::kMac);
    hw_.hw_gpu_mode = "auto";

    const ::goldfish::gpu::VulkanGpuDeviceInfo apple_gpu = MakeTestVulkanGpu({
        .name = "Apple M4 Pro",
        .vendor_id = 0x106bU,
        .device_id = 0x0001U,
        .device_type = VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU,
        .api_version = VK_MAKE_API_VERSION(0, 1, 3, 290),
        .driver_version = VK_MAKE_API_VERSION(0, 1, 0, 0),
    });

    AndroidOptions opts{};
    opts.read_only = true;

    // Intel Mac probe (`is_apple_silicon = false`) falls back to lavapipe in auto mode.
    {
        PrelaunchResult intel_result = PreparePrelaunchSession({
            .avd = avd_,
            .opts = opts,
            .feature_flags = feature_flags_,
            .reporter = reporter_,
            .host_probes = {.is_apple_silicon = false},
            .host_gpus = {apple_gpu},
        });
        ASSERT_TRUE(std::holds_alternative<PrelaunchSession>(intel_result));
        const auto& session = std::get<PrelaunchSession>(intel_result);
        EXPECT_EQ(session.gpu_selection.requested_gpu_mode, "auto");
        EXPECT_FALSE(session.gpu_selection.UsesHostGpu());
        EXPECT_EQ(session.gpu_selection.emu_renderer, "lavapipe");
        EXPECT_FALSE(session.gpu_selection.active_vulkan_gpu.has_value());
    }

    // Apple Silicon probe (`is_apple_silicon = true`) selects host rendering in auto mode.
    {
        PrelaunchResult arm_result = PreparePrelaunchSession({
            .avd = avd_,
            .opts = opts,
            .feature_flags = feature_flags_,
            .reporter = reporter_,
            .host_probes = {.is_apple_silicon = true},
            .host_gpus = {apple_gpu},
        });
        ASSERT_TRUE(std::holds_alternative<PrelaunchSession>(arm_result));
        const auto& session = std::get<PrelaunchSession>(arm_result);
        EXPECT_EQ(session.gpu_selection.requested_gpu_mode, "auto");
        EXPECT_TRUE(session.gpu_selection.UsesHostGpu());
        EXPECT_EQ(session.gpu_selection.emu_renderer, "host");
        ASSERT_TRUE(session.gpu_selection.active_vulkan_gpu.has_value());
        EXPECT_EQ(session.gpu_selection.active_vulkan_gpu->DeviceName(), "Apple M4 Pro");
    }
}

TEST_F(PrelaunchTest, AutoModeFallbackAvoidsFatalGpuCheckWhileExplicitHostFails) {
    EXPECT_CALL(avd_, PrepareWritableState(_)).WillRepeatedly(Return(absl::OkStatus()));
    sys_.SetOsType(android::base::OsType::kLinux);
    hw_.hw_gpu_mode = "auto";

    const ::goldfish::gpu::VulkanGpuDeviceInfo old_nvidia = MakeTestVulkanGpu({
        .driver_version = PackNvidiaDriverVersion(553U, 34U),
    });

    // Auto mode falls back to lavapipe and bypasses the fatal hardware GPU compatibility error.
    {
        FeatureFlags auto_flags = feature_flags_;
        AndroidOptions opts{};
        opts.read_only = true;
        PrelaunchResult result = PreparePrelaunchSession({
            .avd = avd_,
            .opts = opts,
            .feature_flags = auto_flags,
            .reporter = reporter_,
            .host_gpus = {old_nvidia},
        });
        ASSERT_TRUE(std::holds_alternative<PrelaunchSession>(result));
        const auto& session = std::get<PrelaunchSession>(result);
        EXPECT_EQ(session.gpu_selection.requested_gpu_mode, "auto");
        EXPECT_EQ(session.gpu_selection.emu_renderer, "lavapipe");
        EXPECT_FALSE(session.gpu_selection.UsesHostGpu());
    }

    // Explicit `-gpu host` honors host selection and fails the hardware GPU compatibility check.
    {
        FeatureFlags host_flags = feature_flags_;
        std::string host_mode = "host";
        AndroidOptions opts{};
        opts.read_only = true;
        opts.gpu = host_mode.data();
        PrelaunchResult result = PreparePrelaunchSession({
            .avd = avd_,
            .opts = opts,
            .feature_flags = host_flags,
            .reporter = reporter_,
            .host_gpus = {old_nvidia},
        });
        ASSERT_TRUE(std::holds_alternative<PrelaunchExit>(result));
        const auto& exit = std::get<PrelaunchExit>(result);
        EXPECT_EQ(exit.exit_code, 1);
        EXPECT_THAT(exit.studio_fatal_message, HasSubstr("553.35.0"));
    }
}

TEST_F(PrelaunchTest, DefaultsVulkanSnapshotsForMinigbmAfterHostAndGpuPatterns) {
    using S = android_studio::EmulatorFeatureFlagState;
    EXPECT_CALL(avd_, PrepareWritableState(_)).WillRepeatedly(Return(absl::OkStatus()));

    const std::filesystem::path host_ini_off = temp_dir_.path / "host_off.ini";
    const std::filesystem::path host_ini_on = temp_dir_.path / "host_on.ini";
    const std::filesystem::path guest_ini = temp_dir_.path / "guest.ini";
    const std::filesystem::path user_ini_off = temp_dir_.path / "user_off.ini";
    const std::filesystem::path disable_host_pattern = temp_dir_.path / "disable_host.protobuf";
    const std::filesystem::path disable_gpu_pattern = temp_dir_.path / "disable_gpu.protobuf";
    const std::filesystem::path enable_host_pattern = temp_dir_.path / "enable_host.protobuf";

    ASSERT_OK(android::base::file::CreatePrivateFileExclusive(
            host_ini_off, "Minigbm = on\nGuestAngle = on\nVulkanSnapshots = off\n"));
    ASSERT_OK(android::base::file::CreatePrivateFileExclusive(
            host_ini_on, "Minigbm = on\nGuestAngle = on\nVulkanSnapshots = on\n"));
    ASSERT_OK(android::base::file::CreatePrivateFileExclusive(
            guest_ini, "Minigbm = on\nGuestAngle = on\nVulkanSnapshots = off\n"));
    ASSERT_OK(android::base::file::CreatePrivateFileExclusive(user_ini_off,
                                                              "VulkanSnapshots = off\n"));
    ASSERT_OK(android::base::file::CreatePrivateFileExclusive(
            disable_host_pattern,
            R"pb(pattern {
                   hwconfig { hostinfo { os_platform: "Linux" } }
                   featureaction { feature: Minigbm enable: false }
                 })pb"));
    ASSERT_OK(android::base::file::CreatePrivateFileExclusive(
            disable_gpu_pattern,
            R"pb(pattern {
                   hwconfig { hostgpuinfo { make: "8086" } }
                   featureaction { feature: Minigbm enable: false }
                 })pb"));
    ASSERT_OK(android::base::file::CreatePrivateFileExclusive(
            enable_host_pattern,
            R"pb(pattern {
                   hwconfig { hostinfo { os_platform: "Linux" } }
                   featureaction { feature: Minigbm enable: true }
                 })pb"));

    const ::goldfish::gpu::VulkanGpuDeviceInfo intel_gpu = MakeTestVulkanGpu({
        .name = "Intel Graphics",
        .vendor_id = 0x8086U,
        .device_id = 0x1234U,
        .device_type = VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU,
        .api_version = VK_MAKE_API_VERSION(0, 1, 3, 250),
    });

    AndroidOptions opts{};
    opts.read_only = true;

    // 1. Minigbm enabled -> PreparePrelaunchSession defaults VulkanSnapshots on (not overridden).
    {
        ASSERT_OK_AND_ASSIGN(FeatureFlags flags, FeatureFlags::Create({
                                                     .host_ini_path = host_ini_off,
                                                     .guest_ini_path = guest_ini,
                                                 }));
        EXPECT_FALSE(flags.IsEnabled(S::VULKAN_SNAPSHOTS));
        PrelaunchResult res = PreparePrelaunchSession({
            .avd = avd_,
            .opts = opts,
            .feature_flags = flags,
            .reporter = reporter_,
            .select_gpu_fn = FakeLavapipeGpuSelector(),
        });
        ASSERT_TRUE(std::holds_alternative<PrelaunchSession>(res));
        EXPECT_TRUE(flags.IsEnabled(S::MINIGBM));
        EXPECT_TRUE(flags.IsEnabled(S::VULKAN_SNAPSHOTS));
        EXPECT_FALSE(flags.IsOverridden(S::VULKAN_SNAPSHOTS));
    }

    // 2. Host pattern disabling Minigbm leaves VulkanSnapshots off when host INI set it off.
    {
        ASSERT_OK_AND_ASSIGN(FeatureFlags flags, FeatureFlags::Create({
                                                     .host_ini_path = host_ini_off,
                                                     .guest_ini_path = guest_ini,
                                                     .default_patterns_path = disable_host_pattern,
                                                 }));
        flags.ApplyHostFeaturePatterns(HostInfo{.os_platform = "Linux"});
        PrelaunchResult res = PreparePrelaunchSession({
            .avd = avd_,
            .opts = opts,
            .feature_flags = flags,
            .reporter = reporter_,
            .select_gpu_fn = FakeLavapipeGpuSelector(),
        });
        ASSERT_TRUE(std::holds_alternative<PrelaunchSession>(res));
        EXPECT_FALSE(flags.IsEnabled(S::MINIGBM));
        EXPECT_FALSE(flags.IsEnabled(S::VULKAN_SNAPSHOTS));
        EXPECT_THAT(flags.GetEnabledNonOverride(),
                    ::testing::Not(::testing::Contains(S::VULKAN_SNAPSHOTS)));
    }

    // 3. GPU pattern disabling Minigbm leaves VulkanSnapshots off when host INI set it off.
    {
        ASSERT_OK_AND_ASSIGN(FeatureFlags flags, FeatureFlags::Create({
                                                     .host_ini_path = host_ini_off,
                                                     .guest_ini_path = guest_ini,
                                                     .default_patterns_path = disable_gpu_pattern,
                                                 }));
        PrelaunchResult res = PreparePrelaunchSession({
            .avd = avd_,
            .opts = opts,
            .feature_flags = flags,
            .reporter = reporter_,
            .host_gpus = {intel_gpu},
            .select_gpu_fn = FakeLavapipeGpuSelector(),
        });
        ASSERT_TRUE(std::holds_alternative<PrelaunchSession>(res));
        EXPECT_FALSE(flags.IsEnabled(S::MINIGBM));
        EXPECT_FALSE(flags.IsEnabled(S::VULKAN_SNAPSHOTS));
        EXPECT_THAT(flags.GetEnabledNonOverride(),
                    ::testing::Not(::testing::Contains(S::VULKAN_SNAPSHOTS)));
    }

    // 4. Host INI VulkanSnapshots = on stays on when a pattern disables Minigbm.
    {
        ASSERT_OK_AND_ASSIGN(FeatureFlags flags, FeatureFlags::Create({
                                                     .host_ini_path = host_ini_on,
                                                     .guest_ini_path = guest_ini,
                                                     .default_patterns_path = disable_host_pattern,
                                                 }));
        flags.ApplyHostFeaturePatterns(HostInfo{.os_platform = "Linux"});
        PrelaunchResult res = PreparePrelaunchSession({
            .avd = avd_,
            .opts = opts,
            .feature_flags = flags,
            .reporter = reporter_,
            .select_gpu_fn = FakeLavapipeGpuSelector(),
        });
        ASSERT_TRUE(std::holds_alternative<PrelaunchSession>(res));
        EXPECT_FALSE(flags.IsEnabled(S::MINIGBM));
        EXPECT_TRUE(flags.IsEnabled(S::VULKAN_SNAPSHOTS));
    }

    // 5. Explicit user INI override (VulkanSnapshots = off) stays honored even when a host pattern
    // enables Minigbm.
    {
        const std::filesystem::path host_minigbm_off = temp_dir_.path / "host_minigbm_off.ini";
        ASSERT_OK(android::base::file::CreatePrivateFileExclusive(
                host_minigbm_off, "Minigbm = off\nGuestAngle = on\nVulkanSnapshots = off\n"));
        ASSERT_OK_AND_ASSIGN(FeatureFlags flags, FeatureFlags::Create({
                                                     .host_ini_path = host_minigbm_off,
                                                     .guest_ini_path = guest_ini,
                                                     .user_ini_path = user_ini_off,
                                                     .default_patterns_path = enable_host_pattern,
                                                 }));
        flags.ApplyHostFeaturePatterns(HostInfo{.os_platform = "Linux"});
        PrelaunchResult res = PreparePrelaunchSession({
            .avd = avd_,
            .opts = opts,
            .feature_flags = flags,
            .reporter = reporter_,
            .select_gpu_fn = FakeLavapipeGpuSelector(),
        });
        ASSERT_TRUE(std::holds_alternative<PrelaunchSession>(res));
        EXPECT_TRUE(flags.IsEnabled(S::MINIGBM));
        EXPECT_FALSE(flags.IsEnabled(S::VULKAN_SNAPSHOTS));
        EXPECT_TRUE(flags.IsOverridden(S::VULKAN_SNAPSHOTS));
    }
}

TEST_F(PrelaunchTest, ForwardsTmpDirectoryIntoAvdWritableOptions) {
    AndroidOptions opts{};
    opts.read_only = true;
    const std::filesystem::path expected_tmp = temp_dir_.path / "forwarded_tmp_dir";

    EXPECT_CALL(avd_, PrepareWritableState(_))
            .WillOnce([&expected_tmp](const AvdWritableOptions& writable_opts) {
                EXPECT_TRUE(writable_opts.read_only);
                EXPECT_EQ(writable_opts.tmp_directory, expected_tmp);
                return absl::OkStatus();
            });

    const PrelaunchResult result = PreparePrelaunchSession({
        .avd = avd_,
        .opts = opts,
        .feature_flags = feature_flags_,
        .reporter = reporter_,
        .tmp_directory = expected_tmp,
        .select_gpu_fn = FakeLavapipeGpuSelector(),
    });

    EXPECT_TRUE(std::holds_alternative<PrelaunchSession>(result));
}

}  // namespace
}  // namespace android::goldfish
