// Copyright (C) 2025 The Android Open Source Project
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
// http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS);
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include "android/goldfish/input_paths.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>

#if defined(__aarch64__) && defined(__linux__)
#include "absl/base/log_severity.h"
#include "absl/log/scoped_mock_log.h"
#endif
#include "absl/log/log.h"
#include "absl/status/status.h"
#include "absl/status/status_matchers.h"

#include "android/base/testing/test_system.h"
#include "android/base/testing/test_temp_dir.h"
#include "android/status/status_matcher_macros.h"
#include "goldfish/file/file.h"

using android::base::TestSystem;
using android::base::TestTempDir;

namespace android::goldfish {

namespace fs = std::filesystem;

class InputPathsTest : public ::testing::Test {
  protected:
    void SetUp() override {
        sys_ = std::make_unique<TestSystem>("/ignored", "/home");
        tmp_ = sys_->GetTempRoot();
        sys_->EnvSet("ANDROID_TMP", (tmp_->Path() / "android_tmp").string());
        sys_->EnvSet("TMPDIR", (tmp_->Path() / "netsim_tmp").string());
        // TestSystem home is /home, but it's not created automatically in the temp root
        // as a subpath.
        // Actually, TestSystem redirects everything starting with / to its temp root.
        // But we must create the directory if we want exists() to pass.
    }

    void WriteToFile(const fs::path& path, std::string_view text) {
        base::file::mkdir_recursive(path.parent_path(), 0755).IgnoreError();
        std::ofstream file(path, std::ios::trunc);
        file << text;
    }

    std::unique_ptr<TestSystem> sys_;
    TestTempDir* tmp_;
};

TEST_F(InputPathsTest, ResolveUserPaths) {
    fs::path user_dir = tmp_->Path() / "user_home";
    fs::path avd_root = tmp_->Path() / "avd_root";
    fs::path sdk_root = tmp_->Path() / "sdk_root";
    fs::path runtime_dir = tmp_->Path() / "runtime";

    tmp_->MakeSubDir("user_home");
    tmp_->MakeSubDir("avd_root");
    tmp_->MakeSubDir("avd_root/avd");
    tmp_->MakeSubDir("sdk_root");
    tmp_->MakeSubDir("sdk_root/platforms");
    tmp_->MakeSubDir("sdk_root/platform-tools");
    tmp_->MakeSubDir("runtime");

    sys_->EnvSet("ANDROID_EMULATOR_HOME", user_dir.string());
    sys_->EnvSet("ANDROID_AVD_HOME", avd_root.string());
    sys_->EnvSet("ANDROID_HOME", sdk_root.string());
    sys_->EnvSet("XDG_RUNTIME_DIR", runtime_dir.string());

    ASSERT_OK_AND_ASSIGN(auto paths, ResolveUserPaths(tmp_->Path(), false));

    EXPECT_EQ(paths.user_directory, user_dir);
    EXPECT_FALSE(paths.is_shared_user_directory);
    EXPECT_EQ(paths.avd_directory, avd_root);
    EXPECT_EQ(paths.sdk_directory, sdk_root);
#ifdef __linux__
    EXPECT_EQ(paths.discovery_directory, runtime_dir / "avd" / "running");
#else
    EXPECT_EQ(paths.discovery_directory, user_dir / "avd" / "running");
#endif
    EXPECT_EQ(paths.netsim_discovery_directory, tmp_->Path() / "netsim_tmp");
    EXPECT_EQ(paths.tmp_directory, tmp_->Path() / "android_tmp");
    EXPECT_TRUE(base::file::is_dir(paths.tmp_directory));
}

TEST_F(InputPathsTest, ResolveUserPathsWithoutSdkRoot) {
    fs::path user_dir = tmp_->Path() / "user_home";
    fs::path avd_root = tmp_->Path() / "avd_root";
    fs::path runtime_dir = tmp_->Path() / "runtime";

    tmp_->MakeSubDir("user_home");
    tmp_->MakeSubDir("avd_root");
    tmp_->MakeSubDir("avd_root/avd");
    tmp_->MakeSubDir("runtime");

    sys_->EnvSet("ANDROID_EMULATOR_HOME", user_dir.string());
    sys_->EnvSet("ANDROID_AVD_HOME", avd_root.string());
    sys_->EnvSet("XDG_RUNTIME_DIR", runtime_dir.string());

    ASSERT_OK_AND_ASSIGN(auto paths, ResolveUserPaths(tmp_->Path(), false));

    EXPECT_EQ(paths.user_directory, user_dir);
    EXPECT_FALSE(paths.is_shared_user_directory);
    EXPECT_EQ(paths.avd_directory, avd_root);
    EXPECT_EQ(paths.sdk_directory, fs::path());
#ifdef __linux__
    EXPECT_EQ(paths.discovery_directory, runtime_dir / "avd" / "running");
#else
    EXPECT_EQ(paths.discovery_directory, user_dir / "avd" / "running");
#endif
    EXPECT_EQ(paths.netsim_discovery_directory, tmp_->Path() / "netsim_tmp");
    EXPECT_EQ(paths.tmp_directory, tmp_->Path() / "android_tmp");
    EXPECT_TRUE(base::file::is_dir(paths.tmp_directory));
}

TEST_F(InputPathsTest, ResolveUserPathsMarksSharedUserDirectoryWhenNotOverridden) {
    if (!android::base::System::IsUtf8CodePage()) {
        GTEST_SKIP() << "Requires active UTF-8 code page for non-ASCII paths";
    }
    const fs::path home_dir = tmp_->Path() / "测试_🚀_é";
    const fs::path shared_user_dir = home_dir / ".android";
    const fs::path avd_root = shared_user_dir / "avd";
    const fs::path runtime_dir = tmp_->Path() / "runtime";

    ASSERT_OK(base::file::mkdir_recursive(avd_root, 0755));
    ASSERT_OK(base::file::mkdir_recursive(runtime_dir, 0755));

    sys_->SetHomeDirectory(home_dir);
    sys_->EnvSet("XDG_RUNTIME_DIR", runtime_dir.string());

    ASSERT_OK_AND_ASSIGN(const UserPaths paths, ResolveUserPaths(tmp_->Path(), false));
    EXPECT_EQ(paths.user_directory, shared_user_dir);
    EXPECT_TRUE(paths.is_shared_user_directory);

    const fs::path non_ascii_tmp = home_dir / "tmp_dir";
    const fs::path non_ascii_netsim = home_dir / "netsim_dir";
    sys_->EnvSet("ANDROID_TMP", non_ascii_tmp.string());
    sys_->EnvSet("TMPDIR", non_ascii_netsim.string());
    ASSERT_OK_AND_ASSIGN(const UserPaths non_ascii_paths, ResolveUserPaths(tmp_->Path(), false));
    EXPECT_EQ(non_ascii_paths.tmp_directory, non_ascii_tmp);
    EXPECT_TRUE(base::file::is_dir(non_ascii_tmp));
    EXPECT_EQ(non_ascii_paths.netsim_discovery_directory, non_ascii_netsim);
}

TEST_F(InputPathsTest, ResolveUserPathsFailsWhenTmpDirectoryIsRegularFile) {
    const fs::path user_dir = tmp_->Path() / "user_home";
    const fs::path avd_root = tmp_->Path() / "avd_root";
    const fs::path runtime_dir = tmp_->Path() / "runtime";
    const fs::path bad_tmp_file = tmp_->Path() / "bad_tmp_file";

    tmp_->MakeSubDir("user_home");
    tmp_->MakeSubDir("avd_root");
    tmp_->MakeSubDir("avd_root/avd");
    tmp_->MakeSubDir("runtime");
    WriteToFile(bad_tmp_file, "not a directory");

    sys_->EnvSet("ANDROID_EMULATOR_HOME", user_dir.string());
    sys_->EnvSet("ANDROID_AVD_HOME", avd_root.string());
    sys_->EnvSet("XDG_RUNTIME_DIR", runtime_dir.string());
    sys_->EnvSet("ANDROID_TMP", bad_tmp_file.string());

    EXPECT_THAT(ResolveUserPaths(tmp_->Path(), false),
                absl_testing::StatusIs(absl::StatusCode::kFailedPrecondition,
                                       testing::HasSubstr("ANDROID_TMP")));
}

TEST_F(InputPathsTest, ResolveUserPathsFallsBackToTmpDirectoryWhenHomeIsEmpty) {
    if (!android::base::System::IsUtf8CodePage()) {
        GTEST_SKIP() << "Requires active UTF-8 code page for non-ASCII paths";
    }
    const fs::path fallback_tmp = tmp_->Path() / "fallback_测试_🚀_é";
    const fs::path runtime_dir = tmp_->Path() / "runtime";
    ASSERT_OK(base::file::mkdir_recursive(fallback_tmp / "avd", 0700));
    ASSERT_OK(base::file::mkdir_recursive(runtime_dir, 0755));

    sys_->SetHomeDirectory("");
    sys_->EnvSet("ANDROID_TMP", fallback_tmp.string());
    sys_->EnvSet("XDG_RUNTIME_DIR", runtime_dir.string());
#ifndef __linux__
    ASSERT_OK(base::file::mkdir_recursive(fallback_tmp / "avd" / "running", 0700));
#endif

    ASSERT_OK_AND_ASSIGN(const UserPaths paths, ResolveUserPaths(tmp_->Path(), false));
    EXPECT_EQ(paths.tmp_directory, fallback_tmp);
    EXPECT_EQ(paths.user_directory, fallback_tmp);
    EXPECT_FALSE(paths.is_shared_user_directory);
    EXPECT_EQ(paths.avd_directory, fallback_tmp / "avd");
}

TEST_F(InputPathsTest, ResolveSystemImagePaths) {
    fs::path sysimg_dir = tmp_->Path() / "sysimg";
    tmp_->MakeSubDir("sysimg");
    tmp_->MakeSubDir("sysimg/data");

    WriteToFile(sysimg_dir / "build.prop", "");
    WriteToFile(sysimg_dir / "advancedFeatures.ini", "");
    WriteToFile(sysimg_dir / "VerifiedBootParams.textproto", "");
    WriteToFile(sysimg_dir / "kernel_cmdline.txt", "");
    WriteToFile(sysimg_dir / "kernel-ranchu", "");
    WriteToFile(sysimg_dir / "ramdisk.img", "");
    WriteToFile(sysimg_dir / "system.img", "");
    WriteToFile(sysimg_dir / "vendor.img", "");
    WriteToFile(sysimg_dir / "encryptionkey.img", "");

    AndroidOptions opts = {};
    ASSERT_OK_AND_ASSIGN(auto paths,
                         ResolveSystemImagePaths({sysimg_dir}, opts, /*android_build=*/false));

    EXPECT_EQ(paths.build_properties, sysimg_dir / "build.prop");
    EXPECT_EQ(paths.kernel_image, sysimg_dir / "kernel-ranchu");
    EXPECT_EQ(paths.system_image, sysimg_dir / "system.img");
    EXPECT_EQ(paths.data_dir, sysimg_dir / "data");
    EXPECT_TRUE(paths.skins_dir.empty());
    EXPECT_EQ(paths.kernel_cmdline, sysimg_dir / "kernel_cmdline.txt");
}

TEST_F(InputPathsTest, ResolveSystemImagePathsFallsBackToKernelRanchu64) {
    fs::path sysimg_dir = tmp_->Path() / "sysimg_x86";
    tmp_->MakeSubDir("sysimg_x86/data");

    WriteToFile(sysimg_dir / "build.prop", "");
    WriteToFile(sysimg_dir / "advancedFeatures.ini", "");
    WriteToFile(sysimg_dir / "kernel-ranchu-64", "");
    WriteToFile(sysimg_dir / "ramdisk.img", "");
    WriteToFile(sysimg_dir / "system.img", "");

    AndroidOptions opts = {};
    // 1. Falls back to kernel-ranchu-64 when kernel-ranchu is absent (API 27-31 32-bit x86 images).
    {
        ASSERT_OK_AND_ASSIGN(auto paths,
                             ResolveSystemImagePaths({sysimg_dir}, opts, /*android_build=*/false));
        EXPECT_EQ(paths.kernel_image, sysimg_dir / "kernel-ranchu-64");
    }

    // 2. Checks modern kernel-ranchu first when present.
    WriteToFile(sysimg_dir / "kernel-ranchu", "");
    {
        ASSERT_OK_AND_ASSIGN(auto paths,
                             ResolveSystemImagePaths({sysimg_dir}, opts, /*android_build=*/false));
        EXPECT_EQ(paths.kernel_image, sysimg_dir / "kernel-ranchu");
    }

    // 3. Explicit -kernel flag overrides both.
    const fs::path custom_kernel = tmp_->Path() / "custom_kernel";
    WriteToFile(custom_kernel, "");
    std::string custom_kernel_str = custom_kernel.string();
    opts.kernel = custom_kernel_str.data();
    {
        ASSERT_OK_AND_ASSIGN(auto paths,
                             ResolveSystemImagePaths({sysimg_dir}, opts, /*android_build=*/false));
        EXPECT_EQ(paths.kernel_image, custom_kernel);
    }
}

TEST_F(InputPathsTest, ResolveSystemImagePathsWithoutAdvancedFeatures) {
    // API 26 and older system images don't ship advancedFeatures.ini.
    fs::path sysimg_dir = tmp_->Path() / "sysimg_api24";
    tmp_->MakeSubDir("sysimg_api24");

    WriteToFile(sysimg_dir / "build.prop", "");
    WriteToFile(sysimg_dir / "kernel-ranchu", "");
    WriteToFile(sysimg_dir / "ramdisk.img", "");
    WriteToFile(sysimg_dir / "system.img", "");

    AndroidOptions opts = {};
    ASSERT_OK_AND_ASSIGN(auto paths,
                         ResolveSystemImagePaths({sysimg_dir}, opts, /*android_build=*/false));

    EXPECT_TRUE(paths.advanced_features.empty());
    EXPECT_EQ(paths.build_properties, sysimg_dir / "build.prop");
    EXPECT_EQ(paths.system_image, sysimg_dir / "system.img");
}

TEST_F(InputPathsTest, ResolveSystemImagePathsWithSkinsDir) {
    fs::path sysimg_dir = tmp_->Path() / "sysimg";
    tmp_->MakeSubDir("sysimg");
    tmp_->MakeSubDir("sysimg/data");
    tmp_->MakeSubDir("sysimg/skins");

    WriteToFile(sysimg_dir / "build.prop", "");
    WriteToFile(sysimg_dir / "advancedFeatures.ini", "");
    WriteToFile(sysimg_dir / "VerifiedBootParams.textproto", "");
    WriteToFile(sysimg_dir / "kernel_cmdline.txt", "");
    WriteToFile(sysimg_dir / "kernel-ranchu", "");
    WriteToFile(sysimg_dir / "ramdisk.img", "");
    WriteToFile(sysimg_dir / "system.img", "");
    WriteToFile(sysimg_dir / "vendor.img", "");
    WriteToFile(sysimg_dir / "encryptionkey.img", "");

    AndroidOptions opts = {};
    ASSERT_OK_AND_ASSIGN(auto paths,
                         ResolveSystemImagePaths({sysimg_dir}, opts, /*android_build=*/false));
    EXPECT_EQ(paths.skins_dir, sysimg_dir / "skins");
}

TEST_F(InputPathsTest, ResolveSystemImagePathsWithParentSkinsDir) {
    fs::path sdk_dir = tmp_->Path() / "sdk";
    fs::path sysimg_dir = sdk_dir / "sysimg";
    tmp_->MakeSubDir("sdk/sysimg/data");
    tmp_->MakeSubDir("sdk/skins");

    WriteToFile(sysimg_dir / "build.prop", "");
    WriteToFile(sysimg_dir / "advancedFeatures.ini", "");
    WriteToFile(sysimg_dir / "VerifiedBootParams.textproto", "");
    WriteToFile(sysimg_dir / "kernel_cmdline.txt", "");
    WriteToFile(sysimg_dir / "kernel-ranchu", "");
    WriteToFile(sysimg_dir / "ramdisk.img", "");
    WriteToFile(sysimg_dir / "system.img", "");
    WriteToFile(sysimg_dir / "vendor.img", "");
    WriteToFile(sysimg_dir / "encryptionkey.img", "");

    AndroidOptions opts = {};
    ASSERT_OK_AND_ASSIGN(auto paths,
                         ResolveSystemImagePaths({sysimg_dir}, opts, /*android_build=*/false));
    EXPECT_EQ(paths.skins_dir, sdk_dir / "skins");
}

TEST_F(InputPathsTest, ResolveSystemImagePathsWithDotSearchPathStripsPrefix) {
    fs::path sysimg_dir = tmp_->Path() / "sysimg";
    tmp_->MakeSubDir("sysimg");
    tmp_->MakeSubDir("sysimg/data");

    WriteToFile(sysimg_dir / "build.prop", "");
    WriteToFile(sysimg_dir / "advancedFeatures.ini", "");
    WriteToFile(sysimg_dir / "VerifiedBootParams.textproto", "");
    WriteToFile(sysimg_dir / "kernel_cmdline.txt", "");
    WriteToFile(sysimg_dir / "kernel-ranchu", "");
    WriteToFile(sysimg_dir / "ramdisk.img", "");
    WriteToFile(sysimg_dir / "system.img", "");
    WriteToFile(sysimg_dir / "vendor.img", "");
    WriteToFile(sysimg_dir / "encryptionkey.img", "");

    struct ScopedCurrentPath {
        explicit ScopedCurrentPath(const fs::path& new_cwd) {
            std::error_code ec;
            old_cwd = fs::current_path(ec);
            EXPECT_FALSE(ec) << ec.message();
            set_current_path(new_cwd);
        }
        ~ScopedCurrentPath() {
            if (!old_cwd.empty()) {
                set_current_path(old_cwd);
            }
        }

        static void set_current_path(const fs::path& cwd) {
            std::error_code ec;
            fs::current_path(cwd, ec);
            EXPECT_FALSE(ec) << ec.message();
        }

        fs::path old_cwd;
    } cwd_guard(sysimg_dir);
    ASSERT_FALSE(HasFailure());

    AndroidOptions opts = {};
    for (const fs::path& dot_path : {fs::path("."), fs::path("./"), fs::path("./.")}) {
        ASSERT_OK_AND_ASSIGN(auto paths,
                             ResolveSystemImagePaths({dot_path}, opts, /*android_build=*/false));
        EXPECT_EQ(paths.build_properties, fs::path("build.prop"));
        EXPECT_EQ(paths.system_image, fs::path("system.img"));
        EXPECT_EQ(paths.vendor_image, fs::path("vendor.img"));
        EXPECT_EQ(paths.data_dir, fs::path("data"));
        EXPECT_EQ(paths.kernel_cmdline, fs::path("kernel_cmdline.txt"));
    }
}

TEST_F(InputPathsTest, ResolveSystemImagePathsWithoutKernelCmdline) {
    fs::path sysimg_dir = tmp_->Path() / "sysimg";
    tmp_->MakeSubDir("sysimg");
    tmp_->MakeSubDir("sysimg/data");

    WriteToFile(sysimg_dir / "build.prop", "");
    WriteToFile(sysimg_dir / "advancedFeatures.ini", "");
    WriteToFile(sysimg_dir / "VerifiedBootParams.textproto", "");
    // kernel_cmdline.txt is omitted (e.g., 4K or legacy system images)
    WriteToFile(sysimg_dir / "kernel-ranchu", "");
    WriteToFile(sysimg_dir / "ramdisk.img", "");
    WriteToFile(sysimg_dir / "system.img", "");
    WriteToFile(sysimg_dir / "vendor.img", "");
    WriteToFile(sysimg_dir / "encryptionkey.img", "");

    AndroidOptions opts = {};
    ASSERT_OK_AND_ASSIGN(auto paths,
                         ResolveSystemImagePaths({sysimg_dir}, opts, /*android_build=*/false));

    EXPECT_EQ(paths.build_properties, sysimg_dir / "build.prop");
    EXPECT_EQ(paths.system_image, sysimg_dir / "system.img");
    EXPECT_EQ(paths.data_dir, sysimg_dir / "data");
    EXPECT_TRUE(paths.kernel_cmdline.empty());
}

TEST_F(InputPathsTest, ResolveSystemImagePathsAndroidBuild) {
    fs::path sysimg_dir = tmp_->Path() / "sysimg";
    tmp_->MakeSubDir("sysimg");
    tmp_->MakeSubDir("sysimg/data");

    WriteToFile(sysimg_dir / "build.prop", "");
    WriteToFile(sysimg_dir / "advancedFeatures.ini", "");
    WriteToFile(sysimg_dir / "VerifiedBootParams.textproto", "");
    WriteToFile(sysimg_dir / "kernel_cmdline.txt", "");
    WriteToFile(sysimg_dir / "kernel-ranchu", "");
    WriteToFile(sysimg_dir / "ramdisk-qemu.img", "");
    WriteToFile(sysimg_dir / "system-qemu.img", "");
    WriteToFile(sysimg_dir / "vendor-qemu.img", "");
    WriteToFile(sysimg_dir / "encryptionkey.img", "");

    AndroidOptions opts = {};
    ASSERT_OK_AND_ASSIGN(auto paths,
                         ResolveSystemImagePaths({sysimg_dir}, opts, /*android_build=*/true));

    EXPECT_EQ(paths.build_properties, sysimg_dir / "build.prop");
    EXPECT_EQ(paths.ramdisk_image, sysimg_dir / "ramdisk-qemu.img");
    EXPECT_EQ(paths.system_image, sysimg_dir / "system-qemu.img");
    EXPECT_EQ(paths.vendor_image, sysimg_dir / "vendor-qemu.img");
    EXPECT_EQ(paths.data_dir, sysimg_dir / "data");
}

TEST_F(InputPathsTest, ResolveSystemImagePathsWithOverrides) {
    fs::path sysimg_dir = tmp_->Path() / "sysimg";
    tmp_->MakeSubDir("sysimg");
    tmp_->MakeSubDir("sysimg/data");

    WriteToFile(sysimg_dir / "build.prop", "");
    WriteToFile(sysimg_dir / "advancedFeatures.ini", "");
    WriteToFile(sysimg_dir / "VerifiedBootParams.textproto", "");
    WriteToFile(sysimg_dir / "kernel_cmdline.txt", "");
    WriteToFile(sysimg_dir / "kernel-ranchu", "");
    WriteToFile(sysimg_dir / "ramdisk.img", "");
    WriteToFile(sysimg_dir / "system.img", "");
    WriteToFile(sysimg_dir / "vendor.img", "");
    WriteToFile(sysimg_dir / "encryptionkey.img", "");

    fs::path override_kernel = tmp_->Path() / "custom-kernel";
    WriteToFile(override_kernel, "kernel data");
    std::string override_kernel_str = override_kernel.string();

    fs::path override_ramdisk = tmp_->Path() / "custom-ramdisk";
    WriteToFile(override_ramdisk, "ramdisk data");
    std::string override_ramdisk_str = override_ramdisk.string();

    fs::path override_system = tmp_->Path() / "custom-system";
    WriteToFile(override_system, "system data");
    std::string override_system_str = override_system.string();

    fs::path override_vendor = tmp_->Path() / "custom-vendor";
    WriteToFile(override_vendor, "vendor data");
    std::string override_vendor_str = override_vendor.string();

    fs::path override_encryption_key = tmp_->Path() / "custom-encryption_key";
    WriteToFile(override_encryption_key, "encryption_key data");
    std::string override_encryption_key_str = override_encryption_key.string();

    AndroidOptions opts = {};
    opts.kernel = const_cast<char*>(override_kernel_str.c_str());
    opts.ramdisk = const_cast<char*>(override_ramdisk_str.c_str());
    opts.system = const_cast<char*>(override_system_str.c_str());
    opts.vendor = const_cast<char*>(override_vendor_str.c_str());
    opts.encryption_key = const_cast<char*>(override_encryption_key_str.c_str());

    ASSERT_OK_AND_ASSIGN(auto paths,
                         ResolveSystemImagePaths({sysimg_dir}, opts, /*android_build=*/false));

    EXPECT_EQ(paths.kernel_image, override_kernel);
    EXPECT_EQ(paths.ramdisk_image, override_ramdisk);
    EXPECT_EQ(paths.system_image, override_system);
    EXPECT_EQ(paths.vendor_image, override_vendor);
    EXPECT_EQ(paths.encryption_key_image, override_encryption_key);
}

TEST_F(InputPathsTest, ResolveEmulatorPaths) {
    tmp_->MakeSubDir("launcher");
    tmp_->MakeSubDir("launcher/bin");
    tmp_->MakeSubDir("launcher/lib/qemu");
    tmp_->MakeSubDir("launcher/lib64");
    tmp_->MakeSubDir("launcher/share/qemu");

    fs::path launcher_dir = tmp_->Path() / "launcher";
    // For Windows, canonicalize.
    ASSERT_OK_AND_ASSIGN(auto canon, android::base::file::make_canonical(launcher_dir));
    launcher_dir = canon;

    std::string suffix = "";
#ifdef _WIN32
    suffix = ".exe";
#endif

    WriteToFile(launcher_dir / "bin" / ("qemu-system-x86_64" + suffix), "");
    WriteToFile(launcher_dir / "bin" / ("qemu-system-aarch64" + suffix), "");
    WriteToFile(launcher_dir / "bin" / ("netsimd" + suffix), "");
    WriteToFile(launcher_dir / "bin" / ("crashpad_handler" + suffix), "");
    WriteToFile(launcher_dir / "lib" / "advancedFeatures.ini", "");
    WriteToFile(launcher_dir / "lib" / "emu-original-feature-flags.protobuf", "");

    sys_->SetEnvironmentVariable("ANDROID_EMULATOR_LAUNCHER_DIR", launcher_dir.string());

    // ResolveEmulatorPaths will use the current binary path as launcher_binary,
    // but should use ANDROID_EMULATOR_LAUNCHER_DIR for other paths.
    ASSERT_OK_AND_ASSIGN(auto paths, ResolveEmulatorPaths(false));

    EXPECT_EQ(paths.launcher_directory, launcher_dir);
    EXPECT_EQ(paths.binary_directory, launcher_dir / "bin");
    EXPECT_EQ(paths.advanced_features, launcher_dir / "lib" / "advancedFeatures.ini");
    EXPECT_EQ(paths.feature_patterns, launcher_dir / "lib" / "emu-original-feature-flags.protobuf");
#if defined(__aarch64__) || defined(_M_ARM64) || defined(__arm64__)
    EXPECT_TRUE(paths.qemu_system_x86_binary.empty());
    EXPECT_EQ(paths.qemu_system_arm_binary,
              launcher_dir / "bin" / ("qemu-system-aarch64" + suffix));
#else
    EXPECT_EQ(paths.qemu_system_x86_binary, launcher_dir / "bin" / ("qemu-system-x86_64" + suffix));
    EXPECT_TRUE(paths.qemu_system_arm_binary.empty());
#endif
    EXPECT_TRUE(paths.HasNetsim());
    EXPECT_EQ(paths.netsim_binary, launcher_dir / "bin" / ("netsimd" + suffix));
    EXPECT_FALSE(paths.HasAndroidDeviceHub());
}

TEST_F(InputPathsTest, ResolveEmulatorPathsWithoutNetsimd) {
    tmp_->MakeSubDir("launcher");
    tmp_->MakeSubDir("launcher/bin");
    tmp_->MakeSubDir("launcher/lib/qemu");
    tmp_->MakeSubDir("launcher/lib64");
    tmp_->MakeSubDir("launcher/share/qemu");

    fs::path launcher_dir = tmp_->Path() / "launcher";
    ASSERT_OK_AND_ASSIGN(auto canon, android::base::file::make_canonical(launcher_dir));
    launcher_dir = canon;

    std::string suffix = "";
#ifdef _WIN32
    suffix = ".exe";
#endif

    WriteToFile(launcher_dir / "bin" / ("qemu-system-x86_64" + suffix), "");
    WriteToFile(launcher_dir / "bin" / ("qemu-system-aarch64" + suffix), "");
    WriteToFile(launcher_dir / "bin" / ("crashpad_handler" + suffix), "");
    WriteToFile(launcher_dir / "lib" / "advancedFeatures.ini", "");
    WriteToFile(launcher_dir / "lib" / "emu-original-feature-flags.protobuf", "");

    sys_->SetEnvironmentVariable("ANDROID_EMULATOR_LAUNCHER_DIR", launcher_dir.string());

#if defined(__aarch64__) && defined(__linux__)
    absl::ScopedMockLog mock_log(absl::MockLogDefault::kIgnoreUnexpected);
    EXPECT_CALL(mock_log,
                Log(absl::LogSeverity::kWarning, testing::_,
                    testing::AllOf(testing::HasSubstr(
                                           "Optional netsimd binary not available on Linux ARM64"),
                                   testing::HasSubstr("netsimd"))))
            .Times(1);
    mock_log.StartCapturingLogs();

    ASSERT_OK_AND_ASSIGN(auto paths, ResolveEmulatorPaths(false));
    mock_log.StopCapturingLogs();

    EXPECT_FALSE(paths.HasNetsim());
    EXPECT_TRUE(paths.netsim_binary.empty());
#else
    // Main release platforms bundle netsimd and must fail fast on packaging omissions.
    EXPECT_THAT(ResolveEmulatorPaths(false),
                absl_testing::StatusIs(absl::StatusCode::kNotFound, testing::HasSubstr("netsimd")));
#endif
}

TEST_F(InputPathsTest, ResolveEmulatorPathsFailsWithoutAdvancedFeatures) {
    tmp_->MakeSubDir("launcher");
    tmp_->MakeSubDir("launcher/bin");
    tmp_->MakeSubDir("launcher/lib/qemu");
    tmp_->MakeSubDir("launcher/lib64");
    tmp_->MakeSubDir("launcher/share/qemu");

    fs::path launcher_dir = tmp_->Path() / "launcher";
    ASSERT_OK_AND_ASSIGN(auto canon, android::base::file::make_canonical(launcher_dir));
    launcher_dir = canon;

    std::string suffix = "";
#ifdef _WIN32
    suffix = ".exe";
#endif

    WriteToFile(launcher_dir / "bin" / ("qemu-system-x86_64" + suffix), "");
    WriteToFile(launcher_dir / "bin" / ("qemu-system-aarch64" + suffix), "");
    WriteToFile(launcher_dir / "bin" / ("netsimd" + suffix), "");
    WriteToFile(launcher_dir / "bin" / ("crashpad_handler" + suffix), "");
    WriteToFile(launcher_dir / "lib" / "emu-original-feature-flags.protobuf", "");

    sys_->SetEnvironmentVariable("ANDROID_EMULATOR_LAUNCHER_DIR", launcher_dir.string());

    EXPECT_EQ(ResolveEmulatorPaths(false).status().code(), absl::StatusCode::kNotFound);
}

TEST_F(InputPathsTest, ResolveEmulatorPathsFailsWithoutFeaturePatterns) {
    tmp_->MakeSubDir("launcher");
    tmp_->MakeSubDir("launcher/bin");
    tmp_->MakeSubDir("launcher/lib/qemu");
    tmp_->MakeSubDir("launcher/lib64");
    tmp_->MakeSubDir("launcher/share/qemu");

    fs::path launcher_dir = tmp_->Path() / "launcher";
    ASSERT_OK_AND_ASSIGN(auto canon, android::base::file::make_canonical(launcher_dir));
    launcher_dir = canon;

    std::string suffix = "";
#ifdef _WIN32
    suffix = ".exe";
#endif

    WriteToFile(launcher_dir / "bin" / ("qemu-system-x86_64" + suffix), "");
    WriteToFile(launcher_dir / "bin" / ("qemu-system-aarch64" + suffix), "");
    WriteToFile(launcher_dir / "bin" / ("netsimd" + suffix), "");
    WriteToFile(launcher_dir / "bin" / ("crashpad_handler" + suffix), "");
    WriteToFile(launcher_dir / "lib" / "advancedFeatures.ini", "");

    sys_->SetEnvironmentVariable("ANDROID_EMULATOR_LAUNCHER_DIR", launcher_dir.string());

    EXPECT_THAT(ResolveEmulatorPaths(false),
                absl_testing::StatusIs(absl::StatusCode::kNotFound,
                                       testing::HasSubstr("feature patterns")));
}

TEST_F(InputPathsTest, ResolveEmulatorPathsWithOnlyOneQemuSystemBinary) {
    tmp_->MakeSubDir("launcher");
    tmp_->MakeSubDir("launcher/bin");
    tmp_->MakeSubDir("launcher/lib/qemu");
    tmp_->MakeSubDir("launcher/lib64");
    tmp_->MakeSubDir("launcher/share/qemu");

    fs::path launcher_dir = tmp_->Path() / "launcher";
    ASSERT_OK_AND_ASSIGN(auto canon, android::base::file::make_canonical(launcher_dir));
    launcher_dir = canon;

    std::string suffix = "";
#ifdef _WIN32
    suffix = ".exe";
#endif

    // Release packages only ship the host-native qemu-system binary.
#if defined(__aarch64__) || defined(_M_ARM64) || defined(__arm64__)
    WriteToFile(launcher_dir / "bin" / ("qemu-system-aarch64" + suffix), "");
#else
    WriteToFile(launcher_dir / "bin" / ("qemu-system-x86_64" + suffix), "");
#endif
    WriteToFile(launcher_dir / "bin" / ("qemu-img" + suffix), "");
    WriteToFile(launcher_dir / "bin" / ("netsimd" + suffix), "");
    WriteToFile(launcher_dir / "bin" / ("crashpad_handler" + suffix), "");
    WriteToFile(launcher_dir / "lib" / "advancedFeatures.ini", "");
    WriteToFile(launcher_dir / "lib" / "emu-original-feature-flags.protobuf", "");

    sys_->SetEnvironmentVariable("ANDROID_EMULATOR_LAUNCHER_DIR", launcher_dir.string());

    ASSERT_OK_AND_ASSIGN(auto paths, ResolveEmulatorPaths(false));

#if defined(__aarch64__) || defined(_M_ARM64) || defined(__arm64__)
    EXPECT_TRUE(paths.qemu_system_x86_binary.empty());
    EXPECT_EQ(paths.qemu_system_arm_binary,
              launcher_dir / "bin" / ("qemu-system-aarch64" + suffix));
#else
    EXPECT_EQ(paths.qemu_system_x86_binary, launcher_dir / "bin" / ("qemu-system-x86_64" + suffix));
    EXPECT_TRUE(paths.qemu_system_arm_binary.empty());
#endif
}

TEST_F(InputPathsTest, ResolveEmulatorPathsFailsWithOnlyNonNativeQemuSystemBinary) {
    tmp_->MakeSubDir("launcher");
    tmp_->MakeSubDir("launcher/bin");
    tmp_->MakeSubDir("launcher/lib/qemu");
    tmp_->MakeSubDir("launcher/lib64");
    tmp_->MakeSubDir("launcher/share/qemu");

    fs::path launcher_dir = tmp_->Path() / "launcher";
    ASSERT_OK_AND_ASSIGN(auto canon, android::base::file::make_canonical(launcher_dir));
    launcher_dir = canon;

    std::string suffix = "";
#ifdef _WIN32
    suffix = ".exe";
#endif

#if defined(__aarch64__) || defined(_M_ARM64) || defined(__arm64__)
    WriteToFile(launcher_dir / "bin" / ("qemu-system-x86_64" + suffix), "");
#else
    WriteToFile(launcher_dir / "bin" / ("qemu-system-aarch64" + suffix), "");
#endif
    WriteToFile(launcher_dir / "bin" / ("qemu-img" + suffix), "");
    WriteToFile(launcher_dir / "bin" / ("netsimd" + suffix), "");
    WriteToFile(launcher_dir / "bin" / ("crashpad_handler" + suffix), "");
    WriteToFile(launcher_dir / "lib" / "advancedFeatures.ini", "");
    WriteToFile(launcher_dir / "lib" / "emu-original-feature-flags.protobuf", "");

    sys_->SetEnvironmentVariable("ANDROID_EMULATOR_LAUNCHER_DIR", launcher_dir.string());

#if defined(__aarch64__) || defined(_M_ARM64) || defined(__arm64__)
    EXPECT_THAT(ResolveEmulatorPaths(false),
                absl_testing::StatusIs(absl::StatusCode::kNotFound,
                                       testing::HasSubstr("qemu-system-aarch64")));
#else
    EXPECT_THAT(ResolveEmulatorPaths(false),
                absl_testing::StatusIs(absl::StatusCode::kNotFound,
                                       testing::HasSubstr("qemu-system-x86_64")));
#endif
}

TEST_F(InputPathsTest, ResolveEmulatorPathsFailsWithoutQemuSystemBinary) {
    tmp_->MakeSubDir("launcher");
    tmp_->MakeSubDir("launcher/bin");
    tmp_->MakeSubDir("launcher/lib/qemu");
    tmp_->MakeSubDir("launcher/lib64");
    tmp_->MakeSubDir("launcher/share/qemu");

    fs::path launcher_dir = tmp_->Path() / "launcher";
    ASSERT_OK_AND_ASSIGN(auto canon, android::base::file::make_canonical(launcher_dir));
    launcher_dir = canon;

    std::string suffix = "";
#ifdef _WIN32
    suffix = ".exe";
#endif

    WriteToFile(launcher_dir / "bin" / ("qemu-img" + suffix), "");
    WriteToFile(launcher_dir / "bin" / ("netsimd" + suffix), "");
    WriteToFile(launcher_dir / "bin" / ("crashpad_handler" + suffix), "");
    WriteToFile(launcher_dir / "lib" / "advancedFeatures.ini", "");
    WriteToFile(launcher_dir / "lib" / "emu-original-feature-flags.protobuf", "");

    sys_->SetEnvironmentVariable("ANDROID_EMULATOR_LAUNCHER_DIR", launcher_dir.string());

    EXPECT_EQ(ResolveEmulatorPaths(false).status().code(), absl::StatusCode::kNotFound);
}

TEST_F(InputPathsTest, ResolveEmulatorPathsWithAndroidDeviceHubInNonAsciiDir) {
    tmp_->MakeSubDir("täst_中文_🚀/launcher/bin");
    tmp_->MakeSubDir("täst_中文_🚀/launcher/lib/qemu");
    tmp_->MakeSubDir("täst_中文_🚀/launcher/lib64");
    tmp_->MakeSubDir("täst_中文_🚀/launcher/share/qemu");
    tmp_->MakeSubDir("täst_中文_🚀/launcher/android-device-hub");

    fs::path launcher_dir = tmp_->Path() / "täst_中文_🚀" / "launcher";
    ASSERT_OK_AND_ASSIGN(auto canon, android::base::file::make_canonical(launcher_dir));
    launcher_dir = canon;

    std::string suffix = "";
    std::string device_hub_name = "android-device-hub";
#ifdef _WIN32
    suffix = ".exe";
    device_hub_name = "android_device_hub.exe";
#endif

    WriteToFile(launcher_dir / "bin" / ("qemu-system-x86_64" + suffix), "");
    WriteToFile(launcher_dir / "bin" / ("qemu-system-aarch64" + suffix), "");
    WriteToFile(launcher_dir / "bin" / ("netsimd" + suffix), "");
    WriteToFile(launcher_dir / "bin" / ("crashpad_handler" + suffix), "");
    WriteToFile(launcher_dir / "lib" / "advancedFeatures.ini", "");
    WriteToFile(launcher_dir / "lib" / "emu-original-feature-flags.protobuf", "");
    WriteToFile(launcher_dir / "android-device-hub" / device_hub_name, "mock_executable_bytes");

    sys_->SetEnvironmentVariable("ANDROID_EMULATOR_LAUNCHER_DIR", launcher_dir.string());

    ASSERT_OK_AND_ASSIGN(auto paths, ResolveEmulatorPaths(false));

    EXPECT_TRUE(paths.HasAndroidDeviceHub());
    EXPECT_EQ(paths.android_device_hub_binary,
              launcher_dir / "android-device-hub" / device_hub_name);
}

TEST_F(InputPathsTest, ResolveEmulatorPathsWithZeroByteAndroidDeviceHub) {
    tmp_->MakeSubDir("launcher/bin");
    tmp_->MakeSubDir("launcher/lib/qemu");
    tmp_->MakeSubDir("launcher/lib64");
    tmp_->MakeSubDir("launcher/share/qemu");
    tmp_->MakeSubDir("launcher/android-device-hub");

    fs::path launcher_dir = tmp_->Path() / "launcher";
    ASSERT_OK_AND_ASSIGN(auto canon, android::base::file::make_canonical(launcher_dir));
    launcher_dir = canon;

    std::string suffix = "";
    std::string device_hub_name = "android-device-hub";
#ifdef _WIN32
    suffix = ".exe";
    device_hub_name = "android_device_hub.exe";
#endif

    WriteToFile(launcher_dir / "bin" / ("qemu-system-x86_64" + suffix), "");
    WriteToFile(launcher_dir / "bin" / ("qemu-system-aarch64" + suffix), "");
    WriteToFile(launcher_dir / "bin" / ("netsimd" + suffix), "");
    WriteToFile(launcher_dir / "bin" / ("crashpad_handler" + suffix), "");
    WriteToFile(launcher_dir / "lib" / "advancedFeatures.ini", "");
    WriteToFile(launcher_dir / "lib" / "emu-original-feature-flags.protobuf", "");
    WriteToFile(launcher_dir / "android-device-hub" / device_hub_name, "");

    sys_->SetEnvironmentVariable("ANDROID_EMULATOR_LAUNCHER_DIR", launcher_dir.string());

    ASSERT_OK_AND_ASSIGN(auto paths, ResolveEmulatorPaths(false));

    EXPECT_FALSE(paths.HasAndroidDeviceHub());
    EXPECT_TRUE(paths.android_device_hub_binary.empty());
}

TEST_F(InputPathsTest, ResolveEmulatorPathsWithNonAsciiDirectory) {
    tmp_->MakeSubDir("José Smith/launcher/bin");
    tmp_->MakeSubDir("José Smith/launcher/lib/qemu");
    tmp_->MakeSubDir("José Smith/launcher/lib64");
    tmp_->MakeSubDir("José Smith/launcher/share/qemu");

    fs::path launcher_dir = tmp_->Path() / "José Smith" / "launcher";
    ASSERT_OK_AND_ASSIGN(auto canon, android::base::file::make_canonical(launcher_dir));
    launcher_dir = canon;

    std::string suffix = "";
#ifdef _WIN32
    suffix = ".exe";
#endif

    WriteToFile(launcher_dir / "bin" / ("qemu-system-x86_64" + suffix), "");
    WriteToFile(launcher_dir / "bin" / ("qemu-system-aarch64" + suffix), "");
    WriteToFile(launcher_dir / "bin" / ("netsimd" + suffix), "");
    WriteToFile(launcher_dir / "bin" / ("crashpad_handler" + suffix), "");
    WriteToFile(launcher_dir / "lib" / "advancedFeatures.ini", "");
    WriteToFile(launcher_dir / "lib" / "emu-original-feature-flags.protobuf", "");

    sys_->SetEnvironmentVariable("ANDROID_EMULATOR_LAUNCHER_DIR", launcher_dir.string());

    ASSERT_OK_AND_ASSIGN(auto paths, ResolveEmulatorPaths(false));

    EXPECT_EQ(paths.launcher_directory, launcher_dir);
    EXPECT_EQ(paths.binary_directory, launcher_dir / "bin");
#if defined(__aarch64__) || defined(_M_ARM64) || defined(__arm64__)
    EXPECT_TRUE(paths.qemu_system_x86_binary.empty());
    EXPECT_EQ(paths.qemu_system_arm_binary,
              launcher_dir / "bin" / ("qemu-system-aarch64" + suffix));
#else
    EXPECT_EQ(paths.qemu_system_x86_binary, launcher_dir / "bin" / ("qemu-system-x86_64" + suffix));
    EXPECT_TRUE(paths.qemu_system_arm_binary.empty());
#endif
}

#ifndef _WIN32
TEST_F(InputPathsTest, ResolveEmulatorPathsPreservesSymlinksOnPosix) {
    tmp_->MakeSubDir("real_targets");
    tmp_->MakeSubDir("launcher/bin");
    tmp_->MakeSubDir("launcher/lib/qemu");
    tmp_->MakeSubDir("launcher/lib64");
    tmp_->MakeSubDir("launcher/share/qemu");

    ASSERT_OK_AND_ASSIGN(auto target_dir,
                         android::base::file::make_canonical(tmp_->Path() / "real_targets"));
    ASSERT_OK_AND_ASSIGN(auto launcher_dir,
                         android::base::file::make_canonical(tmp_->Path() / "launcher"));

    for (std::string_view name :
         {"qemu-system-x86_64", "qemu-system-aarch64", "netsimd", "crashpad_handler"}) {
        WriteToFile(target_dir / name, "");
        std::error_code ec;
        fs::create_symlink(target_dir / name, launcher_dir / "bin" / name, ec);
        ASSERT_FALSE(ec) << "Failed to symlink " << name << ": " << ec.message();
    }
    WriteToFile(launcher_dir / "lib" / "advancedFeatures.ini", "");
    WriteToFile(launcher_dir / "lib" / "emu-original-feature-flags.protobuf", "");

    sys_->SetEnvironmentVariable("ANDROID_EMULATOR_LAUNCHER_DIR", launcher_dir.string());

    ASSERT_OK_AND_ASSIGN(auto paths, ResolveEmulatorPaths(false));

#if defined(__aarch64__) || defined(_M_ARM64) || defined(__arm64__)
    EXPECT_TRUE(paths.qemu_system_x86_binary.empty());
    EXPECT_EQ(paths.qemu_system_arm_binary, launcher_dir / "bin" / "qemu-system-aarch64");
    EXPECT_TRUE(android::base::file::is_link(paths.qemu_system_arm_binary));
#else
    EXPECT_EQ(paths.qemu_system_x86_binary, launcher_dir / "bin" / "qemu-system-x86_64");
    EXPECT_TRUE(paths.qemu_system_arm_binary.empty());
    EXPECT_TRUE(android::base::file::is_link(paths.qemu_system_x86_binary));
#endif
    EXPECT_EQ(paths.netsim_binary, launcher_dir / "bin" / "netsimd");
    EXPECT_EQ(paths.crashpad_handler_binary, launcher_dir / "bin" / "crashpad_handler");
    EXPECT_TRUE(android::base::file::is_link(paths.netsim_binary));
}
#endif

}  // namespace android::goldfish
