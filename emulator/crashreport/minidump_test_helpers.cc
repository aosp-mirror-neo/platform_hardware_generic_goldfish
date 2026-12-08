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

#include "emulator/crashreport/minidump_test_helpers.h"

#include <cstdint>
#include <cstdio>
#include <memory>

#include "client/annotation.h"
#include "minidump/minidump_file_writer.h"
#include "snapshot/annotation_snapshot.h"
#include "snapshot/test/test_module_snapshot.h"
#include "snapshot/test/test_process_snapshot.h"
#include "snapshot/test/test_system_snapshot.h"
#include "util/file/file_writer.h"
#include "util/file/string_file.h"

// clang-format off
#include "emulator/crashreport/undef_crashpad_logging_macros.h"
// clang-format on

#include <gtest/gtest.h>

namespace android::crashreport::testing {

std::string BuildTestMinidumpBytes(
        const std::map<std::string, std::string>& process_annotations,
        const std::vector<std::pair<std::string, std::string>>& module_string_annotations) {
    crashpad::test::TestProcessSnapshot process_snapshot;
    auto sys = std::make_unique<crashpad::test::TestSystemSnapshot>();
    sys->SetCPUArchitecture(crashpad::kCPUArchitectureX86_64);
    sys->SetOperatingSystem(crashpad::SystemSnapshot::kOperatingSystemLinux);
    process_snapshot.SetSystem(std::move(sys));
    process_snapshot.SetAnnotationsSimpleMap(process_annotations);

    auto mod = std::make_unique<crashpad::test::TestModuleSnapshot>();
    mod->SetName("qemu-system-x86_64");
    mod->SetAddressAndSize(0x400000ULL, 0x10000ULL);
    std::vector<crashpad::AnnotationSnapshot> objects;
    objects.reserve(module_string_annotations.size());
    for (const auto& [key, val] : module_string_annotations) {
        objects.emplace_back(key, static_cast<uint16_t>(crashpad::Annotation::Type::kString),
                             std::vector<uint8_t>(val.begin(), val.end()));
    }
    mod->SetAnnotationObjects(objects);
    process_snapshot.AddModule(std::move(mod));

    crashpad::MinidumpFileWriter writer;
    writer.InitializeFromSnapshot(&process_snapshot);
    crashpad::StringFile minidump;
    EXPECT_TRUE(writer.WriteEverything(&minidump));
    return minidump.string();
}

crashpad::UUID AddReportBytesToDatabase(crashpad::CrashReportDatabase* db,
                                        std::string_view payload) {
    return AddSizedReportBytesToDatabase(db, payload, payload.size());
}

crashpad::UUID AddSizedReportBytesToDatabase(crashpad::CrashReportDatabase* db,
                                             std::string_view payload, size_t total_size_bytes) {
    std::unique_ptr<crashpad::CrashReportDatabase::NewReport> new_report;
    EXPECT_EQ(db->PrepareNewCrashReport(&new_report), crashpad::CrashReportDatabase::kNoError);
    EXPECT_TRUE(new_report->Writer()->Write(payload.data(), payload.size()));
    if (total_size_bytes > payload.size()) {
        const auto last_byte_offset = static_cast<crashpad::FileOffset>(total_size_bytes - 1U);
        EXPECT_EQ(new_report->Writer()->Seek(last_byte_offset, SEEK_SET), last_byte_offset);
        constexpr char kZero = '\0';
        EXPECT_TRUE(new_report->Writer()->Write(&kZero, 1U));
    }
    crashpad::UUID uuid;
    EXPECT_EQ(db->FinishedWritingCrashReport(std::move(new_report), &uuid),
              crashpad::CrashReportDatabase::kNoError);
    return uuid;
}

}  // namespace android::crashreport::testing
