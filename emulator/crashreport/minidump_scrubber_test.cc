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

#include "android/crashreport/minidump_scrubber.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/strings/match.h"

#include "android/base/testing/test_system.h"

// test_system.h pulls in absl/log/log.h, whose logging macros collide with
// Crashpad's mini_chromium/base/logging.h under -Werror,-Wmacro-redefined.
#undef LOG
#undef LOG_IF
#undef VLOG
#undef PLOG
#undef PLOG_IF
#undef DLOG
#undef DLOG_IF
#undef DVLOG

#include "client/annotation.h"
#include "handler/minidump_to_upload_parameters.h"
#include "minidump/minidump_extensions.h"
#include "minidump/minidump_file_writer.h"
#include "snapshot/annotation_snapshot.h"
#include "snapshot/minidump/process_snapshot_minidump.h"
#include "snapshot/test/test_module_snapshot.h"
#include "snapshot/test/test_process_snapshot.h"
#include "snapshot/test/test_system_snapshot.h"
#include "util/file/string_file.h"

namespace android::crashreport {
namespace {

crashpad::AnnotationSnapshot MakeStringAnnotation(std::string name, std::string_view text) {
    return crashpad::AnnotationSnapshot(std::move(name),
                                        static_cast<uint16_t>(crashpad::Annotation::Type::kString),
                                        std::vector<uint8_t>(text.begin(), text.end()));
}

crashpad::AnnotationSnapshot MakeBinaryAnnotation(std::string name, std::string_view payload) {
    constexpr uint16_t kBinaryType = 0x9001U;
    return crashpad::AnnotationSnapshot(std::move(name), kBinaryType,
                                        std::vector<uint8_t>(payload.begin(), payload.end()));
}

TEST(MinidumpScrubberTest, RespectsBuildInfraDisableEnvVar) {
    android::base::TestSystem test_sys("");
    EXPECT_TRUE(ShouldScrubCrashPii());

    test_sys.EnvSet(std::string(kScrubCrashPiiEnvVar), "0");
    EXPECT_FALSE(ShouldScrubCrashPii());

    test_sys.EnvSet(std::string(kScrubCrashPiiEnvVar), "false");
    EXPECT_FALSE(ShouldScrubCrashPii());

    test_sys.EnvSet(std::string(kScrubCrashPiiEnvVar), "NO");
    EXPECT_FALSE(ShouldScrubCrashPii());

    test_sys.EnvSet(std::string(kScrubCrashPiiEnvVar), "off");
    EXPECT_FALSE(ShouldScrubCrashPii());

    test_sys.EnvSet(std::string(kScrubCrashPiiEnvVar), "OFF");
    EXPECT_FALSE(ShouldScrubCrashPii());

    test_sys.EnvSet(std::string(kScrubCrashPiiEnvVar), "  false \n");
    EXPECT_FALSE(ShouldScrubCrashPii());

    test_sys.EnvSet(std::string(kScrubCrashPiiEnvVar), "   ");
    EXPECT_TRUE(ShouldScrubCrashPii());

    test_sys.EnvSet(std::string(kScrubCrashPiiEnvVar), "1");
    EXPECT_TRUE(ShouldScrubCrashPii());
}

TEST(MinidumpScrubberTest, ScrubsEveryStringAnnotationWhilePreservingMetadataAndBinaryCrumbs) {
    crashpad::test::TestProcessSnapshot process_snapshot;
    auto system_snapshot = std::make_unique<crashpad::test::TestSystemSnapshot>();
    system_snapshot->SetCPUArchitecture(crashpad::kCPUArchitectureX86_64);
    system_snapshot->SetOperatingSystem(crashpad::SystemSnapshot::kOperatingSystemMacOSX);
    process_snapshot.SetSystem(std::move(system_snapshot));
    process_snapshot.SetAnnotationsSimpleMap({
        {"prod", "AndroidEmulator"},
        {"ver", "36.5.0-14223434"},
        {"session_id", "11111111-2222-3333-4444-555555555555"},
        {"process_type", "qemu"},
        {"kInit", "Booting /Users/proc_owner/.android/avd/ProcLevel.avd"},
        // Not a log annotation, but sanitized all the same.
        {"launch_dir", "/Users/launch_owner/AndroidStudioProjects"},
    });

    auto main_module = std::make_unique<crashpad::test::TestModuleSnapshot>();
    main_module->SetName("qemu-system-x86_64");
    main_module->SetAddressAndSize(0x400000ULL, 0x10000ULL);
    main_module->SetAnnotationsSimpleMap({
        // Out-of-line expand (6 -> 15 bytes), in-place shrink, and unchanged no-op.
        {"internal-msg", "-avd a"},
        {"kEvents", "Event from /Users/shrink_user/.android/avd/Shrink.avd"},
        {"kGrpc", "gRPC server listening on port 8554"},
        {"build_variant", "userdebug"},
    });
    main_module->SetAnnotationsVector({
        "dyld config: DYLD_LIBRARY_PATH=/Users/jpcottin/src/emu/out/lib64:/Volumes/work/lib",
        "dlopen(/Users/Jäne_中文_🚀/.android/lib/libplugin.dylib, 0x0002): image not found",
    });

    constexpr std::string_view kBinaryPayload = "RAW_BINARY_RING_BUFFER_PAYLOAD";
    main_module->SetAnnotationObjects({
        MakeStringAnnotation(
                "kQemu",
                "emulator/plugin/avd/avd_start.cc:234 avd_dir specified is not a valid directory: "
                "/Users/Jäne_中文_🚀/.android/avd/My Secret.avd\n"
                "snapshot.cc:88 Failed to load snapshot 'banking_state'\n"),
        // Thread breadcrumbs, a name set at runtime through SetAnnotation(), and an
        // unchanged no-op: the annotation name does not decide what is sanitized.
        MakeStringAnnotation("7", "Thread 7 opened /Users/thread_seven/.android/avd/Test.avd"),
        MakeStringAnnotation(
                "1234567", "Opening C:\\Users\\Alice\\AppData\\Local\\Android\\Sdk\\userdata.img"),
        MakeStringAnnotation("session_phase", "Loading /Users/runtime_key/.android/avd/Phase.avd"),
        MakeStringAnnotation("2", "Heartbeat healthy"),
        // Structured annotations whose bare keys share names with CLI flags.
        MakeStringAnnotation(
                "avd_summary",
                "api=36 abi=arm64-v8a arch=arm64 type=phone device=pixel_9 image=PLAY_STORE_KIND"),
        MakeStringAnnotation("active_vulkan_gpu",
                             "NVIDIA GeForce RTX 4090 (vendor=0x10de device=0x2684 type=2 "
                             "driver=0x8a3c4000 api=1.3.277 vram_mb=24564)"),
        MakeStringAnnotation("cmdline_flags", "-gpu host -device virtio-uwb-pci,id=uwb0,name=uwb"),
        MakeStringAnnotation("session_id", "11111111-2222-3333-4444-555555555555"),
        MakeBinaryAnnotation("grpc_breadcrumbs", kBinaryPayload),
    });
    process_snapshot.AddModule(std::move(main_module));

    auto second_module = std::make_unique<crashpad::test::TestModuleSnapshot>();
    second_module->SetName("libgoldfish.so");
    second_module->SetAddressAndSize(0x500000ULL, 0x8000ULL);
    second_module->SetAnnotationObjects({
        MakeStringAnnotation("3", "Plugin loaded /Users/second_mod/.android/avd/Wear.avd"),
    });
    process_snapshot.AddModule(std::move(second_module));

    crashpad::MinidumpFileWriter writer;
    writer.InitializeFromSnapshot(&process_snapshot);
    crashpad::StringFile raw_minidump;
    ASSERT_TRUE(writer.WriteEverything(&raw_minidump));
    // Seek to non-zero offset to verify ScrubMinidumpPii rewinds input and output to 0.
    ASSERT_TRUE(raw_minidump.SeekSet(16));

    crashpad::StringFile scrubbed;
    ASSERT_TRUE(ScrubMinidumpPii(&raw_minidump, &scrubbed));
    EXPECT_EQ(scrubbed.SeekGet(), 0);

    EXPECT_FALSE(absl::StrContains(scrubbed.string(), "proc_owner"));
    EXPECT_FALSE(absl::StrContains(scrubbed.string(), "shrink_user"));
    EXPECT_FALSE(absl::StrContains(scrubbed.string(), "jpcottin"));
    EXPECT_FALSE(absl::StrContains(scrubbed.string(), "Jäne_中文_🚀"));
    EXPECT_FALSE(absl::StrContains(scrubbed.string(), "My Secret.avd"));
    EXPECT_FALSE(absl::StrContains(scrubbed.string(), "banking_state"));
    EXPECT_FALSE(absl::StrContains(scrubbed.string(), "thread_seven"));
    EXPECT_FALSE(absl::StrContains(scrubbed.string(), "Alice"));
    EXPECT_FALSE(absl::StrContains(scrubbed.string(), "second_mod"));
    EXPECT_FALSE(absl::StrContains(scrubbed.string(), "launch_owner"));
    EXPECT_FALSE(absl::StrContains(scrubbed.string(), "runtime_key"));
    EXPECT_FALSE(absl::StrContains(scrubbed.string(), "-avd a"));

    crashpad::ProcessSnapshotMinidump parsed;
    ASSERT_TRUE(parsed.Initialize(&scrubbed));
    const auto params = crashpad::BreakpadHTTPFormParametersFromMinidump(&parsed);

    ASSERT_TRUE(params.contains("kInit"));
    EXPECT_EQ(params.at("kInit"), "Booting <redacted>");
    ASSERT_TRUE(params.contains("internal-msg"));
    EXPECT_EQ(params.at("internal-msg"), "-avd <redacted>");
    ASSERT_TRUE(params.contains("kEvents"));
    EXPECT_EQ(params.at("kEvents"), "Event from <redacted>");
    ASSERT_TRUE(params.contains("kGrpc"));
    EXPECT_EQ(params.at("kGrpc"), "gRPC server listening on port 8554");
    ASSERT_TRUE(params.contains("list_annotations"));
    EXPECT_TRUE(absl::StrContains(params.at("list_annotations"),
                                  "dyld config: DYLD_LIBRARY_PATH=<redacted>"));

    ASSERT_TRUE(params.contains("kQemu"));
    EXPECT_EQ(params.at("kQemu"),
              "emulator/plugin/avd/avd_start.cc:234 avd_dir specified is not a valid directory: "
              "<redacted>\n"
              "snapshot.cc:88 Failed to load snapshot '<redacted>'\n");

    ASSERT_TRUE(params.contains("7"));
    EXPECT_EQ(params.at("7"), "Thread 7 opened <redacted>");
    ASSERT_TRUE(params.contains("1234567"));
    EXPECT_EQ(params.at("1234567"), "Opening <redacted>");
    ASSERT_TRUE(params.contains("session_phase"));
    EXPECT_EQ(params.at("session_phase"), "Loading <redacted>");
    ASSERT_TRUE(params.contains("launch_dir"));
    EXPECT_EQ(params.at("launch_dir"), "<redacted>");
    ASSERT_TRUE(params.contains("2"));
    EXPECT_EQ(params.at("2"), "Heartbeat healthy");
    ASSERT_TRUE(params.contains("avd_summary"));
    EXPECT_EQ(params.at("avd_summary"),
              "api=36 abi=arm64-v8a arch=arm64 type=phone device=pixel_9 image=PLAY_STORE_KIND");
    ASSERT_TRUE(params.contains("active_vulkan_gpu"));
    EXPECT_EQ(params.at("active_vulkan_gpu"),
              "NVIDIA GeForce RTX 4090 (vendor=0x10de device=0x2684 type=2 driver=0x8a3c4000 "
              "api=1.3.277 vram_mb=24564)");
    ASSERT_TRUE(params.contains("cmdline_flags"));
    EXPECT_EQ(params.at("cmdline_flags"), "-gpu host -device virtio-uwb-pci,id=uwb0,name=uwb");
    ASSERT_TRUE(params.contains("3"));
    EXPECT_EQ(params.at("3"), "Plugin loaded <redacted>");

    // The uploader copies prod and ver into the upload URL.
    ASSERT_TRUE(params.contains("prod"));
    EXPECT_EQ(params.at("prod"), "AndroidEmulator");
    ASSERT_TRUE(params.contains("ver"));
    EXPECT_EQ(params.at("ver"), "36.5.0-14223434");
    ASSERT_TRUE(params.contains("session_id"));
    EXPECT_EQ(params.at("session_id"), "11111111-2222-3333-4444-555555555555");
    ASSERT_TRUE(params.contains("process_type"));
    EXPECT_EQ(params.at("process_type"), "qemu");
    ASSERT_TRUE(params.contains("build_variant"));
    EXPECT_EQ(params.at("build_variant"), "userdebug");

    ASSERT_EQ(parsed.Modules().size(), 2U);
    bool found_binary = false;
    for (const auto& ann : parsed.Modules()[0]->AnnotationObjects()) {
        if (ann.name == "grpc_breadcrumbs") {
            found_binary = true;
            const std::string actual(reinterpret_cast<const char*>(ann.value.data()),
                                     ann.value.size());
            EXPECT_EQ(actual, kBinaryPayload);
        }
    }
    EXPECT_TRUE(found_binary);
}

TEST(MinidumpScrubberTest, HandlesNullAndMalformedMinidumpBoundariesSafely) {
    crashpad::StringFile scrubbed;
    EXPECT_FALSE(ScrubMinidumpPii(nullptr, &scrubbed));

    crashpad::StringFile invalid;
    invalid.SetString("not a valid minidump");
    EXPECT_FALSE(ScrubMinidumpPii(&invalid, nullptr));
    EXPECT_FALSE(ScrubMinidumpPii(&invalid, &scrubbed));

    // Valid MINIDUMP_HEADER magic with out-of-bounds StreamDirectoryRva / NumberOfStreams.
    MINIDUMP_HEADER bad_dir_header{};
    bad_dir_header.Signature = MINIDUMP_SIGNATURE;
    bad_dir_header.Version = MINIDUMP_VERSION;
    bad_dir_header.NumberOfStreams = 4U;
    bad_dir_header.StreamDirectoryRva = 0xFFFFFF00U;
    crashpad::StringFile bad_dir_file;
    bad_dir_file.SetString(
            std::string(reinterpret_cast<const char*>(&bad_dir_header), sizeof(bad_dir_header)));
    EXPECT_FALSE(ScrubMinidumpPii(&bad_dir_file, &scrubbed));

    bad_dir_header.NumberOfStreams = 0x1000000U;
    bad_dir_header.StreamDirectoryRva = sizeof(MINIDUMP_HEADER);
    bad_dir_file.SetString(
            std::string(reinterpret_cast<const char*>(&bad_dir_header), sizeof(bad_dir_header)));
    EXPECT_FALSE(ScrubMinidumpPii(&bad_dir_file, &scrubbed));

    // Valid header + directory with (a) truncated CrashpadInfo stream and (b) CrashpadInfo stream
    // carrying out-of-bounds simple_annotations RVA: both must skip safely without crashing.
    std::string synthetic(sizeof(MINIDUMP_HEADER) + 2U * sizeof(MINIDUMP_DIRECTORY) +
                                  sizeof(crashpad::MinidumpCrashpadInfo),
                          '\0');
    MINIDUMP_HEADER ok_header{};
    ok_header.Signature = MINIDUMP_SIGNATURE;
    ok_header.Version = MINIDUMP_VERSION;
    ok_header.NumberOfStreams = 2U;
    ok_header.StreamDirectoryRva = sizeof(MINIDUMP_HEADER);
    std::memcpy(synthetic.data(), &ok_header, sizeof(ok_header));

    MINIDUMP_DIRECTORY trunc_dir{};
    trunc_dir.StreamType = crashpad::kMinidumpStreamTypeCrashpadInfo;
    trunc_dir.Location.Rva =
            static_cast<RVA>(sizeof(MINIDUMP_HEADER) + 2U * sizeof(MINIDUMP_DIRECTORY));
    trunc_dir.Location.DataSize = 4U;
    std::memcpy(synthetic.data() + sizeof(MINIDUMP_HEADER), &trunc_dir, sizeof(trunc_dir));

    crashpad::MinidumpCrashpadInfo oob_cp_info{};
    oob_cp_info.version = crashpad::MinidumpCrashpadInfo::kVersion;
    oob_cp_info.simple_annotations.Rva = 0xFFFFFF00U;
    oob_cp_info.simple_annotations.DataSize = 64U;
    MINIDUMP_DIRECTORY oob_dir{};
    oob_dir.StreamType = crashpad::kMinidumpStreamTypeCrashpadInfo;
    oob_dir.Location.Rva = trunc_dir.Location.Rva;
    oob_dir.Location.DataSize = sizeof(oob_cp_info);
    std::memcpy(synthetic.data() + sizeof(MINIDUMP_HEADER) + sizeof(MINIDUMP_DIRECTORY), &oob_dir,
                sizeof(oob_dir));
    std::memcpy(synthetic.data() + oob_dir.Location.Rva, &oob_cp_info, sizeof(oob_cp_info));

    crashpad::StringFile trunc_or_oob_file;
    trunc_or_oob_file.SetString(synthetic);
    EXPECT_TRUE(ScrubMinidumpPii(&trunc_or_oob_file, &scrubbed));
}

}  // namespace
}  // namespace android::crashreport
