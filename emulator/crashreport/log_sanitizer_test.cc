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

#include "android/crashreport/log_sanitizer.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_replace.h"

namespace android::crashreport {
namespace {

// Explicit allowlist of emulator parameter CLI flags whose values are purely
// non-PII hardware/mode enums, numeric counts, ports, or feature toggles.
// Every parameter-taking flag added to `android/cmdline_options.h` MUST either
// be redacted by `SanitizeLogMessageForCrashAnnotation` or be explicitly
// reviewed and listed here.
constexpr auto kSafeDiagnosticParamFlags = std::to_array<std::string_view>({
    "V",
    "accel",
    "audio",
    "avd_arch",
    "bootchart",
    "cache_size",
    "camera_back",
    "camera_front",
    "change_country",
    "change_language",
    "change_locale",
    "cores",
    "cpu_delay",
    "dpi_device",
    "engine",
    "feature",
    "gnss_grpc_port",
    "gpu",
    "grpc",
    "idle_grpc_timeout",
    "is_restart",
    "logcat",
    "memory",
    "modem_simulator_port",
    "monitor_adb",
    "multidisplay",
    "nand_limits",
    "netdelay",
    "netsim_startup_timeout",
    "netspeed",
    "onion_alpha",
    "onion_rotation",
    "partition_size",
    "port",
    "ports",
    "ports_search_range",
    "quit_after_boot",
    "renderer_features",
    "scale",
    "screen",
    "selinux",
    "shared_net_id",
    "systemui_renderer",
    "timezone",
    "ui_only",
    "usb_passthrough",
    "vmodule",
    "vsync_rate",
    "vulkan_validation",
    "vulkan_validation_exclude_filter",
    "vulkan_validation_include_filter",
    "waterfall",
    "wifi_client_port",
    "wifi_server_port",
    "window_size",
});
static_assert(std::ranges::is_sorted(kSafeDiagnosticParamFlags));

std::vector<std::string_view> CollectAllCmdlineParamFlags() {
    std::vector<std::string_view> flags;
#define OPT_FLAG(name, desc)
#define CFG_FLAG(name, desc)
#define OPT_FLAG_HIDDEN(name, desc)
#define OPT_FLAG_OBSOLETE(name)
#define OPT_PARAM(name, tmpl, desc) flags.push_back(#name);
#define CFG_PARAM(name, tmpl, desc) flags.push_back(#name);
#define OPT_LIST(name, tmpl, desc) flags.push_back(#name);
#define OPT_PARAM_OBSOLETE(name, tmpl) flags.push_back(#name);
#ifndef ANDROID_WEBRTC
#define ANDROID_WEBRTC 1
#define LOG_SANITIZER_TEST_DEFINED_WEBRTC 1
#endif
#include "android/cmdline_options.h"
#ifdef LOG_SANITIZER_TEST_DEFINED_WEBRTC
#undef ANDROID_WEBRTC
#undef LOG_SANITIZER_TEST_DEFINED_WEBRTC
#endif
    return flags;
}

TEST(LogSanitizerTest, PreservesTechnicalDiagnosticsAndRelativeSourceLocations) {
    EXPECT_EQ(SanitizeLogMessageForCrashAnnotation(
                      "Vulkan error VK_ERROR_DEVICE_LOST (-4) on I/O queue 3/4 (TCP/IP idle)"),
              "Vulkan error VK_ERROR_DEVICE_LOST (-4) on I/O queue 3/4 (TCP/IP idle)");
    EXPECT_EQ(SanitizeLogMessageForCrashAnnotation(
                      "goldfish_gpu_end: snapshot blob of 8192 bytes exceeds maximum"),
              "goldfish_gpu_end: snapshot blob of 8192 bytes exceeds maximum");
    EXPECT_EQ(SanitizeLogMessageForCrashAnnotation("virtio_gpu: snapshot_directory not configured"),
              "virtio_gpu: snapshot_directory not configured");
    EXPECT_EQ(SanitizeLogMessageForCrashAnnotation(
                      "emulator/plugin/avd/avd_start.cc:234 avd_dir specified is not a valid "
                      "directory: /Users/alice/.android/avd/Pixel.avd\n"),
              "emulator/plugin/avd/avd_start.cc:234 avd_dir specified is not a valid "
              "directory: <redacted>\n");
}

TEST(LogSanitizerTest, RedactsPosixAndWindowsHostPathsIncludingSpacesAndUnicode) {
    EXPECT_EQ(SanitizeLogMessageForCrashAnnotation(
                      "failed to restore gfxstream from "
                      "/Users/alice/.android/avd/Pixel_9.avd/snapshots/work_login/renderer"),
              "failed to restore gfxstream from <redacted>");

    EXPECT_EQ(SanitizeLogMessageForCrashAnnotation(
                      "failed to restore gfxstream from "
                      "/Users/Jane Doe/.android/avd/My Phone.avd/snapshots/work snap/renderer"),
              "failed to restore gfxstream from <redacted>");

    EXPECT_EQ(
            SanitizeLogMessageForCrashAnnotation(
                    "Failed to create staging directory "
                    "C:\\Users\\Jörg Müller\\AppData\\Local\\Android\\staging: Access is denied."),
            "Failed to create staging directory <redacted>: Access is denied.");

    EXPECT_EQ(SanitizeLogMessageForCrashAnnotation(
                      "Cannot open /home/山田太郎/.android/avd/テスト端末.avd/hardware-qemu.ini"),
              "Cannot open <redacted>");
}

TEST(LogSanitizerTest, RedactsCustomSnapshotAndAvdNamesWhileKeepingDefaultBoot) {
    EXPECT_EQ(SanitizeLogMessageForCrashAnnotation("The emulator hardware cannot load snapshot: "
                                                   "my_banking_session"),
              "The emulator hardware cannot load snapshot: <redacted>");
    EXPECT_EQ(SanitizeLogMessageForCrashAnnotation("Failed to load snapshot 'secret_snap': EIO"),
              "Failed to load snapshot '<redacted>': EIO");
    EXPECT_EQ(SanitizeLogMessageForCrashAnnotation("Failed to load snapshot default_boot"),
              "Failed to load snapshot default_boot");
    EXPECT_EQ(SanitizeLogMessageForCrashAnnotation(
                      "Ignoring '-logcat-output /Users/Jane Doe/out.txt': AVD 'My Secret Phone' "
                      "uses a 'user' system image"),
              "Ignoring '-logcat-output <redacted>': AVD '<redacted>' uses a 'user' system image");
}

TEST(LogSanitizerTest, RedactsCliFlagsKeyValuePropertiesAndProxyCredentials) {
    EXPECT_EQ(SanitizeLogMessageForCrashAnnotation(
                      "invalid option: -avd Pixel_Private -snapshot work_snap @SecretAvd "
                      "-http-proxy http://alice:hunter2@proxy.corp:8080"),
              "invalid option: -avd <redacted> -snapshot <redacted> <redacted> "
              "-http-proxy <redacted>");

    EXPECT_EQ(SanitizeLogMessageForCrashAnnotation(
                      "avdstart,serial_number=5554,avd_display_name=Doe,, Jane,"
                      "avd_dir=/home/Doe,, Jane/.android/avd/test.avd,"
                      "logcat_output=/home/Doe,, Jane/secret_logcat.txt,"
                      "tmp_dir=jane_doe_custom_tmp,"
                      "snapshot_name=custom_snap,metrics_user_id=00112233-4455-6677-8899-"
                      "aabbccddeeff"),
              "avdstart,serial_number=5554,avd_display_name=<redacted>,"
              "avd_dir=<redacted>,logcat_output=<redacted>,tmp_dir=<redacted>,"
              "snapshot_name=<redacted>,metrics_user_id=<redacted>");

    EXPECT_EQ(SanitizeLogMessageForCrashAnnotation(
                      "avdstart,serial_number=5554,logcat_output=secret_logcat.txt,"
                      "snapshot_name=default_boot"),
              "avdstart,serial_number=5554,logcat_output=<redacted>,snapshot_name=default_boot");

    EXPECT_EQ(
            SanitizeLogMessageForCrashAnnotation(
                    "passthrough error: -qemu -append secret_kernel_arg=1 -drive file=/tmp/a.img"),
            "passthrough error: -qemu <redacted>");
}

TEST(LogSanitizerTest, KeepsBareKeyValuePropertiesNamedLikeCliFlags) {
    // Structured crash annotations use bare keys that share names with CLI
    // flags (image, vendor, name, id). Only the flag spelling is sensitive.
    for (const std::string_view text : {
             "api=36 abi=arm64-v8a arch=arm64 type=phone device=pixel_9 image=PLAY_STORE_KIND",
             "NVIDIA GeForce RTX 4090 (vendor=0x10de device=0x2684 type=2 driver=0x8a3c4000 "
             "api=1.3.277 vram_mb=24564)",
             "-device virtio-uwb-pci,id=uwb0,name=uwb",
         }) {
        EXPECT_EQ(SanitizeLogMessageForCrashAnnotation(text), text);
    }
    EXPECT_EQ(SanitizeLogMessageForCrashAnnotation("bad option -name=MyPhone --id=Pixel_Private"),
              "bad option -name=<redacted> --id=<redacted>");
    // An AVD id is sensitive as a property too.
    EXPECT_EQ(SanitizeLogMessageForCrashAnnotation(
                      "avdstart,serial_number=5554,avd_id=Pixel_Private"),
              "avdstart,serial_number=5554,avd_id=<redacted>");
}

TEST(LogSanitizerTest, RedactsQemuOptionValuesContainingPlainSpaces) {
    // EscapeQemuOptionValue() only doubles commas, so spaces inside option
    // values (AVD display names, paths) reach logs unescaped.
    EXPECT_EQ(SanitizeLogMessageForCrashAnnotation(
                      "emulator -device avdstart,avd_display_name=Jane Doe,avd_id=Pixel_9"),
              "emulator -device avdstart,avd_display_name=<redacted>,avd_id=<redacted>");
    EXPECT_EQ(SanitizeLogMessageForCrashAnnotation(
                      "-device avdstart,serial_number=5554,avd_display_name=Pixel 9 Pro API 35 "
                      "-no-window"),
              "-device avdstart,serial_number=5554,avd_display_name=<redacted> -no-window");
    EXPECT_EQ(SanitizeLogMessageForCrashAnnotation(
                      "qemu: -device avdstart,avd_display_name=Jane Doe: Property 'avdstart.foo' "
                      "not found"),
              "qemu: -device avdstart,avd_display_name=<redacted>: Property 'avdstart.foo' "
              "not found");
    EXPECT_EQ(SanitizeLogMessageForCrashAnnotation(
                      "-device avdstart,avd_display_name=Doe,, Jane Q,avd_id=Pixel_9"),
              "-device avdstart,avd_display_name=<redacted>,avd_id=<redacted>");

    // Apostrophes after ASCII or UTF-8 letters and balanced brackets stay in the value.
    for (const std::string_view name :
         {"Jane's Pixel", "José's Pixel", "Chris' Pixel", "17 (C) - API 37",
          "Jane Doe (Work) API 37", "(Work) Jane Doe"}) {
        EXPECT_EQ(SanitizeLogMessageForCrashAnnotation(absl::StrCat(
                          "-device avdstart,avd_display_name=", name, ",avd_id=Pixel_9")),
                  "-device avdstart,avd_display_name=<redacted>,avd_id=<redacted>")
                << name;
    }
    // A quote after `=` or `(` still opens a quoted span.
    EXPECT_EQ(SanitizeLogMessageForCrashAnnotation("config='/Users/Jane Doe/a.ini'"),
              "config='<redacted>'");
    EXPECT_EQ(SanitizeLogMessageForCrashAnnotation("Ignoring ('/Users/Jane Doe/out.txt')"),
              "Ignoring ('<redacted>')");
    // A closing bracket the value did not open ends it.
    EXPECT_EQ(SanitizeLogMessageForCrashAnnotation(
                      "(-device avdstart,avd_display_name=Jane Doe) failed"),
              "(-device avdstart,avd_display_name=<redacted>) failed");

    // Paths with spaces, including UTF-8 ones, in single- and multi-option lists.
    EXPECT_EQ(SanitizeLogMessageForCrashAnnotation(
                      "-drive file=/srv/Jane Doe/disks/system.img,if=none,id=system"),
              "-drive file=<redacted>,if=none,id=system");
    EXPECT_EQ(SanitizeLogMessageForCrashAnnotation("-drive file=/srv/Jane Doe/disks/system.img"),
              "-drive file=<redacted>");
    EXPECT_EQ(SanitizeLogMessageForCrashAnnotation(
                      "-drive file=/srv/Jane Doe/disks/system.img,readonly"),
              "-drive file=<redacted>,readonly");
    EXPECT_EQ(SanitizeLogMessageForCrashAnnotation(
                      "-drive file=/srv/山田 太郎/disks/system.img,if=none"),
              "-drive file=<redacted>,if=none");

    // Outside option lists a spaced path value is still redacted, but prose after a
    // standalone property is kept.
    EXPECT_EQ(SanitizeLogMessageForCrashAnnotation(
                      "Opened file=/srv/Jane Doe/disks/system.img successfully"),
              "Opened file=<redacted> successfully");
    EXPECT_EQ(SanitizeLogMessageForCrashAnnotation(
                      "Failed to load snapshot_name=work from disk, retrying"),
              "Failed to load snapshot_name=<redacted> from disk, retrying");
    EXPECT_EQ(SanitizeLogMessageForCrashAnnotation(
                      "auth passwd=topsecret proxy.passwd=hunter2 mode=auto"),
              "auth passwd=<redacted> proxy.passwd=<redacted> mode=auto");
    EXPECT_EQ(SanitizeLogMessageForCrashAnnotation("cli: -d -avd MySecretAvd -snapshot -no-window"),
              "cli: -d -avd <redacted> -snapshot -no-window");
    EXPECT_EQ(SanitizeLogMessageForCrashAnnotation(
                      "cli: -netsim-args \"--log-dir /Users/alice/netsim\" -no-window"),
              "cli: -netsim-args \"<redacted>\" -no-window");
}

TEST(LogSanitizerTest, RedactsAvdStartPhoneNumber) {
    EXPECT_EQ(SanitizeLogMessageForCrashAnnotation(
                      "-device avdstart,serial_number=5554,phone_number=+15551234567,"
                      "avd_id=Pixel_9"),
              "-device avdstart,serial_number=5554,phone_number=<redacted>,avd_id=<redacted>");
}

TEST(LogSanitizerTest, AllCmdlineParameterFlagsAreClassifiedOrRedacted) {
    constexpr std::string_view kCanarySecret = "CustomSensitiveCanaryValue99";
    const std::vector<std::string_view> param_flags = CollectAllCmdlineParamFlags();
    ASSERT_FALSE(param_flags.empty());

    for (const std::string_view raw_name : param_flags) {
        if (std::ranges::binary_search(kSafeDiagnosticParamFlags, raw_name)) {
            continue;
        }
        const std::string hyphen_name = absl::StrReplaceAll(raw_name, {{"_", "-"}});

        const std::string space_hyphen = SanitizeLogMessageForCrashAnnotation(
                absl::StrCat("cli error: -", hyphen_name, " ", kCanarySecret));
        EXPECT_FALSE(absl::StrContains(space_hyphen, kCanarySecret))
                << "Unclassified CLI flag '-" << hyphen_name
                << "' leaked its argument; add it to kSensitiveCliFlags in log_sanitizer.cc or, "
                   "if strictly non-sensitive, to kSafeDiagnosticParamFlags in "
                   "log_sanitizer_test.cc.";

        const std::string space_underscore = SanitizeLogMessageForCrashAnnotation(
                absl::StrCat("cli error: -", raw_name, " ", kCanarySecret));
        EXPECT_FALSE(absl::StrContains(space_underscore, kCanarySecret))
                << "Underscore CLI flag '-" << raw_name << "' leaked its argument.";

        if (hyphen_name != "qemu") {
            const std::string eq_form = SanitizeLogMessageForCrashAnnotation(
                    absl::StrCat("cli error: -", hyphen_name, "=", kCanarySecret));
            EXPECT_FALSE(absl::StrContains(eq_form, kCanarySecret))
                    << "Equals-form CLI flag '-" << hyphen_name << "=...' leaked its value.";

            const std::string eq_argv =
                    SanitizeCommandLineForCrashAnnotation(std::array<std::string_view, 2>{
                        "emulator", absl::StrCat("-", hyphen_name, "=", kCanarySecret)});
            EXPECT_FALSE(absl::StrContains(eq_argv, kCanarySecret))
                    << "Argv equals-form CLI flag '-" << hyphen_name << "=...' leaked its value.";
        }

        const std::string space_argv =
                SanitizeCommandLineForCrashAnnotation(std::array<std::string_view, 3>{
                    "emulator", absl::StrCat("-", hyphen_name), kCanarySecret});
        EXPECT_FALSE(absl::StrContains(space_argv, kCanarySecret))
                << "Argv CLI flag '-" << hyphen_name << "' leaked its argument.";
    }
}

TEST(LogSanitizerTest, SanitizesLauncherAndQemuCommandLineArguments) {
    using ::testing::HasSubstr;
    using ::testing::Not;

    const std::vector<std::string_view> launcher_args = {
        "/Users/alice/Library/Android/sdk/emulator/emulator",
        "-avd",
        "Alice_Secret_Pixel_9",
        "@Another_Secret_Avd",
        "-gpu",
        "host",
        "-feature",
        "Vulkan,-GLDirectMem",
        "-studio-params",
        "/Users/alice/tmp/测试_🚀_é/studio_params.txt",
        "-metrics-to-file=/Users/alice/.android/metrics/spool",
        "-net-tap",
        "tap_alice0",
        "-vmnet-start-address",
        "10.42.0.1",
        "-wifi-user-mode-options",
        "hostfwd=tcp::8080-:8080",
        "-no-snapshot-load",
    };
    const std::string sanitized_launcher = SanitizeCommandLineForCrashAnnotation(launcher_args);
    EXPECT_EQ(sanitized_launcher,
              "emulator -avd <redacted> <redacted> -gpu host -feature Vulkan,-GLDirectMem "
              "-studio-params <redacted> -metrics-to-file=<redacted> -net-tap <redacted> "
              "-vmnet-start-address <redacted> -wifi-user-mode-options <redacted> "
              "-no-snapshot-load");
    EXPECT_EQ(SanitizeLogMessageForCrashAnnotation(sanitized_launcher), sanitized_launcher);
    EXPECT_THAT(sanitized_launcher, Not(HasSubstr("alice")));
    EXPECT_THAT(sanitized_launcher, Not(HasSubstr("Secret")));
    EXPECT_THAT(sanitized_launcher, Not(HasSubstr("测试_🚀_é")));

    const std::vector<std::string_view> qemu_args = {
        R"(C:\Users\bob\AppData\Local\Android\Sdk\emulator\qemu\windows-x86_64\qemu-system-x86_64.exe)",
        "-smp",
        "cores=4",
        "-m",
        "4096",
        "-hda",
        "secret_disk.qcow2",
        "-bios",
        "custom_ovmf.fd",
        "-initrd",
        "custom_ramdisk.cpio",
        "-drive",
        "if=none,index=0,id=system,file=/Users/bob/.android/avd/Comma,,Avd.avd/"
        "system.img,read-only",
        "-device",
        "avdinfo,avd_dir=C:\\Users\\bob\\.android\\avd\\Test.avd,avd_name=SecretAvd,"
        "avd_display_name=Jane Doe,metrics_type=studio,metrics_file_path=C:\\Users\\bob\\spool,"
        "metrics_user_id=user-uuid-123",
        "-L",
        R"(C:\Users\bob\Sdk\emulator\lib\pc-bios)",
    };
    EXPECT_EQ(SanitizeCommandLineForCrashAnnotation(qemu_args),
              "qemu-system-x86_64.exe -smp cores=4 -m 4096 -hda <redacted> -bios <redacted> "
              "-initrd <redacted> -drive if=none,index=0,id=system,file=<redacted>,read-only "
              "-device avdinfo,avd_dir=<redacted>,avd_name=<redacted>,"
              "avd_display_name=<redacted>,metrics_type=studio,metrics_file_path=<redacted>,"
              "metrics_user_id=<redacted> -L <redacted>");
}

TEST(LogSanitizerTest, SanitizesCommandLineEdgeCasesQemuVmFlagsAndPassthrough) {
    EXPECT_EQ(SanitizeCommandLineForCrashAnnotation(std::span<const std::string_view>{}), "");
    EXPECT_EQ(SanitizeCommandLineForCrashAnnotation(0, nullptr), "");
    const char* raw_argv[] = {"/opt/sdk/emulator", nullptr, "-avd", "Secret", "-no-window"};
    EXPECT_EQ(SanitizeCommandLineForCrashAnnotation(5, raw_argv),
              "emulator -avd <redacted> -no-window");
    const std::vector<std::string_view> dev_null_args = {"qemu", "/dev/null", "stdio"};
    EXPECT_EQ(SanitizeCommandLineForCrashAnnotation(dev_null_args), "qemu /dev/null stdio");

    const std::vector<std::string_view> flags_and_bundles = {
        "emulator",
        "-id",
        "PrivateAvdId",
        "-metrics-session-id",
        "session-secret-123",
        "--device=avdstart,avd_name=SecretAvd,metrics_user_id=user-uuid-999,mode=fast",
        "-d",
        "-avd",
        "MySecretAvdAfterFlagWithoutArg",
        "-hda",
        "-avd",
        "SecretAvdAfterMalformedFlag",
        "-netsim-args",
        "--log-dir /Users/alice/netsim",
        "-L/Users/alice/bios",
        R"(-LC:\Users\alice\bios)",
        "-phttp://user:pw@proxy:8080",
        "-prop",
        "passwd=secret123",
        "-device",
        "virtio-net,passwd=secret456,spice.passwd=secret789,mode=fast",
        "-serial",
        "stdio",
        "-chardev",
        "file,id=log0,path=/dev/null",
        "C:drive_relative_secret.img",
        "-qemu",
        "-vnc",
        ":0,password=secret_pw",
    };
    EXPECT_EQ(SanitizeCommandLineForCrashAnnotation(flags_and_bundles),
              "emulator -id <redacted> -metrics-session-id <redacted> "
              "--device=avdstart,avd_name=<redacted>,metrics_user_id=<redacted>,mode=fast "
              "-d -avd <redacted> -hda -avd <redacted> -netsim-args <redacted> "
              "<redacted> <redacted> <redacted> -prop <redacted> "
              "-device virtio-net,passwd=<redacted>,spice.passwd=<redacted>,mode=fast "
              "-serial stdio -chardev file,id=log0,path=<redacted> "
              "<redacted> -qemu <redacted>");

    const std::vector<std::string_view> qemu_vm_args = {
        "/Users/alice/sdk/emulator/qemu/darwin-aarch64/qemu-system-aarch64",
        "-name",
        "Alice_Secret_Pixel_9,debug-threads=on",
        "-kernel",
        "/Users/alice/sdk/system-images/android-30/kernel-ranchu",
        "-append",
        "console=ttyAMA0 earlyprintk=ttyAMA0 qemu=1 androidboot.serialno=AliceSecretSerial "
        "qemu.avd_name=Alice_Secret_Pixel_9",
        "-device",
        "virtserialport,chardev=uwb,name=uwb",
        "-device",
        "avdstart,serial_number=5554,adb_port=5555,avd_display_name=Alice,, Secret Pixel 9,"
        "avd_id=Alice_Secret_Pixel_9,icc_profile=custom_display.icc,snapshot_name=SecretSnap,"
        "snapshots_enabled=true,snapshot_version=42",
        "-loadvm",
        "SecretSnap",
        "-loadvm",
        "default_boot",
        "-strict-loadvm",
        "-savevm",
        "SecretSaveSnap",
    };
    EXPECT_EQ(SanitizeCommandLineForCrashAnnotation(qemu_vm_args),
              "qemu-system-aarch64 -name <redacted> -kernel <redacted> -append <redacted> "
              "-device virtserialport,chardev=uwb,name=uwb "
              "-device avdstart,serial_number=5554,adb_port=5555,avd_display_name=<redacted>,"
              "avd_id=<redacted>,icc_profile=<redacted>,snapshot_name=<redacted>,"
              "snapshots_enabled=true,snapshot_version=42 "
              "-loadvm <redacted> -loadvm default_boot -strict-loadvm -savevm <redacted>");
}

TEST(LogSanitizerTest, RedactsSinglePropertyEqualsFormQemuFlags) {
    const std::vector<std::string_view> args = {
        "qemu-system-x86_64",
        "--global=virtio-serial-pci.ioeventfd=off",
        "--global=spice.passwd=hunter2",
        "--drive=file=secret_disk.qcow2",
        "--chardev=path=secret.sock",
    };
    EXPECT_EQ(SanitizeCommandLineForCrashAnnotation(args),
              "qemu-system-x86_64 --global=virtio-serial-pci.ioeventfd=off "
              "--global=spice.passwd=<redacted> --drive=file=<redacted> "
              "--chardev=path=<redacted>");
}

TEST(LogSanitizerTest, RedactsPathsAndCredentialsContainingEqualsInArgv) {
    const std::vector<std::string_view> args = {
        "emulator",
        "-vmodule=/Users/alice/work=2",
        "-vmodule=foo=2,/Users/alice/work=2",
        "--custom-flag=/Users/alice/dir=1/file.txt",
        R"(--custom-flag=C:\Users\alice\dir=1)",
        "--custom-flag=relative/dir=1/file.txt",
        "--custom-flag=alice=1/file.txt",
        "--custom-flag=C:dir=1,alice_secret",
        "--custom-flag=//Users/alice/my,secret=1",
        "--custom-flag=relative/dir=1,alice_secret",
        "--endpoint=https://corp.internal/alice?a=1,org=mycorp",
        "-L/Users/alice/dir=1",
        "-LC:secret_bios",
        "-LC:dir=1",
        "/Users/alice/dir=1",
        "-phttp://user:pw@proxy:8080/pac?k=v",
        "-foo,passwd=hunter2,mode=fast",
        "/Users/alice/work=2,foo=2",
        "--flag=@SecretAvd",
        "foo,@SecretAvd,bar=1",
        "--drive=file=/Users/alice/a.img,format=raw",
        "--global=virtio-blk-pci.disable-modern=on",
    };
    const std::string sanitized = SanitizeCommandLineForCrashAnnotation(args);
    EXPECT_EQ(sanitized,
              "emulator -vmodule=<redacted> -vmodule=foo=2,<redacted> "
              "--custom-flag=<redacted> --custom-flag=<redacted> --custom-flag=<redacted> "
              "--custom-flag=<redacted> --custom-flag=<redacted> --custom-flag=<redacted> "
              "--custom-flag=<redacted> --endpoint=<redacted> "
              "<redacted> <redacted> <redacted> <redacted> <redacted> "
              "-foo,passwd=<redacted>,mode=fast <redacted>,foo=2 "
              "--flag=<redacted> foo,<redacted>,bar=1 "
              "--drive=file=<redacted>,format=raw --global=virtio-blk-pci.disable-modern=on");
    EXPECT_EQ(SanitizeLogMessageForCrashAnnotation(sanitized), sanitized);

    // Null argv[0] must not promote argv[1] into the executable-basename slot.
    const char* null_argv0[] = {nullptr, "-avd", "SecretAvd", "-no-window"};
    EXPECT_EQ(SanitizeCommandLineForCrashAnnotation(4, null_argv0), "-avd <redacted> -no-window");

    // Preserve safe diagnostic slash-valued QEMU properties without leaking host paths.
    const std::vector<std::string_view> safe_slash_args = {
        "qemu-system-aarch64",
        "-device",
        "avdstart,build_fingerprint=google/sdk_gphone64_arm64/emu64a:16/BP2A/123:userdebug/"
        "dev-keys,"
        "timezone=America/Los_Angeles,host_timezone=America/Los_Angeles",
        "-timezone=America/Los_Angeles",
        "-timezone=/Users/alice/tz",
        "/dev/null",
    };
    const std::string sanitized_safe = SanitizeCommandLineForCrashAnnotation(safe_slash_args);
    EXPECT_EQ(sanitized_safe,
              "qemu-system-aarch64 -device "
              "avdstart,build_fingerprint=google/sdk_gphone64_arm64/emu64a:16/BP2A/123:userdebug/"
              "dev-keys,timezone=America/Los_Angeles,host_timezone=America/Los_Angeles "
              "-timezone=America/Los_Angeles -timezone=<redacted> /dev/null");
    EXPECT_EQ(SanitizeLogMessageForCrashAnnotation(sanitized_safe), sanitized_safe);

    // Free-text log sanitizer also handles single-property equals-form QEMU flags and multi-URLs.
    EXPECT_EQ(SanitizeLogMessageForCrashAnnotation(
                      "qemu --global=spice.passwd=hunter2 --drive=file=secret.qcow2 "
                      "--global=virtio-serial-pci.ioeventfd=off"),
              "qemu --global=spice.passwd=<redacted> --drive=file=<redacted> "
              "--global=virtio-serial-pci.ioeventfd=off");
    EXPECT_EQ(SanitizeLogMessageForCrashAnnotation(
                      "http://public.example/a;http://alice:hunter2@proxy:8080"),
              "<redacted>");
    EXPECT_EQ(SanitizeLogMessageForCrashAnnotation(
                      "proxy=http://public.example/a;http://alice:hunter2@proxy:8080"),
              "<redacted>");
    EXPECT_EQ(SanitizeLogMessageForCrashAnnotation("Using proxy http://alice:p;ss@proxy:8080"),
              "Using proxy <redacted>");
    EXPECT_EQ(SanitizeLogMessageForCrashAnnotation("smb://CORP;alice:pw@files/share"),
              "<redacted>");
    EXPECT_EQ(SanitizeLogMessageForCrashAnnotation("http://alice:p,ss@proxy:8080"), "<redacted>");

    // Safe slash-valued keys still redact Windows backslash paths.
    const std::vector<std::string_view> backslash_safe_key_args = {
        "qemu-system-x86_64",
        "-timezone=alice\\secret_tz",
        "-device",
        "avdstart,build_fingerprint=alice\\secret,timezone=America/Los_Angeles",
        "--fsdev=foo.bar=/Users/alice/share",
        "--audiodev=foo.bar=/Users/alice/audio",
    };
    EXPECT_EQ(SanitizeCommandLineForCrashAnnotation(backslash_safe_key_args),
              "qemu-system-x86_64 -timezone=<redacted> -device "
              "avdstart,build_fingerprint=<redacted>,timezone=America/Los_Angeles "
              "--fsdev=foo.bar=<redacted> --audiodev=foo.bar=<redacted>");

    // Deeply nested `-=-=...` tokens stay bounded to depth 1 without overflowing the stack.
    std::string repeated_dash_eq;
    repeated_dash_eq.reserve(4000);
    for (int i = 0; i < 2000; ++i) {
        repeated_dash_eq += "-=";
    }
    EXPECT_EQ(SanitizeLogMessageForCrashAnnotation(repeated_dash_eq), repeated_dash_eq);
}

TEST(LogSanitizerTest, RedactsDashPrefixedValuesForRequiredArgumentFlags) {
    EXPECT_EQ(SanitizeCommandLineForCrashAnnotation(std::array<std::string_view, 3>{
                  "qemu-system-x86_64", "-name", "-Alice_Pixel,debug-threads=on"}),
              "qemu-system-x86_64 -name <redacted>");
    EXPECT_EQ(SanitizeCommandLineForCrashAnnotation(std::array<std::string_view, 3>{
                  "emulator", "-google-maps-key", "-AIzaSySecretKey123"}),
              "emulator -google-maps-key <redacted>");
    EXPECT_EQ(SanitizeCommandLineForCrashAnnotation(std::array<std::string_view, 3>{
                  "emulator", "-netsim-args", "--instance-name=Secret123"}),
              "emulator -netsim-args <redacted>");
    EXPECT_EQ(SanitizeCommandLineForCrashAnnotation(
                      std::array<std::string_view, 3>{"emulator", "-snapshot", "-no-window"}),
              "emulator -snapshot -no-window");

    EXPECT_EQ(SanitizeLogMessageForCrashAnnotation("qemu -name -Alice_Pixel,debug-threads=on"),
              "qemu -name <redacted>");
    EXPECT_EQ(SanitizeLogMessageForCrashAnnotation("cli: -google-maps-key -AIzaSySecretKey123"),
              "cli: -google-maps-key <redacted>");
    EXPECT_EQ(SanitizeLogMessageForCrashAnnotation("cli: -netsim-args --instance-name=Secret123"),
              "cli: -netsim-args <redacted>");
}

TEST(LogSanitizerTest, RedactsSpacedEqualsFormAndTranslatedQemuPassthroughFlags) {
    const std::vector<std::string_view> spaced_eq_args = {
        "emulator",
        "-name=Jane Doe",
        "-loadvm=my snap",
        "--name=Doe, Jane,debug-threads=on",
        "--device=avdstart,avd_display_name=Jane Doe,mode=fast",
    };
    EXPECT_EQ(SanitizeCommandLineForCrashAnnotation(spaced_eq_args),
              "emulator -name=<redacted> -loadvm=<redacted> --name=<redacted> "
              "--device=avdstart,avd_display_name=<redacted>,mode=fast");

    const std::vector<std::string_view> qemu_passthrough_args = {
        "qemu-system-x86_64",
        "-device",
        "netsim-connection,id=netsim,grpc_endpoint=myhost.corp:8554,ws_endpoint=myhost.corp:8888",
        "-blockdev",
        "driver=qcow2,node-name=userdata,file.driver=file,file.filename=secret_user.qcow2",
        "-device",
        "virtio-gpu-gfxstream,id=gpu0,snapshot_directory=secret_snaps",
        "-object",
        "secret,id=sec0,data=hunter2",
        "-pidfile",
        "alice.pid",
        "-readconfig",
        "alice.cfg",
        "-writeconfig",
        "bob.cfg",
    };
    EXPECT_EQ(SanitizeCommandLineForCrashAnnotation(qemu_passthrough_args),
              "qemu-system-x86_64 "
              "-device netsim-connection,id=netsim,grpc_endpoint=<redacted>,ws_endpoint=<redacted> "
              "-blockdev driver=qcow2,node-name=userdata,file.driver=file,file.filename=<redacted> "
              "-device virtio-gpu-gfxstream,id=gpu0,snapshot_directory=<redacted> "
              "-object secret,id=sec0,data=<redacted> "
              "-pidfile <redacted> -readconfig <redacted> -writeconfig <redacted>");
}

TEST(LogSanitizerTest, ArgvToStringViewsHandlesEmptyNullAndValidEntries) {
    using ::testing::ElementsAre;
    using ::testing::IsEmpty;

    const char* valid_argv[] = {"emulator", "-avd", "Pixel_9", "-no-window"};
    EXPECT_THAT(internal::ArgvToStringViews(0, valid_argv), IsEmpty());
    EXPECT_THAT(internal::ArgvToStringViews(-1, valid_argv), IsEmpty());
    EXPECT_THAT(internal::ArgvToStringViews(4, nullptr), IsEmpty());
    EXPECT_THAT(internal::ArgvToStringViews(4, valid_argv),
                ElementsAre("emulator", "-avd", "Pixel_9", "-no-window"));

    const char* null_argv0[] = {nullptr, "-avd", "SecretAvd"};
    EXPECT_THAT(internal::ArgvToStringViews(3, null_argv0), ElementsAre("", "-avd", "SecretAvd"));

    const char* interior_nulls[] = {"emulator", nullptr, "-avd", nullptr, "Pixel_9"};
    EXPECT_THAT(internal::ArgvToStringViews(5, interior_nulls),
                ElementsAre("emulator", "-avd", "Pixel_9"));

    const char* all_nulls[] = {nullptr, nullptr};
    EXPECT_THAT(internal::ArgvToStringViews(2, all_nulls), ElementsAre(""));
}

}  // namespace
}  // namespace android::crashreport
