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

#include "client/annotation.h"
#include "google_breakpad/processor/minidump.h"
#include "handler/minidump_to_upload_parameters.h"
#include "minidump/minidump_extensions.h"
#include "minidump/minidump_file_writer.h"
#include "snapshot/annotation_snapshot.h"
#include "snapshot/minidump/process_snapshot_minidump.h"
#include "snapshot/test/test_module_snapshot.h"
#include "snapshot/test/test_process_snapshot.h"
#include "snapshot/test/test_system_snapshot.h"
#include "snapshot/unloaded_module_snapshot.h"
#include "util/file/string_file.h"
#include "util/misc/uuid.h"

// Crashpad's mini_chromium/base/logging.h defines logging macros that collide
// with Abseil's absl/log/log.h under -Werror,-Wmacro-redefined on macOS.
#undef LOG
#undef LOG_IF
#undef VLOG
#undef PLOG
#undef PLOG_IF
#undef DLOG
#undef DLOG_IF
#undef DVLOG

#include <gtest/gtest.h>

#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/strings/match.h"

#include "android/base/testing/test_system.h"
#include "goldfish/parsing/utf16.h"

namespace android::crashreport {
namespace {

static_assert(std::endian::native == std::endian::little);

std::vector<uint8_t> Utf8ToUtf16LeBytes(std::string_view utf8) {
    const std::u16string utf16 = goldfish::parsing::Utf8ToUtf16(utf8);
    std::vector<uint8_t> out(utf16.size() * sizeof(char16_t));
    if (!out.empty()) {
        std::memcpy(out.data(), utf16.data(), out.size());
    }
    return out;
}

bool ContainsUtf16LeSubstring(std::string_view binary, std::string_view needle_utf8) {
    const std::vector<uint8_t> pat = Utf8ToUtf16LeBytes(needle_utf8);
    const std::string_view pat_view(reinterpret_cast<const char*>(pat.data()), pat.size());
    return absl::StrContains(binary, pat_view);
}

void InitProcessSnapshot(crashpad::test::TestProcessSnapshot* snapshot,
                         crashpad::CPUArchitecture arch,
                         crashpad::SystemSnapshot::OperatingSystem os) {
    auto sys = std::make_unique<crashpad::test::TestSystemSnapshot>();
    sys->SetCPUArchitecture(arch);
    sys->SetOperatingSystem(os);
    snapshot->SetSystem(std::move(sys));
    snapshot->SetAnnotationsSimpleMap({{"prod", "AndroidEmulator"}});
}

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

bool WriteRawMinidump(crashpad::ProcessSnapshot* snapshot, std::string* raw_out) {
    crashpad::MinidumpFileWriter writer;
    writer.InitializeFromSnapshot(snapshot);
    crashpad::StringFile raw_minidump;
    if (!writer.WriteEverything(&raw_minidump)) {
        return false;
    }
    *raw_out = raw_minidump.string();
    return true;
}

bool ScrubRawMinidumpString(std::string_view raw_bytes, crashpad::StringFile* scrubbed) {
    crashpad::StringFile input;
    input.SetString(std::string(raw_bytes));
    if (raw_bytes.size() > 16U && !input.SeekSet(16)) {
        return false;
    }
    return ScrubMinidumpPii(&input, scrubbed);
}

bool WriteAndScrubMinidump(crashpad::ProcessSnapshot* snapshot, crashpad::StringFile* scrubbed) {
    std::string raw;
    return WriteRawMinidump(snapshot, &raw) && ScrubRawMinidumpString(raw, scrubbed);
}

// Verifies that Breakpad's crash-server minidump parser accepts the scrubbed
// minidump, including MemoryListStream when expected_memory_regions >= 0.
void VerifyBreakpadAcceptsMinidump(const std::string& dmp_bytes, int expected_memory_regions) {
    std::istringstream stream(dmp_bytes, std::ios::in | std::ios::binary);
    google_breakpad::Minidump breakpad_dmp(stream);
    ASSERT_TRUE(breakpad_dmp.Read());
    if (expected_memory_regions >= 0) {
        google_breakpad::MinidumpMemoryList* mem_list = breakpad_dmp.GetMemoryList();
        ASSERT_NE(mem_list, nullptr);
        EXPECT_EQ(mem_list->region_count(), static_cast<unsigned int>(expected_memory_regions));
    }
}

std::optional<MINIDUMP_LOCATION_DESCRIPTOR> FindStreamLocation(const std::string& dmp,
                                                               uint32_t stream_type,
                                                               size_t* dir_entry_off_out) {
    MINIDUMP_HEADER hdr{};
    if (dmp.size() < sizeof(hdr)) {
        return std::nullopt;
    }
    std::memcpy(&hdr, dmp.data(), sizeof(hdr));
    for (uint32_t i = 0; i < hdr.NumberOfStreams; ++i) {
        const size_t off = hdr.StreamDirectoryRva + i * sizeof(MINIDUMP_DIRECTORY);
        if (off + sizeof(MINIDUMP_DIRECTORY) > dmp.size()) {
            return std::nullopt;
        }
        MINIDUMP_DIRECTORY dir{};
        std::memcpy(&dir, dmp.data() + off, sizeof(dir));
        if (dir.StreamType == stream_type) {
            if (dir_entry_off_out != nullptr) {
                *dir_entry_off_out = off;
            }
            return dir.Location;
        }
    }
    return std::nullopt;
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
    InitProcessSnapshot(&process_snapshot, crashpad::kCPUArchitectureX86_64,
                        crashpad::SystemSnapshot::kOperatingSystemMacOSX);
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
    main_module->SetName("qemu-system-aarch64");
    main_module->SetAddressAndSize(0x400000ULL, 0x10000ULL);
    main_module->SetAnnotationsSimpleMap({
        {"internal-msg", "-avd a"},
        {"kEvents", "Event from /Users/shrink_user/.android/avd/Shrink.avd"},
        {"kGrpc", "gRPC server listening on port 8554"},
        {"build_variant", "userdebug"},
    });
    main_module->SetAnnotationsVector({
        "dyld config: DYLD_LIBRARY_PATH=/Users/jpcottin/src/emu/out/lib64:/Volumes/work/lib",
        "Assertion failed: (ok), file /Users/jpcottin/src/qemu/vl.c, line 42",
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

    crashpad::StringFile scrubbed;
    ASSERT_TRUE(WriteAndScrubMinidump(&process_snapshot, &scrubbed));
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
    EXPECT_FALSE(absl::StrContains(params.at("list_annotations"), "jpcottin"));
    EXPECT_FALSE(absl::StrContains(params.at("list_annotations"), "/Volumes/work/lib"));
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

TEST(MinidumpScrubberTest, StripsModuleDebugAndUnloadedModulePathsIncludingUnicode) {
    crashpad::test::TestProcessSnapshot process_snapshot;
    InitProcessSnapshot(&process_snapshot, crashpad::kCPUArchitectureX86_64,
                        crashpad::SystemSnapshot::kOperatingSystemWindows);

    auto win_mod = std::make_unique<crashpad::test::TestModuleSnapshot>();
    win_mod->SetName(
            "C:\\Users\\测试_🚀_é\\AppData\\Local\\Android\\Sdk\\emulator\\qemu-system-x86_64.exe");
    win_mod->SetAddressAndSize(0x140000000ULL, 0x200000ULL);
    crashpad::UUID pdb_uuid;
    ASSERT_TRUE(pdb_uuid.InitializeFromString("00112233-4455-6677-8899-aabbccddeeff"));
    win_mod->SetUUIDAndAge(pdb_uuid, 1U);
    win_mod->SetDebugFileName("C:\\build\\Users\\builder_ldap\\out\\qemu-system-x86_64.pdb");
    process_snapshot.AddModule(std::move(win_mod));

    auto elf_mod = std::make_unique<crashpad::test::TestModuleSnapshot>();
    elf_mod->SetName("/home/secret_dev/Android/Sdk/emulator/lib64/libgfxstream_backend.so");
    elf_mod->SetAddressAndSize(0x7f0000000000ULL, 0x80000ULL);
    const std::vector<uint8_t> build_id = {0xdeU, 0xadU, 0xbeU, 0xefU, 0x42U};
    elf_mod->SetBuildID(build_id);
    process_snapshot.AddModule(std::move(elf_mod));

    // Trailing-separator and root-only unloaded module paths must not leak prefixes.
    process_snapshot.AddModule(crashpad::UnloadedModuleSnapshot(
            0x7ff000000000ULL, 0x10000ULL, 0U, 0U,
            "C:\\Users\\unloaded_user\\AppData\\Local\\Temp\\vulkan-1.dll"));
    process_snapshot.AddModule(crashpad::UnloadedModuleSnapshot(
            0x7ff000010000ULL, 0x8000ULL, 0U, 0U, "C:\\Users\\trailing_sep_user\\dir\\"));
    process_snapshot.AddModule(
            crashpad::UnloadedModuleSnapshot(0x7ff000020000ULL, 0x4000ULL, 0U, 0U, "C:\\"));

    std::string raw;
    ASSERT_TRUE(WriteRawMinidump(&process_snapshot, &raw));

    // Attach a non-NUL-terminated narrow IMAGE_DEBUG_MISC record to module 1.
    auto mod_list_loc = FindStreamLocation(raw, crashpad::kMinidumpStreamTypeModuleList, nullptr);
    ASSERT_TRUE(mod_list_loc.has_value());
    while ((raw.size() & 3U) != 0) {
        raw.push_back('\0');
    }
    constexpr std::string_view kNonNulMiscPath = "C:\\Users\\misc_non_nul\\bin\\helper.exe";
    constexpr size_t kMiscHeaderBytes = offsetof(IMAGE_DEBUG_MISC, Data);
    const auto misc_rva = static_cast<RVA>(raw.size());
    const auto misc_total_size = static_cast<uint32_t>(kMiscHeaderBytes + kNonNulMiscPath.size());
    IMAGE_DEBUG_MISC misc_hdr{};
    misc_hdr.DataType = IMAGE_DEBUG_MISC_EXENAME;
    misc_hdr.Length = misc_total_size;
    misc_hdr.Unicode = 0U;
    raw.append(reinterpret_cast<const char*>(&misc_hdr), kMiscHeaderBytes);
    raw.append(kNonNulMiscPath);

    const size_t mod1_off = mod_list_loc->Rva + sizeof(uint32_t) + sizeof(MINIDUMP_MODULE);
    MINIDUMP_MODULE mod1{};
    std::memcpy(&mod1, raw.data() + mod1_off, sizeof(mod1));
    mod1.MiscRecord.Rva = misc_rva;
    mod1.MiscRecord.DataSize = misc_total_size;
    std::memcpy(raw.data() + mod1_off, &mod1, sizeof(mod1));

    crashpad::StringFile scrubbed;
    ASSERT_TRUE(ScrubRawMinidumpString(raw, &scrubbed));

    EXPECT_FALSE(ContainsUtf16LeSubstring(scrubbed.string(), "测试_🚀_é"));
    EXPECT_FALSE(ContainsUtf16LeSubstring(scrubbed.string(), "secret_dev"));
    EXPECT_FALSE(ContainsUtf16LeSubstring(scrubbed.string(), "unloaded_user"));
    EXPECT_FALSE(ContainsUtf16LeSubstring(scrubbed.string(), "trailing_sep_user"));
    EXPECT_FALSE(absl::StrContains(scrubbed.string(), "builder_ldap"));
    EXPECT_FALSE(absl::StrContains(scrubbed.string(), "misc_non_nul"));
    EXPECT_STREQ(scrubbed.string().data() + misc_rva + kMiscHeaderBytes, "helper.exe");

    VerifyBreakpadAcceptsMinidump(scrubbed.string(), /*expected_memory_regions=*/-1);

    crashpad::ProcessSnapshotMinidump parsed;
    ASSERT_TRUE(parsed.Initialize(&scrubbed));
    ASSERT_EQ(parsed.Modules().size(), 2U);
    EXPECT_EQ(parsed.Modules()[0]->Name(), "qemu-system-x86_64.exe");
    EXPECT_EQ(parsed.Modules()[0]->DebugFileName(), "qemu-system-x86_64.pdb");
    EXPECT_EQ(parsed.Modules()[1]->Name(), "libgfxstream_backend.so");
    EXPECT_EQ(parsed.Modules()[1]->BuildID(), build_id);
    auto unloaded_loc = FindStreamLocation(
            scrubbed.string(), crashpad::kMinidumpStreamTypeUnloadedModuleList, nullptr);
    ASSERT_TRUE(unloaded_loc.has_value());
    MINIDUMP_UNLOADED_MODULE_LIST ulist{};
    std::memcpy(&ulist, scrubbed.string().data() + unloaded_loc->Rva, sizeof(ulist));
    ASSERT_EQ(ulist.NumberOfEntries, 3U);
    auto read_unloaded_name = [&](uint32_t idx) {
        MINIDUMP_UNLOADED_MODULE umod{};
        const size_t off = unloaded_loc->Rva + ulist.SizeOfHeader +
                           static_cast<size_t>(idx) * ulist.SizeOfEntry;
        std::memcpy(&umod, scrubbed.string().data() + off, sizeof(umod));
        uint32_t byte_len = 0;
        std::memcpy(&byte_len, scrubbed.string().data() + umod.ModuleNameRva, sizeof(byte_len));
        std::u16string u16(byte_len / sizeof(char16_t), u'\0');
        if (byte_len > 0) {
            std::memcpy(u16.data(),
                        scrubbed.string().data() + umod.ModuleNameRva + sizeof(uint32_t), byte_len);
        }
        return goldfish::parsing::Utf16ToUtf8(u16);
    };
    EXPECT_EQ(read_unloaded_name(0), "vulkan-1.dll");
    EXPECT_EQ(read_unloaded_name(1), "dir");
    EXPECT_EQ(read_unloaded_name(2), "");
}

enum class DebugRecordKind {
    kModuleName,
    kUnloadedModuleName,
    kCodeViewPdb70,
    kCodeViewPdb20,
    kMiscNarrow,
    kMiscUnicode,
    kMiscUnicodeOddExtraByte,
};

struct DebugPathBasenameCase {
    const char* name;
    DebugRecordKind kind;
    const char* input_path;
    const char* forbidden_substring;
    const char* expected_basename;
};

class MinidumpDebugPathBasenameParamTest : public ::testing::TestWithParam<DebugPathBasenameCase> {
};

TEST_P(MinidumpDebugPathBasenameParamTest, StripsDirectoryPrefixAndPreservesBasename) {
    const DebugPathBasenameCase& tc = GetParam();
    crashpad::test::TestProcessSnapshot snapshot;
    InitProcessSnapshot(&snapshot, crashpad::kCPUArchitectureX86_64,
                        crashpad::SystemSnapshot::kOperatingSystemWindows);

    auto mod = std::make_unique<crashpad::test::TestModuleSnapshot>();
    mod->SetName(tc.kind == DebugRecordKind::kModuleName ? tc.input_path : "host.exe");
    mod->SetAddressAndSize(0x140000000ULL, 0x20000ULL);
    if (tc.kind == DebugRecordKind::kCodeViewPdb70) {
        crashpad::UUID uuid;
        ASSERT_TRUE(uuid.InitializeFromString("00112233-4455-6677-8899-aabbccddeeff"));
        mod->SetUUIDAndAge(uuid, 1U);
        mod->SetDebugFileName(tc.input_path);
    }
    snapshot.AddModule(std::move(mod));

    if (tc.kind == DebugRecordKind::kUnloadedModuleName) {
        snapshot.AddModule(crashpad::UnloadedModuleSnapshot(0x7ff000000000ULL, 0x4000ULL, 0U, 0U,
                                                            tc.input_path));
    }

    std::string raw;
    ASSERT_TRUE(WriteRawMinidump(&snapshot, &raw));

    auto mod_loc = FindStreamLocation(raw, crashpad::kMinidumpStreamTypeModuleList, nullptr);
    ASSERT_TRUE(mod_loc.has_value());
    const size_t mod0_off = mod_loc->Rva + sizeof(uint32_t);
    MINIDUMP_MODULE mod0{};
    std::memcpy(&mod0, raw.data() + mod0_off, sizeof(mod0));

    while ((raw.size() & 3U) != 0) {
        raw.push_back('\0');
    }

    RVA custom_rva = static_cast<RVA>(raw.size());
    constexpr size_t kMiscHdrBytes = offsetof(IMAGE_DEBUG_MISC, Data);
    if (tc.kind == DebugRecordKind::kCodeViewPdb20) {
        constexpr size_t kPdb20HdrBytes = offsetof(crashpad::CodeViewRecordPDB20, pdb_name);
        crashpad::CodeViewRecordPDB20 pdb20{};
        pdb20.signature = crashpad::CodeViewRecordPDB20::kSignature;
        pdb20.timestamp = 0x12345678U;
        pdb20.age = 2U;
        const std::string_view p(tc.input_path);
        const auto total = static_cast<uint32_t>(kPdb20HdrBytes + p.size() + 1U);
        raw.append(reinterpret_cast<const char*>(&pdb20), kPdb20HdrBytes);
        raw.append(p);
        raw.push_back('\0');
        mod0.CvRecord = {.DataSize = total, .Rva = custom_rva};
        std::memcpy(raw.data() + mod0_off, &mod0, sizeof(mod0));
    } else if (tc.kind == DebugRecordKind::kMiscNarrow) {
        const std::string_view p(tc.input_path);
        IMAGE_DEBUG_MISC misc{};
        misc.DataType = IMAGE_DEBUG_MISC_EXENAME;
        misc.Length = static_cast<uint32_t>(kMiscHdrBytes + p.size() + 1U);
        misc.Unicode = 0U;
        raw.append(reinterpret_cast<const char*>(&misc), kMiscHdrBytes);
        raw.append(p);
        raw.push_back('\0');
        mod0.MiscRecord = {.DataSize = misc.Length, .Rva = custom_rva};
        std::memcpy(raw.data() + mod0_off, &mod0, sizeof(mod0));
    } else if (tc.kind == DebugRecordKind::kMiscUnicode ||
               tc.kind == DebugRecordKind::kMiscUnicodeOddExtraByte) {
        auto u16_bytes = Utf8ToUtf16LeBytes(tc.input_path);
        u16_bytes.push_back(0U);
        u16_bytes.push_back(0U);
        if (tc.kind == DebugRecordKind::kMiscUnicodeOddExtraByte) {
            u16_bytes.push_back(0x7FU);  // Non-zero odd trailing slack byte.
        }
        IMAGE_DEBUG_MISC misc{};
        misc.DataType = IMAGE_DEBUG_MISC_EXENAME;
        misc.Length = static_cast<uint32_t>(kMiscHdrBytes + u16_bytes.size());
        misc.Unicode = 1U;
        raw.append(reinterpret_cast<const char*>(&misc), kMiscHdrBytes);
        raw.append(reinterpret_cast<const char*>(u16_bytes.data()), u16_bytes.size());
        mod0.MiscRecord = {.DataSize = misc.Length, .Rva = custom_rva};
        std::memcpy(raw.data() + mod0_off, &mod0, sizeof(mod0));
    }

    crashpad::StringFile scrubbed;
    ASSERT_TRUE(ScrubRawMinidumpString(raw, &scrubbed));

    if (std::strlen(tc.forbidden_substring) > 0) {
        EXPECT_FALSE(absl::StrContains(scrubbed.string(), tc.forbidden_substring));
        EXPECT_FALSE(ContainsUtf16LeSubstring(scrubbed.string(), tc.forbidden_substring));
    }
    VerifyBreakpadAcceptsMinidump(scrubbed.string(), /*expected_memory_regions=*/-1);

    if (tc.kind == DebugRecordKind::kModuleName) {
        crashpad::ProcessSnapshotMinidump parsed;
        ASSERT_TRUE(parsed.Initialize(&scrubbed));
        ASSERT_EQ(parsed.Modules().size(), 1U);
        EXPECT_EQ(parsed.Modules()[0]->Name(), tc.expected_basename);
    } else if (tc.kind == DebugRecordKind::kCodeViewPdb70 ||
               tc.kind == DebugRecordKind::kCodeViewPdb20) {
        std::istringstream stream(scrubbed.string(), std::ios::in | std::ios::binary);
        google_breakpad::Minidump bp(stream);
        ASSERT_TRUE(bp.Read());
        google_breakpad::MinidumpModuleList* ml = bp.GetModuleList();
        ASSERT_NE(ml, nullptr);
        ASSERT_EQ(ml->module_count(), 1U);
        EXPECT_EQ(ml->GetModuleAtIndex(0)->debug_file(), tc.expected_basename);
    } else if (tc.kind == DebugRecordKind::kMiscNarrow) {
        EXPECT_STREQ(scrubbed.string().data() + custom_rva + kMiscHdrBytes, tc.expected_basename);
    } else if (tc.kind == DebugRecordKind::kMiscUnicode ||
               tc.kind == DebugRecordKind::kMiscUnicodeOddExtraByte) {
        const auto expected_u16 = Utf8ToUtf16LeBytes(tc.expected_basename);
        const char* p = scrubbed.string().data() + custom_rva + kMiscHdrBytes;
        EXPECT_EQ(std::memcmp(p, expected_u16.data(), expected_u16.size()), 0);
        // Trailing bytes after basename (including any odd trailing byte) must be zeroed.
        const size_t total_payload = mod0.MiscRecord.DataSize - kMiscHdrBytes;
        for (size_t i = expected_u16.size(); i < total_payload; ++i) {
            EXPECT_EQ(static_cast<uint8_t>(p[i]), 0U) << "offset=" << i;
        }
    }
}

INSTANTIATE_TEST_SUITE_P(
        DebugPathCases, MinidumpDebugPathBasenameParamTest,
        ::testing::Values(
                DebugPathBasenameCase{"ModuleUncPath", DebugRecordKind::kModuleName,
                                      "\\\\corp_server\\sdk_share\\x.dll", "corp_server", "x.dll"},
                DebugPathBasenameCase{
                    "UnloadedModuleUncUnicode", DebugRecordKind::kUnloadedModuleName,
                    "\\\\corp_server\\测试_🚀_é\\unloaded_x.dll", "测试_🚀_é", "unloaded_x.dll"},
                DebugPathBasenameCase{"CodeViewPdb70Unc", DebugRecordKind::kCodeViewPdb70,
                                      "\\\\sym_srv\\share_secret\\qemu.pdb", "sym_srv", "qemu.pdb"},
                DebugPathBasenameCase{"CodeViewPdb70Unicode", DebugRecordKind::kCodeViewPdb70,
                                      "C:\\Users\\测试_🚀_é\\out\\测试_emu.pdb", "Users",
                                      "测试_emu.pdb"},
                DebugPathBasenameCase{"CodeViewPdb20Unc", DebugRecordKind::kCodeViewPdb20,
                                      "\\\\pdb20_srv\\share_secret\\legacy.pdb", "pdb20_srv",
                                      "legacy.pdb"},
                DebugPathBasenameCase{"CodeViewPdb20Unicode", DebugRecordKind::kCodeViewPdb20,
                                      "D:\\build\\测试_🚀_é\\pdb20_测试.pdb", "build",
                                      "pdb20_测试.pdb"},
                DebugPathBasenameCase{"MiscNarrowUnc", DebugRecordKind::kMiscNarrow,
                                      "\\\\misc_srv\\share\\helper.dll", "misc_srv", "helper.dll"},
                DebugPathBasenameCase{"MiscNarrowUnicode", DebugRecordKind::kMiscNarrow,
                                      "/home/测试_🚀_é/bin/misc_测试.exe", "home", "misc_测试.exe"},
                DebugPathBasenameCase{"MiscUnicodeUnc", DebugRecordKind::kMiscUnicode,
                                      "\\\\uni_srv\\share\\uni_helper.dll", "uni_srv",
                                      "uni_helper.dll"},
                DebugPathBasenameCase{"MiscUnicodeNonAscii", DebugRecordKind::kMiscUnicode,
                                      "C:\\Users\\测试_🚀_é\\bin\\uni_测试.exe", "Users",
                                      "uni_测试.exe"},
                DebugPathBasenameCase{
                    "MiscUnicodeOddPathLength", DebugRecordKind::kMiscUnicodeOddExtraByte,
                    "C:\\Users\\odd_misc_user\\bin\\odd.exe", "odd_misc_user", "odd.exe"},
                DebugPathBasenameCase{"MiscUnicodeOddAlreadyBare",
                                      DebugRecordKind::kMiscUnicodeOddExtraByte, "bare_odd.exe", "",
                                      "bare_odd.exe"}),
        [](const ::testing::TestParamInfo<DebugPathBasenameCase>& info) {
            return info.param.name;
        });

TEST(MinidumpScrubberTest, HandlesNullAndMalformedMinidumpBoundariesSafely) {
    crashpad::StringFile scrubbed;
    EXPECT_FALSE(ScrubMinidumpPii(nullptr, &scrubbed));

    crashpad::StringFile invalid;
    invalid.SetString("not a valid minidump");
    EXPECT_FALSE(ScrubMinidumpPii(&invalid, nullptr));
    EXPECT_FALSE(ScrubMinidumpPii(&invalid, &scrubbed));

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

    struct RawStreamSpec {
        uint32_t stream_type = 0;
        std::string payload;
        std::optional<RVA> rva_override;
        std::optional<uint32_t> size_override;
    };
    auto make_minidump_from_specs = [](const std::vector<RawStreamSpec>& specs) {
        const size_t dir_off = sizeof(MINIDUMP_HEADER);
        size_t payload_off = dir_off + specs.size() * sizeof(MINIDUMP_DIRECTORY);
        std::string buf(payload_off, '\0');
        MINIDUMP_HEADER hdr{};
        hdr.Signature = MINIDUMP_SIGNATURE;
        hdr.Version = MINIDUMP_VERSION;
        hdr.NumberOfStreams = static_cast<uint32_t>(specs.size());
        hdr.StreamDirectoryRva = static_cast<RVA>(dir_off);
        std::memcpy(buf.data(), &hdr, sizeof(hdr));

        for (size_t i = 0; i < specs.size(); ++i) {
            while ((buf.size() & 3U) != 0) {
                buf.push_back('\0');
            }
            const auto actual_rva = static_cast<RVA>(buf.size());
            buf.append(specs[i].payload);
            MINIDUMP_DIRECTORY dir{};
            dir.StreamType = specs[i].stream_type;
            dir.Location.Rva = specs[i].rva_override.value_or(actual_rva);
            dir.Location.DataSize =
                    specs[i].size_override.value_or(static_cast<uint32_t>(specs[i].payload.size()));
            std::memcpy(buf.data() + dir_off + i * sizeof(MINIDUMP_DIRECTORY), &dir, sizeof(dir));
        }
        return buf;
    };

    // Truncated streams must fail closed inside each stream's own parser.
    for (const uint32_t truncated_stream : {
             static_cast<uint32_t>(crashpad::kMinidumpStreamTypeCrashpadInfo),
             static_cast<uint32_t>(crashpad::kMinidumpStreamTypeModuleList),
             static_cast<uint32_t>(crashpad::kMinidumpStreamTypeUnloadedModuleList),
         }) {
        std::vector<RawStreamSpec> specs;
        specs.push_back({truncated_stream, "xx", std::nullopt, 2U});
        crashpad::StringFile f;
        f.SetString(make_minidump_from_specs(specs));
        EXPECT_FALSE(ScrubMinidumpPii(&f, &scrubbed)) << "stream_type=" << truncated_stream;
    }

    // Out-of-bounds simple_annotations RVA inside CrashpadInfoStream must also fail closed.
    crashpad::MinidumpCrashpadInfo oob_cp_info{};
    oob_cp_info.version = crashpad::MinidumpCrashpadInfo::kVersion;
    oob_cp_info.simple_annotations.Rva = 0xFFFFFF00U;
    oob_cp_info.simple_annotations.DataSize = 64U;
    crashpad::StringFile oob_cp_file;
    oob_cp_file.SetString(make_minidump_from_specs(
            {{crashpad::kMinidumpStreamTypeCrashpadInfo,
              std::string(reinterpret_cast<const char*>(&oob_cp_info), sizeof(oob_cp_info)),
              std::nullopt, std::nullopt}}));
    EXPECT_FALSE(ScrubMinidumpPii(&oob_cp_file, &scrubbed));
}

TEST(MinidumpScrubberTest, RejectsNestedMalformedRecordsAndHandlesExpandedSanitizedAnnotations) {
    // Build a valid baseline minidump containing CrashpadInfo, ModuleCrashpadInfo, ModuleList
    // (with CodeView), and UnloadedModuleList, plus short PII annotations that expand when
    // sanitized ("<redacted>" > "/a/b").
    crashpad::test::TestProcessSnapshot snapshot;
    InitProcessSnapshot(&snapshot, crashpad::kCPUArchitectureX86_64,
                        crashpad::SystemSnapshot::kOperatingSystemWindows);
    snapshot.SetAnnotationsSimpleMap({
        {"prod", "AndroidEmulator"},
        {"short_proc", "/a/b"},  // 4 bytes -> "<redacted>" (10 bytes): exercises append path
    });

    auto mod = std::make_unique<crashpad::test::TestModuleSnapshot>();
    mod->SetName("C:\\Users\\alice\\emu.exe");
    mod->SetAddressAndSize(0x140000000ULL, 0x10000ULL);
    crashpad::UUID uuid;
    ASSERT_TRUE(uuid.InitializeFromString("00112233-4455-6677-8899-aabbccddeeff"));
    mod->SetUUIDAndAge(uuid, 1U);
    mod->SetDebugFileName("C:\\Users\\alice\\emu.pdb");
    mod->SetAnnotationsVector({"/c/d"});  // 4 B -> 10 B (list_annotations append)
    mod->SetAnnotationObjects({MakeStringAnnotation("kShort", "/e/f")});  // 4 B -> 10 B (no NUL)
    snapshot.AddModule(std::move(mod));

    snapshot.AddModule(
            crashpad::UnloadedModuleSnapshot(0x7ff000000000ULL, 0x4000ULL, 0U, 0U, "C:\\x.dll"));

    std::string valid_base;
    ASSERT_TRUE(WriteRawMinidump(&snapshot, &valid_base));
    // Pad by 1 byte so valid_base.size() % 4 != 0, exercising AlignBufferTo4 non-zero padding too.
    valid_base.push_back('\0');

    // Verify the baseline passes and exercises the append path for expanded sanitized strings.
    {
        crashpad::StringFile scrubbed;
        ASSERT_TRUE(ScrubRawMinidumpString(valid_base, &scrubbed));
        EXPECT_GT(scrubbed.string().size(), valid_base.size());
        EXPECT_FALSE(absl::StrContains(scrubbed.string(), "/a/b"));
        EXPECT_FALSE(absl::StrContains(scrubbed.string(), "/c/d"));
        EXPECT_FALSE(absl::StrContains(scrubbed.string(), "/e/f"));

        crashpad::ProcessSnapshotMinidump parsed;
        ASSERT_TRUE(parsed.Initialize(&scrubbed));
        const auto params = crashpad::BreakpadHTTPFormParametersFromMinidump(&parsed);
        EXPECT_EQ(params.at("short_proc"), "<redacted>");
        EXPECT_EQ(params.at("kShort"), "<redacted>");
        EXPECT_TRUE(absl::StrContains(params.at("list_annotations"), "<redacted>"));
    }

    auto expect_mutation_rejected = [&](auto mutate_fn) {
        std::string mutated = valid_base;
        mutate_fn(&mutated);
        crashpad::StringFile out;
        EXPECT_FALSE(ScrubRawMinidumpString(mutated, &out));
    };

    const auto cp_loc =
            FindStreamLocation(valid_base, crashpad::kMinidumpStreamTypeCrashpadInfo, nullptr);
    const auto mod_loc =
            FindStreamLocation(valid_base, crashpad::kMinidumpStreamTypeModuleList, nullptr);
    const auto umod_loc = FindStreamLocation(
            valid_base, crashpad::kMinidumpStreamTypeUnloadedModuleList, nullptr);
    ASSERT_TRUE(cp_loc && mod_loc && umod_loc);

    // 1. CrashpadInfo version mismatch & ModuleCrashpadInfo version mismatch.
    expect_mutation_rejected([&](std::string* d) {
        const uint32_t bad_ver = 99U;
        std::memcpy(d->data() + cp_loc->Rva, &bad_ver, sizeof(bad_ver));
    });
    expect_mutation_rejected([&](std::string* d) {
        MINIDUMP_LOCATION_DESCRIPTOR mlist{};
        std::memcpy(&mlist,
                    d->data() + cp_loc->Rva + offsetof(crashpad::MinidumpCrashpadInfo, module_list),
                    sizeof(mlist));
        crashpad::MinidumpModuleCrashpadInfoLink link{};
        std::memcpy(&link, d->data() + mlist.Rva + sizeof(uint32_t), sizeof(link));
        const uint32_t bad_ver = 99U;
        std::memcpy(d->data() + link.location.Rva, &bad_ver, sizeof(bad_ver));
    });

    // 2. Bad SizeOfHeader / SizeOfEntry in UnloadedModuleList.
    expect_mutation_rejected([&](std::string* d) {
        MINIDUMP_UNLOADED_MODULE_LIST hdr{};
        std::memcpy(&hdr, d->data() + umod_loc->Rva, sizeof(hdr));
        hdr.SizeOfHeader = 4U;
        std::memcpy(d->data() + umod_loc->Rva, &hdr, sizeof(hdr));
    });
    expect_mutation_rejected([&](std::string* d) {
        MINIDUMP_UNLOADED_MODULE_LIST hdr{};
        std::memcpy(&hdr, d->data() + umod_loc->Rva, sizeof(hdr));
        hdr.SizeOfEntry = 4U;
        std::memcpy(d->data() + umod_loc->Rva, &hdr, sizeof(hdr));
    });

    // 3. CodeView PDB70/PDB20 record no bigger than header, and Misc record no bigger than header.
    const size_t mod0_off = mod_loc->Rva + sizeof(uint32_t);
    expect_mutation_rejected([&](std::string* d) {
        MINIDUMP_MODULE m{};
        std::memcpy(&m, d->data() + mod0_off, sizeof(m));
        m.CvRecord.DataSize = offsetof(crashpad::CodeViewRecordPDB70, pdb_name);
        std::memcpy(d->data() + mod0_off, &m, sizeof(m));
    });
    expect_mutation_rejected([&](std::string* d) {
        MINIDUMP_MODULE m{};
        std::memcpy(&m, d->data() + mod0_off, sizeof(m));
        const uint32_t pdb20_sig = crashpad::CodeViewRecordPDB20::kSignature;
        std::memcpy(d->data() + m.CvRecord.Rva, &pdb20_sig, sizeof(pdb20_sig));
        m.CvRecord.DataSize = offsetof(crashpad::CodeViewRecordPDB20, pdb_name);
        std::memcpy(d->data() + mod0_off, &m, sizeof(m));
    });
    expect_mutation_rejected([&](std::string* d) {
        while ((d->size() & 3U) != 0) {
            d->push_back('\0');
        }
        const auto rva = static_cast<RVA>(d->size());
        IMAGE_DEBUG_MISC misc{};
        d->append(reinterpret_cast<const char*>(&misc), offsetof(IMAGE_DEBUG_MISC, Data));
        MINIDUMP_MODULE m{};
        std::memcpy(&m, d->data() + mod0_off, sizeof(m));
        m.MiscRecord = {.DataSize = static_cast<uint32_t>(offsetof(IMAGE_DEBUG_MISC, Data)),
                        .Rva = rva};
        std::memcpy(d->data() + mod0_off, &m, sizeof(m));
    });
    // A 1-byte odd Unicode IMAGE_DEBUG_MISC payload (`data_max == 1`) is valid and zeroed cleanly.
    {
        std::string one_byte_misc = valid_base;
        while ((one_byte_misc.size() & 3U) != 0) {
            one_byte_misc.push_back('\0');
        }
        const auto rva = static_cast<RVA>(one_byte_misc.size());
        constexpr size_t kMiscHdr = offsetof(IMAGE_DEBUG_MISC, Data);
        IMAGE_DEBUG_MISC misc{};
        misc.DataType = IMAGE_DEBUG_MISC_EXENAME;
        misc.Length = static_cast<uint32_t>(kMiscHdr + 1U);
        misc.Unicode = 1U;
        one_byte_misc.append(reinterpret_cast<const char*>(&misc), kMiscHdr);
        one_byte_misc.push_back('\x7f');
        MINIDUMP_MODULE m{};
        std::memcpy(&m, one_byte_misc.data() + mod0_off, sizeof(m));
        m.MiscRecord = {.DataSize = misc.Length, .Rva = rva};
        std::memcpy(one_byte_misc.data() + mod0_off, &m, sizeof(m));

        crashpad::StringFile out;
        ASSERT_TRUE(ScrubRawMinidumpString(one_byte_misc, &out));
        EXPECT_EQ(out.string()[rva + kMiscHdr], '\0');
    }

    // 4. ModuleName UTF-16 byte length that is odd or runs past EOF.
    expect_mutation_rejected([&](std::string* d) {
        MINIDUMP_MODULE m{};
        std::memcpy(&m, d->data() + mod0_off, sizeof(m));
        const uint32_t odd_len = 5U;
        std::memcpy(d->data() + m.ModuleNameRva, &odd_len, sizeof(odd_len));
    });
    expect_mutation_rejected([&](std::string* d) {
        MINIDUMP_MODULE m{};
        std::memcpy(&m, d->data() + mod0_off, sizeof(m));
        const auto past_eof_len = static_cast<uint32_t>(d->size() + 64U);
        std::memcpy(d->data() + m.ModuleNameRva, &past_eof_len, sizeof(past_eof_len));
    });
}

}  // namespace
}  // namespace android::crashreport
