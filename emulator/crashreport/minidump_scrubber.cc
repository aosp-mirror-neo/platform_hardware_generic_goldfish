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

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <string>
#include <string_view>

#include "absl/strings/ascii.h"
#include "absl/strings/match.h"

#include "android/base/system.h"
#include "android/crashreport/log_sanitizer.h"
#include "client/annotation.h"
#include "minidump/minidump_extensions.h"

namespace android::crashreport {
namespace {

constexpr size_t kReadChunkBytes = size_t{64} * 1024;
constexpr size_t kMinCrashpadInfoV1Bytes = offsetof(crashpad::MinidumpCrashpadInfo, reserved);

bool HasBounds(size_t buf_size, uint64_t offset, uint64_t size) {
    return offset <= buf_size && size <= buf_size - offset;
}

template <typename T>
bool ReadPod(const std::string& buf, uint64_t offset, T* out) {
    if (!HasBounds(buf.size(), offset, sizeof(T))) {
        return false;
    }
    std::memcpy(out, buf.data() + offset, sizeof(T));
    return true;
}

template <typename T>
void WritePod(std::string* buf, uint64_t offset, const T& val) {
    std::memcpy(buf->data() + offset, &val, sizeof(T));
}

bool AlignBufferTo4(std::string* dmp) {
    const size_t pad = (4U - (dmp->size() & 3U)) & 3U;
    if (dmp->size() + pad > std::numeric_limits<RVA>::max()) {
        return false;
    }
    dmp->append(pad, '\0');
    return true;
}

void ScrubMinidumpTextValue(std::string* dmp, uint64_t rva_field_offset, RVA value_rva,
                            bool nul_terminated) {
    if (value_rva == 0) {
        return;
    }
    uint32_t orig_len = 0;
    if (!ReadPod(*dmp, value_rva, &orig_len)) {
        return;
    }
    const size_t nul_bytes = nul_terminated ? 1U : 0U;
    const uint64_t payload_offset = static_cast<uint64_t>(value_rva) + sizeof(uint32_t);
    if (!HasBounds(dmp->size(), payload_offset, static_cast<uint64_t>(orig_len) + nul_bytes)) {
        return;
    }

    const std::string_view raw(dmp->data() + payload_offset, orig_len);
    const std::string sanitized = SanitizeLogMessageForCrashAnnotation(raw);
    if (sanitized == raw) {
        return;
    }

    // Zero the entire original payload (plus trailing NUL when present) so no PII bytes remain.
    std::memset(dmp->data() + payload_offset, 0, static_cast<size_t>(orig_len) + nul_bytes);

    if (sanitized.size() <= orig_len) {
        const auto new_len = static_cast<uint32_t>(sanitized.size());
        WritePod(dmp, value_rva, new_len);
        std::memcpy(dmp->data() + payload_offset, sanitized.data(), sanitized.size());
        return;
    }

    const uint32_t zero_len = 0;
    WritePod(dmp, value_rva, zero_len);
    if (!AlignBufferTo4(dmp)) {
        return;
    }
    const uint64_t appended_total = sizeof(uint32_t) + sanitized.size() + nul_bytes;
    if (dmp->size() + appended_total > std::numeric_limits<RVA>::max() ||
        sanitized.size() > std::numeric_limits<uint32_t>::max()) {
        return;
    }
    const auto new_rva = static_cast<RVA>(dmp->size());
    const auto new_len = static_cast<uint32_t>(sanitized.size());
    dmp->append(reinterpret_cast<const char*>(&new_len), sizeof(new_len));
    dmp->append(sanitized);
    if (nul_terminated) {
        dmp->push_back('\0');
    }
    WritePod(dmp, rva_field_offset, new_rva);
}

void ScrubListAnnotations(std::string* dmp, const MINIDUMP_LOCATION_DESCRIPTOR& loc) {
    if (loc.Rva == 0 || loc.DataSize < sizeof(uint32_t)) {
        return;
    }
    uint32_t count = 0;
    if (!ReadPod(*dmp, loc.Rva, &count)) {
        return;
    }
    const uint64_t children_offset = static_cast<uint64_t>(loc.Rva) + sizeof(uint32_t);
    const uint64_t children_bytes = static_cast<uint64_t>(count) * sizeof(RVA);
    if (loc.DataSize < sizeof(uint32_t) + children_bytes ||
        !HasBounds(dmp->size(), children_offset, children_bytes)) {
        return;
    }
    for (uint32_t i = 0; i < count; ++i) {
        const uint64_t rva_off = children_offset + i * sizeof(RVA);
        RVA str_rva = 0;
        if (!ReadPod(*dmp, rva_off, &str_rva)) {
            continue;
        }
        ScrubMinidumpTextValue(dmp, rva_off, str_rva, /*nul_terminated=*/true);
    }
}

void ScrubSimpleStringDictionary(std::string* dmp, const MINIDUMP_LOCATION_DESCRIPTOR& loc) {
    if (loc.Rva == 0 || loc.DataSize < sizeof(uint32_t)) {
        return;
    }
    uint32_t count = 0;
    if (!ReadPod(*dmp, loc.Rva, &count)) {
        return;
    }
    const uint64_t entries_offset = static_cast<uint64_t>(loc.Rva) + sizeof(uint32_t);
    const uint64_t entries_bytes =
            static_cast<uint64_t>(count) * sizeof(crashpad::MinidumpSimpleStringDictionaryEntry);
    if (loc.DataSize < sizeof(uint32_t) + entries_bytes ||
        !HasBounds(dmp->size(), entries_offset, entries_bytes)) {
        return;
    }
    for (uint32_t i = 0; i < count; ++i) {
        const uint64_t entry_off =
                entries_offset + i * sizeof(crashpad::MinidumpSimpleStringDictionaryEntry);
        crashpad::MinidumpSimpleStringDictionaryEntry entry{};
        if (!ReadPod(*dmp, entry_off, &entry)) {
            continue;
        }
        ScrubMinidumpTextValue(
                dmp, entry_off + offsetof(crashpad::MinidumpSimpleStringDictionaryEntry, value),
                entry.value, /*nul_terminated=*/true);
    }
}

void ScrubAnnotationObjectList(std::string* dmp, const MINIDUMP_LOCATION_DESCRIPTOR& loc) {
    if (loc.Rva == 0 || loc.DataSize < sizeof(uint32_t)) {
        return;
    }
    uint32_t count = 0;
    if (!ReadPod(*dmp, loc.Rva, &count)) {
        return;
    }
    const uint64_t objs_offset = static_cast<uint64_t>(loc.Rva) + sizeof(uint32_t);
    const uint64_t objs_bytes = static_cast<uint64_t>(count) * sizeof(crashpad::MinidumpAnnotation);
    if (loc.DataSize < sizeof(uint32_t) + objs_bytes ||
        !HasBounds(dmp->size(), objs_offset, objs_bytes)) {
        return;
    }

    constexpr uint16_t kStringType = static_cast<uint16_t>(crashpad::Annotation::Type::kString);
    for (uint32_t i = 0; i < count; ++i) {
        const uint64_t ann_off = objs_offset + i * sizeof(crashpad::MinidumpAnnotation);
        crashpad::MinidumpAnnotation ann{};
        if (!ReadPod(*dmp, ann_off, &ann) || ann.type != kStringType) {
            continue;
        }
        ScrubMinidumpTextValue(dmp, ann_off + offsetof(crashpad::MinidumpAnnotation, value),
                               ann.value, /*nul_terminated=*/false);
    }
}

void ScrubCrashpadInfoStream(std::string* dmp, const MINIDUMP_LOCATION_DESCRIPTOR& stream_loc) {
    if (stream_loc.Rva == 0 || stream_loc.DataSize < kMinCrashpadInfoV1Bytes ||
        !HasBounds(dmp->size(), stream_loc.Rva, stream_loc.DataSize)) {
        return;
    }
    uint32_t version = 0;
    if (!ReadPod(*dmp, stream_loc.Rva, &version) || version < 1U) {
        return;
    }
    MINIDUMP_LOCATION_DESCRIPTOR simple_loc{};
    MINIDUMP_LOCATION_DESCRIPTOR module_list_loc{};
    if (!ReadPod(*dmp,
                 stream_loc.Rva + offsetof(crashpad::MinidumpCrashpadInfo, simple_annotations),
                 &simple_loc) ||
        !ReadPod(*dmp, stream_loc.Rva + offsetof(crashpad::MinidumpCrashpadInfo, module_list),
                 &module_list_loc)) {
        return;
    }
    ScrubSimpleStringDictionary(dmp, simple_loc);

    if (module_list_loc.Rva == 0 || module_list_loc.DataSize < sizeof(uint32_t)) {
        return;
    }
    uint32_t mod_count = 0;
    if (!ReadPod(*dmp, module_list_loc.Rva, &mod_count)) {
        return;
    }
    const uint64_t links_offset = static_cast<uint64_t>(module_list_loc.Rva) + sizeof(uint32_t);
    const uint64_t links_bytes =
            static_cast<uint64_t>(mod_count) * sizeof(crashpad::MinidumpModuleCrashpadInfoLink);
    if (module_list_loc.DataSize < sizeof(uint32_t) + links_bytes ||
        !HasBounds(dmp->size(), links_offset, links_bytes)) {
        return;
    }

    for (uint32_t i = 0; i < mod_count; ++i) {
        crashpad::MinidumpModuleCrashpadInfoLink link{};
        if (!ReadPod(*dmp, links_offset + i * sizeof(link), &link)) {
            continue;
        }
        if (link.location.Rva == 0 ||
            link.location.DataSize < sizeof(crashpad::MinidumpModuleCrashpadInfo) ||
            !HasBounds(dmp->size(), link.location.Rva,
                       sizeof(crashpad::MinidumpModuleCrashpadInfo))) {
            continue;
        }
        crashpad::MinidumpModuleCrashpadInfo mod_info{};
        if (!ReadPod(*dmp, link.location.Rva, &mod_info) || mod_info.version < 1U) {
            continue;
        }
        ScrubListAnnotations(dmp, mod_info.list_annotations);
        ScrubSimpleStringDictionary(dmp, mod_info.simple_annotations);
        ScrubAnnotationObjectList(dmp, mod_info.annotation_objects);
    }
}

bool ReadEntireStream(crashpad::FileReaderInterface* reader, std::string* out) {
    if (reader == nullptr || !reader->SeekSet(0)) {
        return false;
    }
    out->clear();
    char chunk[kReadChunkBytes];
    while (true) {
        const crashpad::FileOperationResult n = reader->Read(chunk, sizeof(chunk));
        if (n < 0) {
            return false;
        }
        if (n == 0) {
            break;
        }
        out->append(chunk, static_cast<size_t>(n));
    }
    return true;
}

}  // namespace

bool ShouldScrubCrashPii() {
    const std::string raw = android::base::System::Get()->EnvGet(kScrubCrashPiiEnvVar);
    const std::string_view val = absl::StripAsciiWhitespace(raw);
    if (val.empty()) {
        return true;
    }
    return !(val == "0" || absl::EqualsIgnoreCase(val, "false") ||
             absl::EqualsIgnoreCase(val, "no") || absl::EqualsIgnoreCase(val, "off"));
}

bool ScrubMinidumpPii(crashpad::FileReaderInterface* reader, crashpad::StringFile* sanitized_out) {
    if (sanitized_out == nullptr) {
        return false;
    }
    std::string dmp;
    if (!ReadEntireStream(reader, &dmp)) {
        return false;
    }

    MINIDUMP_HEADER header{};
    if (!ReadPod(dmp, 0, &header) || header.Signature != MINIDUMP_SIGNATURE) {
        return false;
    }

    const uint64_t dir_bytes =
            static_cast<uint64_t>(header.NumberOfStreams) * sizeof(MINIDUMP_DIRECTORY);
    if (!HasBounds(dmp.size(), header.StreamDirectoryRva, dir_bytes)) {
        return false;
    }

    for (uint32_t i = 0; i < header.NumberOfStreams; ++i) {
        MINIDUMP_DIRECTORY entry{};
        if (!ReadPod(dmp, header.StreamDirectoryRva + i * sizeof(entry), &entry)) {
            return false;
        }
        if (entry.StreamType == crashpad::kMinidumpStreamTypeCrashpadInfo) {
            ScrubCrashpadInfoStream(&dmp, entry.Location);
        }
    }

    sanitized_out->SetString(dmp);
    return sanitized_out->SeekSet(0);
}

}  // namespace android::crashreport
