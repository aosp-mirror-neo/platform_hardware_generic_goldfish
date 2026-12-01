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

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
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
        }
    }
}

}  // namespace
}  // namespace android::crashreport
