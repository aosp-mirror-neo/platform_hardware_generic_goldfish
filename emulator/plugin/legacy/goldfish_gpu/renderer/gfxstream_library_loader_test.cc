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

#include "goldfish/legacy/goldfish_gpu/renderer/gfxstream_library_loader.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "absl/base/log_severity.h"
#include "absl/log/scoped_mock_log.h"
#include "absl/status/status.h"

#include "android/base/testing/test_system.h"
#include "android/base/testing/test_temp_dir.h"
#include "render-utils/renderer_enums.h"

namespace goldfish::legacy {
namespace {

using ::absl::ScopedMockLog;
using ::testing::_;
using ::testing::AllOf;
using ::testing::ElementsAre;
using ::testing::HasSubstr;

const std::filesystem::path kPlugin{"/opt/emu/lib64"};

TEST(GfxstreamLibraryLoaderTest, CandidatesPackagedDirFirstThenPluginDir) {
    EXPECT_THAT(GfxstreamLibraryCandidates("/sdk/emulator/lib64", kPlugin),
                ElementsAre(std::filesystem::path("/sdk/emulator/lib64") / GfxstreamLibraryName(),
                            kPlugin / GfxstreamLibraryName()));
}

TEST(GfxstreamLibraryLoaderTest, CandidatesSkipDuplicatePluginDir) {
    EXPECT_THAT(GfxstreamLibraryCandidates("/opt/emu/lib64", kPlugin),
                ElementsAre(kPlugin / GfxstreamLibraryName()));
}

TEST(GfxstreamLibraryLoaderTest, CandidatesFallBackToLoaderSearchPathOnlyWhenUnset) {
    EXPECT_THAT(GfxstreamLibraryCandidates("", kPlugin),
                ElementsAre(kPlugin / GfxstreamLibraryName(),
                            std::filesystem::path(GfxstreamLibraryName())));
    EXPECT_THAT(GfxstreamLibraryCandidates("", {}),
                ElementsAre(std::filesystem::path(GfxstreamLibraryName())));
}

TEST(GfxstreamLibraryLoaderTest, CandidatesKeepNonAsciiDirectory) {
    const std::filesystem::path dir = std::filesystem::path("/tmp/测试_🚀_é");
    const auto candidates = GfxstreamLibraryCandidates(dir.string(), {});
    ASSERT_EQ(candidates.size(), 1U);
    EXPECT_EQ(candidates[0], dir / GfxstreamLibraryName());
}

TEST(GfxstreamLibraryLoaderTest, LoadReportsEveryCandidateWhenNothingLoads) {
    android::base::TestTempDir temp_dir("gfxstream_loader_missing");
    const std::filesystem::path dir = temp_dir.path / "测试_🚀_é";
    GfxstreamLibraryLoader loader;
    const absl::Status st = loader.Load(dir.string()).status();
    EXPECT_EQ(st.code(), absl::StatusCode::kNotFound) << st;
    EXPECT_THAT(std::string(st.message()), HasSubstr((dir / GfxstreamLibraryName()).string()));
    EXPECT_THAT(std::string(st.message()), HasSubstr("ANDROID_EMULATOR_LIBRARY_DIR="));
    EXPECT_TRUE(loader.LoadedPath().empty());
}

TEST(GfxstreamLibraryLoaderTest, LinuxEglDefaultsRespectExistingValues) {
    for (const SelectedRenderer renderer : {SELECTED_RENDERER_LAVAPIPE, SELECTED_RENDERER_HOST}) {
        android::base::TestSystem sys("");
        ApplyRendererEnvDefaults(&sys, renderer, {});
#if defined(__linux__)
        EXPECT_EQ(sys.EnvGet("EGL_PLATFORM"), "surfaceless");
        EXPECT_EQ(sys.EnvGet("LIBGL_ALWAYS_SOFTWARE"), "1");
#else
        EXPECT_TRUE(sys.EnvGet("EGL_PLATFORM").empty());
        EXPECT_TRUE(sys.EnvGet("LIBGL_ALWAYS_SOFTWARE").empty());
#endif
        sys.EnvSet("EGL_PLATFORM", "x11");
        sys.EnvSet("LIBGL_ALWAYS_SOFTWARE", "0");
        ApplyRendererEnvDefaults(&sys, renderer, {});
        EXPECT_EQ(sys.EnvGet("EGL_PLATFORM"), "x11");
        EXPECT_EQ(sys.EnvGet("LIBGL_ALWAYS_SOFTWARE"), "0");
    }
}

TEST(GfxstreamLibraryLoaderTest, LavapipeIcdDefaultsConfigureVulkanLoaderAndRespectOverrides) {
    android::base::TestTempDir temp_dir("gfxstream_loader_icd");
    const std::filesystem::path lib_dir = temp_dir.path / "测试_🚀_é" / "lib64";
    const std::filesystem::path vulkan_dir = lib_dir / "vulkan";
    std::filesystem::create_directories(vulkan_dir);
    const std::filesystem::path icd_path = vulkan_dir / "lvp_icd.json";
    {
        std::ofstream out(icd_path);
        out << "{}";
    }

    android::base::TestSystem sys("");
    sys.EnvSet("ANDROID_EMULATOR_LIBRARY_DIR", lib_dir.string());
    ApplyRendererEnvDefaults(&sys, SELECTED_RENDERER_LAVAPIPE, {});
    EXPECT_EQ(sys.EnvGet("VK_DRIVER_FILES"), icd_path.string());
    EXPECT_EQ(sys.EnvGet("VK_ICD_FILENAMES"), icd_path.string());

    sys.EnvSet("VK_DRIVER_FILES", "/custom/icd.json");
    sys.EnvSet("VK_ICD_FILENAMES", "");
    ApplyRendererEnvDefaults(&sys, SELECTED_RENDERER_LAVAPIPE, {});
    EXPECT_EQ(sys.EnvGet("VK_DRIVER_FILES"), "/custom/icd.json");
    EXPECT_TRUE(sys.EnvGet("VK_ICD_FILENAMES").empty());

    sys.EnvSet("VK_DRIVER_FILES", "");
    sys.EnvSet("VK_ICD_FILENAMES", "/legacy/icd.json");
    ApplyRendererEnvDefaults(&sys, SELECTED_RENDERER_LAVAPIPE, {});
    EXPECT_TRUE(sys.EnvGet("VK_DRIVER_FILES").empty());
    EXPECT_EQ(sys.EnvGet("VK_ICD_FILENAMES"), "/legacy/icd.json");
}

TEST(GfxstreamLibraryLoaderTest, HostRendererLeavesSystemIcdUnsetAndResolvesExplicitBundledIcds) {
    android::base::TestTempDir temp_dir("gfxstream_loader_host_icd");
    const std::filesystem::path lib_dir = temp_dir.path / "测试_🚀_é" / "lib64";
    const std::filesystem::path vulkan_dir = lib_dir / "vulkan";
    std::filesystem::create_directories(vulkan_dir);
    const std::filesystem::path lvp_path = vulkan_dir / "lvp_icd.json";
    const std::filesystem::path kk_path = vulkan_dir / "libkosmickrisp_icd.json";
    const std::filesystem::path mvk_path = vulkan_dir / "MoltenVK_icd.json";
    for (const auto& path : {lvp_path, kk_path, mvk_path}) {
        std::ofstream out(path);
        out << "{}";
    }

    // Empty ANDROID_EMU_VK_ICD (Linux/Windows system host driver) must not force Lavapipe.
    {
        android::base::TestSystem sys("");
        sys.EnvSet("ANDROID_EMULATOR_LIBRARY_DIR", lib_dir.string());
        ScopedMockLog log(absl::MockLogDefault::kIgnoreUnexpected);
        EXPECT_CALL(log, Log(absl::LogSeverity::kWarning, _, _)).Times(0);
        log.StartCapturingLogs();
        ApplyRendererEnvDefaults(&sys, SELECTED_RENDERER_HOST, {});
        log.StopCapturingLogs();
        EXPECT_TRUE(sys.EnvGet("VK_DRIVER_FILES").empty());
        EXPECT_TRUE(sys.EnvGet("VK_ICD_FILENAMES").empty());
    }

    // Explicit bundled ICD names resolve to their packaged JSON manifests.
    for (const auto& [icd_name, expected_path] :
         std::vector<std::pair<const char*, std::filesystem::path>>{
             {"kosmickrisp", kk_path},
             {"moltenvk", mvk_path},
             {"lavapipe", lvp_path},
         }) {
        android::base::TestSystem sys("");
        sys.EnvSet("ANDROID_EMULATOR_LIBRARY_DIR", lib_dir.string());
        sys.EnvSet("ANDROID_EMU_VK_ICD", icd_name);
        ApplyRendererEnvDefaults(&sys, SELECTED_RENDERER_HOST, {});
        EXPECT_EQ(sys.EnvGet("VK_DRIVER_FILES"), expected_path.string()) << icd_name;
        EXPECT_EQ(sys.EnvGet("VK_ICD_FILENAMES"), expected_path.string()) << icd_name;
    }

    // MoltenVK applies default MVK_CONFIG_* workarounds and respects existing overrides.
    {
        android::base::TestSystem sys("");
        sys.EnvSet("ANDROID_EMULATOR_LIBRARY_DIR", lib_dir.string());
        sys.EnvSet("ANDROID_EMU_VK_ICD", "moltenvk");
        ApplyRendererEnvDefaults(&sys, SELECTED_RENDERER_HOST, {});
        EXPECT_EQ(sys.EnvGet("MVK_CONFIG_LOG_LEVEL"), "1");
        EXPECT_EQ(sys.EnvGet("MVK_CONFIG_VK_SEMAPHORE_SUPPORT_STYLE"), "0");
        EXPECT_EQ(sys.EnvGet("MVK_CONFIG_USE_METAL_ARGUMENT_BUFFERS"), "0");
        EXPECT_EQ(sys.EnvGet("MVK_CONFIG_USE_MTLHEAP"), "1");

        android::base::TestSystem verbose_sys("");
        verbose_sys.EnvSet("ANDROID_EMULATOR_LIBRARY_DIR", lib_dir.string());
        verbose_sys.EnvSet("ANDROID_EMU_VK_ICD", "moltenvk");
        verbose_sys.EnvSet("ANDROID_EMUGL_VERBOSE", "1");
        verbose_sys.EnvSet("MVK_CONFIG_USE_MTLHEAP", "0");
        ApplyRendererEnvDefaults(&verbose_sys, SELECTED_RENDERER_HOST, {});
        EXPECT_EQ(verbose_sys.EnvGet("MVK_CONFIG_LOG_LEVEL"), "4");
        EXPECT_EQ(verbose_sys.EnvGet("MVK_CONFIG_USE_MTLHEAP"), "0");
    }

    // Existing VK_DRIVER_FILES or VK_ICD_FILENAMES override is preserved in host mode too.
    {
        android::base::TestSystem sys("");
        sys.EnvSet("ANDROID_EMULATOR_LIBRARY_DIR", lib_dir.string());
        sys.EnvSet("ANDROID_EMU_VK_ICD", "kosmickrisp");
        sys.EnvSet("VK_DRIVER_FILES", "/custom/host_icd.json");
        ApplyRendererEnvDefaults(&sys, SELECTED_RENDERER_HOST, {});
        EXPECT_EQ(sys.EnvGet("VK_DRIVER_FILES"), "/custom/host_icd.json");
        EXPECT_TRUE(sys.EnvGet("VK_ICD_FILENAMES").empty());

        sys.EnvSet("VK_DRIVER_FILES", "");
        sys.EnvSet("VK_ICD_FILENAMES", "/legacy/host_icd.json");
        ApplyRendererEnvDefaults(&sys, SELECTED_RENDERER_HOST, {});
        EXPECT_TRUE(sys.EnvGet("VK_DRIVER_FILES").empty());
        EXPECT_EQ(sys.EnvGet("VK_ICD_FILENAMES"), "/legacy/host_icd.json");
    }

    // Unrecognized ANDROID_EMU_VK_ICD warns with accepted values and leaves loader variables unset.
    {
        android::base::TestSystem sys("");
        sys.EnvSet("ANDROID_EMULATOR_LIBRARY_DIR", lib_dir.string());
        sys.EnvSet("ANDROID_EMU_VK_ICD", "unknown_icd");
        ScopedMockLog log(absl::MockLogDefault::kIgnoreUnexpected);
        EXPECT_CALL(log, Log(absl::LogSeverity::kWarning, _,
                             AllOf(HasSubstr("unknown_icd"), HasSubstr("'kosmickrisp'"),
                                   HasSubstr("'moltenvk'"), HasSubstr("'lavapipe'"),
                                   HasSubstr("VK_DRIVER_FILES"))))
                .Times(1);
        log.StartCapturingLogs();
        ApplyRendererEnvDefaults(&sys, SELECTED_RENDERER_HOST, {});
        log.StopCapturingLogs();
        EXPECT_TRUE(sys.EnvGet("VK_DRIVER_FILES").empty());
        EXPECT_TRUE(sys.EnvGet("VK_ICD_FILENAMES").empty());
    }

    // Missing requested host manifest warns with searched roots and does not fall back to
    // lvp_icd.json.
    {
        android::base::TestTempDir missing_dir("gfxstream_loader_missing_mvk");
        const std::filesystem::path lvp_only_lib = missing_dir.path / "lib64";
        std::filesystem::create_directories(lvp_only_lib / "vulkan");
        {
            std::ofstream out(lvp_only_lib / "vulkan" / "lvp_icd.json");
            out << "{}";
        }
        android::base::TestSystem sys("");
        sys.EnvSet("ANDROID_EMULATOR_LIBRARY_DIR", lvp_only_lib.string());
        sys.EnvSet("ANDROID_EMU_VK_ICD", "moltenvk");
        ScopedMockLog log(absl::MockLogDefault::kIgnoreUnexpected);
        EXPECT_CALL(log, Log(absl::LogSeverity::kWarning, _,
                             AllOf(HasSubstr("MoltenVK_icd.json"), HasSubstr(lvp_only_lib.string()),
                                   HasSubstr("ANDROID_EMULATOR_LIBRARY_DIR"),
                                   HasSubstr("VK_DRIVER_FILES"))))
                .Times(1);
        log.StartCapturingLogs();
        ApplyRendererEnvDefaults(&sys, SELECTED_RENDERER_HOST, {});
        log.StopCapturingLogs();
        EXPECT_TRUE(sys.EnvGet("VK_DRIVER_FILES").empty());
        EXPECT_TRUE(sys.EnvGet("VK_ICD_FILENAMES").empty());
    }

    // Missing manifest with no configured search roots logs "<none>".
    {
        android::base::TestSystem sys("");
        sys.EnvSet("ANDROID_EMU_VK_ICD", "kosmickrisp");
        ScopedMockLog log(absl::MockLogDefault::kIgnoreUnexpected);
        EXPECT_CALL(log, Log(absl::LogSeverity::kWarning, _,
                             AllOf(HasSubstr("libkosmickrisp_icd.json"), HasSubstr("[<none>]"),
                                   HasSubstr("ANDROID_EMULATOR_LIBRARY_DIR"))))
                .Times(1);
        log.StartCapturingLogs();
        ApplyRendererEnvDefaults(&sys, SELECTED_RENDERER_HOST, {});
        log.StopCapturingLogs();
        EXPECT_TRUE(sys.EnvGet("VK_DRIVER_FILES").empty());
        EXPECT_TRUE(sys.EnvGet("VK_ICD_FILENAMES").empty());
    }

    // Relative ANDROID_EMULATOR_LIBRARY_DIR resolves to an absolute manifest path.
    std::error_code ec;
    const std::filesystem::path rel_lib_dir =
            std::filesystem::relative(lib_dir, std::filesystem::current_path(ec), ec);
    if (!ec && !rel_lib_dir.empty() && rel_lib_dir.is_relative()) {
        android::base::TestSystem sys("");
        sys.EnvSet("ANDROID_EMULATOR_LIBRARY_DIR", rel_lib_dir.string());
        sys.EnvSet("ANDROID_EMU_VK_ICD", "kosmickrisp");
        ApplyRendererEnvDefaults(&sys, SELECTED_RENDERER_HOST, {});
        const std::string vk_driver = sys.EnvGet("VK_DRIVER_FILES");
        EXPECT_TRUE(std::filesystem::path(vk_driver).is_absolute())
                << "rel_lib_dir='" << rel_lib_dir.string() << "', VK_DRIVER_FILES='" << vk_driver
                << "'";
        EXPECT_EQ(vk_driver, sys.EnvGet("VK_ICD_FILENAMES"));
        std::error_code eq_ec;
        EXPECT_TRUE(std::filesystem::equivalent(std::filesystem::path(vk_driver), kk_path, eq_ec))
                << "vk_driver='" << vk_driver << "', kk_path='" << kk_path.string() << "'";
        EXPECT_FALSE(eq_ec);
    }
}

}  // namespace
}  // namespace goldfish::legacy
