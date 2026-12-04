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
#include "client/crash_report_database.h"
#include "client/settings.h"
#include "google_breakpad/processor/minidump.h"
#include "handler/minidump_to_upload_parameters.h"
#include "minidump/minidump_extensions.h"
#include "minidump/minidump_file_writer.h"
#include "snapshot/annotation_snapshot.h"
#include "snapshot/cpu_context.h"
#include "snapshot/memory_snapshot.h"
#include "snapshot/minidump/process_snapshot_minidump.h"
#include "snapshot/test/test_module_snapshot.h"
#include "snapshot/test/test_process_snapshot.h"
#include "snapshot/test/test_system_snapshot.h"
#include "snapshot/test/test_thread_snapshot.h"
#include "snapshot/unloaded_module_snapshot.h"
#include "util/file/file_reader.h"
#include "util/file/string_file.h"
#include "util/misc/uuid.h"
#include "util/numeric/checked_range.h"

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

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <limits>
#include <memory>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/strings/match.h"
#include "absl/time/clock.h"
#include "absl/time/time.h"

#include "android/base/bazel_info.h"
#include "android/base/system.h"
#include "android/base/testing/test_system.h"
#include "android/base/testing/test_temp_dir.h"
#include "android/crashreport/crash_system.h"
#include "android/process/command.h"
#include "goldfish/parsing/utf16.h"
#include "goldfish/storage/storage_capacity.h"

namespace android::crashreport {
namespace {

using ::android::base::operator""_KiB;

static_assert(std::endian::native == std::endian::little);

class BufferMemorySnapshot final : public crashpad::MemorySnapshot {
  public:
    BufferMemorySnapshot(uint64_t address, std::vector<uint8_t> bytes)
            : address_(address), bytes_(std::move(bytes)) {}

    uint64_t Address() const override { return address_; }
    size_t Size() const override { return bytes_.size(); }
    bool Read(Delegate* delegate) const override {
        return delegate->MemorySnapshotDelegateRead(
                bytes_.empty() ? nullptr : const_cast<uint8_t*>(bytes_.data()), bytes_.size());
    }
    const crashpad::MemorySnapshot* MergeWithOtherSnapshot(
            const crashpad::MemorySnapshot* other) const override {
        const auto* other_buf = dynamic_cast<const BufferMemorySnapshot*>(other);
        if (other_buf == nullptr) {
            return nullptr;
        }
        crashpad::CheckedRange<uint64_t, size_t> merged(0, 0);
        if (!DetermineMergedRange(this, other_buf, &merged)) {
            return nullptr;
        }
        std::vector<uint8_t> combined(merged.size(), 0U);
        std::memcpy(combined.data() + (address_ - merged.base()), bytes_.data(), bytes_.size());
        std::memcpy(combined.data() + (other_buf->address_ - merged.base()),
                    other_buf->bytes_.data(), other_buf->bytes_.size());
        return new BufferMemorySnapshot(merged.base(), std::move(combined));
    }

  private:
    uint64_t address_;
    std::vector<uint8_t> bytes_;
};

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

void WriteU64Le(std::vector<uint8_t>* buf, size_t offset, uint64_t val) {
    std::memcpy(buf->data() + offset, &val, sizeof(val));
}

void WriteU32Le(std::vector<uint8_t>* buf, size_t offset, uint32_t val) {
    std::memcpy(buf->data() + offset, &val, sizeof(val));
}

void InitProcessSnapshot(crashpad::test::TestProcessSnapshot* snapshot,
                         crashpad::CPUArchitecture arch,
                         crashpad::SystemSnapshot::OperatingSystem os) {
    auto sys = std::make_unique<crashpad::test::TestSystemSnapshot>();
    sys->SetCPUArchitecture(arch);
    if (arch == crashpad::kCPUArchitectureX86) {
        sys->SetCPUVendor("GenuineIntel");
    }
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

// Builds the top of a POSIX main-thread stack: argc, argv, envp (including ANSI
// terminal control bytes and on macOS the apple[] strings) followed by the
// NUL-terminated string block right below stack top.
std::vector<uint8_t> BuildSyntheticPosixMainStack(uint64_t stack_base,
                                                  crashpad::SystemSnapshot::OperatingSystem os,
                                                  bool valid_frame_pointers, uint64_t* out_rsp,
                                                  uint64_t* out_rbp) {
    std::vector<uint8_t> stack(0x500U, 0U);
    *out_rsp = stack_base + 0x040ULL;

    constexpr std::string_view kFrameMarker = "ACTIVE_STACK_FRAME_LOCAL_DATA";
    std::memcpy(stack.data() + 0x060U, kFrameMarker.data(), kFrameMarker.size());

    if (valid_frame_pointers) {
        *out_rbp = stack_base + 0x090ULL;
        WriteU64Le(&stack, 0x090U, stack_base + 0x160ULL);
        WriteU64Le(&stack, 0x098U, 0x401234ULL);
        WriteU64Le(&stack, 0x160U, 0ULL);
        WriteU64Le(&stack, 0x168U, 0x401000ULL);
    } else {
        // Under -fomit-frame-pointer, rbp can point at an aligned stack local
        // starting with 0 below live caller frames; caller data at +0x120 must survive.
        *out_rbp = stack_base + 0x080ULL;
        WriteU64Le(&stack, 0x080U, 0ULL);
        WriteU64Le(&stack, 0x088U, 0x12345678ULL);
        constexpr std::string_view kCallerFrame = "CALLER_FRAME_ABOVE_RBP_LOCAL";
        std::memcpy(stack.data() + 0x120U, kCallerFrame.data(), kCallerFrame.size());
    }

    // Linux create_elf_tables places AT_RANDOM below the NUL-terminated platform
    // string ("x86_64\0") and alignment NULs below argv[0].
    const uint8_t at_random[16] = {0x03U, 0x9fU, 0x11U, 0x8aU, 0x07U, 0xfeU, 0x19U, 0x01U,
                                   0x55U, 0x02U, 0x14U, 0xc3U, 0x08U, 0x7bU, 0x1dU, 0x05U};
    std::memcpy(stack.data() + 0x220U, at_random, sizeof(at_random));
    constexpr std::string_view kPlatform = "x86_64";
    std::memcpy(stack.data() + 0x230U, kPlatform.data(), kPlatform.size());

    std::vector<std::string_view> strings = {
        "/Users/jane_doe/Android/Sdk/emulator/qemu-system-x86_64",
        "-device",
        "avdstart,metrics_user_id=99887766-secret-uid,avd_dir=/Users/jane_doe/.android/avd/"
        "Pixel.avd",
        "HOME=/Users/jane_doe",
        "AWS_SECRET_ACCESS_KEY=top_secret_env_token_123",
        "LESS_TERMCAP_mb=\x1b[01;31m",
        "PS1=\x01\x1b[01;32m\x02user\x07\x01\x1b[00m\x02$ ",
    };
    const bool is_mac = os == crashpad::SystemSnapshot::kOperatingSystemMacOSX;
    if (is_mac) {
        strings.push_back(
                "executable_path=/Users/jane_doe/Android/Sdk/emulator/qemu-system-aarch64");
    }
    std::vector<uint64_t> str_addrs;
    size_t cursor = 0x240U;
    for (std::string_view s : strings) {
        str_addrs.push_back(stack_base + cursor);
        std::memcpy(stack.data() + cursor, s.data(), s.size());
        stack[cursor + s.size()] = 0U;
        cursor += s.size() + 1U;
    }
    // Real Linux/macOS stacks have <= 16 alignment NULs above the top string.
    stack.resize((cursor + 8U) & ~size_t{7}, 0U);

    // Spilled {1, getenv("HOME"), 0, 0} inside an active frame below caller data
    // (+0x120) must never match ahead of or in place of the real argc/argv/envp table.
    WriteU64Le(&stack, 0x0c0U, 1ULL);
    WriteU64Le(&stack, 0x0c8U, str_addrs[3]);
    WriteU64Le(&stack, 0x0d0U, 0ULL);
    WriteU64Le(&stack, 0x0d8U, 0ULL);

    WriteU64Le(&stack, 0x180U, 3ULL);
    WriteU64Le(&stack, 0x188U, str_addrs[0]);
    WriteU64Le(&stack, 0x190U, str_addrs[1]);
    WriteU64Le(&stack, 0x198U, str_addrs[2]);
    WriteU64Le(&stack, 0x1a0U, 0ULL);
    WriteU64Le(&stack, 0x1a8U, str_addrs[3]);
    WriteU64Le(&stack, 0x1b0U, str_addrs[4]);
    WriteU64Le(&stack, 0x1b8U, str_addrs[5]);
    WriteU64Le(&stack, 0x1c0U, str_addrs[6]);
    WriteU64Le(&stack, 0x1c8U, 0ULL);
    if (is_mac) {
        WriteU64Le(&stack, 0x1d0U, str_addrs[7]);
        WriteU64Le(&stack, 0x1d8U, 0ULL);
    }
    return stack;
}

void SetStackRegisters(crashpad::CPUContext* ctx, crashpad::CPUArchitecture arch, uint64_t sp,
                       uint64_t fp) {
    ctx->architecture = arch;
    if (arch == crashpad::kCPUArchitectureARM64) {
        ctx->arm64->sp = sp;
        ctx->arm64->regs[29] = fp;  // x29 is the AArch64 frame pointer.
        ctx->arm64->pc = 0x401250ULL;
        return;
    }
    if (arch == crashpad::kCPUArchitectureX86) {
        ctx->x86->esp = static_cast<uint32_t>(sp);
        ctx->x86->ebp = static_cast<uint32_t>(fp);
        ctx->x86->eip = 0x401250U;
        return;
    }
    ctx->x86_64->rsp = sp;
    ctx->x86_64->rbp = fp;
    ctx->x86_64->rip = 0x401250ULL;
}

void VerifyPosixStackTrimming(crashpad::SystemSnapshot::OperatingSystem os,
                              crashpad::CPUArchitecture arch, bool valid_frame_pointers) {
    crashpad::test::TestProcessSnapshot process_snapshot;
    InitProcessSnapshot(&process_snapshot, arch, os);
    process_snapshot.SetProcessID(1001);

    auto exe_mod = std::make_unique<crashpad::test::TestModuleSnapshot>();
    exe_mod->SetName("qemu-system-x86_64");
    exe_mod->SetAddressAndSize(0x400000ULL, 0x10000ULL);
    process_snapshot.AddModule(std::move(exe_mod));

    constexpr uint64_t kMainStackBase = 0x7fffffffe000ULL;
    uint64_t rsp = 0;
    uint64_t rbp = 0;
    auto main_stack_bytes =
            BuildSyntheticPosixMainStack(kMainStackBase, os, valid_frame_pointers, &rsp, &rbp);

    auto main_thread = std::make_unique<crashpad::test::TestThreadSnapshot>();
    // On macOS, Mach thread IDs never equal BSD pid_t; on Linux, main TID == PID.
    const uint64_t main_tid =
            os == crashpad::SystemSnapshot::kOperatingSystemMacOSX ? 987654ULL : 1001ULL;
    main_thread->SetThreadID(main_tid);
    SetStackRegisters(main_thread->MutableContext(), arch, rsp, rbp);
    main_thread->SetStack(
            std::make_unique<BufferMemorySnapshot>(kMainStackBase, std::move(main_stack_bytes)));
    process_snapshot.AddThread(std::move(main_thread));

    constexpr uint64_t kWorkerStackBase = 0x7fffef000000ULL;
    std::vector<uint8_t> worker_bytes(256U, 0U);
    constexpr std::string_view kWorkerTop = "WORKER_THREAD_TOP_MARKER=keep";
    std::memcpy(worker_bytes.data() + 200U, kWorkerTop.data(), kWorkerTop.size());
    auto worker_thread = std::make_unique<crashpad::test::TestThreadSnapshot>();
    worker_thread->SetThreadID(1002ULL);
    SetStackRegisters(worker_thread->MutableContext(), arch, kWorkerStackBase + 16ULL,
                      /*fp=*/0ULL);
    worker_thread->SetStack(
            std::make_unique<BufferMemorySnapshot>(kWorkerStackBase, std::move(worker_bytes)));
    process_snapshot.AddThread(std::move(worker_thread));

    crashpad::StringFile scrubbed;
    ASSERT_TRUE(WriteAndScrubMinidump(&process_snapshot, &scrubbed));

    EXPECT_FALSE(absl::StrContains(scrubbed.string(), "99887766-secret-uid"));
    EXPECT_FALSE(absl::StrContains(scrubbed.string(), "jane_doe"));
    EXPECT_FALSE(absl::StrContains(scrubbed.string(), "top_secret_env_token_123"));
    EXPECT_TRUE(absl::StrContains(scrubbed.string(), "ACTIVE_STACK_FRAME_LOCAL_DATA"));
    if (!valid_frame_pointers) {
        EXPECT_TRUE(absl::StrContains(scrubbed.string(), "CALLER_FRAME_ABOVE_RBP_LOCAL"));
    }
    EXPECT_TRUE(absl::StrContains(scrubbed.string(), "WORKER_THREAD_TOP_MARKER=keep"));

    VerifyBreakpadAcceptsMinidump(scrubbed.string(), /*expected_memory_regions=*/2);

    crashpad::ProcessSnapshotMinidump parsed;
    ASSERT_TRUE(parsed.Initialize(&scrubbed));
    ASSERT_EQ(parsed.Threads().size(), 2U);
    EXPECT_EQ(parsed.Threads()[0]->Stack()->Address(), kMainStackBase);
    EXPECT_EQ(parsed.Threads()[0]->Stack()->Size(), 0x180U);
    EXPECT_EQ(parsed.Threads()[1]->Stack()->Size(), 256U);
}

TEST(MinidumpScrubberTest, TrimsPosixMainThreadStackArgvAndEnvironWithFramePointers) {
    VerifyPosixStackTrimming(crashpad::SystemSnapshot::kOperatingSystemLinux,
                             crashpad::kCPUArchitectureX86_64, /*valid_frame_pointers=*/true);
}

TEST(MinidumpScrubberTest, TrimsPosixMainThreadStackArgvAndEnvironWithoutFramePointers) {
    VerifyPosixStackTrimming(crashpad::SystemSnapshot::kOperatingSystemLinux,
                             crashpad::kCPUArchitectureX86_64, /*valid_frame_pointers=*/false);
}

TEST(MinidumpScrubberTest, TrimsMacArm64MainThreadStackArgvEnvironAndAppleStrings) {
    VerifyPosixStackTrimming(crashpad::SystemSnapshot::kOperatingSystemMacOSX,
                             crashpad::kCPUArchitectureARM64, /*valid_frame_pointers=*/true);
    VerifyPosixStackTrimming(crashpad::SystemSnapshot::kOperatingSystemMacOSX,
                             crashpad::kCPUArchitectureARM64, /*valid_frame_pointers=*/false);

    // 1. Real macOS Crashpad captures VM_MEMORY_STACK up to the 16 KiB page-aligned top, leaving
    //    thousands of trailing NUL bytes above XNU's bottom-up exec_copyout_strings block.
    {
        crashpad::test::TestProcessSnapshot snap;
        InitProcessSnapshot(&snap, crashpad::kCPUArchitectureARM64,
                            crashpad::SystemSnapshot::kOperatingSystemMacOSX);
        constexpr uint64_t kMacStackBase = 0x16fdf0000ULL;
        uint64_t sp = 0;
        uint64_t fp = 0;
        auto mac_stack = BuildSyntheticPosixMainStack(
                kMacStackBase, crashpad::SystemSnapshot::kOperatingSystemMacOSX,
                /*valid_frame_pointers=*/false, &sp, &fp);
        // Append 8 KiB of page-alignment zero-fill at the top of VM_MEMORY_STACK.
        mac_stack.resize(mac_stack.size() + static_cast<size_t>((8_KiB).Bytes()), 0U);

        auto th = std::make_unique<crashpad::test::TestThreadSnapshot>();
        th->SetThreadID(943507018ULL);
        SetStackRegisters(th->MutableContext(), crashpad::kCPUArchitectureARM64, sp, fp);
        th->SetStack(std::make_unique<BufferMemorySnapshot>(kMacStackBase, std::move(mac_stack)));
        snap.AddThread(std::move(th));

        crashpad::StringFile scrubbed;
        ASSERT_TRUE(WriteAndScrubMinidump(&snap, &scrubbed));
        EXPECT_FALSE(absl::StrContains(scrubbed.string(), "99887766-secret-uid"));
        EXPECT_FALSE(absl::StrContains(scrubbed.string(), "jane_doe"));
        EXPECT_FALSE(absl::StrContains(scrubbed.string(), "top_secret_env_token_123"));
        EXPECT_TRUE(absl::StrContains(scrubbed.string(), "ACTIVE_STACK_FRAME_LOCAL_DATA"));
        EXPECT_TRUE(absl::StrContains(scrubbed.string(), "CALLER_FRAME_ABOVE_RBP_LOCAL"));

        crashpad::ProcessSnapshotMinidump parsed;
        ASSERT_TRUE(parsed.Initialize(&scrubbed));
        ASSERT_EQ(parsed.Threads().size(), 1U);
        EXPECT_EQ(parsed.Threads()[0]->Stack()->Size(), 0x180U);
    }

    // 2. Apple Silicon arm64e dyld signs saved link registers (`lr`) on stack frames with PAC
    //    bits in the upper bits (both intermediate dyld4::prepare frames and pacibsp-signed lr=0
    //    in dyld4::start). Verify FindRootFrameEndOffset strips PAC bits when argc=1 / env -i.
    {
        crashpad::test::TestProcessSnapshot snap;
        InitProcessSnapshot(&snap, crashpad::kCPUArchitectureARM64,
                            crashpad::SystemSnapshot::kOperatingSystemMacOSX);

        auto exe_mod = std::make_unique<crashpad::test::TestModuleSnapshot>();
        exe_mod->SetName("crash-me");
        exe_mod->SetAddressAndSize(0x104000000ULL, 0x20000ULL);
        snap.AddModule(std::move(exe_mod));

        auto dyld_mod = std::make_unique<crashpad::test::TestModuleSnapshot>();
        dyld_mod->SetName("dyld");
        dyld_mod->SetAddressAndSize(0x180000000ULL, 0x80000ULL);
        snap.AddModule(std::move(dyld_mod));

        constexpr uint64_t kPacStackBase = 0x16fdfc000ULL;
        std::vector<uint8_t> stack_bytes(0x4000U, 0U);
        constexpr std::string_view kActiveLocal = "MAC_ARM64E_ACTIVE_LOCAL_KEEP";
        std::memcpy(stack_bytes.data() + 0x40U, kActiveLocal.data(), kActiveLocal.size());

        // Frame 0 (0x080, crash-me) -> Frame 1 (0x0c0, dyld4::prepare with PAC-signed dyld lr)
        // -> Frame 2 (0x100, dyld4::start root frame with saved_fp=0 and PAC-signed lr=0).
        WriteU64Le(&stack_bytes, 0x080U, kPacStackBase + 0x0c0ULL);
        WriteU64Le(&stack_bytes, 0x088U, 0x180012340ULL);
        WriteU64Le(&stack_bytes, 0x0c0U, kPacStackBase + 0x100ULL);
        WriteU64Le(&stack_bytes, 0x0c8U, 0x9c45800180004560ULL);  // PAC tag + dyld PC
        WriteU64Le(&stack_bytes, 0x100U, 0ULL);
        WriteU64Le(&stack_bytes, 0x108U, 0x8a31800000000000ULL);  // PAC tag on lr == 0

        // Single argv[0] string (`num_strings == 1`) with 12 KiB of page zero-fill above it so
        // FindExecArgEnvTrimOffset returns nullopt and FindRootFrameEndOffset does the trim.
        constexpr std::string_view kSingleArg = "/Users/pac_owner/emu";
        std::memcpy(stack_bytes.data() + 0x200U, kSingleArg.data(), kSingleArg.size());
        WriteU64Le(&stack_bytes, 0x120U, 1ULL);
        WriteU64Le(&stack_bytes, 0x128U, kPacStackBase + 0x200ULL);

        auto th = std::make_unique<crashpad::test::TestThreadSnapshot>();
        th->SetThreadID(943507019ULL);
        SetStackRegisters(th->MutableContext(), crashpad::kCPUArchitectureARM64,
                          kPacStackBase + 0x20ULL, kPacStackBase + 0x080ULL);
        th->SetStack(std::make_unique<BufferMemorySnapshot>(kPacStackBase, std::move(stack_bytes)));
        snap.AddThread(std::move(th));

        crashpad::StringFile scrubbed;
        ASSERT_TRUE(WriteAndScrubMinidump(&snap, &scrubbed));
        EXPECT_FALSE(absl::StrContains(scrubbed.string(), "pac_owner"));
        EXPECT_TRUE(absl::StrContains(scrubbed.string(), kActiveLocal));

        crashpad::ProcessSnapshotMinidump parsed;
        ASSERT_TRUE(parsed.Initialize(&scrubbed));
        ASSERT_EQ(parsed.Threads().size(), 1U);
        EXPECT_EQ(parsed.Threads()[0]->Stack()->Size(), 0x110U);
    }
}

TEST(MinidumpScrubberTest, RejectsFakeArgvLocalsAndMidStringPointersInActiveStackFrame) {
    crashpad::test::TestProcessSnapshot snapshot;
    InitProcessSnapshot(&snapshot, crashpad::kCPUArchitectureX86_64,
                        crashpad::SystemSnapshot::kOperatingSystemLinux);
    snapshot.SetProcessID(2002);

    constexpr uint64_t kMainBase = 0x7fffffffe000ULL;
    uint64_t rsp = 0;
    uint64_t rbp = 0;
    auto main_stack =
            BuildSyntheticPosixMainStack(kMainBase, crashpad::SystemSnapshot::kOperatingSystemLinux,
                                         /*valid_frame_pointers=*/false, &rsp, &rbp);
    // Erase the real argc/argv/envp table at +0x180..+0x1d0 while leaving:
    //  1) {1, env_str_addr, 0, 0} at +0x0c0 (constructed by BuildSyntheticPosixMainStack), and
    //  2) {1, mid_string_ptr, 0, env_str_addr, 0} at +0x0e0 (mid-string pointer into argv[0]),
    // both below CALLER_FRAME_ABOVE_RBP_LOCAL at +0x120.
    const uint64_t env_str_addr = [&]() {
        uint64_t v = 0;
        std::memcpy(&v, main_stack.data() + 0x1a8U, sizeof(v));
        return v;
    }();
    std::memset(main_stack.data() + 0x180U, 0, 0x58U);
    WriteU64Le(&main_stack, 0x0e0U, 1ULL);
    WriteU64Le(&main_stack, 0x0e8U, (kMainBase + 0x240ULL) + 7ULL);  // mid-string, not boundary
    WriteU64Le(&main_stack, 0x0f0U, 0ULL);
    WriteU64Le(&main_stack, 0x0f8U, env_str_addr);
    WriteU64Le(&main_stack, 0x100U, 0ULL);

    auto main_th = std::make_unique<crashpad::test::TestThreadSnapshot>();
    main_th->SetThreadID(2002ULL);
    SetStackRegisters(main_th->MutableContext(), crashpad::kCPUArchitectureX86_64, rsp, rbp);
    main_th->SetStack(std::make_unique<BufferMemorySnapshot>(kMainBase, std::move(main_stack)));
    snapshot.AddThread(std::move(main_th));

    crashpad::StringFile scrubbed;
    ASSERT_TRUE(WriteAndScrubMinidump(&snapshot, &scrubbed));

    EXPECT_FALSE(absl::StrContains(scrubbed.string(), "99887766-secret-uid"));
    EXPECT_FALSE(absl::StrContains(scrubbed.string(), "jane_doe"));
    EXPECT_FALSE(absl::StrContains(scrubbed.string(), "top_secret_env_token_123"));
    EXPECT_TRUE(absl::StrContains(scrubbed.string(), "ACTIVE_STACK_FRAME_LOCAL_DATA"));
    EXPECT_TRUE(absl::StrContains(scrubbed.string(), "CALLER_FRAME_ABOVE_RBP_LOCAL"));

    crashpad::ProcessSnapshotMinidump parsed;
    ASSERT_TRUE(parsed.Initialize(&scrubbed));
    ASSERT_EQ(parsed.Threads().size(), 1U);
    // Trimmed at string_area_off (0x240) instead of wiping caller frames above 0x0c0/0x0e0.
    EXPECT_EQ(parsed.Threads()[0]->Stack()->Size(), 0x240U);
}

TEST(MinidumpScrubberTest, MatchesLinuxMainThreadByPidAndSkipsWorkerWhenMainOmitted) {
    // 1. Main thread at threads[1] (worker at threads[0]): only threads[1] is trimmed.
    {
        crashpad::test::TestProcessSnapshot snapshot;
        InitProcessSnapshot(&snapshot, crashpad::kCPUArchitectureX86_64,
                            crashpad::SystemSnapshot::kOperatingSystemLinux);
        snapshot.SetProcessID(5000);

        constexpr uint64_t kWorkerBase = 0x7fffef000000ULL;
        std::vector<uint8_t> worker_stack(0x200U, 0U);
        constexpr std::string_view kWorkerEnvLike = "WORKER_LOCAL_KV=keep_me\0SECOND_STR=keep";
        std::memcpy(worker_stack.data() + 0x200U - kWorkerEnvLike.size() - 4U,
                    kWorkerEnvLike.data(), kWorkerEnvLike.size());
        auto worker = std::make_unique<crashpad::test::TestThreadSnapshot>();
        worker->SetThreadID(5001ULL);
        SetStackRegisters(worker->MutableContext(), crashpad::kCPUArchitectureX86_64,
                          kWorkerBase + 0x20ULL, /*fp=*/0ULL);
        worker->SetStack(std::make_unique<BufferMemorySnapshot>(kWorkerBase, worker_stack));
        snapshot.AddThread(std::move(worker));

        constexpr uint64_t kMainBase = 0x7fffffffe000ULL;
        uint64_t rsp = 0;
        uint64_t rbp = 0;
        auto main_stack = BuildSyntheticPosixMainStack(
                kMainBase, crashpad::SystemSnapshot::kOperatingSystemLinux,
                /*valid_frame_pointers=*/false, &rsp, &rbp);
        auto main_th = std::make_unique<crashpad::test::TestThreadSnapshot>();
        main_th->SetThreadID(5000ULL);
        SetStackRegisters(main_th->MutableContext(), crashpad::kCPUArchitectureX86_64, rsp, rbp);
        main_th->SetStack(std::make_unique<BufferMemorySnapshot>(kMainBase, std::move(main_stack)));
        snapshot.AddThread(std::move(main_th));

        crashpad::StringFile scrubbed;
        ASSERT_TRUE(WriteAndScrubMinidump(&snapshot, &scrubbed));
        EXPECT_FALSE(absl::StrContains(scrubbed.string(), "99887766-secret-uid"));
        EXPECT_TRUE(absl::StrContains(scrubbed.string(), "WORKER_LOCAL_KV=keep_me"));

        crashpad::ProcessSnapshotMinidump parsed;
        ASSERT_TRUE(parsed.Initialize(&scrubbed));
        ASSERT_EQ(parsed.Threads().size(), 2U);
        EXPECT_EQ(parsed.Threads()[0]->Stack()->Size(), 0x200U);
        EXPECT_EQ(parsed.Threads()[1]->Stack()->Size(), 0x180U);
    }

    // 2. Main thread omitted (ProcessId=5000, only worker TID=5001 at threads[0]):
    //    threads[0] must not be treated as the main thread, and >64 trailing zeros
    //    at stack top must not scan down into live frames even when PID is 0.
    for (const uint32_t pid : {5000U, 0U}) {
        crashpad::test::TestProcessSnapshot snapshot;
        InitProcessSnapshot(&snapshot, crashpad::kCPUArchitectureX86_64,
                            crashpad::SystemSnapshot::kOperatingSystemLinux);
        snapshot.SetProcessID(pid);

        constexpr uint64_t kStackBase = 0x7fffef000000ULL;
        std::vector<uint8_t> stack_bytes(0x300U, 0U);
        constexpr std::string_view kMidFrame = "LIVE_FRAME_KEY=must_survive\0NEXT_LOCAL=keep";
        // Leave 0x100 (> 64) trailing zero bytes above kMidFrame when pid == 0.
        const size_t offset = pid == 0 ? 0x180U : (0x300U - kMidFrame.size() - 4U);
        std::memcpy(stack_bytes.data() + offset, kMidFrame.data(), kMidFrame.size());

        auto worker = std::make_unique<crashpad::test::TestThreadSnapshot>();
        worker->SetThreadID(5001ULL);
        SetStackRegisters(worker->MutableContext(), crashpad::kCPUArchitectureX86_64,
                          kStackBase + 0x20ULL, /*fp=*/0ULL);
        worker->SetStack(std::make_unique<BufferMemorySnapshot>(kStackBase, stack_bytes));
        snapshot.AddThread(std::move(worker));

        crashpad::StringFile scrubbed;
        ASSERT_TRUE(WriteAndScrubMinidump(&snapshot, &scrubbed));
        EXPECT_TRUE(absl::StrContains(scrubbed.string(), "LIVE_FRAME_KEY=must_survive"));
    }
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

TEST(MinidumpScrubberTest, TrimsRealisticLinuxCreateElfTablesStackWithAuxvAndExecfn) {
    // Mirrors fs/binfmt_elf.c:create_elf_tables():
    //   [active frames] -> argc -> argv[] -> NULL -> envp[] -> NULL ->
    //   auxv (~20 pairs ending in AT_NULL) -> AT_RANDOM (16B) -> AT_PLATFORM ("x86_64\0") ->
    //   argv strings -> envp strings (with non-ASCII) -> AT_EXECFN path -> top NUL alignment.
    crashpad::test::TestProcessSnapshot snapshot;
    InitProcessSnapshot(&snapshot, crashpad::kCPUArchitectureX86_64,
                        crashpad::SystemSnapshot::kOperatingSystemLinux);
    snapshot.SetProcessID(7777);

    auto exe_mod = std::make_unique<crashpad::test::TestModuleSnapshot>();
    exe_mod->SetName("qemu-system-x86_64");
    exe_mod->SetAddressAndSize(0x400000ULL, 0x20000ULL);
    snapshot.AddModule(std::move(exe_mod));

    constexpr uint64_t kStackBase = 0x7fffffffe000ULL;
    std::vector<uint8_t> stack(0x700U, 0U);
    constexpr std::string_view kCallerData = "ELF_CALLER_FRAME_BELOW_START_OK";
    std::memcpy(stack.data() + 0x0c0U, kCallerData.data(), kCallerData.size());

    // Place AT_RANDOM at 0x3b0 and AT_PLATFORM ("x86_64\0") at 0x3c0 right below strings at 0x3d0.
    const uint8_t at_random[16] = {0x91U, 0x04U, 0xaeU, 0x77U, 0x12U, 0xf0U, 0x33U, 0x88U,
                                   0x5cU, 0x19U, 0xfeU, 0x02U, 0x6bU, 0xd1U, 0x47U, 0xeeU};
    std::memcpy(stack.data() + 0x3b0U, at_random, sizeof(at_random));
    constexpr std::string_view kPlatform = "x86_64";
    std::memcpy(stack.data() + 0x3c0U, kPlatform.data(), kPlatform.size());

    const std::vector<std::string_view> argv_strs = {
        "/home/测试_🚀_é/Android/Sdk/emulator/qemu-system-x86_64",
        "-avd",
        "Pixel_Secret_Avd",
    };
    const std::vector<std::string_view> env_strs = {
        "HOME=/home/测试_🚀_é",
        "USER=elf_secret_user",
        "GEMINI_API_KEY=elf_secret_api_key_xyz",
        "PATH=/usr/local/bin:/usr/bin",
    };
    constexpr std::string_view kExecFn = "/home/测试_🚀_é/Android/Sdk/emulator/qemu-system-x86_64";

    size_t cursor = 0x3d0U;
    auto push_str = [&](std::string_view s) {
        const uint64_t addr = kStackBase + cursor;
        std::memcpy(stack.data() + cursor, s.data(), s.size());
        stack[cursor + s.size()] = 0U;
        cursor += s.size() + 1U;
        return addr;
    };
    std::vector<uint64_t> argv_addrs;
    for (std::string_view s : argv_strs) {
        argv_addrs.push_back(push_str(s));
    }
    std::vector<uint64_t> env_addrs;
    for (std::string_view s : env_strs) {
        env_addrs.push_back(push_str(s));
    }
    const uint64_t execfn_addr = push_str(kExecFn);
    stack.resize((cursor + 15U) & ~size_t{15}, 0U);

    // Build argc / argv / envp / 21-pair auxv starting at +0x140.
    size_t tbl = 0x140U;
    auto push_u64 = [&](uint64_t v) {
        WriteU64Le(&stack, tbl, v);
        tbl += sizeof(uint64_t);
    };
    push_u64(argv_addrs.size());
    for (uint64_t a : argv_addrs) {
        push_u64(a);
    }
    push_u64(0ULL);
    for (uint64_t e : env_addrs) {
        push_u64(e);
    }
    push_u64(0ULL);

    const std::pair<uint64_t, uint64_t> auxv[] = {
        {33ULL, 0x7ffff7ffa000ULL},      // AT_SYSINFO_EHDR
        {51ULL, 0xd30ULL},               // AT_MINSIGSTKSZ
        {16ULL, 0x178bfbffULL},          // AT_HWCAP
        {6ULL, 4096ULL},                 // AT_PAGESZ
        {17ULL, 100ULL},                 // AT_CLKTCK
        {3ULL, 0x400040ULL},             // AT_PHDR
        {4ULL, 56ULL},                   // AT_PHENT
        {5ULL, 13ULL},                   // AT_PHNUM
        {7ULL, 0x7ffff7fc1000ULL},       // AT_BASE
        {8ULL, 0ULL},                    // AT_FLAGS
        {9ULL, 0x401000ULL},             // AT_ENTRY
        {11ULL, 1000ULL},                // AT_UID
        {12ULL, 1000ULL},                // AT_EUID
        {13ULL, 1000ULL},                // AT_GID
        {14ULL, 1000ULL},                // AT_EGID
        {23ULL, 0ULL},                   // AT_SECURE
        {25ULL, kStackBase + 0x3b0ULL},  // AT_RANDOM
        {26ULL, 0x2ULL},                 // AT_HWCAP2
        {31ULL, execfn_addr},            // AT_EXECFN
        {15ULL, kStackBase + 0x3c0ULL},  // AT_PLATFORM
        {1ULL, 0ULL},                    // AT_IGNORE (value 1 in auxv must not false-match argc=1)
        {0ULL, 0ULL},                    // AT_NULL
    };
    for (const auto& [k, v] : auxv) {
        push_u64(k);
        push_u64(v);
    }
    ASSERT_LE(tbl, 0x3b0U);

    auto main_th = std::make_unique<crashpad::test::TestThreadSnapshot>();
    main_th->SetThreadID(7777ULL);
    SetStackRegisters(main_th->MutableContext(), crashpad::kCPUArchitectureX86_64,
                      kStackBase + 0x40ULL, /*fp=*/0ULL);
    main_th->SetStack(std::make_unique<BufferMemorySnapshot>(kStackBase, std::move(stack)));
    snapshot.AddThread(std::move(main_th));

    crashpad::StringFile scrubbed;
    ASSERT_TRUE(WriteAndScrubMinidump(&snapshot, &scrubbed));

    EXPECT_FALSE(absl::StrContains(scrubbed.string(), "测试_🚀_é"));
    EXPECT_FALSE(absl::StrContains(scrubbed.string(), "Pixel_Secret_Avd"));
    EXPECT_FALSE(absl::StrContains(scrubbed.string(), "elf_secret_user"));
    EXPECT_FALSE(absl::StrContains(scrubbed.string(), "elf_secret_api_key_xyz"));
    EXPECT_TRUE(absl::StrContains(scrubbed.string(), kCallerData));

    VerifyBreakpadAcceptsMinidump(scrubbed.string(), /*expected_memory_regions=*/1);
    crashpad::ProcessSnapshotMinidump parsed;
    ASSERT_TRUE(parsed.Initialize(&scrubbed));
    ASSERT_EQ(parsed.Threads().size(), 1U);
    EXPECT_EQ(parsed.Threads()[0]->Stack()->Size(), 0x140U);
}

// Expects every MemoryListStream region in `parsed` to lie fully inside a thread
// stack or a loaded module image.
void ExpectOnlyStackAndModuleMemory(const crashpad::ProcessSnapshotMinidump& parsed) {
    std::vector<std::pair<uint64_t, uint64_t>> allowed;
    for (const crashpad::ThreadSnapshot* th : parsed.Threads()) {
        if (th->Stack() != nullptr) {
            allowed.emplace_back(th->Stack()->Address(), th->Stack()->Size());
        }
    }
    for (const crashpad::ModuleSnapshot* m : parsed.Modules()) {
        allowed.emplace_back(m->Address(), m->Size());
    }
    for (const crashpad::MemorySnapshot* mem : parsed.ExtraMemory()) {
        const uint64_t start = mem->Address();
        const uint64_t size = mem->Size();
        const bool contained = std::ranges::any_of(allowed, [&](const auto& r) {
            return start >= r.first && start - r.first <= r.second &&
                   size <= r.second - (start - r.first);
        });
        EXPECT_TRUE(contained) << "Unattributed memory region 0x" << std::hex << start
                               << " (size 0x" << size << ") survived scrubbing";
    }
}

TEST(MinidumpScrubberTest, DropsRegisterWindowsOutsideThreadStacksAndModules) {
    constexpr uint64_t kModBase = 0x400000ULL;
    constexpr uint64_t kModSize = 0x10000ULL;
    constexpr uint64_t kStackBase = 0x70000000ULL;
    constexpr uint64_t kGuestRamAddr = 0x200001000ULL;
    constexpr uint64_t kHostHeapAddr = 0x50000100ULL;
    constexpr std::string_view kGuestSecret = "GUEST_RAM_REGISTER_WINDOW_测试_🚀_é";
    constexpr std::string_view kHeapSecret = "HOST_HEAP_REGISTER_WINDOW_SECRET";
    constexpr std::string_view kStraddleSecret = "MODULE_TAIL_STRADDLING_WINDOW_SECRET";
    constexpr std::string_view kModuleGlobal = "MODULE_GLOBAL_REGISTER_WINDOW_KEEP";
    constexpr std::string_view kStackLocal = "WORKER_STACK_LOCAL_KEEP";

    for (const auto os : {crashpad::SystemSnapshot::kOperatingSystemLinux,
                          crashpad::SystemSnapshot::kOperatingSystemWindows}) {
        SCOPED_TRACE(testing::Message() << "os=" << static_cast<int>(os));
        crashpad::test::TestProcessSnapshot snap;
        InitProcessSnapshot(&snap, crashpad::kCPUArchitectureX86_64, os);
        snap.SetProcessID(1001);

        auto mod = std::make_unique<crashpad::test::TestModuleSnapshot>();
        mod->SetName("qemu-system-x86_64");
        mod->SetAddressAndSize(kModBase, kModSize);
        snap.AddModule(std::move(mod));

        // A worker thread whose ID differs from the Linux PID, so main-stack trimming
        // stays out of the way and the full stack is kept.
        std::vector<uint8_t> stack_bytes(0x200U, 0U);
        std::memcpy(stack_bytes.data() + 0x80U, kStackLocal.data(), kStackLocal.size());
        auto th = std::make_unique<crashpad::test::TestThreadSnapshot>();
        th->SetThreadID(4242ULL);
        SetStackRegisters(th->MutableContext(), crashpad::kCPUArchitectureX86_64,
                          kStackBase + 0x40ULL, /*fp=*/0ULL);
        th->SetStack(std::make_unique<BufferMemorySnapshot>(kStackBase, std::move(stack_bytes)));
        snap.AddThread(std::move(th));

        auto add_slice = [&](uint64_t addr, std::string_view marker) {
            snap.AddExtraMemory(std::make_unique<BufferMemorySnapshot>(
                    addr, std::vector<uint8_t>(marker.begin(), marker.end())));
        };
        add_slice(kGuestRamAddr, kGuestSecret);
        add_slice(kHostHeapAddr, kHeapSecret);
        add_slice(kModBase + kModSize - 8U, kStraddleSecret);
        add_slice(kModBase + 0x100ULL, kModuleGlobal);

        crashpad::StringFile scrubbed;
        ASSERT_TRUE(WriteAndScrubMinidump(&snap, &scrubbed));

        EXPECT_FALSE(absl::StrContains(scrubbed.string(), kGuestSecret));
        EXPECT_FALSE(absl::StrContains(scrubbed.string(), kHeapSecret));
        EXPECT_FALSE(absl::StrContains(scrubbed.string(), kStraddleSecret));
        EXPECT_TRUE(absl::StrContains(scrubbed.string(), kModuleGlobal));
        EXPECT_TRUE(absl::StrContains(scrubbed.string(), kStackLocal));

        // Thread stack + module global.
        VerifyBreakpadAcceptsMinidump(scrubbed.string(), /*expected_memory_regions=*/2);

        crashpad::ProcessSnapshotMinidump parsed;
        ASSERT_TRUE(parsed.Initialize(&scrubbed));
        ASSERT_EQ(parsed.Threads().size(), 1U);
        EXPECT_EQ(parsed.Threads()[0]->Stack()->Size(), 0x200U);
        ExpectOnlyStackAndModuleMemory(parsed);
    }
}

TEST(MinidumpScrubberTest, ScrubsRealCrashMinidumpCapturedByCrashpadHandler) {
#ifdef _WIN32
    // Matches crash_dump_test.cc (b/449212254).
    GTEST_SKIP() << "crash-me minidump generation is currently disabled on Windows";
#else
    if (!android::base::Bazel::InBazel()) {
        GTEST_SKIP() << "Requires Bazel runfiles for crash-me and crashpad_handler";
    }
    android::base::TestTempDir temp_dir("real_crash_scrubber");
    const std::filesystem::path db_path = temp_dir.Path() / "测试_🚀_é" / "db";
    std::filesystem::create_directories(db_path);

    auto* sys = android::base::System::Get();
    const std::string prev_db = sys->EnvGet(kCrashDatabaseEnvVar);
    const std::string prev_handler = sys->EnvGet(kCrashpadHandlerEnvVar);
    const std::string prev_secret = sys->EnvGet("AEMU_TEST_REAL_SECRET");
    const std::string prev_unicode = sys->EnvGet("AEMU_TEST_UNICODE_PATH");

    struct EnvRestore {
        std::string prev_db;
        std::string prev_handler;
        std::string prev_secret;
        std::string prev_unicode;
        ~EnvRestore() {
            auto* s = android::base::System::Get();
            s->EnvSet(std::string(kCrashDatabaseEnvVar), prev_db);
            s->EnvSet(std::string(kCrashpadHandlerEnvVar), prev_handler);
            s->EnvSet("AEMU_TEST_REAL_SECRET", prev_secret);
            s->EnvSet("AEMU_TEST_UNICODE_PATH", prev_unicode);
        }
    } restore{prev_db, prev_handler, prev_secret, prev_unicode};

    sys->EnvSet(std::string(kCrashDatabaseEnvVar), db_path.string());
    sys->EnvSet(std::string(kCrashpadHandlerEnvVar),
                android::base::Bazel::RunfilesPath("crashpad+/handler/crashpad_handler"));
    sys->EnvSet("AEMU_TEST_REAL_SECRET", "real_env_secret_token_98765");
    sys->EnvSet("AEMU_TEST_UNICODE_PATH", "/Users/测试_🚀_é/.android/avd/Real.avd");

    auto db = crashpad::CrashReportDatabase::Initialize(::base::FilePath(db_path.native()));
    ASSERT_NE(db, nullptr);
    if (db->GetSettings() != nullptr) {
        db->GetSettings()->SetUploadsEnabled(false);
    }

    const std::string crash_me =
            android::base::Bazel::RunfilesPath("goldfish+/emulator/crashreport/crash-me");
    const std::vector<std::string> args = {
        crash_me,
        "--delay_ms=0",
        "--process_type=qemu",
        "--plant_log_pii=Booting /Users/real_argv_owner/.android/avd/Pixel_9.avd",
        "/Users/real_positional_argv_secret/avd",
    };
    std::basic_stringbuf<char> std_err;
    auto proc = android::base::Command::Create(args)
                        .Inherit()
                        .RedirectStderrToUnsafe(&std_err)
                        .Execute();
    ASSERT_NE(proc, nullptr);
    proc->WaitFor(std::chrono::seconds(15));

    std::vector<crashpad::CrashReportDatabase::Report> reports;
    const absl::Time deadline = absl::Now() + absl::Seconds(15);
    while (absl::Now() < deadline && reports.empty()) {
        db->GetCompletedReports(&reports);
        if (reports.empty()) {
            db->GetPendingReports(&reports);
        }
        if (reports.empty()) {
            absl::SleepFor(absl::Milliseconds(50));
        }
    }
    ASSERT_EQ(reports.size(), 1U);

    crashpad::FileReader reader;
    ASSERT_TRUE(reader.Open(reports[0].file_path));
    std::string raw_dmp;
    char buf[16384];
    while (true) {
        const crashpad::FileOperationResult n = reader.Read(buf, sizeof(buf));
        ASSERT_GE(n, 0);
        if (n == 0) {
            break;
        }
        raw_dmp.append(buf, static_cast<size_t>(n));
    }

    // Confirm the real OS minidump genuinely captured our planted PII before scrubbing.
    EXPECT_TRUE(absl::StrContains(raw_dmp, "real_argv_owner"));
    EXPECT_TRUE(absl::StrContains(raw_dmp, "real_positional_argv_secret"));
    EXPECT_TRUE(absl::StrContains(raw_dmp, "real_env_secret_token_98765"));
    EXPECT_TRUE(absl::StrContains(raw_dmp, "测试_🚀_é"));

    crashpad::StringFile scrubbed;
    ASSERT_TRUE(ScrubMinidumpPii(&reader, &scrubbed));

    EXPECT_FALSE(absl::StrContains(scrubbed.string(), "real_argv_owner"));
    EXPECT_FALSE(absl::StrContains(scrubbed.string(), "real_positional_argv_secret"));
    EXPECT_FALSE(absl::StrContains(scrubbed.string(), "real_env_secret_token_98765"));
    EXPECT_FALSE(absl::StrContains(scrubbed.string(), "测试_🚀_é"));

    VerifyBreakpadAcceptsMinidump(scrubbed.string(), /*expected_memory_regions=*/-1);

    crashpad::ProcessSnapshotMinidump parsed;
    ASSERT_TRUE(parsed.Initialize(&scrubbed));
    EXPECT_GE(parsed.Threads().size(), 1U);
    ASSERT_NE(parsed.Exception(), nullptr);
    for (const crashpad::ModuleSnapshot* m : parsed.Modules()) {
        EXPECT_EQ(m->Name().find('/'), std::string::npos) << m->Name();
        EXPECT_EQ(m->Name().find('\\'), std::string::npos) << m->Name();
    }
    ExpectOnlyStackAndModuleMemory(parsed);
    const auto params = crashpad::BreakpadHTTPFormParametersFromMinidump(&parsed);
    ASSERT_TRUE(params.contains("kQemu"));
    EXPECT_EQ(params.at("kQemu"), "Booting <redacted>");
#endif
}

TEST(MinidumpScrubberTest, CoversAndroidMacX64And32BitX86ContextsAndAlignedMemoryListHeader) {
    // 1. macOS x86_64 (with and without frame pointers) and Android arm64.
    VerifyPosixStackTrimming(crashpad::SystemSnapshot::kOperatingSystemMacOSX,
                             crashpad::kCPUArchitectureX86_64, /*valid_frame_pointers=*/true);
    VerifyPosixStackTrimming(crashpad::SystemSnapshot::kOperatingSystemMacOSX,
                             crashpad::kCPUArchitectureX86_64, /*valid_frame_pointers=*/false);
    VerifyPosixStackTrimming(crashpad::SystemSnapshot::kOperatingSystemAndroid,
                             crashpad::kCPUArchitectureARM64, /*valid_frame_pointers=*/true);
    VerifyPosixStackTrimming(crashpad::SystemSnapshot::kOperatingSystemAndroid,
                             crashpad::kCPUArchitectureARM64, /*valid_frame_pointers=*/false);

    // Android omitted main thread (TID != PID) must leave worker thread[0] untouched.
    {
        crashpad::test::TestProcessSnapshot snap;
        InitProcessSnapshot(&snap, crashpad::kCPUArchitectureARM64,
                            crashpad::SystemSnapshot::kOperatingSystemAndroid);
        snap.SetProcessID(9000);
        constexpr uint64_t kWorkerBase = 0x70000000ULL;
        std::vector<uint8_t> worker_bytes(0x200U, 0U);
        constexpr std::string_view kWorkerStr = "ANDROID_WORKER_ENV=keep\0SECOND=keep";
        std::memcpy(worker_bytes.data() + 0x200U - kWorkerStr.size() - 4U, kWorkerStr.data(),
                    kWorkerStr.size());
        auto th = std::make_unique<crashpad::test::TestThreadSnapshot>();
        th->SetThreadID(9001ULL);
        SetStackRegisters(th->MutableContext(), crashpad::kCPUArchitectureARM64,
                          kWorkerBase + 0x20ULL, /*fp=*/0ULL);
        th->SetStack(std::make_unique<BufferMemorySnapshot>(kWorkerBase, std::move(worker_bytes)));
        snap.AddThread(std::move(th));
        crashpad::StringFile scrubbed;
        ASSERT_TRUE(WriteAndScrubMinidump(&snap, &scrubbed));
        EXPECT_TRUE(absl::StrContains(scrubbed.string(), "ANDROID_WORKER_ENV=keep"));
    }

    // 2. 32-bit x86 (both 32-bit argc/argv/envp vector and 32-bit ebp frame-pointer fallback).
    for (const bool include_argc_table : {true, false}) {
        crashpad::test::TestProcessSnapshot snap;
        InitProcessSnapshot(&snap, crashpad::kCPUArchitectureX86,
                            crashpad::SystemSnapshot::kOperatingSystemLinux);
        snap.SetProcessID(3200);

        auto exe_mod = std::make_unique<crashpad::test::TestModuleSnapshot>();
        exe_mod->SetName("qemu-system-i386");
        exe_mod->SetAddressAndSize(0x08048000ULL, 0x10000ULL);
        snap.AddModule(std::move(exe_mod));

        constexpr uint32_t kStackBase32 = 0xffbf0000U;
        std::vector<uint8_t> stack32(0x300U, 0U);
        constexpr std::string_view kFrame32 = "X86_32BIT_ACTIVE_FRAME_OK";
        std::memcpy(stack32.data() + 0x40U, kFrame32.data(), kFrame32.size());
        // Valid 32-bit frame chain: ebp (0x80) -> root frame (0x100 -> saved_ebp=0, saved_eip).
        WriteU32Le(&stack32, 0x080U, kStackBase32 + 0x100U);
        WriteU32Le(&stack32, 0x084U, 0x08048200U);
        WriteU32Le(&stack32, 0x100U, 0U);
        WriteU32Le(&stack32, 0x104U, 0x08048100U);

        constexpr std::string_view kArg0 = "/home/x86_32_user/emu";
        constexpr std::string_view kEnv0 = "HOME=/home/x86_32_user";
        std::memcpy(stack32.data() + 0x200U, kArg0.data(), kArg0.size());
        const size_t env_off = 0x200U + kArg0.size() + 1U;
        std::memcpy(stack32.data() + env_off, kEnv0.data(), kEnv0.size());
        stack32.resize(((env_off + kEnv0.size() + 1U) + 7U) & ~size_t{3}, 0U);

        if (include_argc_table) {
            WriteU32Le(&stack32, 0x140U, 1U);
            WriteU32Le(&stack32, 0x144U, kStackBase32 + 0x200U);
            WriteU32Le(&stack32, 0x148U, 0U);
            WriteU32Le(&stack32, 0x14cU, static_cast<uint32_t>(kStackBase32 + env_off));
            WriteU32Le(&stack32, 0x150U, 0U);
        }

        auto th = std::make_unique<crashpad::test::TestThreadSnapshot>();
        th->SetThreadID(3200ULL);
        SetStackRegisters(th->MutableContext(), crashpad::kCPUArchitectureX86, kStackBase32 + 0x20U,
                          include_argc_table ? 0U : (kStackBase32 + 0x080U));
        th->SetStack(std::make_unique<BufferMemorySnapshot>(kStackBase32, std::move(stack32)));
        snap.AddThread(std::move(th));

        crashpad::StringFile scrubbed;
        ASSERT_TRUE(WriteAndScrubMinidump(&snap, &scrubbed));
        EXPECT_FALSE(absl::StrContains(scrubbed.string(), "x86_32_user"));
        EXPECT_TRUE(absl::StrContains(scrubbed.string(), kFrame32));

        crashpad::ProcessSnapshotMinidump parsed;
        ASSERT_TRUE(parsed.Initialize(&scrubbed));
        ASSERT_EQ(parsed.Threads().size(), 1U);
        EXPECT_EQ(parsed.Threads()[0]->Stack()->Size(), include_argc_table ? 0x140U : 0x108U);
    }

    // 3. 8-byte aligned MemoryListStream header (`DataSize == 8 + count * 16`) exercising
    //    UpdateMatchingMemoryListSize (POSIX stack trim).
    {
        crashpad::test::TestProcessSnapshot snap;
        InitProcessSnapshot(&snap, crashpad::kCPUArchitectureX86_64,
                            crashpad::SystemSnapshot::kOperatingSystemLinux);
        snap.SetProcessID(8080);

        auto mod = std::make_unique<crashpad::test::TestModuleSnapshot>();
        mod->SetName("qemu-system-x86_64");
        mod->SetAddressAndSize(0x400000ULL, 0x10000ULL);
        snap.AddModule(std::move(mod));

        constexpr uint64_t kMainBase = 0x7fffffffe000ULL;
        uint64_t rsp = 0;
        uint64_t rbp = 0;
        auto main_stack = BuildSyntheticPosixMainStack(
                kMainBase, crashpad::SystemSnapshot::kOperatingSystemLinux,
                /*valid_frame_pointers=*/true, &rsp, &rbp);
        auto th = std::make_unique<crashpad::test::TestThreadSnapshot>();
        th->SetThreadID(8080ULL);
        SetStackRegisters(th->MutableContext(), crashpad::kCPUArchitectureX86_64, rsp, rbp);
        th->SetStack(std::make_unique<BufferMemorySnapshot>(kMainBase, std::move(main_stack)));
        snap.AddThread(std::move(th));

        constexpr std::string_view kHeap8 = "ALIGNED8_HOST_HEAP_DROP";
        snap.AddExtraMemory(std::make_unique<BufferMemorySnapshot>(
                0x50000100ULL, std::vector<uint8_t>(kHeap8.begin(), kHeap8.end())));
        constexpr std::string_view kModule8 = "ALIGNED8_MODULE_GLOBAL_KEEP";
        snap.AddExtraMemory(std::make_unique<BufferMemorySnapshot>(
                0x400100ULL, std::vector<uint8_t>(kModule8.begin(), kModule8.end())));

        std::string raw;
        ASSERT_TRUE(WriteRawMinidump(&snap, &raw));

        // Rewrite MemoryListStream at EOF with the 8-byte [count, 0] header.
        size_t mem_dir_off = 0;
        auto mem_loc =
                FindStreamLocation(raw, crashpad::kMinidumpStreamTypeMemoryList, &mem_dir_off);
        ASSERT_TRUE(mem_loc.has_value());
        uint32_t orig_count = 0;
        std::memcpy(&orig_count, raw.data() + mem_loc->Rva, sizeof(orig_count));
        ASSERT_EQ(orig_count, 3U);

        while ((raw.size() & 7U) != 0) {
            raw.push_back('\0');
        }
        const auto new_mem_rva = static_cast<RVA>(raw.size());
        const uint32_t zero_pad = 0U;
        const size_t desc_bytes = orig_count * sizeof(MINIDUMP_MEMORY_DESCRIPTOR);
        const std::string descs_copy(raw.data() + mem_loc->Rva + sizeof(uint32_t), desc_bytes);
        raw.append(reinterpret_cast<const char*>(&orig_count), sizeof(orig_count));
        raw.append(reinterpret_cast<const char*>(&zero_pad), sizeof(zero_pad));
        raw.append(descs_copy);

        MINIDUMP_DIRECTORY dir{};
        std::memcpy(&dir, raw.data() + mem_dir_off, sizeof(dir));
        dir.Location.Rva = new_mem_rva;
        dir.Location.DataSize = static_cast<uint32_t>(8U + desc_bytes);
        std::memcpy(raw.data() + mem_dir_off, &dir, sizeof(dir));

        crashpad::StringFile scrubbed;
        ASSERT_TRUE(ScrubRawMinidumpString(raw, &scrubbed));
        EXPECT_FALSE(absl::StrContains(scrubbed.string(), "jane_doe"));
        EXPECT_FALSE(absl::StrContains(scrubbed.string(), kHeap8));
        EXPECT_TRUE(absl::StrContains(scrubbed.string(), kModule8));

        // 2 surviving regions (trimmed stack + module global) with 8-byte aligned MemoryList
        // header.
        VerifyBreakpadAcceptsMinidump(scrubbed.string(), /*expected_memory_regions=*/2);
        auto out_mem_loc = FindStreamLocation(scrubbed.string(),
                                              crashpad::kMinidumpStreamTypeMemoryList, nullptr);
        ASSERT_TRUE(out_mem_loc.has_value());
        EXPECT_EQ(out_mem_loc->DataSize, 8U + 2U * sizeof(MINIDUMP_MEMORY_DESCRIPTOR));

        MINIDUMP_MEMORY_DESCRIPTOR stack_desc{};
        std::memcpy(&stack_desc, scrubbed.string().data() + out_mem_loc->Rva + 8U,
                    sizeof(stack_desc));
        EXPECT_EQ(stack_desc.StartOfMemoryRange, kMainBase);
        EXPECT_EQ(stack_desc.Memory.DataSize, 0x180U);
    }
}

TEST(MinidumpScrubberTest, HandlesEmptyEnvSingleArgNonAsciiStringsAndLargeEnvPointerTable) {
    // 1. argc=1 with empty env (`env -i`): only 1 string (`argv[0]`) at stack top.
    //    - With valid frame pointers: FindRootFrameEndOffset fallback trims above root frame.
    //    - Without frame pointers: num_strings < 2 pins no-trim behavior so active frames stay
    //    safe.
    for (const bool valid_fp : {true, false}) {
        crashpad::test::TestProcessSnapshot snap;
        InitProcessSnapshot(&snap, crashpad::kCPUArchitectureX86_64,
                            crashpad::SystemSnapshot::kOperatingSystemMacOSX);
        auto exe_mod = std::make_unique<crashpad::test::TestModuleSnapshot>();
        exe_mod->SetName("qemu-system-aarch64");
        exe_mod->SetAddressAndSize(0x400000ULL, 0x10000ULL);
        snap.AddModule(std::move(exe_mod));

        constexpr uint64_t kBase = 0x7fffffffe000ULL;
        std::vector<uint8_t> stack(0x280U, 0U);
        constexpr std::string_view kActive = "ENV_I_ACTIVE_FRAME_DATA";
        std::memcpy(stack.data() + 0x50U, kActive.data(), kActive.size());
        uint64_t rbp = kBase + 0x80ULL;
        if (valid_fp) {
            WriteU64Le(&stack, 0x080U, kBase + 0x120ULL);
            WriteU64Le(&stack, 0x088U, 0x401200ULL);
            WriteU64Le(&stack, 0x120U, 0ULL);
            WriteU64Le(&stack, 0x128U, 0x401000ULL);
        } else {
            WriteU64Le(&stack, 0x080U, 0ULL);
            WriteU64Le(&stack, 0x088U, 0xdeadbeefULL);
        }

        constexpr std::string_view kOnlyArg0 = "/Users/env_i_user/Sdk/emulator/qemu-system-aarch64";
        std::memcpy(stack.data() + 0x200U, kOnlyArg0.data(), kOnlyArg0.size());
        WriteU64Le(&stack, 0x180U, 1ULL);
        WriteU64Le(&stack, 0x188U, kBase + 0x200ULL);
        WriteU64Le(&stack, 0x190U, 0ULL);
        WriteU64Le(&stack, 0x198U, 0ULL);

        auto th = std::make_unique<crashpad::test::TestThreadSnapshot>();
        th->SetThreadID(11ULL);
        SetStackRegisters(th->MutableContext(), crashpad::kCPUArchitectureX86_64, kBase + 0x30ULL,
                          rbp);
        th->SetStack(std::make_unique<BufferMemorySnapshot>(kBase, std::move(stack)));
        snap.AddThread(std::move(th));

        crashpad::StringFile scrubbed;
        ASSERT_TRUE(WriteAndScrubMinidump(&snap, &scrubbed));
        EXPECT_TRUE(absl::StrContains(scrubbed.string(), kActive));
        if (valid_fp) {
            EXPECT_FALSE(absl::StrContains(scrubbed.string(), "env_i_user"));
        } else {
            EXPECT_TRUE(absl::StrContains(scrubbed.string(), "env_i_user"));
        }
    }

    // 2. Non-ASCII argv/env strings (including an all-non-ASCII argv element) +
    // 3. Env pointer table larger than the 16 KiB search window (2,200 pointers = 17,600 bytes).
    for (const bool valid_fp : {false, true}) {
        crashpad::test::TestProcessSnapshot snap;
        InitProcessSnapshot(&snap, crashpad::kCPUArchitectureX86_64,
                            crashpad::SystemSnapshot::kOperatingSystemLinux);
        snap.SetProcessID(6060);
        auto exe_mod = std::make_unique<crashpad::test::TestModuleSnapshot>();
        exe_mod->SetName("qemu-system-x86_64");
        exe_mod->SetAddressAndSize(0x400000ULL, 0x10000ULL);
        snap.AddModule(std::move(exe_mod));

        constexpr uint64_t kBase = 0x7ffffffea000ULL;
        constexpr size_t kEnvCount = 2200U;  // 2200 * 8 = 17,600 B > kMaxArgEnvPointerScan (16 KiB)
        constexpr size_t kTableOff = 0x200U;
        const size_t strings_off =
                kTableOff + (1U + 3U + 1U + kEnvCount + 1U) * sizeof(uint64_t) + 32U;

        std::vector<uint8_t> stack(strings_off + 512U, 0U);
        constexpr std::string_view kCaller = "LARGE_ENV_CALLER_FRAME_OK";
        std::memcpy(stack.data() + 0x120U, kCaller.data(), kCaller.size());
        uint64_t rbp = kBase + 0x80ULL;
        if (valid_fp) {
            WriteU64Le(&stack, 0x080U, kBase + 0x160ULL);
            WriteU64Le(&stack, 0x088U, 0x401200ULL);
            WriteU64Le(&stack, 0x160U, 0ULL);
            WriteU64Le(&stack, 0x168U, 0x401000ULL);
        }

        size_t cur = strings_off;
        auto put_str = [&](std::string_view s) {
            const uint64_t addr = kBase + cur;
            std::memcpy(stack.data() + cur, s.data(), s.size());
            stack[cur + s.size()] = 0U;
            cur += s.size() + 1U;
            return addr;
        };
        const uint64_t a0 = put_str("/home/测试_🚀_é/Sdk/emulator/qemu-system-x86_64");
        const uint64_t a1 = put_str("-avd");
        const uint64_t a2 = put_str("测试_🚀_é");  // All-non-ASCII argv element.
        const uint64_t e0 = put_str("HOME=/home/测试_🚀_é");
        const uint64_t e1 = put_str("SECRET_TOKEN=large_env_table_secret_val");
        stack.resize((cur + 8U) & ~size_t{7}, 0U);

        size_t p = kTableOff;
        WriteU64Le(&stack, p, 3ULL);
        p += 8U;
        WriteU64Le(&stack, p, a0);
        p += 8U;
        WriteU64Le(&stack, p, a1);
        p += 8U;
        WriteU64Le(&stack, p, a2);
        p += 8U;
        WriteU64Le(&stack, p, 0ULL);
        p += 8U;
        for (size_t i = 0; i < kEnvCount; ++i) {
            WriteU64Le(&stack, p, (i & 1U) == 0 ? e0 : e1);
            p += 8U;
        }
        WriteU64Le(&stack, p, 0ULL);

        auto th = std::make_unique<crashpad::test::TestThreadSnapshot>();
        th->SetThreadID(6060ULL);
        SetStackRegisters(th->MutableContext(), crashpad::kCPUArchitectureX86_64, kBase + 0x40ULL,
                          rbp);
        th->SetStack(std::make_unique<BufferMemorySnapshot>(kBase, std::move(stack)));
        snap.AddThread(std::move(th));

        crashpad::StringFile scrubbed;
        ASSERT_TRUE(WriteAndScrubMinidump(&snap, &scrubbed));
        EXPECT_FALSE(absl::StrContains(scrubbed.string(), "测试_🚀_é"));
        EXPECT_FALSE(absl::StrContains(scrubbed.string(), "large_env_table_secret_val"));
        EXPECT_TRUE(absl::StrContains(scrubbed.string(), kCaller));

        crashpad::ProcessSnapshotMinidump parsed;
        ASSERT_TRUE(parsed.Initialize(&scrubbed));
        ASSERT_EQ(parsed.Threads().size(), 1U);
        // Without fp, string_area_off scrubs all strings; with fp, root frame walk trims table too.
        EXPECT_EQ(parsed.Threads()[0]->Stack()->Size(), valid_fp ? 0x170U : strings_off);
    }
}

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

    MINIDUMP_SYSTEM_INFO valid_sys{};
    valid_sys.ProcessorArchitecture = crashpad::kMinidumpCPUArchitectureAMD64;
    valid_sys.PlatformId = crashpad::kMinidumpOSLinux;
    const RawStreamSpec valid_sys_spec{
        crashpad::kMinidumpStreamTypeSystemInfo,
        std::string(reinterpret_cast<const char*>(&valid_sys), sizeof(valid_sys)),
        std::nullopt,
        std::nullopt,
    };

    // Sanity-check: valid SystemInfo + valid empty ThreadList / MemoryList passes, so the
    // subsequent truncated ThreadList case exercises that stream's own bounds checks rather
    // than failing early in ParseSystemInfoStream.
    const uint32_t zero_count = 0U;
    for (const uint32_t os_dep_stream :
         {static_cast<uint32_t>(crashpad::kMinidumpStreamTypeThreadList),
          static_cast<uint32_t>(crashpad::kMinidumpStreamTypeMemoryList)}) {
        crashpad::StringFile valid_empty;
        valid_empty.SetString(make_minidump_from_specs({
            valid_sys_spec,
            {os_dep_stream, std::string(reinterpret_cast<const char*>(&zero_count), 4U),
             std::nullopt, std::nullopt},
        }));
        EXPECT_TRUE(ScrubMinidumpPii(&valid_empty, &scrubbed)) << "stream_type=" << os_dep_stream;
    }
    // Missing SystemInfo when ThreadList or MemoryList is present must also fail closed.
    {
        crashpad::StringFile no_sys;
        no_sys.SetString(make_minidump_from_specs(
                {{crashpad::kMinidumpStreamTypeThreadList,
                  std::string(reinterpret_cast<const char*>(&zero_count), 4U), std::nullopt,
                  std::nullopt}}));
        EXPECT_FALSE(ScrubMinidumpPii(&no_sys, &scrubbed));
    }

    // Truncated streams must fail closed inside each stream's own parser.
    for (const uint32_t truncated_stream : {
             static_cast<uint32_t>(crashpad::kMinidumpStreamTypeCrashpadInfo),
             static_cast<uint32_t>(crashpad::kMinidumpStreamTypeSystemInfo),
             static_cast<uint32_t>(crashpad::kMinidumpStreamTypeMiscInfo),
             static_cast<uint32_t>(crashpad::kMinidumpStreamTypeModuleList),
             static_cast<uint32_t>(crashpad::kMinidumpStreamTypeUnloadedModuleList),
             static_cast<uint32_t>(crashpad::kMinidumpStreamTypeThreadList),
             static_cast<uint32_t>(crashpad::kMinidumpStreamTypeMemoryList),
         }) {
        std::vector<RawStreamSpec> specs;
        if (truncated_stream == crashpad::kMinidumpStreamTypeThreadList ||
            truncated_stream == crashpad::kMinidumpStreamTypeMemoryList) {
            specs.push_back(valid_sys_spec);
        }
        specs.push_back({truncated_stream, "xx", std::nullopt, 2U});
        crashpad::StringFile f;
        f.SetString(make_minidump_from_specs(specs));
        EXPECT_FALSE(ScrubMinidumpPii(&f, &scrubbed)) << "stream_type=" << truncated_stream;
    }

    // MemoryListStream header past EOF or descriptor count exceeding stream/file bounds must fail
    // closed.
    {
        crashpad::StringFile oob_mem_hdr;
        oob_mem_hdr.SetString(make_minidump_from_specs({
            valid_sys_spec,
            {crashpad::kMinidumpStreamTypeMemoryList,
             std::string(reinterpret_cast<const char*>(&zero_count), 4U), 0xFFFFFF00U, 20U},
        }));
        EXPECT_FALSE(ScrubMinidumpPii(&oob_mem_hdr, &scrubbed));

        const uint32_t oversized_count = 4U;
        crashpad::StringFile count_exceeds_stream;
        count_exceeds_stream.SetString(make_minidump_from_specs({
            valid_sys_spec,
            {crashpad::kMinidumpStreamTypeMemoryList,
             std::string(reinterpret_cast<const char*>(&oversized_count), 4U), std::nullopt, 4U},
        }));
        EXPECT_FALSE(ScrubMinidumpPii(&count_exceeds_stream, &scrubbed));

        crashpad::StringFile count_exceeds_file;
        count_exceeds_file.SetString(make_minidump_from_specs({
            valid_sys_spec,
            {crashpad::kMinidumpStreamTypeMemoryList,
             std::string(reinterpret_cast<const char*>(&oversized_count), 4U), std::nullopt,
             static_cast<uint32_t>(4U + oversized_count * sizeof(MINIDUMP_MEMORY_DESCRIPTOR))},
        }));
        EXPECT_FALSE(ScrubMinidumpPii(&count_exceeds_file, &scrubbed));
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
    // (with CodeView), UnloadedModuleList, ThreadList (with stack), and MemoryList,
    // plus short PII annotations that expand when sanitized ("<redacted>" > "/a/b").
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

    auto th = std::make_unique<crashpad::test::TestThreadSnapshot>();
    th->SetThreadID(100ULL);
    SetStackRegisters(th->MutableContext(), crashpad::kCPUArchitectureX86_64, 0x70000020ULL, 0ULL);
    th->SetStack(
            std::make_unique<BufferMemorySnapshot>(0x70000000ULL, std::vector<uint8_t>(64U, 0U)));
    snapshot.AddThread(std::move(th));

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
    const auto th_loc =
            FindStreamLocation(valid_base, crashpad::kMinidumpStreamTypeThreadList, nullptr);
    ASSERT_TRUE(cp_loc && mod_loc && umod_loc && th_loc);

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

    // 5. Thread stack RVA past EOF (with valid SystemInfoStream).
    expect_mutation_rejected([&](std::string* d) {
        const size_t th0_off = th_loc->Rva + sizeof(uint32_t);
        MINIDUMP_THREAD t{};
        std::memcpy(&t, d->data() + th0_off, sizeof(t));
        t.Stack.Memory.Rva = 0xFFFFFF00U;
        std::memcpy(d->data() + th0_off, &t, sizeof(t));
    });

    // 6. Malformed MINIDUMP_MEMORY_DESCRIPTOR entries: Rva == 0 (with DataSize > 0), Rva past EOF,
    //    DataSize exceeding file bounds, and StartOfMemoryRange + DataSize uint64 overflow.
    const auto mem_loc =
            FindStreamLocation(valid_base, crashpad::kMinidumpStreamTypeMemoryList, nullptr);
    ASSERT_TRUE(mem_loc.has_value());
    const size_t desc0_off = mem_loc->Rva + sizeof(uint32_t);
    expect_mutation_rejected([&](std::string* d) {
        MINIDUMP_MEMORY_DESCRIPTOR desc{};
        std::memcpy(&desc, d->data() + desc0_off, sizeof(desc));
        desc.Memory.Rva = 0U;
        std::memcpy(d->data() + desc0_off, &desc, sizeof(desc));
    });
    expect_mutation_rejected([&](std::string* d) {
        MINIDUMP_MEMORY_DESCRIPTOR desc{};
        std::memcpy(&desc, d->data() + desc0_off, sizeof(desc));
        desc.Memory.Rva = 0xFFFFFF00U;
        std::memcpy(d->data() + desc0_off, &desc, sizeof(desc));
    });
    expect_mutation_rejected([&](std::string* d) {
        MINIDUMP_MEMORY_DESCRIPTOR desc{};
        std::memcpy(&desc, d->data() + desc0_off, sizeof(desc));
        desc.Memory.DataSize = static_cast<uint32_t>(d->size() + 64U);
        std::memcpy(d->data() + desc0_off, &desc, sizeof(desc));
    });
    expect_mutation_rejected([&](std::string* d) {
        MINIDUMP_MEMORY_DESCRIPTOR desc{};
        std::memcpy(&desc, d->data() + desc0_off, sizeof(desc));
        desc.StartOfMemoryRange = std::numeric_limits<uint64_t>::max() - 4ULL;
        desc.Memory.DataSize = 16U;
        std::memcpy(d->data() + desc0_off, &desc, sizeof(desc));
    });

    // 7. DataSize == 0 descriptors in MemoryListStream are skipped and compacted cleanly so
    //    Breakpad's MinidumpMemoryList::Read() accepts the scrubbed minidump (both 4-byte and
    //    8-byte aligned MemoryList headers).
    for (const size_t hdr_bytes : {size_t{4}, size_t{8}}) {
        std::string with_empty_desc = valid_base;
        size_t mem_dir_off = 0;
        const auto cur_loc = FindStreamLocation(
                with_empty_desc, crashpad::kMinidumpStreamTypeMemoryList, &mem_dir_off);
        ASSERT_TRUE(cur_loc.has_value());
        uint32_t orig_count = 0;
        std::memcpy(&orig_count, with_empty_desc.data() + cur_loc->Rva, sizeof(orig_count));
        ASSERT_EQ(orig_count, 1U);

        MINIDUMP_MEMORY_DESCRIPTOR stack_desc{};
        std::memcpy(&stack_desc, with_empty_desc.data() + cur_loc->Rva + sizeof(uint32_t),
                    sizeof(stack_desc));
        MINIDUMP_MEMORY_DESCRIPTOR zero_size_desc{};
        zero_size_desc.StartOfMemoryRange = 0x60000000ULL;
        zero_size_desc.Memory.DataSize = 0U;
        zero_size_desc.Memory.Rva = 0U;

        while ((with_empty_desc.size() & 7U) != 0) {
            with_empty_desc.push_back('\0');
        }
        const auto new_rva = static_cast<RVA>(with_empty_desc.size());
        const uint32_t new_count = 2U;
        const uint32_t zero_pad = 0U;
        with_empty_desc.append(reinterpret_cast<const char*>(&new_count), sizeof(new_count));
        if (hdr_bytes == 8U) {
            with_empty_desc.append(reinterpret_cast<const char*>(&zero_pad), sizeof(zero_pad));
        }
        with_empty_desc.append(reinterpret_cast<const char*>(&zero_size_desc),
                               sizeof(zero_size_desc));
        with_empty_desc.append(reinterpret_cast<const char*>(&stack_desc), sizeof(stack_desc));

        MINIDUMP_DIRECTORY dir{};
        std::memcpy(&dir, with_empty_desc.data() + mem_dir_off, sizeof(dir));
        dir.Location.Rva = new_rva;
        dir.Location.DataSize =
                static_cast<uint32_t>(hdr_bytes + new_count * sizeof(MINIDUMP_MEMORY_DESCRIPTOR));
        std::memcpy(with_empty_desc.data() + mem_dir_off, &dir, sizeof(dir));

        crashpad::StringFile compacted;
        ASSERT_TRUE(ScrubRawMinidumpString(with_empty_desc, &compacted))
                << "hdr_bytes=" << hdr_bytes;
        VerifyBreakpadAcceptsMinidump(compacted.string(), /*expected_memory_regions=*/1);

        const auto out_loc = FindStreamLocation(compacted.string(),
                                                crashpad::kMinidumpStreamTypeMemoryList, nullptr);
        ASSERT_TRUE(out_loc.has_value());
        EXPECT_EQ(out_loc->DataSize, hdr_bytes + sizeof(MINIDUMP_MEMORY_DESCRIPTOR));
    }
}

}  // namespace
}  // namespace android::crashreport
