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

#include "gpu_device.h"

#include <gtest/gtest.h>

#include <cstring>
#include <fstream>
#include <string>
#include <utility>
#include <vector>

#include "absl/base/log_severity.h"
#include "absl/log/scoped_mock_log.h"
#include "absl/status/status.h"
#include "absl/status/status_matchers.h"
#include "absl/strings/str_cat.h"
#include "gmock/gmock.h"

#include "android/base/testing/test_system.h"
#include "android/cmdline_definitions.h"
#include "android/status/status_matcher_macros.h"
#include "emulator/launcher/gpu_selection.h"
#include "fake_emulator.h"
#include "goldfish/file/file.h"
#include "snapshot_device.h"

namespace android::goldfish::test {

using ::absl::ScopedMockLog;
using ::testing::_;
using ::testing::AllOf;
using ::testing::ElementsAre;
using ::testing::Eq;
using ::testing::HasSubstr;
using ::testing::Not;
using ::testing::Pair;
using ::testing::Return;
using ::testing::ReturnRef;
using ::testing::StartsWith;
using ::testing::UnorderedElementsAre;

namespace {

// On Linux GpuDevice::getQemuEnv() always adds GLIBC_TUNABLES (static TLS for
// the bundled Mesa, see LinuxStaticTlsTunablesEnv); tests that check the rest
// of the environment on every platform strip it here.
absl::flat_hash_map<std::string, std::string> EnvWithoutGlibcTunables(
        absl::flat_hash_map<std::string, std::string> env) {
    env.erase("GLIBC_TUNABLES");
    return env;
}

}  // namespace
TEST(GpuDeviceTest, DefaultSoftwareGpuEnv) {
    base::TestSystem sys("");
    FakeEmulator emu;
    emu.emulator_paths().launcher_directory = "/default/launcher";
    HardwareConfig hw;
    EXPECT_CALL(emu.mock_avd(), Hw()).WillRepeatedly(ReturnRef(hw));

    SnapshotDevice snapshot_dev;
    GpuDevice dev("gpu0", snapshot_dev);
    EXPECT_OK(dev.initialize(emu.config()));
    EXPECT_EQ(dev.getVulkanIcd(), "lavapipe");
    EXPECT_THAT(EnvWithoutGlibcTunables(dev.getQemuEnv(emu.config())),
                UnorderedElementsAre(Pair("ANDROID_EMU_RENDERER", "lavapipe"),
                                     Pair("ANDROID_EMU_VK_ICD", "lavapipe"),
                                     Pair("ANDROID_EGL_ON_EGL", "1"),
                                     Pair("ANGLE_DEFAULT_PLATFORM", "vulkan"),
                                     Pair("ANGLE_FEATURE_OVERRIDES_DISABLED",
                                          "useVkEventForImageBarrier:useVkEventForBufferBarrier"),
                                     Pair("ANDROID_EMULATOR_LAUNCHER_DIR", "/default/launcher")));
}

TEST(GpuDeviceTest, EmitsVirtioGpuGfxstreamDevice) {
    base::TestSystem sys("");
    FakeEmulator emu;
    HardwareConfig hw;
    EXPECT_CALL(emu.mock_avd(), Hw()).WillRepeatedly(ReturnRef(hw));

    ScopedMockLog log(absl::MockLogDefault::kIgnoreUnexpected);
    EXPECT_CALL(log, Log(absl::LogSeverity::kInfo, _,
                         HasSubstr("Using virtio-gpu device: virtio-gpu-gfxstream")));
    log.StartCapturingLogs();
    SnapshotDevice snapshot_dev;
    GpuDevice dev("gpu0", snapshot_dev);
    EXPECT_OK(dev.initialize(emu.config()));
    log.StopCapturingLogs();
    const std::vector<std::string> params = dev.getQemuParameters(emu.config());
    ASSERT_THAT(params, ElementsAre(Eq("-device"), AllOf(HasSubstr("gfxstream-vulkan=on"),
                                                         HasSubstr("wsi=surfaceless"))));
    EXPECT_THAT(params[1], StartsWith("virtio-gpu-gfxstream,"));
}

TEST(GpuDeviceTest, NoWindowUsesSurfacelessWsi) {
    base::TestSystem sys("");
    AndroidOptions opts{};
    opts.no_window = true;
    FakeEmulator emu(opts);
    HardwareConfig hw;
    hw.hw_lcd_width = 1080;
    hw.hw_lcd_height = 2400;
    EXPECT_CALL(emu.mock_avd(), Hw()).WillRepeatedly(ReturnRef(hw));

    SnapshotDevice snapshot_dev;
    GpuDevice dev("gpu0", snapshot_dev);
    EXPECT_OK(dev.initialize(emu.config()));

    EXPECT_THAT(dev.getQemuParameters(emu.config()),
                ElementsAre(Eq("-device"),
                            AllOf(StartsWith("virtio-gpu-gfxstream,"), HasSubstr("wsi=surfaceless"),
                                  Not(HasSubstr("wsi=headless")))));
}

TEST(GpuDeviceTest, EscapesCommasInSnapshotDirectoryAndRendererFeatures) {
    base::TestSystem sys("");
    const fs::path avd_content = sys.GetTempRoot()->Path() / "avd,with,comma";
    ASSERT_OK(base::file::mkdir_recursive(avd_content, 0755));

    char renderer_features[] = "FeatureA:enabled,FeatureB:disabled";
    AndroidOptions opts{.renderer_features = renderer_features};
    FakeEmulator emu(opts);
    HardwareConfig hw;
    hw.hw_lcd_width = 1080;
    hw.hw_lcd_height = 2400;
    EXPECT_CALL(emu.mock_avd(), Hw()).WillRepeatedly(ReturnRef(hw));
    EXPECT_CALL(emu.mock_avd(), GetContentPath()).WillRepeatedly(Return(avd_content));

    SnapshotDevice snapshot_dev;
    EXPECT_OK(snapshot_dev.initialize(emu.config()));
    ASSERT_TRUE(snapshot_dev.is_enabled());

    GpuDevice dev("gpu0", snapshot_dev);
    EXPECT_OK(dev.initialize(emu.config()));

    const fs::path expected_snapshot_dir = avd_content / "snapshots" / "";
    EXPECT_THAT(
            dev.getQemuParameters(emu.config()),
            ElementsAre(Eq("-device"),
                        AllOf(HasSubstr(";FeatureA:enabled,,FeatureB:disabled"),
                              HasSubstr(absl::StrCat("snapshot_directory=",
                                                     Device::EscapeQemuOptionValue(
                                                             expected_snapshot_dir.string()))))));
}

TEST(GpuDeviceTest, SnapshotDirectoryPresentWhenOnlyQuickbootIsOff) {
    base::TestSystem sys("");
    const fs::path avd_content = sys.GetTempRoot()->Path() / "avd";
    ASSERT_OK(base::file::mkdir_recursive(avd_content, 0755));

    // Runtime snapshots (gRPC, console) stay available with -no-snapshot-load
    // -no-snapshot-save, so the GPU still needs its snapshot directory.
    AndroidOptions opts{};
    opts.no_snapshot_load = true;
    opts.no_snapshot_save = true;
    FakeEmulator emu(opts);
    HardwareConfig hw;
    hw.hw_lcd_width = 1080;
    hw.hw_lcd_height = 2400;
    EXPECT_CALL(emu.mock_avd(), Hw()).WillRepeatedly(ReturnRef(hw));
    EXPECT_CALL(emu.mock_avd(), GetContentPath()).WillRepeatedly(Return(avd_content));

    SnapshotDevice snapshot_dev;
    EXPECT_OK(snapshot_dev.initialize(emu.config()));
    ASSERT_FALSE(snapshot_dev.is_enabled());
    ASSERT_TRUE(snapshot_dev.snapshots_enabled());

    GpuDevice dev("gpu0", snapshot_dev);
    EXPECT_OK(dev.initialize(emu.config()));

    const fs::path expected_snapshot_dir = avd_content / "snapshots" / "";
    EXPECT_THAT(
            dev.getQemuParameters(emu.config()),
            ElementsAre(Eq("-device"),
                        AllOf(HasSubstr("VulkanSnapshots:enabled"),
                              HasSubstr(absl::StrCat("snapshot_directory=",
                                                     Device::EscapeQemuOptionValue(
                                                             expected_snapshot_dir.string()))))));
}

TEST(GpuDeviceTest, NoSnapshotDisablesSnapshotDirectory) {
    base::TestSystem sys("");
    const fs::path avd_content = sys.GetTempRoot()->Path() / "avd";
    ASSERT_OK(base::file::mkdir_recursive(avd_content, 0755));

    AndroidOptions opts{};
    opts.no_snapshot = true;
    FakeEmulator emu(opts);
    HardwareConfig hw;
    hw.hw_lcd_width = 1080;
    hw.hw_lcd_height = 2400;
    EXPECT_CALL(emu.mock_avd(), Hw()).WillRepeatedly(ReturnRef(hw));
    EXPECT_CALL(emu.mock_avd(), GetContentPath()).WillRepeatedly(Return(avd_content));

    SnapshotDevice snapshot_dev;
    EXPECT_OK(snapshot_dev.initialize(emu.config()));
    ASSERT_FALSE(snapshot_dev.snapshots_enabled());

    GpuDevice dev("gpu0", snapshot_dev);
    EXPECT_OK(dev.initialize(emu.config()));
    EXPECT_THAT(dev.getQemuParameters(emu.config()),
                ElementsAre(Eq("-device"), AllOf(Not(HasSubstr("VulkanSnapshots:enabled")),
                                                 Not(HasSubstr("snapshot_directory=")))));
}

TEST(GpuDeviceTest, HostGpuModeAndLauncherDirEnv) {
    base::TestSystem sys("");

    FakeEmulator emu;
    emu.emulator_paths().launcher_directory = "/path/to/launcher";
    emu.gpu_selection() = {
        .requested_gpu_mode = "host",
        .emu_renderer = "host",
#if defined(__APPLE__)
        .vulkan_icd = "kosmickrisp",
#else
        .vulkan_icd = "",
#endif
    };
    HardwareConfig hw;
    EXPECT_CALL(emu.mock_avd(), Hw()).WillRepeatedly(ReturnRef(hw));

    SnapshotDevice snapshot_dev;
    GpuDevice dev("gpu0", snapshot_dev);
    EXPECT_OK(dev.initialize(emu.config()));

#if defined(__APPLE__)
    EXPECT_EQ(dev.getVulkanIcd(), "kosmickrisp");
    EXPECT_THAT(dev.getQemuEnv(emu.config()),
                UnorderedElementsAre(Pair("ANDROID_EMU_RENDERER", "host"),
                                     Pair("ANDROID_EMU_VK_ICD", "kosmickrisp"),
                                     Pair("ANDROID_EGL_ON_EGL", "1"),
                                     Pair("ANGLE_DEFAULT_PLATFORM", "vulkan"),
                                     Pair("ANDROID_EMULATOR_LAUNCHER_DIR", "/path/to/launcher")));

    sys.EnvSet("ANDROID_EMU_VK_SELECT_GPU", "1");
    EXPECT_THAT(dev.getQemuEnv(emu.config()),
                UnorderedElementsAre(Pair("ANDROID_EMU_RENDERER", "host"),
                                     Pair("ANDROID_EMU_VK_ICD", "kosmickrisp"),
                                     Pair("ANDROID_EGL_ON_EGL", "1"),
                                     Pair("ANGLE_DEFAULT_PLATFORM", "vulkan"),
                                     Pair("ANDROID_EMULATOR_LAUNCHER_DIR", "/path/to/launcher"),
                                     Pair("ANDROID_EMU_VK_SELECT_GPU", "1")));
#else
    EXPECT_EQ(dev.getVulkanIcd(), "");
    EXPECT_THAT(EnvWithoutGlibcTunables(dev.getQemuEnv(emu.config())),
                UnorderedElementsAre(
                        Pair("ANDROID_EMU_RENDERER", "host"), Pair("ANDROID_EMU_VK_ICD", ""),
                        Pair("ANDROID_EGL_ON_EGL", "1"), Pair("ANGLE_DEFAULT_PLATFORM", "vulkan"),
                        Pair("ANDROID_EMULATOR_LAUNCHER_DIR", "/path/to/launcher")));

    sys.EnvSet("ANDROID_EMU_VK_SELECT_GPU", "1");
    EXPECT_THAT(EnvWithoutGlibcTunables(dev.getQemuEnv(emu.config())),
                UnorderedElementsAre(
                        Pair("ANDROID_EMU_RENDERER", "host"), Pair("ANDROID_EMU_VK_ICD", ""),
                        Pair("ANDROID_EGL_ON_EGL", "1"), Pair("ANGLE_DEFAULT_PLATFORM", "vulkan"),
                        Pair("ANDROID_EMULATOR_LAUNCHER_DIR", "/path/to/launcher"),
                        Pair("ANDROID_EMU_VK_SELECT_GPU", "1")));
#endif
}

TEST(GpuDeviceTest, AngleFeatureOverridesDisabledForLavapipeAndPreservesCaller) {
    base::TestSystem sys("");
    HardwareConfig hw;
    SnapshotDevice snapshot_dev;

    // Lavapipe disables VkEvent-based barriers by default and merges caller overrides without
    // duplicating already-present features.
    {
        FakeEmulator emu;
        EXPECT_CALL(emu.mock_avd(), Hw()).WillRepeatedly(ReturnRef(hw));
        GpuDevice dev("gpu0", snapshot_dev);
        EXPECT_OK(dev.initialize(emu.config()));

        EXPECT_THAT(
                dev.getQemuEnv(emu.config()),
                testing::Contains(Pair("ANGLE_FEATURE_OVERRIDES_DISABLED",
                                       "useVkEventForImageBarrier:useVkEventForBufferBarrier")));

        sys.EnvSet("ANGLE_FEATURE_OVERRIDES_DISABLED", "customFeature:useVkEventForImageBarrier");
        EXPECT_THAT(dev.getQemuEnv(emu.config()),
                    testing::Contains(Pair(
                            "ANGLE_FEATURE_OVERRIDES_DISABLED",
                            "customFeature:useVkEventForImageBarrier:useVkEventForBufferBarrier")));
    }

    // Host GPU mode does not add Lavapipe overrides, but preserves caller overrides when set.
    {
        sys.EnvSet("ANGLE_FEATURE_OVERRIDES_DISABLED", "");
        FakeEmulator emu;
        emu.gpu_selection() = {
            .requested_gpu_mode = "host",
            .emu_renderer = "host",
#if defined(__APPLE__)
            .vulkan_icd = "kosmickrisp",
#else
            .vulkan_icd = "",
#endif
        };
        EXPECT_CALL(emu.mock_avd(), Hw()).WillRepeatedly(ReturnRef(hw));
        GpuDevice dev("gpu0", snapshot_dev);
        EXPECT_OK(dev.initialize(emu.config()));

        EXPECT_THAT(dev.getQemuEnv(emu.config()),
                    Not(testing::Contains(Pair("ANGLE_FEATURE_OVERRIDES_DISABLED", _))));

        sys.EnvSet("ANGLE_FEATURE_OVERRIDES_DISABLED", "customFeature");
        EXPECT_THAT(dev.getQemuEnv(emu.config()),
                    testing::Contains(Pair("ANGLE_FEATURE_OVERRIDES_DISABLED", "customFeature")));
    }
}

#ifdef __linux__
constexpr char kStaticTlsTunable[] = "glibc.rtld.optional_static_tls=16384";

TEST(GpuDeviceTest, LinuxPreloadLibgccEnv) {
    base::TestSystem sys("");
    sys.EnvSet("ANDROID_EMU_PRELOAD_LIBGCC", "1");

    FakeEmulator emu;
    emu.emulator_paths().launcher_directory = "/path/to/launcher";
    HardwareConfig hw;
    EXPECT_CALL(emu.mock_avd(), Hw()).WillRepeatedly(ReturnRef(hw));

    SnapshotDevice snapshot_dev;
    GpuDevice dev("gpu0", snapshot_dev);
    EXPECT_OK(dev.initialize(emu.config()));
    EXPECT_THAT(dev.getQemuEnv(emu.config()),
                UnorderedElementsAre(Pair("ANDROID_EMU_RENDERER", "lavapipe"),
                                     Pair("ANDROID_EMU_VK_ICD", "lavapipe"),
                                     Pair("ANDROID_EGL_ON_EGL", "1"),
                                     Pair("ANGLE_DEFAULT_PLATFORM", "vulkan"),
                                     Pair("ANGLE_FEATURE_OVERRIDES_DISABLED",
                                          "useVkEventForImageBarrier:useVkEventForBufferBarrier"),
                                     Pair("ANDROID_EMULATOR_LAUNCHER_DIR", "/path/to/launcher"),
                                     Pair("GLIBC_TUNABLES", kStaticTlsTunable),
                                     Pair("LD_PRELOAD", "/lib/x86_64-linux-gnu/libgcc_s.so.1")));

    sys.EnvSet("LD_PRELOAD", "/custom/preload.so");
    EXPECT_THAT(
            dev.getQemuEnv(emu.config()),
            UnorderedElementsAre(
                    Pair("ANDROID_EMU_RENDERER", "lavapipe"),
                    Pair("ANDROID_EMU_VK_ICD", "lavapipe"), Pair("ANDROID_EGL_ON_EGL", "1"),
                    Pair("ANGLE_DEFAULT_PLATFORM", "vulkan"),
                    Pair("ANGLE_FEATURE_OVERRIDES_DISABLED",
                         "useVkEventForImageBarrier:useVkEventForBufferBarrier"),
                    Pair("ANDROID_EMULATOR_LAUNCHER_DIR", "/path/to/launcher"),
                    Pair("GLIBC_TUNABLES", kStaticTlsTunable),
                    Pair("LD_PRELOAD", "/lib/x86_64-linux-gnu/libgcc_s.so.1:/custom/preload.so")));
}

// The bundled Mesa GLES libraries need more static TLS than glibc reserves for
// dlopen()ed libraries; the launcher raises the limit without clobbering a
// GLIBC_TUNABLES the user already set.
TEST(GpuDeviceTest, LinuxStaticTlsTunablesEnv) {
    base::TestSystem sys("");
    FakeEmulator emu;
    HardwareConfig hw;
    EXPECT_CALL(emu.mock_avd(), Hw()).WillRepeatedly(ReturnRef(hw));

    SnapshotDevice snapshot_dev;
    GpuDevice dev("gpu0", snapshot_dev);
    EXPECT_OK(dev.initialize(emu.config()));
    EXPECT_THAT(dev.getQemuEnv(emu.config()),
                testing::Contains(Pair("GLIBC_TUNABLES", kStaticTlsTunable)));

    sys.EnvSet("GLIBC_TUNABLES", "glibc.malloc.tcache_count=0");
    EXPECT_THAT(
            dev.getQemuEnv(emu.config()),
            testing::Contains(Pair("GLIBC_TUNABLES", absl::StrCat("glibc.malloc.tcache_count=0:",
                                                                  kStaticTlsTunable))));

    sys.EnvSet("GLIBC_TUNABLES", "glibc.rtld.optional_static_tls=65536");
    EXPECT_THAT(dev.getQemuEnv(emu.config()),
                testing::Contains(Pair("GLIBC_TUNABLES", "glibc.rtld.optional_static_tls=65536")));
}

TEST(GpuDeviceTest, LinuxAngleLibraryPathPrependsAngleAndPreservesExistingLdPath) {
    base::TestSystem sys("");
    const fs::path lib64_dir = sys.GetTempRoot()->Path() / "lib64";
    const fs::path angle_dir = lib64_dir / "gles_angle";
    const fs::path vulkan_dir = lib64_dir / "vulkan";
    ASSERT_OK(base::file::mkdir_recursive(angle_dir, 0755));
    ASSERT_OK(base::file::mkdir_recursive(vulkan_dir, 0755));

    FakeEmulator emu;
    emu.emulator_paths().lib64_directory = lib64_dir;
    HardwareConfig hw;
    EXPECT_CALL(emu.mock_avd(), Hw()).WillRepeatedly(ReturnRef(hw));

    SnapshotDevice snapshot_dev;
    GpuDevice dev("gpu0", snapshot_dev);
    EXPECT_OK(dev.initialize(emu.config()));

    // Unconditionally prepends lib64/gles_angle and lib64/vulkan and sets
    // ANGLE_DEFAULT_PLATFORM=vulkan regardless of host environment variables.
    EXPECT_THAT(
            dev.getQemuEnv(emu.config()),
            AllOf(testing::Contains(Pair("ANGLE_DEFAULT_PLATFORM", "vulkan")),
                  testing::Contains(Pair("LD_LIBRARY_PATH", absl::StrCat(angle_dir.string(), ":",
                                                                         vulkan_dir.string())))));

    // Host ANGLE_DEFAULT_PLATFORM is ignored; QEMU always gets ANGLE over Vulkan.
    sys.EnvSet("ANGLE_DEFAULT_PLATFORM", "other");
    EXPECT_THAT(
            dev.getQemuEnv(emu.config()),
            AllOf(testing::Contains(Pair("ANGLE_DEFAULT_PLATFORM", "vulkan")),
                  testing::Contains(Pair("LD_LIBRARY_PATH", absl::StrCat(angle_dir.string(), ":",
                                                                         vulkan_dir.string())))));

    // Preserves existing LD_LIBRARY_PATH entries after the ANGLE and Vulkan directories.
    sys.EnvSet("LD_LIBRARY_PATH", absl::StrCat(lib64_dir.string(), ":/custom/lib"));
    EXPECT_THAT(dev.getQemuEnv(emu.config()),
                testing::Contains(Pair("LD_LIBRARY_PATH",
                                       absl::StrCat(angle_dir.string(), ":", vulkan_dir.string(),
                                                    ":", lib64_dir.string(), ":/custom/lib"))));
}

TEST(GpuDeviceTest, LinuxAngleLibraryPathWithoutVulkanSubdirAndWithNonAsciiPath) {
    base::TestSystem sys("");
    const fs::path unicode_root =
            sys.GetTempRoot()->Path() / fs::path(std::u8string_view(u8"测试_🚀_é"));
    const fs::path lib64_dir = unicode_root / "lib64";
    const fs::path angle_dir = lib64_dir / "gles_angle";
    ASSERT_OK(base::file::mkdir_recursive(angle_dir, 0755));

    sys.EnvSet("LD_LIBRARY_PATH", lib64_dir.string());

    FakeEmulator emu;
    emu.emulator_paths().lib64_directory = lib64_dir;
    HardwareConfig hw;
    EXPECT_CALL(emu.mock_avd(), Hw()).WillRepeatedly(ReturnRef(hw));

    SnapshotDevice snapshot_dev;
    GpuDevice dev("gpu0", snapshot_dev);
    EXPECT_OK(dev.initialize(emu.config()));

    EXPECT_THAT(dev.getQemuEnv(emu.config()),
                testing::Contains(Pair("LD_LIBRARY_PATH",
                                       absl::StrCat(angle_dir.string(), ":", lib64_dir.string()))));
}

TEST(GpuDeviceTest, LinuxAngleLibraryPathLogsErrorWhenGlesAngleDirMissing) {
    base::TestSystem sys("");
    const fs::path lib64_dir = sys.GetTempRoot()->Path() / "lib64";
    ASSERT_OK(base::file::mkdir_recursive(lib64_dir, 0755));

    FakeEmulator emu;
    emu.emulator_paths().lib64_directory = lib64_dir;
    HardwareConfig hw;
    EXPECT_CALL(emu.mock_avd(), Hw()).WillRepeatedly(ReturnRef(hw));

    SnapshotDevice snapshot_dev;
    GpuDevice dev("gpu0", snapshot_dev);
    EXPECT_OK(dev.initialize(emu.config()));

    ScopedMockLog log(absl::MockLogDefault::kIgnoreUnexpected);
    EXPECT_CALL(log, Log(absl::LogSeverity::kError, _,
                         AllOf(HasSubstr("gles_angle"), HasSubstr("was not found"))));
    log.StartCapturingLogs();
    const auto env = dev.getQemuEnv(emu.config());
    log.StopCapturingLogs();

    EXPECT_THAT(env, Not(testing::Contains(Pair("LD_LIBRARY_PATH", _))));
}

TEST(GpuDeviceTest, LinuxAngleLibraryPathLogsErrorWhenLib64DirEmptyOrNotDirectory) {
    base::TestSystem sys("");

    FakeEmulator emu;
    emu.emulator_paths().lib64_directory.clear();
    HardwareConfig hw;
    EXPECT_CALL(emu.mock_avd(), Hw()).WillRepeatedly(ReturnRef(hw));

    SnapshotDevice snapshot_dev;
    GpuDevice dev("gpu0", snapshot_dev);
    EXPECT_OK(dev.initialize(emu.config()));

    {
        ScopedMockLog log(absl::MockLogDefault::kIgnoreUnexpected);
        EXPECT_CALL(log, Log(absl::LogSeverity::kError, _,
                             HasSubstr("emulator lib64 directory is not configured")));
        log.StartCapturingLogs();
        EXPECT_THAT(dev.getQemuEnv(emu.config()),
                    Not(testing::Contains(Pair("LD_LIBRARY_PATH", _))));
        log.StopCapturingLogs();
    }

    const fs::path lib64_dir = sys.GetTempRoot()->Path() / "lib64_file_conflict";
    ASSERT_OK(base::file::mkdir_recursive(lib64_dir, 0755));
    const fs::path gles_angle_file = lib64_dir / "gles_angle";
    ASSERT_OK(base::file::touch(gles_angle_file));
    emu.emulator_paths().lib64_directory = lib64_dir;

    {
        ScopedMockLog log(absl::MockLogDefault::kIgnoreUnexpected);
        EXPECT_CALL(log, Log(absl::LogSeverity::kError, _,
                             AllOf(HasSubstr("gles_angle"), HasSubstr("is not a directory"))));
        log.StartCapturingLogs();
        EXPECT_THAT(dev.getQemuEnv(emu.config()),
                    Not(testing::Contains(Pair("LD_LIBRARY_PATH", _))));
        log.StopCapturingLogs();
    }
}
#endif

TEST(GpuDeviceTest, RendererFeaturesRespectFeatureFlags) {
    using S = android_studio::EmulatorFeatureFlagState;
    base::TestSystem sys("");
    const fs::path avd_content = sys.GetTempRoot()->Path() / "avd";
    ASSERT_OK(base::file::mkdir_recursive(avd_content, 0755));

    HardwareConfig hw;
    hw.hw_lcd_width = 1080;
    hw.hw_lcd_height = 2400;

    // Default flags: GuestVulkanOnly, VulkanNativeSwapchain, VulkanVirtualQueue,
    // Minigbm, VulkanSnapshots, VulkanUseDedicatedAhbMemoryType enabled;
    // VulkanBatchedDescriptorSetUpdate disabled.
    {
        FakeEmulator emu;
        EXPECT_CALL(emu.mock_avd(), Hw()).WillRepeatedly(ReturnRef(hw));
        EXPECT_CALL(emu.mock_avd(), GetContentPath()).WillRepeatedly(Return(avd_content));

        SnapshotDevice snapshot_dev;
        EXPECT_OK(snapshot_dev.initialize(emu.config()));
        GpuDevice dev("gpu0", snapshot_dev);
        EXPECT_OK(dev.initialize(emu.config()));

        EXPECT_THAT(dev.getQemuParameters(emu.config()),
                    ElementsAre(Eq("-device"),
                                AllOf(HasSubstr("GuestVulkanOnly:enabled"),
                                      HasSubstr("VulkanNativeSwapchain:enabled"),
                                      HasSubstr("VulkanVirtualQueue:enabled"),
                                      HasSubstr("Minigbm:enabled"),
                                      HasSubstr("VulkanSnapshots:enabled"),
                                      HasSubstr("VulkanBatchedDescriptorSetUpdate:disabled"),
                                      HasSubstr("VulkanUseDedicatedAhbMemoryType:enabled"),
                                      testing::Not(HasSubstr("x-gfxstream-gles=on")))));
    }

    // Disabling VulkanVirtualQueue, VulkanSnapshots, VulkanUseDedicatedAhbMemoryType
    // and enabling VulkanBatchedDescriptorSetUpdate + optional Vulkan debug/memory flags
    // (with -no-vulkan-composition requesting host GLES composition).
    {
        FakeEmulator emu(AndroidOptions{.no_vulkan_composition = true});
        emu.feature_flags().SetEnabledOverride(S::VULKAN_VIRTUAL_QUEUE, false);
        emu.feature_flags().SetEnabledOverride(S::VULKAN_SNAPSHOTS, false);
        emu.feature_flags().SetEnabledOverride(S::VULKAN_USE_DEDICATED_AHB_MEMORY_TYPE, false);
        emu.feature_flags().SetEnabledOverride(S::VULKAN_BATCHED_DESCRIPTOR_SET_UPDATE, true);
        emu.feature_flags().SetEnabledOverride(S::BYPASS_VULKAN_DEVICE_FEATURE_OVERRIDES, true);
        emu.feature_flags().SetEnabledOverride(S::VULKAN_ALLOCATE_DEVICE_MEMORY_ONLY, true);
        emu.feature_flags().SetEnabledOverride(S::VULKAN_ALLOCATE_HOST_MEMORY, true);
        emu.feature_flags().SetEnabledOverride(S::VULKAN_DEBUG_UTILS, true);
        emu.feature_flags().SetEnabledOverride(S::VULKAN_COMMAND_BUFFER_CHECKPOINTS, true);
        emu.feature_flags().SetEnabledOverride(S::VULKAN_ROBUSTNESS, true);
        emu.feature_flags().SetEnabledOverride(S::VULKAN_PROTECTED_MEMORY_EMULATION, true);
        EXPECT_CALL(emu.mock_avd(), Hw()).WillRepeatedly(ReturnRef(hw));
        EXPECT_CALL(emu.mock_avd(), GetContentPath()).WillRepeatedly(Return(avd_content));

        SnapshotDevice snapshot_dev;
        EXPECT_OK(snapshot_dev.initialize(emu.config()));
        GpuDevice dev("gpu0", snapshot_dev);
        EXPECT_OK(dev.initialize(emu.config()));

        EXPECT_THAT(
                dev.getQemuParameters(emu.config()),
                ElementsAre(
                        Eq("-device"),
                        AllOf(HasSubstr("GuestVulkanOnly:enabled"),
                              testing::Not(HasSubstr("VulkanNativeSwapchain:enabled")),
                              testing::Not(HasSubstr("VulkanVirtualQueue:enabled")),
                              testing::Not(HasSubstr("VulkanSnapshots:enabled")),
                              testing::Not(HasSubstr("VulkanUseDedicatedAhbMemoryType:enabled")),
                              HasSubstr("x-gfxstream-gles=on"),
                              HasSubstr("VulkanBatchedDescriptorSetUpdate:enabled;"),
                              HasSubstr("BypassVulkanDeviceFeatureOverrides:enabled"),
                              HasSubstr("VulkanAllocateDeviceMemoryOnly:enabled"),
                              HasSubstr("VulkanAllocateHostMemory:enabled"),
                              HasSubstr("VulkanDebugUtils:enabled"),
                              HasSubstr("VulkanCommandBufferCheckpoints:enabled"),
                              HasSubstr("VulkanRobustness:enabled"),
                              HasSubstr("VulkanProtectedMemoryEmulation:enabled"))));
    }

    // VulkanVirtualQueue follows its feature flag regardless of systemui_renderer (skiagl or
    // graphite).
    {
        char skiagl[] = "skiagl";
        FakeEmulator skiagl_on_emu(AndroidOptions{.systemui_renderer = skiagl});
        EXPECT_CALL(skiagl_on_emu.mock_avd(), Hw()).WillRepeatedly(ReturnRef(hw));
        EXPECT_CALL(skiagl_on_emu.mock_avd(), GetContentPath()).WillRepeatedly(Return(avd_content));

        SnapshotDevice snapshot_dev;
        EXPECT_OK(snapshot_dev.initialize(skiagl_on_emu.config()));
        GpuDevice dev("gpu0", snapshot_dev);
        EXPECT_OK(dev.initialize(skiagl_on_emu.config()));
        EXPECT_THAT(dev.getQemuParameters(skiagl_on_emu.config()),
                    ElementsAre(Eq("-device"), HasSubstr("VulkanVirtualQueue:enabled")));

        FakeEmulator skiagl_off_emu(AndroidOptions{.systemui_renderer = skiagl});
        skiagl_off_emu.feature_flags().SetEnabledOverride(S::VULKAN_VIRTUAL_QUEUE, false);
        EXPECT_CALL(skiagl_off_emu.mock_avd(), Hw()).WillRepeatedly(ReturnRef(hw));
        EXPECT_CALL(skiagl_off_emu.mock_avd(), GetContentPath())
                .WillRepeatedly(Return(avd_content));
        EXPECT_THAT(dev.getQemuParameters(skiagl_off_emu.config()),
                    ElementsAre(Eq("-device"), Not(HasSubstr("VulkanVirtualQueue:enabled"))));

        char graphite[] = "graphite";
        FakeEmulator graphite_emu(AndroidOptions{.systemui_renderer = graphite});
        EXPECT_CALL(graphite_emu.mock_avd(), Hw()).WillRepeatedly(ReturnRef(hw));
        EXPECT_CALL(graphite_emu.mock_avd(), GetContentPath()).WillRepeatedly(Return(avd_content));
        EXPECT_THAT(dev.getQemuParameters(graphite_emu.config()),
                    ElementsAre(Eq("-device"), HasSubstr("VulkanVirtualQueue:enabled")));
    }
}

TEST(GpuDeviceTest, Api36ConfiguresGoldfishPipeGlobalsAndSnapshotDirectory) {
    using S = android_studio::EmulatorFeatureFlagState;
    base::TestSystem sys("");
    const fs::path avd_content = sys.GetTempRoot()->Path() / "avd";
    ASSERT_OK(base::file::mkdir_recursive(avd_content, 0755));

    FakeEmulator emu;
    emu.feature_flags().SetEnabledOverride(S::MINIGBM, false);
    emu.feature_flags().SetEnabledOverride(S::GUEST_ANGLE, false);
    HardwareConfig hw;
    hw.hw_lcd_width = 1080;
    hw.hw_lcd_height = 2400;
    EXPECT_CALL(emu.mock_avd(), Hw()).WillRepeatedly(ReturnRef(hw));
    EXPECT_CALL(emu.mock_avd(), GetContentPath()).WillRepeatedly(Return(avd_content));
    EXPECT_CALL(emu.mock_avd(), ApiLevel()).WillRepeatedly(Return(36));

    SnapshotDevice snapshot_dev;
    ASSERT_OK(snapshot_dev.initialize(emu.config()));
    ASSERT_TRUE(snapshot_dev.snapshots_enabled());

    GpuDevice dev("gpu0", snapshot_dev);
    ASSERT_OK(dev.initialize(emu.config()));
    const auto env = dev.getQemuEnv(emu.config());
    for (const auto& [key, value] : env) {
        EXPECT_THAT(value, Not(HasSubstr("swiftshader"))) << key;
    }
    const auto params = dev.getQemuParameters(emu.config());
    for (const std::string& param : params) {
        EXPECT_THAT(param, Not(HasSubstr("swiftshader")));
    }
    const fs::path expected_snapshot_dir = avd_content / "snapshots" / "";

    EXPECT_THAT(params, Not(testing::Contains(Eq("-device"))));
    EXPECT_THAT(params, testing::Contains(Eq("-global")));
    EXPECT_THAT(params, testing::Contains(Eq("driver=goldfish_pipe,property=xres,value=1080")));
    EXPECT_THAT(params, testing::Contains(Eq("driver=goldfish_pipe,property=yres,value=2400")));
    EXPECT_THAT(params,
                testing::Contains(Eq("driver=goldfish_pipe,property=guest_api_level,value=36")));
    EXPECT_THAT(params,
                testing::Contains(StartsWith("driver=goldfish_pipe,property=renderer_features,"
                                             "value=")));
    EXPECT_THAT(params, testing::Contains(HasSubstr("Vulkan:enabled")));
    EXPECT_THAT(params, testing::Contains(HasSubstr("VulkanSnapshots:enabled")));
    EXPECT_THAT(params, testing::Contains(HasSubstr("GlAsyncSwap:enabled")));
    EXPECT_THAT(params, testing::Contains(HasSubstr("GlDirectMem:enabled")));
    EXPECT_THAT(params, testing::Contains(HasSubstr("HasSharedSlotsHostMemoryAllocator:enabled")));
    EXPECT_THAT(params, testing::Contains(HasSubstr("RefCountPipe:enabled")));
    EXPECT_THAT(params, testing::Contains(HasSubstr("YuvCache:enabled")));
    EXPECT_THAT(params, testing::Contains(HasSubstr("HostComposition:enabled")));
    EXPECT_THAT(params, testing::Contains(HasSubstr("VulkanVirtualQueue:enabled")));
    EXPECT_THAT(params, Not(testing::Contains(HasSubstr("Minigbm:enabled"))));
    EXPECT_THAT(params, Not(testing::Contains(HasSubstr("GuestVulkanOnly:enabled"))));
    EXPECT_THAT(params, Not(testing::Contains(HasSubstr("VulkanNativeSwapchain:enabled"))));
    EXPECT_THAT(params,
                Not(testing::Contains(HasSubstr("VulkanUseDedicatedAhbMemoryType:enabled"))));
    EXPECT_THAT(params, testing::Contains(Eq(absl::StrCat(
                                "driver=goldfish_pipe,property=snapshot_directory,value=",
                                Device::EscapeQemuOptionValue(expected_snapshot_dir.string())))));
    // Plain phone AVD: no secondary foldable display console.
    EXPECT_THAT(params, Not(testing::Contains(HasSubstr("property=secondary_xres"))));
    EXPECT_THAT(params, Not(testing::Contains(HasSubstr("property=secondary_yres"))));
}

TEST(GpuDeviceTest, LegacyGoldfishPipeEnablesGuestAngleOnApi31To36WhenFeatureEnabled) {
    using S = android_studio::EmulatorFeatureFlagState;
    base::TestSystem sys("");
    const fs::path avd_content = sys.GetTempRoot()->Path() / "avd";
    ASSERT_OK(base::file::mkdir_recursive(avd_content, 0755));

    HardwareConfig hw;
    hw.hw_lcd_width = 2560;
    hw.hw_lcd_height = 2558;

    // API 34 with MINIGBM=false and GUEST_ANGLE=true (e.g. XR legacy mode).
    {
        FakeEmulator emu;
        emu.feature_flags().SetEnabledOverride(S::MINIGBM, false);
        EXPECT_CALL(emu.mock_avd(), Hw()).WillRepeatedly(ReturnRef(hw));
        EXPECT_CALL(emu.mock_avd(), GetContentPath()).WillRepeatedly(Return(avd_content));
        EXPECT_CALL(emu.mock_avd(), ApiLevel()).WillRepeatedly(Return(34));

        SnapshotDevice snapshot_dev;
        ASSERT_OK(snapshot_dev.initialize(emu.config()));
        GpuDevice dev("gpu0", snapshot_dev);
        ASSERT_OK(dev.initialize(emu.config()));

        const auto params = dev.getQemuParameters(emu.config());
        EXPECT_THAT(params, testing::Contains(HasSubstr("GuestVulkanOnly:enabled")));
        EXPECT_THAT(params, testing::Contains(HasSubstr("VulkanNativeSwapchain:enabled")));
        EXPECT_THAT(params, testing::Contains(HasSubstr("Vulkan:enabled")));
        EXPECT_THAT(params, testing::Contains(HasSubstr("VulkanSnapshots:enabled")));
        EXPECT_THAT(params, testing::Contains(HasSubstr("VulkanVirtualQueue:enabled")));
    }

    // -no-snapshot omits VulkanSnapshots:enabled on legacy goldfish_pipe.
    {
        FakeEmulator emu(AndroidOptions{.no_snapshot = true});
        emu.feature_flags().SetEnabledOverride(S::MINIGBM, false);
        EXPECT_CALL(emu.mock_avd(), Hw()).WillRepeatedly(ReturnRef(hw));
        EXPECT_CALL(emu.mock_avd(), GetContentPath()).WillRepeatedly(Return(avd_content));
        EXPECT_CALL(emu.mock_avd(), ApiLevel()).WillRepeatedly(Return(34));

        SnapshotDevice snapshot_dev;
        ASSERT_OK(snapshot_dev.initialize(emu.config()));
        GpuDevice dev("gpu0", snapshot_dev);
        ASSERT_OK(dev.initialize(emu.config()));

        const auto params = dev.getQemuParameters(emu.config());
        EXPECT_THAT(params, testing::Contains(HasSubstr("Vulkan:enabled")));
        EXPECT_THAT(params, Not(testing::Contains(HasSubstr("VulkanSnapshots:enabled"))));
    }

    // Disabling the VulkanSnapshots feature flag omits VulkanSnapshots:enabled on legacy.
    {
        FakeEmulator emu;
        emu.feature_flags().SetEnabledOverride(S::MINIGBM, false);
        emu.feature_flags().SetEnabledOverride(S::VULKAN_SNAPSHOTS, false);
        EXPECT_CALL(emu.mock_avd(), Hw()).WillRepeatedly(ReturnRef(hw));
        EXPECT_CALL(emu.mock_avd(), GetContentPath()).WillRepeatedly(Return(avd_content));
        EXPECT_CALL(emu.mock_avd(), ApiLevel()).WillRepeatedly(Return(34));

        SnapshotDevice snapshot_dev;
        ASSERT_OK(snapshot_dev.initialize(emu.config()));
        GpuDevice dev("gpu0", snapshot_dev);
        ASSERT_OK(dev.initialize(emu.config()));

        const auto params = dev.getQemuParameters(emu.config());
        EXPECT_THAT(params, testing::Contains(HasSubstr("Vulkan:enabled")));
        EXPECT_THAT(params, Not(testing::Contains(HasSubstr("VulkanSnapshots:enabled"))));
    }

    // -no-vulkan-composition omits VulkanNativeSwapchain while keeping GuestVulkanOnly.
    {
        FakeEmulator emu(AndroidOptions{.no_vulkan_composition = true});
        emu.feature_flags().SetEnabledOverride(S::MINIGBM, false);
        EXPECT_CALL(emu.mock_avd(), Hw()).WillRepeatedly(ReturnRef(hw));
        EXPECT_CALL(emu.mock_avd(), GetContentPath()).WillRepeatedly(Return(avd_content));
        EXPECT_CALL(emu.mock_avd(), ApiLevel()).WillRepeatedly(Return(34));

        SnapshotDevice snapshot_dev;
        ASSERT_OK(snapshot_dev.initialize(emu.config()));
        GpuDevice dev("gpu0", snapshot_dev);
        ASSERT_OK(dev.initialize(emu.config()));

        const auto params = dev.getQemuParameters(emu.config());
        EXPECT_THAT(params, testing::Contains(HasSubstr("GuestVulkanOnly:enabled")));
        EXPECT_THAT(params, Not(testing::Contains(HasSubstr("VulkanNativeSwapchain:enabled"))));
    }

    // Disabling GuestAngle omits both GuestVulkanOnly and VulkanNativeSwapchain.
    {
        FakeEmulator emu;
        emu.feature_flags().SetEnabledOverride(S::MINIGBM, false);
        emu.feature_flags().SetEnabledOverride(S::GUEST_ANGLE, false);
        EXPECT_CALL(emu.mock_avd(), Hw()).WillRepeatedly(ReturnRef(hw));
        EXPECT_CALL(emu.mock_avd(), GetContentPath()).WillRepeatedly(Return(avd_content));
        EXPECT_CALL(emu.mock_avd(), ApiLevel()).WillRepeatedly(Return(34));

        SnapshotDevice snapshot_dev;
        ASSERT_OK(snapshot_dev.initialize(emu.config()));
        GpuDevice dev("gpu0", snapshot_dev);
        ASSERT_OK(dev.initialize(emu.config()));

        const auto params = dev.getQemuParameters(emu.config());
        EXPECT_THAT(params, Not(testing::Contains(HasSubstr("GuestVulkanOnly:enabled"))));
        EXPECT_THAT(params, Not(testing::Contains(HasSubstr("VulkanNativeSwapchain:enabled"))));
        EXPECT_THAT(params, testing::Contains(HasSubstr("VulkanSnapshots:enabled")));
    }

    // Explicit -renderer-features Vulkan:disabled suppresses GuestVulkanOnly/VulkanNativeSwapchain.
    {
        char vk_disabled[] = "Vulkan:disabled";
        FakeEmulator emu(AndroidOptions{.renderer_features = vk_disabled});
        emu.feature_flags().SetEnabledOverride(S::MINIGBM, false);
        EXPECT_CALL(emu.mock_avd(), Hw()).WillRepeatedly(ReturnRef(hw));
        EXPECT_CALL(emu.mock_avd(), GetContentPath()).WillRepeatedly(Return(avd_content));
        EXPECT_CALL(emu.mock_avd(), ApiLevel()).WillRepeatedly(Return(34));

        SnapshotDevice snapshot_dev;
        ASSERT_OK(snapshot_dev.initialize(emu.config()));
        GpuDevice dev("gpu0", snapshot_dev);
        ASSERT_OK(dev.initialize(emu.config()));

        const auto params = dev.getQemuParameters(emu.config());
        EXPECT_THAT(params, Not(testing::Contains(HasSubstr("GuestVulkanOnly:enabled"))));
        EXPECT_THAT(params, Not(testing::Contains(HasSubstr("VulkanNativeSwapchain:enabled"))));
        EXPECT_THAT(params, Not(testing::Contains(HasSubstr("VulkanSnapshots:enabled"))));
    }

    // API <= 30 keeps Vulkan off and never emits GuestVulkanOnly/VulkanNativeSwapchain.
    {
        FakeEmulator emu;
        emu.feature_flags().SetEnabledOverride(S::MINIGBM, false);
        EXPECT_CALL(emu.mock_avd(), Hw()).WillRepeatedly(ReturnRef(hw));
        EXPECT_CALL(emu.mock_avd(), GetContentPath()).WillRepeatedly(Return(avd_content));
        EXPECT_CALL(emu.mock_avd(), ApiLevel()).WillRepeatedly(Return(30));

        SnapshotDevice snapshot_dev;
        ASSERT_OK(snapshot_dev.initialize(emu.config()));
        GpuDevice dev("gpu0", snapshot_dev);
        ASSERT_OK(dev.initialize(emu.config()));

        const auto params = dev.getQemuParameters(emu.config());
        EXPECT_THAT(params, Not(testing::Contains(HasSubstr("GuestVulkanOnly:enabled"))));
        EXPECT_THAT(params, Not(testing::Contains(HasSubstr("VulkanNativeSwapchain:enabled"))));
        EXPECT_THAT(params, Not(testing::Contains(HasSubstr("VulkanSnapshots:enabled"))));
    }
}

TEST(GpuDeviceTest, Api36GoldfishPipeConfiguresSecondaryDisplayForExternalFoldableRegion) {
    using S = android_studio::EmulatorFeatureFlagState;
    base::TestSystem sys("");
    SnapshotDevice snapshot_dev;

    const auto get_params = [&](const HardwareConfig& hw, int api_level = 36) {
        FakeEmulator emu;
        emu.feature_flags().SetEnabledOverride(S::MINIGBM, false);
        EXPECT_CALL(emu.mock_avd(), Hw()).WillRepeatedly(ReturnRef(hw));
        EXPECT_CALL(emu.mock_avd(), ApiLevel()).WillRepeatedly(Return(api_level));
        GpuDevice dev("gpu0", snapshot_dev);
        EXPECT_OK(dev.initialize(emu.config()));
        return dev.getQemuParameters(emu.config());
    };

    HardwareConfig dual_screen_fold;
    dual_screen_fold.hw_lcd_width = 2076;
    dual_screen_fold.hw_lcd_height = 2152;
    dual_screen_fold.hw_sensor_hinge = true;
    dual_screen_fold.hw_displayRegion_0_1_width = 1080;
    dual_screen_fold.hw_displayRegion_0_1_height = 2364;
    const auto fold_params = get_params(dual_screen_fold);
    EXPECT_THAT(fold_params,
                testing::Contains(Eq("driver=goldfish_pipe,property=secondary_xres,value=1080")));
    EXPECT_THAT(fold_params,
                testing::Contains(Eq("driver=goldfish_pipe,property=secondary_yres,value=2364")));

    // API 34 enables secondary foldable display; API <= 33 omits it.
    EXPECT_THAT(get_params(dual_screen_fold, /*api_level=*/34),
                testing::Contains(Eq("driver=goldfish_pipe,property=secondary_xres,value=1080")));
    EXPECT_THAT(get_params(dual_screen_fold, /*api_level=*/33),
                Not(testing::Contains(HasSubstr("property=secondary_xres"))));

    HardwareConfig single_screen_flip;
    single_screen_flip.hw_lcd_width = 1080;
    single_screen_flip.hw_lcd_height = 2640;
    single_screen_flip.hw_sensor_hinge = true;
    single_screen_flip.hw_displayRegion_0_1_width = 0;
    single_screen_flip.hw_displayRegion_0_1_height = 0;
    const auto flip_params = get_params(single_screen_flip);
    EXPECT_THAT(flip_params, Not(testing::Contains(HasSubstr("property=secondary_xres"))));
    EXPECT_THAT(flip_params, Not(testing::Contains(HasSubstr("property=secondary_yres"))));

    HardwareConfig hinge_disabled;
    hinge_disabled.hw_lcd_width = 2076;
    hinge_disabled.hw_lcd_height = 2152;
    hinge_disabled.hw_sensor_hinge = false;
    hinge_disabled.hw_displayRegion_0_1_width = 1080;
    hinge_disabled.hw_displayRegion_0_1_height = 2364;
    const auto hinge_disabled_params = get_params(hinge_disabled);
    EXPECT_THAT(hinge_disabled_params,
                Not(testing::Contains(HasSubstr("property=secondary_xres"))));
    EXPECT_THAT(hinge_disabled_params,
                Not(testing::Contains(HasSubstr("property=secondary_yres"))));

    HardwareConfig phone;
    phone.hw_lcd_width = 1080;
    phone.hw_lcd_height = 2400;
    phone.hw_device_name = "pixel_9";
    const auto phone_params = get_params(phone);
    EXPECT_THAT(phone_params, Not(testing::Contains(HasSubstr("property=secondary_xres"))));
    EXPECT_THAT(phone_params, Not(testing::Contains(HasSubstr("property=secondary_yres"))));
}

TEST(GpuDeviceTest, Api37VirtioGpuMaxOutputsRequiresExternalFoldableDisplayRegion) {
    base::TestSystem sys("");
    SnapshotDevice snapshot_dev;

    const auto get_params = [&](const HardwareConfig& hw) {
        FakeEmulator emu;
        EXPECT_CALL(emu.mock_avd(), Hw()).WillRepeatedly(ReturnRef(hw));
        EXPECT_CALL(emu.mock_avd(), ApiLevel()).WillRepeatedly(Return(37));
        GpuDevice dev("gpu0", snapshot_dev);
        EXPECT_OK(dev.initialize(emu.config()));
        return dev.getQemuParameters(emu.config());
    };

    HardwareConfig dual_screen_fold;
    dual_screen_fold.hw_lcd_width = 2076;
    dual_screen_fold.hw_lcd_height = 2152;
    dual_screen_fold.hw_sensor_hinge = true;
    dual_screen_fold.hw_displayRegion_0_1_width = 1080;
    dual_screen_fold.hw_displayRegion_0_1_height = 2364;
    EXPECT_THAT(get_params(dual_screen_fold), testing::Contains(HasSubstr("max_outputs=2")));

    HardwareConfig single_screen_flip;
    single_screen_flip.hw_lcd_width = 1080;
    single_screen_flip.hw_lcd_height = 2640;
    single_screen_flip.hw_sensor_hinge = true;
    single_screen_flip.hw_displayRegion_0_1_width = 0;
    single_screen_flip.hw_displayRegion_0_1_height = 0;
    EXPECT_THAT(get_params(single_screen_flip), Not(testing::Contains(HasSubstr("max_outputs=2"))));
}

TEST(GpuDeviceTest, Api36WithMinigbmFeatureUsesVirtioGpuGfxstream) {
    using S = android_studio::EmulatorFeatureFlagState;
    base::TestSystem sys("");
    const fs::path avd_content = sys.GetTempRoot()->Path() / "avd";
    ASSERT_OK(base::file::mkdir_recursive(avd_content, 0755));

    FakeEmulator emu;
    emu.feature_flags().SetEnabledOverride(S::MINIGBM, true);
    HardwareConfig hw;
    hw.hw_lcd_width = 1080;
    hw.hw_lcd_height = 2400;
    EXPECT_CALL(emu.mock_avd(), Hw()).WillRepeatedly(ReturnRef(hw));
    EXPECT_CALL(emu.mock_avd(), GetContentPath()).WillRepeatedly(Return(avd_content));
    EXPECT_CALL(emu.mock_avd(), ApiLevel()).WillRepeatedly(Return(36));

    SnapshotDevice snapshot_dev;
    ASSERT_OK(snapshot_dev.initialize(emu.config()));
    ASSERT_TRUE(snapshot_dev.snapshots_enabled());

    GpuDevice dev("gpu0", snapshot_dev);
    ASSERT_OK(dev.initialize(emu.config()));
    const auto params = dev.getQemuParameters(emu.config());

    EXPECT_THAT(params, Not(testing::Contains(Eq("-global"))));
    EXPECT_THAT(params, ElementsAre(Eq("-device"), StartsWith("virtio-gpu-gfxstream,")));
    EXPECT_THAT(params[1], HasSubstr("id=gpu0"));
    EXPECT_THAT(params[1], HasSubstr("gfxstream-vulkan=on"));
    EXPECT_THAT(params[1], Not(HasSubstr("x-gfxstream-gles=on")));
    EXPECT_THAT(params[1], HasSubstr("x-gfxstream-composer=on"));
    EXPECT_THAT(params[1], HasSubstr("GuestVulkanOnly:enabled"));
    EXPECT_THAT(params[1], HasSubstr("VulkanNativeSwapchain:enabled"));
    EXPECT_THAT(params[1], HasSubstr("Vulkan:enabled"));
    EXPECT_THAT(params[1], HasSubstr("VulkanSnapshots:enabled"));
    EXPECT_THAT(params[1], HasSubstr("VulkanVirtualQueue:enabled"));
    EXPECT_THAT(params[1], HasSubstr("Minigbm:enabled"));
    EXPECT_THAT(params[1], HasSubstr("VulkanUseDedicatedAhbMemoryType:enabled"));
    EXPECT_THAT(params[1], Not(HasSubstr("HostComposition:enabled")));
}

TEST(GpuDeviceTest, FailsWhenMinigbmEnabledWithoutGuestAngle) {
    using S = android_studio::EmulatorFeatureFlagState;
    base::TestSystem sys("");
    HardwareConfig hw;
    SnapshotDevice snapshot_dev;

    // API 37+ with GuestAngle explicitly disabled via override.
    {
        FakeEmulator emu;
        emu.feature_flags().SetEnabledOverride(S::GUEST_ANGLE, false);
        EXPECT_CALL(emu.mock_avd(), Hw()).WillRepeatedly(ReturnRef(hw));
        GpuDevice dev("gpu0", snapshot_dev);
        const absl::Status status = dev.initialize(emu.config());
        EXPECT_EQ(status.code(), absl::StatusCode::kInvalidArgument);
        EXPECT_THAT(status.message(), AllOf(HasSubstr("cannot be disabled"),
                                            HasSubstr("remove the GuestAngle override")));
    }

    // API 37+ with GuestAngle missing from baseline (not overridden).
    {
        FakeEmulator emu;
        emu.feature_flags() = FeatureFlags::CreateForTesting({S::MINIGBM});
        EXPECT_CALL(emu.mock_avd(), Hw()).WillRepeatedly(ReturnRef(hw));
        GpuDevice dev("gpu0", snapshot_dev);
        const absl::Status status = dev.initialize(emu.config());
        EXPECT_EQ(status.code(), absl::StatusCode::kInvalidArgument);
        EXPECT_THAT(status.message(),
                    AllOf(HasSubstr("advancedFeatures.ini"), HasSubstr("feature patterns"),
                          HasSubstr("enable GuestAngle")));
    }

    // Below API 37 with -feature Minigbm enabled but GuestAngle disabled in baseline.
    {
        FakeEmulator emu;
        emu.feature_flags() = FeatureFlags::CreateForTesting({});
        emu.feature_flags().SetEnabledOverride(S::MINIGBM, true);
        EXPECT_CALL(emu.mock_avd(), Hw()).WillRepeatedly(ReturnRef(hw));
        EXPECT_CALL(emu.mock_avd(), ApiLevel()).WillRepeatedly(Return(36));
        GpuDevice dev("gpu0", snapshot_dev);
        const absl::Status status = dev.initialize(emu.config());
        EXPECT_EQ(status.code(), absl::StatusCode::kInvalidArgument);
        EXPECT_THAT(status.message(),
                    AllOf(HasSubstr("advancedFeatures.ini"), HasSubstr("feature patterns"),
                          HasSubstr("enable GuestAngle")));
    }

    // Below API 37 with -feature Minigbm,-GuestAngle (overridden off).
    {
        FakeEmulator emu;
        emu.feature_flags().SetEnabledOverride(S::MINIGBM, true);
        emu.feature_flags().SetEnabledOverride(S::GUEST_ANGLE, false);
        EXPECT_CALL(emu.mock_avd(), Hw()).WillRepeatedly(ReturnRef(hw));
        EXPECT_CALL(emu.mock_avd(), ApiLevel()).WillRepeatedly(Return(34));
        GpuDevice dev("gpu0", snapshot_dev);
        const absl::Status status = dev.initialize(emu.config());
        EXPECT_EQ(status.code(), absl::StatusCode::kInvalidArgument);
        EXPECT_THAT(status.message(), AllOf(HasSubstr("cannot be disabled"),
                                            HasSubstr("remove the GuestAngle override")));
    }

    // Below API 37 with Minigbm disabled does not require GuestAngle.
    {
        FakeEmulator emu;
        emu.feature_flags().SetEnabledOverride(S::MINIGBM, false);
        emu.feature_flags().SetEnabledOverride(S::GUEST_ANGLE, false);
        EXPECT_CALL(emu.mock_avd(), Hw()).WillRepeatedly(ReturnRef(hw));
        EXPECT_CALL(emu.mock_avd(), ApiLevel()).WillRepeatedly(Return(36));
        GpuDevice dev("gpu0", snapshot_dev);
        EXPECT_OK(dev.initialize(emu.config()));
    }
}

TEST(GpuDeviceTest, MinigbmDefaultsVulkanSnapshotsOnUnlessOverriddenOrNoSnapshot) {
    base::TestSystem sys("");
    const fs::path root = sys.GetTempRoot()->Path();
    const fs::path avd_content = root / "avd";
    ASSERT_OK(base::file::mkdir_recursive(avd_content, 0755));

    const fs::path host_ini = root / "host_advancedFeatures.ini";
    const fs::path guest_ini = root / "guest_advancedFeatures.ini";
    const fs::path user_ini = root / "user_advancedFeatures.ini";
    {
        std::ofstream os(host_ini);
        os << "Minigbm = on\n"
           << "GuestAngle = on\n"
           << "VulkanSnapshots = off\n";
    }
    {
        std::ofstream os(guest_ini);
        os << "GuestAngle = on\n";
    }

    HardwareConfig hw;
    hw.hw_lcd_width = 2560;
    hw.hw_lcd_height = 2558;

    const auto make_params = [&](AndroidOptions opts, const std::vector<std::string>& cli_features,
                                 const fs::path& user_ini_path = {}) {
        FakeEmulator emu(opts);
        auto flags = FeatureFlags::Create({
            .host_ini_path = host_ini,
            .guest_ini_path = guest_ini,
            .user_ini_path = user_ini_path,
            .guest_api_level = 34,
            .cli_feature_flags = cli_features,
        });
        if (!flags.ok()) {
            ADD_FAILURE() << flags.status();
            return std::vector<std::string>{};
        }
        ::goldfish::gpu::ApplyMinigbmVulkanSnapshotsDefault(*flags);
        emu.feature_flags() = *std::move(flags);
        EXPECT_CALL(emu.mock_avd(), Hw()).WillRepeatedly(ReturnRef(hw));
        EXPECT_CALL(emu.mock_avd(), GetContentPath()).WillRepeatedly(Return(avd_content));
        EXPECT_CALL(emu.mock_avd(), ApiLevel()).WillRepeatedly(Return(34));

        SnapshotDevice snapshot_dev;
        EXPECT_OK(snapshot_dev.initialize(emu.config()));
        GpuDevice dev("gpu0", snapshot_dev);
        EXPECT_OK(dev.initialize(emu.config()));
        return dev.getQemuParameters(emu.config());
    };

    // -feature Minigbm enables VulkanSnapshots even if host advancedFeatures.ini sets it off.
    EXPECT_THAT(make_params(AndroidOptions{}, {"Minigbm"}),
                ElementsAre(Eq("-device"), HasSubstr("VulkanSnapshots:enabled")));

    // -no-snapshot disables VulkanSnapshots even when Minigbm is enabled.
    EXPECT_THAT(make_params(AndroidOptions{.no_snapshot = true}, {"Minigbm"}),
                ElementsAre(Eq("-device"), Not(HasSubstr("VulkanSnapshots:enabled"))));

    // Explicit -feature -VulkanSnapshots disables VulkanSnapshots even when Minigbm is enabled.
    EXPECT_THAT(make_params(AndroidOptions{}, {"Minigbm,-VulkanSnapshots"}),
                ElementsAre(Eq("-device"), Not(HasSubstr("VulkanSnapshots:enabled"))));

    // Explicit user INI VulkanSnapshots = off disables VulkanSnapshots even with -feature Minigbm.
    {
        std::ofstream os(user_ini);
        os << "VulkanSnapshots = off\n";
    }
    EXPECT_THAT(make_params(AndroidOptions{}, {"Minigbm"}, user_ini),
                ElementsAre(Eq("-device"), Not(HasSubstr("VulkanSnapshots:enabled"))));
}

TEST(GpuDeviceTest, LegacyGoldfishPipeGatesVulkanBetweenApi31AndApi36) {
    using S = android_studio::EmulatorFeatureFlagState;
    base::TestSystem sys("");
    const fs::path avd_content = sys.GetTempRoot()->Path() / "avd";
    ASSERT_OK(base::file::mkdir_recursive(avd_content, 0755));

    HardwareConfig hw;
    hw.hw_lcd_width = 1080;
    hw.hw_lcd_height = 2400;

    // API 31 enables Vulkan and VulkanSnapshots on goldfish_pipe when snapshots are on.
    {
        FakeEmulator emu;
        emu.feature_flags().SetEnabledOverride(S::MINIGBM, false);
        EXPECT_CALL(emu.mock_avd(), Hw()).WillRepeatedly(ReturnRef(hw));
        EXPECT_CALL(emu.mock_avd(), GetContentPath()).WillRepeatedly(Return(avd_content));
        EXPECT_CALL(emu.mock_avd(), ApiLevel()).WillRepeatedly(Return(31));

        SnapshotDevice snapshot_dev;
        ASSERT_OK(snapshot_dev.initialize(emu.config()));
        GpuDevice dev("gpu0", snapshot_dev);
        ASSERT_OK(dev.initialize(emu.config()));

        const auto params = dev.getQemuParameters(emu.config());
        EXPECT_THAT(params, testing::Contains(HasSubstr("Vulkan:enabled")));
        EXPECT_THAT(params, testing::Contains(HasSubstr("VulkanSnapshots:enabled")));
    }

    // API 30 disables Vulkan and omits VulkanSnapshots on goldfish_pipe.
    {
        FakeEmulator emu;
        emu.feature_flags().SetEnabledOverride(S::MINIGBM, false);
        EXPECT_CALL(emu.mock_avd(), Hw()).WillRepeatedly(ReturnRef(hw));
        EXPECT_CALL(emu.mock_avd(), GetContentPath()).WillRepeatedly(Return(avd_content));
        EXPECT_CALL(emu.mock_avd(), ApiLevel()).WillRepeatedly(Return(30));

        SnapshotDevice snapshot_dev;
        ASSERT_OK(snapshot_dev.initialize(emu.config()));
        GpuDevice dev("gpu0", snapshot_dev);
        ASSERT_OK(dev.initialize(emu.config()));

        const auto params = dev.getQemuParameters(emu.config());
        EXPECT_THAT(params, testing::Contains(HasSubstr("Vulkan:disabled")));
        EXPECT_THAT(params, Not(testing::Contains(HasSubstr("Vulkan:enabled"))));
        EXPECT_THAT(params, Not(testing::Contains(HasSubstr("VulkanSnapshots:enabled"))));
    }
}

TEST(GpuDeviceTest, Api36GlobalEscapesCommasInRendererFeaturesAndSnapshotDirectory) {
    using S = android_studio::EmulatorFeatureFlagState;
    base::TestSystem sys("");
    const fs::path avd_content = sys.GetTempRoot()->Path() / "avd,with,comma";
    ASSERT_OK(base::file::mkdir_recursive(avd_content, 0755));

    char renderer_features[] = "Foo:enabled,Bar:disabled";
    AndroidOptions opts{.renderer_features = renderer_features};
    FakeEmulator emu(opts);
    emu.feature_flags().SetEnabledOverride(S::MINIGBM, false);
    HardwareConfig hw;
    hw.hw_lcd_width = 720;
    hw.hw_lcd_height = 1280;
    EXPECT_CALL(emu.mock_avd(), Hw()).WillRepeatedly(ReturnRef(hw));
    EXPECT_CALL(emu.mock_avd(), GetContentPath()).WillRepeatedly(Return(avd_content));
    EXPECT_CALL(emu.mock_avd(), ApiLevel()).WillRepeatedly(Return(36));

    SnapshotDevice snapshot_dev;
    ASSERT_OK(snapshot_dev.initialize(emu.config()));
    GpuDevice dev("gpu0", snapshot_dev);
    ASSERT_OK(dev.initialize(emu.config()));

    const fs::path expected_snapshot_dir = avd_content / "snapshots" / "";
    const auto params = dev.getQemuParameters(emu.config());
    EXPECT_THAT(params, testing::Contains(HasSubstr(";Foo:enabled,,Bar:disabled")));
    EXPECT_THAT(params,
                testing::Contains(Eq("driver=goldfish_pipe,property=guest_api_level,value=36")));
    EXPECT_THAT(params, testing::Contains(Eq(absl::StrCat(
                                "driver=goldfish_pipe,property=snapshot_directory,value=",
                                Device::EscapeQemuOptionValue(expected_snapshot_dir.string())))));
}

TEST(GpuDeviceTest, CliRendererFeaturesAppendedAfterFeatureFlagEntries) {
    base::TestSystem sys("");
    char cli_renderer_features[] = "VulkanBatchedDescriptorSetUpdate:enabled";
    AndroidOptions opts{.renderer_features = cli_renderer_features};
    FakeEmulator emu(opts);
    HardwareConfig hw;
    hw.hw_lcd_width = 1080;
    hw.hw_lcd_height = 2400;
    EXPECT_CALL(emu.mock_avd(), Hw()).WillRepeatedly(ReturnRef(hw));

    SnapshotDevice snapshot_dev;
    GpuDevice dev("gpu0", snapshot_dev);
    EXPECT_OK(dev.initialize(emu.config()));

    const std::vector<std::string> params = dev.getQemuParameters(emu.config());
    ASSERT_EQ(params.size(), 2U);
    const size_t default_pos = params[1].find("VulkanBatchedDescriptorSetUpdate:disabled");
    const size_t cli_pos = params[1].find("VulkanBatchedDescriptorSetUpdate:enabled");
    ASSERT_NE(default_pos, std::string::npos);
    ASSERT_NE(cli_pos, std::string::npos);
    EXPECT_LT(default_pos, cli_pos);
}

}  // namespace android::goldfish::test
