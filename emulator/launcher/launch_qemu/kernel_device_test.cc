// Copyright 2014 The Android Open Source Project
//
// This software is licensed under the terms of the GNU General Public
// License version 2, as published by the Free Software Foundation, and
// may be copied, distributed, and modified under those terms.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License for more details.

#include "kernel_device.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <utility>

#include "absl/status/status.h"
#include "absl/strings/str_cat.h"
#include "gmock/gmock.h"

#include "android/base/system.h"
#include "android/base/testing/test_system.h"
#include "android/cmdline_definitions.h"
#include "android/cpu/cpu_accelerator.h"
#include "android/status/status_matcher_macros.h"
#include "cpu_device.h"
#include "fake_emulator.h"
#include "goldfish/file/file.h"

namespace android::goldfish::test {

TEST(Kernel, Basic_x86) {
    FakeEmulator emu;

    SystemImagePaths paths;
    paths.kernel_image = "some/path/kernel-ranchu";
    EXPECT_CALL(emu.mock_avd(), GetSystemImagePaths()).WillRepeatedly(testing::ReturnRef(paths));

    EXPECT_CALL(emu.mock_avd(), Arch())
            .Times(1)
            .WillRepeatedly(testing::Return(Avd::CpuArchitecture::kX86));

    CpuDevice cpu;
    KernelDevice dev(cpu);
    EXPECT_OK(dev.initialize(emu.config()));
    EXPECT_THAT(dev.getQemuParameters(emu.config()),
                testing::ElementsAre(testing::Eq("-kernel"), testing::Eq("some/path/kernel-ranchu"),
                                     testing::Eq("-append"),
                                     testing::AllOf(testing::HasSubstr("console=ttyS0,38400 "),
                                                   testing::HasSubstr("clocksource=pit"),
                                                   testing::HasSubstr("quiet"),
                                                   testing::Not(testing::HasSubstr("earlyprintk")))));
}

TEST(Kernel, Basic_arm64) {
    FakeEmulator emu;

    SystemImagePaths paths;
    paths.kernel_image = "some/path/kernel-ranchu";
    EXPECT_CALL(emu.mock_avd(), GetSystemImagePaths()).WillRepeatedly(testing::ReturnRef(paths));

    EXPECT_CALL(emu.mock_avd(), Arch())
            .Times(1)
            .WillRepeatedly(testing::Return(Avd::CpuArchitecture::kArm));

    CpuDevice cpu;
    KernelDevice dev(cpu);
    EXPECT_OK(dev.initialize(emu.config()));
    EXPECT_THAT(dev.getQemuParameters(emu.config()),
                testing::ElementsAre(testing::Eq("-kernel"), testing::Eq("some/path/kernel-ranchu"),
                                     testing::Eq("-append"),
                                     testing::AllOf(testing::HasSubstr("console=ttyAMA0,38400"),
                                                   testing::HasSubstr("quiet"),
                                                   testing::Not(testing::HasSubstr("earlyprintk")),
                                                   testing::Not(testing::HasSubstr("keep_bootcon")))));
}

TEST(Kernel, AppendExtras) {
    ParamList foo, bar;
    foo.param = "foo";
    foo.next = &bar;
    bar.param = "bar";
    bar.next = nullptr;

    AndroidOptions opts{.append = &foo};
    FakeEmulator emu(std::move(opts));

    SystemImagePaths paths;
    paths.kernel_image = "some/path/kernel-ranchu";
    paths.kernel_cmdline = "some/path/kernel-ranchu-command.txt";
    EXPECT_CALL(emu.mock_avd(), GetSystemImagePaths()).WillRepeatedly(testing::ReturnRef(paths));

    EXPECT_CALL(emu.mock_avd(), Arch())
            .Times(1)
            .WillRepeatedly(testing::Return(Avd::CpuArchitecture::kX86));

    CpuDevice cpu;
    KernelDevice dev(cpu);
    EXPECT_OK(dev.initialize(emu.config()));
    EXPECT_THAT(dev.getQemuParameters(emu.config()),
                testing::ElementsAre(
                        testing::Eq("-kernel"), testing::Eq("some/path/kernel-ranchu"),
                        testing::Eq("-append"),
                        testing::AllOf(testing::HasSubstr("foo"), testing::HasSubstr("bar"),
                                       testing::HasSubstr("quiet"),
                                       testing::Not(testing::HasSubstr("earlyprintk")))));
}

TEST(Kernel, CommandLinePreservesEarlyprintkWhenShowKernel) {
    AndroidOptions opts{.show_kernel = true};
    FakeEmulator emu(std::move(opts));

    SystemImagePaths paths;
    paths.kernel_image = "some/path/kernel-ranchu";
    EXPECT_CALL(emu.mock_avd(), GetSystemImagePaths()).WillRepeatedly(testing::ReturnRef(paths));
    EXPECT_CALL(emu.mock_avd(), Arch()).WillRepeatedly(testing::Return(Avd::CpuArchitecture::kX86));

    CpuDevice cpu;
    KernelDevice dev(cpu);
    EXPECT_OK(dev.initialize(emu.config()));
    EXPECT_THAT(dev.getQemuParameters(emu.config()),
                testing::ElementsAre(
                        testing::Eq("-kernel"), testing::Eq("some/path/kernel-ranchu"),
                        testing::Eq("-append"),
                        testing::AllOf(testing::HasSubstr("earlyprintk=ttyS0"),
                                       testing::HasSubstr("printk.devkmsg=on"),
                                       testing::Not(testing::HasSubstr("quiet")))));
}

TEST(Kernel, CommandLinePreservesEarlyprintkWhenShell) {
    AndroidOptions opts{.shell = true};
    FakeEmulator emu(std::move(opts));

    SystemImagePaths paths;
    paths.kernel_image = "some/path/kernel-ranchu";
    EXPECT_CALL(emu.mock_avd(), GetSystemImagePaths()).WillRepeatedly(testing::ReturnRef(paths));
    EXPECT_CALL(emu.mock_avd(), Arch()).WillRepeatedly(testing::Return(Avd::CpuArchitecture::kArm));

    CpuDevice cpu;
    KernelDevice dev(cpu);
    EXPECT_OK(dev.initialize(emu.config()));
    EXPECT_THAT(dev.getQemuParameters(emu.config()),
                testing::ElementsAre(
                        testing::Eq("-kernel"), testing::Eq("some/path/kernel-ranchu"),
                        testing::Eq("-append"),
                        testing::AllOf(testing::HasSubstr("earlyprintk=ttyAMA0"),
                                       testing::HasSubstr("keep_bootcon"),
                                       testing::HasSubstr("printk.devkmsg=on"),
                                       testing::Not(testing::HasSubstr("quiet")))));
}

TEST(Kernel, CommandLinePreservesEarlyprintkWhenShellSerial) {
    char shell_serial[] = "ttyS1";
    AndroidOptions opts{.shell_serial = shell_serial};
    FakeEmulator emu(std::move(opts));

    SystemImagePaths paths;
    paths.kernel_image = "some/path/kernel-ranchu";
    EXPECT_CALL(emu.mock_avd(), GetSystemImagePaths()).WillRepeatedly(testing::ReturnRef(paths));
    EXPECT_CALL(emu.mock_avd(), Arch()).WillRepeatedly(testing::Return(Avd::CpuArchitecture::kX86));

    CpuDevice cpu;
    KernelDevice dev(cpu);
    EXPECT_OK(dev.initialize(emu.config()));
    EXPECT_THAT(dev.getQemuParameters(emu.config()),
                testing::ElementsAre(
                        testing::Eq("-kernel"), testing::Eq("some/path/kernel-ranchu"),
                        testing::Eq("-append"),
                        testing::AllOf(testing::HasSubstr("earlyprintk=ttyS0"),
                                       testing::HasSubstr("printk.devkmsg=on"),
                                       testing::Not(testing::HasSubstr("quiet")))));
}

TEST(Kernel, CommandLineMergesKernelCmdlineFile) {
    base::TestSystem sys("");
    auto non_ascii_dir = sys.GetTempRoot()->Path() / "测试_🚀_é";
    ASSERT_OK(base::file::mkdir_recursive(non_ascii_dir, 0755));
    auto cmdline_path = non_ascii_dir / "kernel_cmdline.txt";

    {
        std::ofstream ofs(cmdline_path);
        ASSERT_TRUE(ofs.is_open());
        ofs << "test_custom_arg=42 other_flag\n";
    }

    FakeEmulator emu;
    SystemImagePaths paths;
    paths.kernel_image = "some/path/kernel-ranchu";
    paths.kernel_cmdline = cmdline_path;
    EXPECT_CALL(emu.mock_avd(), GetSystemImagePaths()).WillRepeatedly(testing::ReturnRef(paths));
    EXPECT_CALL(emu.mock_avd(), Arch()).WillRepeatedly(testing::Return(Avd::CpuArchitecture::kX86));

    CpuDevice cpu;
    KernelDevice dev(cpu);
    EXPECT_OK(dev.initialize(emu.config()));
    EXPECT_THAT(dev.getQemuParameters(emu.config()),
                testing::ElementsAre(
                        testing::Eq("-kernel"), testing::Eq("some/path/kernel-ranchu"),
                        testing::Eq("-append"),
                        testing::AllOf(testing::HasSubstr("test_custom_arg=42"),
                                       testing::HasSubstr("other_flag"),
                                       testing::HasSubstr("quiet"),
                                       testing::Not(testing::HasSubstr("earlyprintk")))));
}

TEST(Kernel, CommandLinePreservesExplicitAppendEarlyprintk) {
    char append_val[] = "earlyprintk=custom";
    ParamList custom_append;
    custom_append.param = append_val;
    custom_append.next = nullptr;

    AndroidOptions opts{.append = &custom_append};
    FakeEmulator emu(std::move(opts));

    SystemImagePaths paths;
    paths.kernel_image = "some/path/kernel-ranchu";
    EXPECT_CALL(emu.mock_avd(), GetSystemImagePaths()).WillRepeatedly(testing::ReturnRef(paths));
    EXPECT_CALL(emu.mock_avd(), Arch()).WillRepeatedly(testing::Return(Avd::CpuArchitecture::kX86));

    CpuDevice cpu;
    KernelDevice dev(cpu);
    EXPECT_OK(dev.initialize(emu.config()));
    EXPECT_THAT(dev.getQemuParameters(emu.config()),
                testing::ElementsAre(
                        testing::Eq("-kernel"), testing::Eq("some/path/kernel-ranchu"),
                        testing::Eq("-append"),
                        testing::AllOf(testing::HasSubstr("earlyprintk=custom"),
                                       testing::HasSubstr("quiet"))));
}

TEST(Kernel, X86WithKvmAddsTscReliable) {
    FakeEmulator emu;

    auto hw = HardwareConfig();
    EXPECT_CALL(emu.mock_avd(), Hw()).WillRepeatedly(testing::ReturnRef(hw));

    SystemImagePaths paths;
    paths.kernel_image = "some/path/kernel-ranchu";
    EXPECT_CALL(emu.mock_avd(), GetSystemImagePaths()).WillRepeatedly(testing::ReturnRef(paths));
    EXPECT_CALL(emu.mock_avd(), Arch()).WillRepeatedly(testing::Return(Avd::CpuArchitecture::kX86));

    SetCurrentCpuAcceleratorForTesting(CPU_ACCELERATOR_KVM, ANDROID_CPU_ACCELERATION_READY, "");
    CpuDevice::forceHostArch_TestOnly(Avd::CpuArchitecture::kX86);

    CpuDevice cpu;
    EXPECT_OK(cpu.initialize(emu.config()));
    EXPECT_EQ(cpu.accelerator(), "kvm");

    KernelDevice dev(cpu);
    EXPECT_OK(dev.initialize(emu.config()));
    EXPECT_THAT(dev.getQemuParameters(emu.config()),
                testing::ElementsAre(testing::Eq("-kernel"), testing::Eq("some/path/kernel-ranchu"),
                                     testing::Eq("-append"),
                                     testing::HasSubstr("tsc=reliable")));
}

TEST(Kernel, X86WithTcgOverrideOmitsTscReliable) {
    android::base::System::SetEnvironmentVariable("ANDROID_I_WANT_MY_TCG", "yes");
    AndroidOptions opts{.accel = "off"};
    FakeEmulator emu(std::move(opts));

    auto hw = HardwareConfig();
    EXPECT_CALL(emu.mock_avd(), Hw()).WillRepeatedly(testing::ReturnRef(hw));

    SystemImagePaths paths;
    paths.kernel_image = "some/path/kernel-ranchu";
    EXPECT_CALL(emu.mock_avd(), GetSystemImagePaths()).WillRepeatedly(testing::ReturnRef(paths));
    EXPECT_CALL(emu.mock_avd(), Arch()).WillRepeatedly(testing::Return(Avd::CpuArchitecture::kX86));

    SetCurrentCpuAcceleratorForTesting(CPU_ACCELERATOR_KVM, ANDROID_CPU_ACCELERATION_READY, "");
    CpuDevice::forceHostArch_TestOnly(Avd::CpuArchitecture::kX86);

    CpuDevice cpu;
    EXPECT_OK(cpu.initialize(emu.config()));
    EXPECT_EQ(cpu.accelerator(), "tcg");

    KernelDevice dev(cpu);
    EXPECT_OK(dev.initialize(emu.config()));
    EXPECT_THAT(dev.getQemuParameters(emu.config()),
                testing::ElementsAre(testing::Eq("-kernel"), testing::Eq("some/path/kernel-ranchu"),
                                     testing::Eq("-append"),
                                     testing::Not(testing::HasSubstr("tsc=reliable"))));

    android::base::System::SetEnvironmentVariable("ANDROID_I_WANT_MY_TCG", "");
}

TEST(Kernel, X86WithAehdOverrideOmitsTscReliable) {
    android::base::System::SetEnvironmentVariable("ENABLE_AEHD_IN_QEMU", "1");
    FakeEmulator emu;

    auto hw = HardwareConfig();
    EXPECT_CALL(emu.mock_avd(), Hw()).WillRepeatedly(testing::ReturnRef(hw));

    SystemImagePaths paths;
    paths.kernel_image = "some/path/kernel-ranchu";
    EXPECT_CALL(emu.mock_avd(), GetSystemImagePaths()).WillRepeatedly(testing::ReturnRef(paths));
    EXPECT_CALL(emu.mock_avd(), Arch()).WillRepeatedly(testing::Return(Avd::CpuArchitecture::kX86));

    SetCurrentCpuAcceleratorForTesting(CPU_ACCELERATOR_KVM, ANDROID_CPU_ACCELERATION_READY, "");
    CpuDevice::forceHostArch_TestOnly(Avd::CpuArchitecture::kX86);

    CpuDevice cpu;
    EXPECT_OK(cpu.initialize(emu.config()));
    EXPECT_EQ(cpu.accelerator(), "aehd");

    KernelDevice dev(cpu);
    EXPECT_OK(dev.initialize(emu.config()));
    EXPECT_THAT(dev.getQemuParameters(emu.config()),
                testing::ElementsAre(testing::Eq("-kernel"), testing::Eq("some/path/kernel-ranchu"),
                                     testing::Eq("-append"),
                                     testing::Not(testing::HasSubstr("tsc=reliable"))));

    android::base::System::SetEnvironmentVariable("ENABLE_AEHD_IN_QEMU", "");
}

namespace {

std::string GetKernelAppend(int api_level, const std::string& cmdline_content = "",
                            ParamList* append = nullptr) {
    base::TestSystem sys("");
    AndroidOptions opts{.append = append};
    FakeEmulator emu(std::move(opts));

    auto hw = HardwareConfig();
    EXPECT_CALL(emu.mock_avd(), Hw()).WillRepeatedly(testing::ReturnRef(hw));
    EXPECT_CALL(emu.mock_avd(), Name()).WillRepeatedly(testing::Return("mock_avd"));

    SystemImagePaths paths;
    paths.kernel_image = "some/path/kernel-ranchu";
    std::filesystem::path cmdline_path;
    if (!cmdline_content.empty()) {
        cmdline_path = sys.GetTempRoot()->Path() / "kernel_cmdline.txt";
        std::ofstream(cmdline_path) << cmdline_content;
        paths.kernel_cmdline = cmdline_path;
    }
    EXPECT_CALL(emu.mock_avd(), GetSystemImagePaths()).WillRepeatedly(testing::ReturnRef(paths));
    EXPECT_CALL(emu.mock_avd(), Arch()).WillRepeatedly(testing::Return(Avd::CpuArchitecture::kX86));
    EXPECT_CALL(emu.mock_avd(), ApiLevel()).WillRepeatedly(testing::Return(api_level));

    CpuDevice cpu;
    KernelDevice dev(cpu);
    EXPECT_OK(dev.initialize(emu.config()));
    auto params = dev.getQemuParameters(emu.config());
    for (size_t i = 0; i + 1 < params.size(); ++i) {
        if (params[i] == "-append") {
            return params[i + 1];
        }
    }
    return "";
}

}  // namespace

TEST(Kernel, ApiLevelsGateModuleBlacklist) {
    for (int api_level : {0, 30, 33, 38, Avd::kUnknownApiLevel, 10000}) {
        SCOPED_TRACE(absl::StrCat("api_level: ", api_level));
        EXPECT_THAT(GetKernelAppend(api_level),
                    testing::Not(testing::HasSubstr("module_blacklist=test_meminit")));
    }
    for (int api_level : {34, 37}) {
        SCOPED_TRACE(absl::StrCat("api_level: ", api_level));
        EXPECT_THAT(GetKernelAppend(api_level),
                    testing::StartsWith("module_blacklist=test_meminit "));
    }
}

TEST(Kernel, PrependsDefaultModuleBlacklistBeforeUserAppend) {
    char append_val[] = "module_blacklist=aaa";
    ParamList custom_append{.param = append_val, .next = nullptr};
    EXPECT_THAT(GetKernelAppend(/*api_level=*/35, /*cmdline_content=*/"", &custom_append),
                testing::AllOf(testing::StartsWith("module_blacklist=test_meminit "),
                               testing::HasSubstr(" module_blacklist=aaa")));
}

TEST(Kernel, PrependsDefaultModuleBlacklistBeforeKernelCmdline) {
    EXPECT_THAT(GetKernelAppend(/*api_level=*/35,
                                /*cmdline_content=*/"module_blacklist=custom_mod"),
                testing::AllOf(testing::StartsWith("module_blacklist=test_meminit "),
                               testing::HasSubstr(" module_blacklist=custom_mod")));
}

TEST(Kernel, WifiHwsimParamsFollowFeatureFlagsAndApiLevel) {
    using S = android_studio::EmulatorFeatureFlagState;

    const auto make_append = [](int api_level, bool virtio_wifi, bool wifi, bool userspace_managed,
                                bool no_wifi = false) {
        base::TestSystem sys("");
        AndroidOptions opts{};
        opts.no_wifi = no_wifi;
        FakeEmulator emu(EmulatorPorts{.serial_number = 5554, .adb_port = 5555}, opts);
        emu.feature_flags().SetEnabledOverride(S::VIRTIO_WIFI, virtio_wifi);
        emu.feature_flags().SetEnabledOverride(S::WIFI, wifi);
        emu.feature_flags().SetEnabledOverride(S::MAC80211HWSIM_USERSPACE_MANAGED,
                                               userspace_managed);

        auto hw = HardwareConfig();
        SystemImagePaths paths;
        paths.kernel_image = "some/path/kernel-ranchu";
        EXPECT_CALL(emu.mock_avd(), Hw()).WillRepeatedly(testing::ReturnRef(hw));
        EXPECT_CALL(emu.mock_avd(), Name()).WillRepeatedly(testing::Return("mock_avd"));
        EXPECT_CALL(emu.mock_avd(), GetSystemImagePaths())
                .WillRepeatedly(testing::ReturnRef(paths));
        EXPECT_CALL(emu.mock_avd(), Arch())
                .WillRepeatedly(testing::Return(Avd::CpuArchitecture::kX86));
        EXPECT_CALL(emu.mock_avd(), ApiLevel()).WillRepeatedly(testing::Return(api_level));

        CpuDevice cpu;
        KernelDevice dev(cpu);
        EXPECT_OK(dev.initialize(emu.config()));
        auto params = dev.getQemuParameters(emu.config());
        for (size_t i = 0; i + 1 < params.size(); ++i) {
            if (params[i] == "-append") {
                return params[i + 1];
            }
        }
        return std::string();
    };

    // API 31+ with VirtioWifi and Mac80211hwsimUserspaceManaged: bootconfig + radios=0.
    EXPECT_THAT(make_append(/*api_level=*/31, /*virtio_wifi=*/true, /*wifi=*/false,
                            /*userspace_managed=*/true),
                testing::AllOf(testing::HasSubstr("bootconfig"),
                               testing::HasSubstr("mac80211_hwsim.radios=0"),
                               testing::Not(testing::HasSubstr("mac80211_hwsim.channels=2")),
                               testing::Not(testing::HasSubstr("mac80211_hwsim.mac_prefix="))));

    // API 30 with VirtioWifi=on (google_apis r16): kernel creates 1 radio + mac_prefix.
    EXPECT_THAT(make_append(/*api_level=*/30, /*virtio_wifi=*/true, /*wifi=*/true,
                            /*userspace_managed=*/true),
                testing::AllOf(testing::HasSubstr("mac80211_hwsim.radios=1"),
                               testing::HasSubstr("mac80211_hwsim.mac_prefix=5554"),
                               testing::HasSubstr("qemu.virtiowifi=1"),
                               testing::Not(testing::HasSubstr("mac80211_hwsim.channels=2")),
                               testing::Not(testing::HasSubstr("qemu.wifi=1"))));

    // API 30 without VirtioWifi (Play Store / default): radios=0 + channels=2 + qemu.wifi=1.
    EXPECT_THAT(make_append(/*api_level=*/30, /*virtio_wifi=*/false, /*wifi=*/true,
                            /*userspace_managed=*/true),
                testing::AllOf(testing::HasSubstr("mac80211_hwsim.radios=0"),
                               testing::HasSubstr("mac80211_hwsim.channels=2"),
                               testing::HasSubstr("qemu.wifi=1"),
                               testing::Not(testing::HasSubstr("mac80211_hwsim.mac_prefix=")),
                               testing::Not(testing::HasSubstr("qemu.virtiowifi=1"))));

    // API 25-29 (and API 24 with Wifi=on): radios=2 + channels=2 + mac_prefix + qemu.wifi=1.
    for (int api_level : {24, 25, 29}) {
        SCOPED_TRACE(absl::StrCat("api_level=", api_level));
        EXPECT_THAT(make_append(api_level, /*virtio_wifi=*/false, /*wifi=*/true,
                                /*userspace_managed=*/false),
                    testing::AllOf(testing::HasSubstr("mac80211_hwsim.radios=2"),
                                   testing::HasSubstr("mac80211_hwsim.channels=2"),
                                   testing::HasSubstr("mac80211_hwsim.mac_prefix=5554"),
                                   testing::HasSubstr("qemu.wifi=1")));
    }

    // API 25-28 with Wifi=off (google3) and API 24 without Wifi: no hwsim or wifi props.
    for (int api_level : {24, 28}) {
        SCOPED_TRACE(absl::StrCat("api_level=", api_level));
        EXPECT_THAT(make_append(api_level, /*virtio_wifi=*/false, /*wifi=*/false,
                                /*userspace_managed=*/false),
                    testing::AllOf(testing::Not(testing::HasSubstr("mac80211_hwsim.")),
                                   testing::Not(testing::HasSubstr("qemu.wifi=")),
                                   testing::Not(testing::HasSubstr("qemu.virtiowifi="))));
    }

    // -no-wifi on API 30 VirtioWifi omits radios=1, mac_prefix, and qemu.virtiowifi=1.
    EXPECT_THAT(make_append(/*api_level=*/30, /*virtio_wifi=*/true, /*wifi=*/true,
                            /*userspace_managed=*/true, /*no_wifi=*/true),
                testing::AllOf(testing::HasSubstr("mac80211_hwsim.radios=0"),
                               testing::Not(testing::HasSubstr("mac80211_hwsim.radios=1")),
                               testing::Not(testing::HasSubstr("mac80211_hwsim.mac_prefix=")),
                               testing::Not(testing::HasSubstr("qemu.virtiowifi=")),
                               testing::Not(testing::HasSubstr("qemu.wifi="))));
}

TEST(Kernel, LegacyApiGatesLogcatConsolepipeOnKernelCmdline) {
    const auto make_append = [](int api_level, AndroidOptions opts,
                                std::string_view build_type = "userdebug") {
        base::TestSystem sys("");
        FakeEmulator emu(std::move(opts));

        auto hw = HardwareConfig();
        SystemImagePaths paths;
        paths.kernel_image = "some/path/kernel-ranchu";
        EXPECT_CALL(emu.mock_avd(), Hw()).WillRepeatedly(testing::ReturnRef(hw));
        EXPECT_CALL(emu.mock_avd(), Name()).WillRepeatedly(testing::Return("mock_avd"));
        EXPECT_CALL(emu.mock_avd(), GetSystemImagePaths())
                .WillRepeatedly(testing::ReturnRef(paths));
        EXPECT_CALL(emu.mock_avd(), Arch())
                .WillRepeatedly(testing::Return(Avd::CpuArchitecture::kX86));
        EXPECT_CALL(emu.mock_avd(), ApiLevel()).WillRepeatedly(testing::Return(api_level));
        EXPECT_CALL(emu.mock_avd(), BuildType())
                .WillRepeatedly(testing::Return(std::string(build_type)));

        CpuDevice cpu;
        KernelDevice dev(cpu);
        EXPECT_OK(dev.initialize(emu.config()));
        auto params = dev.getQemuParameters(emu.config());
        for (size_t i = 0; i + 1 < params.size(); ++i) {
            if (params[i] == "-append") {
                return params[i + 1];
            }
        }
        return std::string();
    };

    std::string logcat_path = "/tmp/logcat.txt";
    std::string filter = "*:S Zygote:E";

    // Unrequested legacy boot omits androidboot.logcat and androidboot.consolepipe.
    EXPECT_THAT(make_append(/*api_level=*/30, AndroidOptions{}),
                testing::AllOf(testing::Not(testing::HasSubstr("androidboot.logcat=")),
                               testing::Not(testing::HasSubstr("androidboot.consolepipe=")),
                               testing::Not(testing::HasSubstr("qemu.logcat="))));

    // -logcat-output on userdebug legacy API appends both properties.
    EXPECT_THAT(make_append(/*api_level=*/30, AndroidOptions{.logcat_output = logcat_path.data()}),
                testing::AllOf(testing::HasSubstr("androidboot.logcat=*:V"),
                               testing::HasSubstr("androidboot.consolepipe=qemu_pipe,pipe:logcat"),
                               testing::Not(testing::HasSubstr("qemu.logcat="))));

    // -logcat alone without -logcat-output omits both properties on legacy APIs.
    EXPECT_THAT(make_append(/*api_level=*/26, AndroidOptions{.logcat = filter.data()}),
                testing::AllOf(testing::Not(testing::HasSubstr("androidboot.logcat=")),
                               testing::Not(testing::HasSubstr("androidboot.consolepipe="))));

    // -logcat-output (even with -logcat) on a user legacy build omits both properties.
    EXPECT_THAT(make_append(/*api_level=*/30,
                            AndroidOptions{.logcat_output = logcat_path.data(),
                                           .logcat = filter.data()},
                            /*build_type=*/"user"),
                testing::AllOf(testing::Not(testing::HasSubstr("androidboot.logcat=")),
                               testing::Not(testing::HasSubstr("androidboot.consolepipe="))));

    // Explicit -logcat filter with active -logcat-output on legacy API appends normalized tags and
    // consolepipe.
    EXPECT_THAT(
            make_append(/*api_level=*/26, AndroidOptions{.logcat_output = logcat_path.data(),
                                                         .logcat = filter.data()}),
            testing::AllOf(testing::HasSubstr("androidboot.logcat=*:S,Zygote:E"),
                           testing::HasSubstr("androidboot.consolepipe=qemu_pipe,pipe:logcat")));

    // API 31+ uses bootconfig and never appends androidboot.consolepipe.
    EXPECT_THAT(make_append(/*api_level=*/31, AndroidOptions{.logcat_output = logcat_path.data()}),
                testing::AllOf(testing::HasSubstr("bootconfig"),
                               testing::Not(testing::HasSubstr("androidboot.consolepipe="))));
}

TEST(Kernel, LegacyApiPropagatesAndroidSerialNoOnKernelCmdline) {
    const auto make_append = [](int api_level, AndroidOptions opts) {
        base::TestSystem sys("");
        FakeEmulator emu(std::move(opts));

        auto hw = HardwareConfig();
        SystemImagePaths paths;
        paths.kernel_image = "some/path/kernel-ranchu";
        EXPECT_CALL(emu.mock_avd(), Hw()).WillRepeatedly(testing::ReturnRef(hw));
        EXPECT_CALL(emu.mock_avd(), Name()).WillRepeatedly(testing::Return("mock_avd"));
        EXPECT_CALL(emu.mock_avd(), GetSystemImagePaths())
                .WillRepeatedly(testing::ReturnRef(paths));
        EXPECT_CALL(emu.mock_avd(), Arch())
                .WillRepeatedly(testing::Return(Avd::CpuArchitecture::kX86));
        EXPECT_CALL(emu.mock_avd(), ApiLevel()).WillRepeatedly(testing::Return(api_level));

        CpuDevice cpu;
        KernelDevice dev(cpu);
        EXPECT_OK(dev.initialize(emu.config()));
        auto params = dev.getQemuParameters(emu.config());
        for (size_t i = 0; i + 1 < params.size(); ++i) {
            if (params[i] == "-append") {
                return params[i + 1];
            }
        }
        return std::string();
    };

    std::string valid_serial = "MUSE-US-5554";
    EXPECT_THAT(
            make_append(/*api_level=*/30, AndroidOptions{.android_serialno = valid_serial.data()}),
            testing::AllOf(testing::HasSubstr("androidboot.serialno=MUSE-US-5554"),
                           testing::Not(testing::HasSubstr("androidboot.serialno=mockXavd"))));

    std::string invalid_serial = "bad serial";
    EXPECT_THAT(make_append(/*api_level=*/30,
                            AndroidOptions{.android_serialno = invalid_serial.data()}),
                testing::HasSubstr("androidboot.serialno=mockXavd"));

    // API 31+ passes androidboot.serialno via bootconfig in InitrdDevice, not on -append.
    EXPECT_THAT(
            make_append(/*api_level=*/31, AndroidOptions{.android_serialno = valid_serial.data()}),
            testing::AllOf(testing::HasSubstr("bootconfig"),
                           testing::Not(testing::HasSubstr("androidboot.serialno="))));
}

}  // namespace android::goldfish::test
