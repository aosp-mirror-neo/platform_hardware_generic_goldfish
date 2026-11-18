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
#include "minidump/minidump_context.h"
#include "minidump/minidump_extensions.h"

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

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "absl/log/log.h"
#include "absl/strings/ascii.h"
#include "absl/strings/match.h"

#include "android/base/system.h"
#include "android/crashreport/log_sanitizer.h"
#include "goldfish/storage/storage_capacity.h"

namespace android::crashreport {
namespace {

using ::android::base::StorageCapacity;
using ::android::base::operator""_KiB;

constexpr StorageCapacity kReadChunkSize = 64_KiB;
constexpr size_t kMinCrashpadInfoV1Bytes = offsetof(crashpad::MinidumpCrashpadInfo, reserved);
constexpr size_t kMaxFramePointerHops = 4096U;
constexpr size_t kMaxStackTopZeroPadBytes = 64U;
constexpr StorageCapacity kMaxMacStackTopZeroPad = 64_KiB;
constexpr size_t kMaxInterStringNulBytes = 64U;
constexpr size_t kMinExecStackHeadroomBytes = 32U;
constexpr size_t kMinExecStringBytesWithoutEquals = 32U;
constexpr uint64_t kMaxExecVectorEntries = 4096ULL;
constexpr size_t kMemoryListAlignedHeaderBytes = 8U;
constexpr uint8_t kFirstPrintableAscii = 0x20U;
constexpr uint8_t kAsciiDel = 0x7FU;
constexpr StorageCapacity kMaxArgEnvPointerScan = 16_KiB;

struct AddressRange {
    uint64_t start = 0;
    uint64_t end = 0;
};

struct IndexedStream {
    MINIDUMP_LOCATION_DESCRIPTOR location{};
    uint64_t dir_entry_offset = 0;
};

struct StreamLocations {
    std::optional<IndexedStream> system_info;
    std::optional<IndexedStream> misc_info;
    std::optional<IndexedStream> crashpad_info;
    std::optional<IndexedStream> module_list;
    std::optional<IndexedStream> unloaded_module_list;
    std::optional<IndexedStream> thread_list;
    std::optional<IndexedStream> memory_list;
};

bool HasBounds(size_t buf_size, uint64_t offset, uint64_t size) {
    return offset <= buf_size && size <= buf_size - offset;
}

bool IsEmptyLocation(const MINIDUMP_LOCATION_DESCRIPTOR& loc) {
    return loc.Rva == 0 && loc.DataSize == 0;
}

bool IsPathSeparator(uint16_t unit) {
    return unit == '/' || unit == '\\';
}

bool IsAsciiAlphaUnit(uint16_t unit) {
    return unit < 0x80U && absl::ascii_isalpha(static_cast<unsigned char>(unit));
}

bool IsAddressInRanges(uint64_t addr, const std::vector<AddressRange>& ranges) {
    return std::ranges::any_of(
            ranges, [addr](const AddressRange& r) { return addr >= r.start && addr < r.end; });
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

uint16_t ReadU16Le(const char* ptr) {
    uint16_t val = 0;
    std::memcpy(&val, ptr, sizeof(val));
    return val;
}

// Minidump UTF-16 strings are little-endian, like every supported host.
static_assert(std::endian::native == std::endian::little);

bool AlignBufferTo4(std::string* dmp) {
    const size_t pad = (4U - (dmp->size() & 3U)) & 3U;
    if (dmp->size() + pad > std::numeric_limits<RVA>::max()) {
        return false;
    }
    dmp->append(pad, '\0');
    return true;
}

bool ScrubMinidumpTextValue(std::string* dmp, std::string_view context, uint64_t rva_field_offset,
                            RVA value_rva, bool nul_terminated) {
    if (value_rva == 0) {
        return true;
    }
    uint32_t orig_len = 0;
    if (!ReadPod(*dmp, value_rva, &orig_len)) {
        LOG(WARNING) << "Failed to scrub minidump " << context << ": string header at RVA 0x"
                     << std::hex << value_rva << std::dec << " exceeds file size " << dmp->size()
                     << "; rejecting minidump so unverified bytes are not uploaded.";
        return false;
    }
    const size_t nul_bytes = nul_terminated ? 1U : 0U;
    const uint64_t payload_offset = static_cast<uint64_t>(value_rva) + sizeof(uint32_t);
    if (!HasBounds(dmp->size(), payload_offset, static_cast<uint64_t>(orig_len) + nul_bytes)) {
        LOG(WARNING) << "Failed to scrub minidump " << context << ": string payload at RVA 0x"
                     << std::hex << value_rva << std::dec << " (length " << orig_len << " + "
                     << nul_bytes << " NUL byte) exceeds file size " << dmp->size()
                     << "; rejecting minidump so unverified bytes are not uploaded.";
        return false;
    }

    const std::string_view raw(dmp->data() + payload_offset, orig_len);
    const std::string sanitized = SanitizeLogMessageForCrashAnnotation(raw);
    if (sanitized == raw) {
        return true;
    }

    std::memset(dmp->data() + payload_offset, 0, static_cast<size_t>(orig_len) + nul_bytes);

    if (sanitized.size() <= orig_len) {
        const auto new_len = static_cast<uint32_t>(sanitized.size());
        WritePod(dmp, value_rva, new_len);
        std::memcpy(dmp->data() + payload_offset, sanitized.data(), sanitized.size());
        return true;
    }

    const uint32_t zero_len = 0;
    WritePod(dmp, value_rva, zero_len);
    if (!AlignBufferTo4(dmp)) {
        LOG(WARNING) << "Failed to scrub minidump " << context << ": minidump size " << dmp->size()
                     << " overflows 32-bit RVA alignment limit (" << std::numeric_limits<RVA>::max()
                     << "); rejecting minidump so unverified bytes are not uploaded.";
        return false;
    }
    const uint64_t appended_total = sizeof(uint32_t) + sanitized.size() + nul_bytes;
    if (dmp->size() + appended_total > std::numeric_limits<RVA>::max() ||
        sanitized.size() > std::numeric_limits<uint32_t>::max()) {
        LOG(WARNING) << "Failed to scrub minidump " << context << ": appending " << appended_total
                     << " sanitized bytes at offset " << dmp->size()
                     << " overflows 32-bit RVA limit (" << std::numeric_limits<RVA>::max()
                     << "); rejecting minidump so unverified bytes are not uploaded.";
        return false;
    }
    const auto new_rva = static_cast<RVA>(dmp->size());
    const auto new_len = static_cast<uint32_t>(sanitized.size());
    dmp->append(reinterpret_cast<const char*>(&new_len), sizeof(new_len));
    dmp->append(sanitized);
    if (nul_terminated) {
        dmp->push_back('\0');
    }
    WritePod(dmp, rva_field_offset, new_rva);
    return true;
}

bool ValidateCountedTableLocation(const std::string& dmp, std::string_view table_name,
                                  const MINIDUMP_LOCATION_DESCRIPTOR& loc, size_t entry_size,
                                  uint32_t* count_out, uint64_t* entries_off_out) {
    *count_out = 0;
    *entries_off_out = 0;
    if (IsEmptyLocation(loc)) {
        return true;
    }
    if (loc.Rva == 0 || loc.DataSize < sizeof(uint32_t) ||
        !HasBounds(dmp.size(), loc.Rva, loc.DataSize)) {
        LOG(WARNING) << "Failed to scrub minidump " << table_name << ": stream location RVA 0x"
                     << std::hex << loc.Rva << std::dec << " (size " << loc.DataSize
                     << ") is truncated or exceeds file size " << dmp.size()
                     << "; rejecting minidump so unverified bytes are not uploaded.";
        return false;
    }
    uint32_t count = 0;
    if (!ReadPod(dmp, loc.Rva, &count)) {
        return false;
    }
    const uint64_t entries_off = static_cast<uint64_t>(loc.Rva) + sizeof(uint32_t);
    const uint64_t entries_bytes = static_cast<uint64_t>(count) * entry_size;
    if (loc.DataSize < sizeof(uint32_t) + entries_bytes ||
        !HasBounds(dmp.size(), entries_off, entries_bytes)) {
        LOG(WARNING) << "Failed to scrub minidump " << table_name << ": " << count << " entries ("
                     << entries_bytes << " bytes) at RVA 0x" << std::hex << loc.Rva << std::dec
                     << " exceed descriptor size " << loc.DataSize << " or file size " << dmp.size()
                     << "; rejecting minidump so unverified bytes are not uploaded.";
        return false;
    }
    *count_out = count;
    *entries_off_out = entries_off;
    return true;
}

bool ScrubListAnnotations(std::string* dmp, const MINIDUMP_LOCATION_DESCRIPTOR& loc) {
    uint32_t count = 0;
    uint64_t children_offset = 0;
    if (!ValidateCountedTableLocation(*dmp, "CrashpadInfo.list_annotations", loc, sizeof(RVA),
                                      &count, &children_offset)) {
        return false;
    }
    for (uint32_t i = 0; i < count; ++i) {
        const uint64_t rva_off = children_offset + static_cast<uint64_t>(i) * sizeof(RVA);
        RVA str_rva = 0;
        if (!ReadPod(*dmp, rva_off, &str_rva) ||
            !ScrubMinidumpTextValue(dmp, "CrashpadInfo.list_annotations", rva_off, str_rva,
                                    /*nul_terminated=*/true)) {
            return false;
        }
    }
    return true;
}

bool ScrubSimpleStringDictionary(std::string* dmp, const MINIDUMP_LOCATION_DESCRIPTOR& loc) {
    uint32_t count = 0;
    uint64_t entries_offset = 0;
    if (!ValidateCountedTableLocation(*dmp, "CrashpadInfo.simple_annotations", loc,
                                      sizeof(crashpad::MinidumpSimpleStringDictionaryEntry), &count,
                                      &entries_offset)) {
        return false;
    }
    for (uint32_t i = 0; i < count; ++i) {
        const uint64_t entry_off =
                entries_offset +
                static_cast<uint64_t>(i) * sizeof(crashpad::MinidumpSimpleStringDictionaryEntry);
        crashpad::MinidumpSimpleStringDictionaryEntry entry{};
        if (!ReadPod(*dmp, entry_off, &entry)) {
            return false;
        }
        const uint64_t val_field_off =
                entry_off + offsetof(crashpad::MinidumpSimpleStringDictionaryEntry, value);
        if (!ScrubMinidumpTextValue(dmp, "CrashpadInfo.simple_annotations", val_field_off,
                                    entry.value, /*nul_terminated=*/true)) {
            return false;
        }
    }
    return true;
}

bool ScrubAnnotationObjectList(std::string* dmp, const MINIDUMP_LOCATION_DESCRIPTOR& loc) {
    uint32_t count = 0;
    uint64_t objs_offset = 0;
    if (!ValidateCountedTableLocation(*dmp, "CrashpadInfo.annotation_objects", loc,
                                      sizeof(crashpad::MinidumpAnnotation), &count, &objs_offset)) {
        return false;
    }

    constexpr uint16_t kStringType = static_cast<uint16_t>(crashpad::Annotation::Type::kString);
    for (uint32_t i = 0; i < count; ++i) {
        const uint64_t ann_off =
                objs_offset + static_cast<uint64_t>(i) * sizeof(crashpad::MinidumpAnnotation);
        crashpad::MinidumpAnnotation ann{};
        if (!ReadPod(*dmp, ann_off, &ann)) {
            return false;
        }
        if (ann.type != kStringType) {
            continue;
        }
        const uint64_t val_field_off = ann_off + offsetof(crashpad::MinidumpAnnotation, value);
        if (!ScrubMinidumpTextValue(dmp, "CrashpadInfo.annotation_objects", val_field_off,
                                    ann.value, /*nul_terminated=*/false)) {
            return false;
        }
    }
    return true;
}

bool ScrubCrashpadInfoStream(std::string* dmp, const MINIDUMP_LOCATION_DESCRIPTOR& stream_loc) {
    if (IsEmptyLocation(stream_loc)) {
        return true;
    }
    if (stream_loc.Rva == 0 || stream_loc.DataSize < kMinCrashpadInfoV1Bytes ||
        !HasBounds(dmp->size(), stream_loc.Rva, stream_loc.DataSize)) {
        LOG(WARNING) << "Failed to scrub minidump CrashpadInfoStream: RVA 0x" << std::hex
                     << stream_loc.Rva << std::dec << " (size " << stream_loc.DataSize
                     << ", min required " << kMinCrashpadInfoV1Bytes << ") exceeds file size "
                     << dmp->size() << "; rejecting minidump so unverified bytes are not uploaded.";
        return false;
    }
    uint32_t version = 0;
    if (!ReadPod(*dmp, stream_loc.Rva, &version) ||
        version != crashpad::MinidumpCrashpadInfo::kVersion) {
        LOG(WARNING) << "Failed to scrub minidump CrashpadInfoStream: unsupported version "
                     << version << " at RVA 0x" << std::hex << stream_loc.Rva << std::dec
                     << " (expected " << crashpad::MinidumpCrashpadInfo::kVersion
                     << "); rejecting minidump so unverified bytes are not uploaded.";
        return false;
    }
    MINIDUMP_LOCATION_DESCRIPTOR simple_loc{};
    MINIDUMP_LOCATION_DESCRIPTOR module_list_loc{};
    if (!ReadPod(*dmp,
                 stream_loc.Rva + offsetof(crashpad::MinidumpCrashpadInfo, simple_annotations),
                 &simple_loc) ||
        !ReadPod(*dmp, stream_loc.Rva + offsetof(crashpad::MinidumpCrashpadInfo, module_list),
                 &module_list_loc)) {
        return false;
    }
    if (!ScrubSimpleStringDictionary(dmp, simple_loc)) {
        return false;
    }

    uint32_t mod_count = 0;
    uint64_t links_offset = 0;
    if (!ValidateCountedTableLocation(*dmp, "CrashpadInfo.module_list", module_list_loc,
                                      sizeof(crashpad::MinidumpModuleCrashpadInfoLink), &mod_count,
                                      &links_offset)) {
        return false;
    }

    for (uint32_t i = 0; i < mod_count; ++i) {
        crashpad::MinidumpModuleCrashpadInfoLink link{};
        if (!ReadPod(*dmp, links_offset + static_cast<uint64_t>(i) * sizeof(link), &link)) {
            return false;
        }
        if (IsEmptyLocation(link.location)) {
            continue;
        }
        if (link.location.Rva == 0 ||
            link.location.DataSize < sizeof(crashpad::MinidumpModuleCrashpadInfo) ||
            !HasBounds(dmp->size(), link.location.Rva, link.location.DataSize)) {
            LOG(WARNING) << "Failed to scrub minidump CrashpadInfo module entry " << i << ": RVA 0x"
                         << std::hex << link.location.Rva << std::dec << " (size "
                         << link.location.DataSize << ", min required "
                         << sizeof(crashpad::MinidumpModuleCrashpadInfo) << ") exceeds file size "
                         << dmp->size()
                         << "; rejecting minidump so unverified bytes are not uploaded.";
            return false;
        }
        crashpad::MinidumpModuleCrashpadInfo mod_info{};
        if (!ReadPod(*dmp, link.location.Rva, &mod_info) ||
            mod_info.version != crashpad::MinidumpModuleCrashpadInfo::kVersion) {
            LOG(WARNING) << "Failed to scrub minidump CrashpadInfo module entry " << i
                         << ": unsupported version " << mod_info.version << " at RVA 0x" << std::hex
                         << link.location.Rva << std::dec << " (expected "
                         << crashpad::MinidumpModuleCrashpadInfo::kVersion
                         << "); rejecting minidump so unverified bytes are not uploaded.";
            return false;
        }
        if (!ScrubListAnnotations(dmp, mod_info.list_annotations) ||
            !ScrubSimpleStringDictionary(dmp, mod_info.simple_annotations) ||
            !ScrubAnnotationObjectList(dmp, mod_info.annotation_objects)) {
            return false;
        }
    }
    return true;
}

// Strips directory prefixes and trailing separators from a UTF-16LE buffer in
// place, zeroing all trailing bytes in [new_byte_len, clear_bytes). Returns the
// updated active byte length when modified, or std::nullopt if already a bare
// basename of length `byte_len`.
std::optional<uint32_t> StripUtf16BufferToBasenameInPlace(char* buf, size_t byte_len,
                                                          size_t clear_bytes) {
    if ((byte_len & 1U) != 0 || clear_bytes < byte_len) {
        return std::nullopt;
    }
    if (byte_len == 0) {
        if (clear_bytes > 0) {
            std::memset(buf, 0, clear_bytes);
        }
        return std::nullopt;
    }

    const size_t max_units = byte_len / sizeof(uint16_t);
    size_t units = 0;
    while (units < max_units && ReadU16Le(buf + units * sizeof(uint16_t)) != 0) {
        ++units;
    }

    bool had_trailing_sep = false;
    while (units > 0 && IsPathSeparator(ReadU16Le(buf + (units - 1U) * sizeof(uint16_t)))) {
        --units;
        had_trailing_sep = true;
    }

    const bool is_bare_drive = units == 2U && IsAsciiAlphaUnit(ReadU16Le(buf)) &&
                               ReadU16Le(buf + sizeof(uint16_t)) == ':';
    if (units == 0 || is_bare_drive) {
        std::memset(buf, 0, clear_bytes);
        return uint32_t{0};
    }

    std::optional<size_t> last_sep;
    for (size_t i = 0; i < units; ++i) {
        const uint16_t u = ReadU16Le(buf + i * sizeof(uint16_t));
        if (IsPathSeparator(u) || u == ':') {
            last_sep = i;
        }
    }

    const size_t active_bytes = units * sizeof(uint16_t);
    if (!last_sep.has_value() && !had_trailing_sep) {
        if (clear_bytes > active_bytes) {
            std::memset(buf + active_bytes, 0, clear_bytes - active_bytes);
        }
        if (active_bytes < byte_len) {
            return static_cast<uint32_t>(active_bytes);
        }
        return std::nullopt;
    }

    const size_t base_start = last_sep.has_value() ? (*last_sep + 1U) : 0U;
    const size_t base_units = units - base_start;
    const size_t new_byte_len = base_units * sizeof(uint16_t);
    if (base_start > 0 && new_byte_len > 0) {
        std::memmove(buf, buf + base_start * sizeof(uint16_t), new_byte_len);
    }
    std::memset(buf + new_byte_len, 0, clear_bytes - new_byte_len);
    return static_cast<uint32_t>(new_byte_len);
}

bool ScrubMinidumpUtf16StringBasename(std::string* dmp, std::string_view context, RVA rva) {
    if (rva == 0) {
        return true;
    }
    uint32_t byte_len = 0;
    if (!ReadPod(*dmp, rva, &byte_len) || (byte_len & 1U) != 0) {
        LOG(WARNING) << "Failed to scrub minidump " << context << ": invalid UTF-16 string at RVA "
                     << "0x" << std::hex << rva << std::dec << " (byte_len=" << byte_len
                     << ", file_size=" << dmp->size()
                     << "); rejecting minidump so unverified bytes are not uploaded.";
        return false;
    }
    const uint64_t payload_off = static_cast<uint64_t>(rva) + sizeof(uint32_t);
    if (!HasBounds(dmp->size(), payload_off, byte_len)) {
        LOG(WARNING) << "Failed to scrub minidump " << context << ": UTF-16 string payload at RVA "
                     << "0x" << std::hex << rva << std::dec << " (byte_len=" << byte_len
                     << ") exceeds file size " << dmp->size()
                     << "; rejecting minidump so unverified bytes are not uploaded.";
        return false;
    }
    const size_t clear_bytes =
            HasBounds(dmp->size(), payload_off, static_cast<uint64_t>(byte_len) + sizeof(char16_t))
                    ? static_cast<size_t>(byte_len) + sizeof(char16_t)
                    : static_cast<size_t>(byte_len);
    if (auto new_len = StripUtf16BufferToBasenameInPlace(dmp->data() + payload_off, byte_len,
                                                         clear_bytes)) {
        WritePod(dmp, rva, *new_len);
    }
    return true;
}

std::optional<uint32_t> StripNarrowBufferToBasenameInPlace(char* buf, size_t max_bytes) {
    if (max_bytes == 0) {
        return std::nullopt;
    }
    const void* nul_ptr = std::memchr(buf, '\0', max_bytes);
    const size_t raw_len = nul_ptr != nullptr
                                   ? static_cast<size_t>(static_cast<const char*>(nul_ptr) - buf)
                                   : max_bytes;
    std::string_view path(buf, raw_len);

    bool had_trailing_sep = false;
    while (!path.empty() && (path.back() == '/' || path.back() == '\\')) {
        path.remove_suffix(1);
        had_trailing_sep = true;
    }

    const bool is_bare_drive = path.size() == 2U &&
                               absl::ascii_isalpha(static_cast<unsigned char>(path[0])) &&
                               path[1] == ':';
    if (path.empty() || is_bare_drive) {
        std::memset(buf, 0, max_bytes);
        return uint32_t{1};
    }

    const size_t last_sep = path.find_last_of("/\\:");
    if (last_sep == std::string_view::npos && !had_trailing_sep) {
        if (nul_ptr != nullptr && max_bytes > raw_len) {
            std::memset(buf + raw_len, 0, max_bytes - raw_len);
        }
        return std::nullopt;
    }

    const std::string_view base =
            last_sep == std::string_view::npos ? path : path.substr(last_sep + 1U);
    const size_t copy_len = std::min(base.size(), max_bytes - 1U);
    if (copy_len > 0 && base.data() != buf) {
        std::memmove(buf, base.data(), copy_len);
    }
    std::memset(buf + copy_len, 0, max_bytes - copy_len);
    return static_cast<uint32_t>(copy_len + 1U);
}

bool ScrubModuleCvRecord(std::string* dmp, uint64_t cv_loc_off, MINIDUMP_LOCATION_DESCRIPTOR cv) {
    if (IsEmptyLocation(cv)) {
        return true;
    }
    if (cv.Rva == 0 || cv.DataSize < sizeof(uint32_t) ||
        !HasBounds(dmp->size(), cv.Rva, cv.DataSize)) {
        LOG(WARNING) << "Failed to scrub minidump ModuleList CvRecord: RVA 0x" << std::hex << cv.Rva
                     << std::dec << " (size " << cv.DataSize << ") exceeds file size "
                     << dmp->size() << "; rejecting minidump so unverified bytes are not uploaded.";
        return false;
    }
    uint32_t signature = 0;
    if (!ReadPod(*dmp, cv.Rva, &signature)) {
        return false;
    }
    size_t header_bytes = 0;
    if (signature == crashpad::CodeViewRecordPDB70::kSignature) {
        header_bytes = offsetof(crashpad::CodeViewRecordPDB70, pdb_name);
    } else if (signature == crashpad::CodeViewRecordPDB20::kSignature) {
        header_bytes = offsetof(crashpad::CodeViewRecordPDB20, pdb_name);
    } else {
        return true;
    }
    if (cv.DataSize <= header_bytes) {
        LOG(WARNING) << "Failed to scrub minidump ModuleList PDB CvRecord: size " << cv.DataSize
                     << " at RVA 0x" << std::hex << cv.Rva << std::dec
                     << " is smaller than header (" << header_bytes
                     << " bytes); rejecting minidump so unverified bytes are not uploaded.";
        return false;
    }
    if (auto new_name_bytes = StripNarrowBufferToBasenameInPlace(
                dmp->data() + cv.Rva + header_bytes, cv.DataSize - header_bytes)) {
        cv.DataSize = static_cast<uint32_t>(header_bytes) + *new_name_bytes;
        WritePod(dmp, cv_loc_off, cv);
    }
    return true;
}

bool ScrubModuleMiscRecord(std::string* dmp, MINIDUMP_LOCATION_DESCRIPTOR misc) {
    if (IsEmptyLocation(misc)) {
        return true;
    }
    constexpr size_t kMiscHeaderBytes = offsetof(IMAGE_DEBUG_MISC, Data);
    if (misc.Rva == 0 || misc.DataSize <= kMiscHeaderBytes ||
        !HasBounds(dmp->size(), misc.Rva, misc.DataSize)) {
        LOG(WARNING) << "Failed to scrub minidump ModuleList MiscRecord: RVA 0x" << std::hex
                     << misc.Rva << std::dec << " (size " << misc.DataSize << ", min > "
                     << kMiscHeaderBytes << ") exceeds file size " << dmp->size()
                     << "; rejecting minidump so unverified bytes are not uploaded.";
        return false;
    }
    uint32_t data_type = 0;
    uint8_t unicode = 0;
    if (!ReadPod(*dmp, misc.Rva + offsetof(IMAGE_DEBUG_MISC, DataType), &data_type) ||
        !ReadPod(*dmp, misc.Rva + offsetof(IMAGE_DEBUG_MISC, Unicode), &unicode)) {
        return false;
    }
    if (data_type != IMAGE_DEBUG_MISC_EXENAME) {
        return true;
    }
    char* data_ptr = dmp->data() + misc.Rva + kMiscHeaderBytes;
    const size_t data_max = misc.DataSize - kMiscHeaderBytes;
    if (unicode == 1U) {
        const size_t even_bytes = data_max & ~size_t{1};
        StripUtf16BufferToBasenameInPlace(data_ptr, even_bytes, data_max);
    } else {
        StripNarrowBufferToBasenameInPlace(data_ptr, data_max);
    }
    return true;
}

bool ScrubModuleListStream(std::string* dmp, const MINIDUMP_LOCATION_DESCRIPTOR& loc,
                           std::vector<AddressRange>* ranges_out) {
    ranges_out->clear();
    uint32_t count = 0;
    uint64_t mods_off = 0;
    if (!ValidateCountedTableLocation(*dmp, "ModuleListStream", loc, sizeof(MINIDUMP_MODULE),
                                      &count, &mods_off)) {
        return false;
    }

    ranges_out->reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        const uint64_t entry_off = mods_off + static_cast<uint64_t>(i) * sizeof(MINIDUMP_MODULE);
        MINIDUMP_MODULE mod{};
        if (!ReadPod(*dmp, entry_off, &mod)) {
            return false;
        }
        if (mod.SizeOfImage > 0 &&
            mod.BaseOfImage <= std::numeric_limits<uint64_t>::max() - mod.SizeOfImage) {
            ranges_out->push_back({mod.BaseOfImage, mod.BaseOfImage + mod.SizeOfImage});
        }
        if (!ScrubMinidumpUtf16StringBasename(dmp, "ModuleListStream.ModuleName",
                                              mod.ModuleNameRva) ||
            !ScrubModuleCvRecord(dmp, entry_off + offsetof(MINIDUMP_MODULE, CvRecord),
                                 mod.CvRecord) ||
            !ScrubModuleMiscRecord(dmp, mod.MiscRecord)) {
            return false;
        }
    }
    return true;
}

bool ScrubUnloadedModuleListStream(std::string* dmp, const MINIDUMP_LOCATION_DESCRIPTOR& loc) {
    if (IsEmptyLocation(loc)) {
        return true;
    }
    if (loc.Rva == 0 || loc.DataSize < sizeof(MINIDUMP_UNLOADED_MODULE_LIST) ||
        !HasBounds(dmp->size(), loc.Rva, loc.DataSize)) {
        LOG(WARNING) << "Failed to scrub minidump UnloadedModuleListStream: RVA 0x" << std::hex
                     << loc.Rva << std::dec << " (size " << loc.DataSize << ", min required "
                     << sizeof(MINIDUMP_UNLOADED_MODULE_LIST) << ") exceeds file size "
                     << dmp->size() << "; rejecting minidump so unverified bytes are not uploaded.";
        return false;
    }
    MINIDUMP_UNLOADED_MODULE_LIST hdr{};
    if (!ReadPod(*dmp, loc.Rva, &hdr) || hdr.SizeOfHeader < sizeof(MINIDUMP_UNLOADED_MODULE_LIST) ||
        hdr.SizeOfEntry < sizeof(MINIDUMP_UNLOADED_MODULE)) {
        LOG(WARNING) << "Failed to scrub minidump UnloadedModuleListStream: invalid header/entry "
                        "sizes ("
                     << hdr.SizeOfHeader << "/" << hdr.SizeOfEntry << ") at RVA 0x" << std::hex
                     << loc.Rva << std::dec
                     << "; rejecting minidump so unverified bytes are not uploaded.";
        return false;
    }
    const uint64_t entries_off = static_cast<uint64_t>(loc.Rva) + hdr.SizeOfHeader;
    const uint64_t entries_bytes = static_cast<uint64_t>(hdr.NumberOfEntries) * hdr.SizeOfEntry;
    if (loc.DataSize < hdr.SizeOfHeader + entries_bytes ||
        !HasBounds(dmp->size(), entries_off, entries_bytes)) {
        LOG(WARNING) << "Failed to scrub minidump UnloadedModuleListStream: " << hdr.NumberOfEntries
                     << " entries (" << entries_bytes << " bytes) at RVA 0x" << std::hex << loc.Rva
                     << std::dec << " exceed stream size " << loc.DataSize << " or file size "
                     << dmp->size() << "; rejecting minidump so unverified bytes are not uploaded.";
        return false;
    }
    for (uint32_t i = 0; i < hdr.NumberOfEntries; ++i) {
        MINIDUMP_UNLOADED_MODULE umod{};
        if (!ReadPod(*dmp, entries_off + static_cast<uint64_t>(i) * hdr.SizeOfEntry, &umod) ||
            !ScrubMinidumpUtf16StringBasename(dmp, "UnloadedModuleListStream.ModuleName",
                                              umod.ModuleNameRva)) {
            return false;
        }
    }
    return true;
}

struct ThreadFrameRegs {
    std::optional<uint64_t> sp;
    std::optional<uint64_t> fp;
};

size_t PointerBytesForArch(uint16_t cpu_arch) {
    if (cpu_arch == crashpad::kMinidumpCPUArchitectureX86 ||
        cpu_arch == crashpad::kMinidumpCPUArchitectureX86Win64 ||
        cpu_arch == crashpad::kMinidumpCPUArchitectureARM) {
        return sizeof(uint32_t);
    }
    return sizeof(uint64_t);
}

bool ReadTargetWord(const std::string& dmp, uint64_t offset, size_t ptr_bytes, uint64_t* out) {
    if (ptr_bytes == sizeof(uint32_t)) {
        uint32_t v32 = 0;
        if (!ReadPod(dmp, offset, &v32)) {
            return false;
        }
        *out = v32;
        return true;
    }
    return ReadPod(dmp, offset, out);
}

ThreadFrameRegs ReadThreadFrameRegs(const std::string& dmp, uint16_t cpu_arch,
                                    const MINIDUMP_LOCATION_DESCRIPTOR& ctx_loc) {
    ThreadFrameRegs regs;
    if (ctx_loc.Rva == 0 || !HasBounds(dmp.size(), ctx_loc.Rva, ctx_loc.DataSize)) {
        return regs;
    }
    if (cpu_arch == crashpad::kMinidumpCPUArchitectureAMD64 &&
        ctx_loc.DataSize >= sizeof(crashpad::MinidumpContextAMD64)) {
        crashpad::MinidumpContextAMD64 ctx{};
        if (ReadPod(dmp, ctx_loc.Rva, &ctx)) {
            if ((ctx.context_flags & crashpad::kMinidumpContextAMD64Control) ==
                crashpad::kMinidumpContextAMD64Control) {
                regs.sp = ctx.rsp;
            }
            if ((ctx.context_flags & crashpad::kMinidumpContextAMD64Integer) ==
                crashpad::kMinidumpContextAMD64Integer) {
                regs.fp = ctx.rbp;
            }
        }
    } else if ((cpu_arch == crashpad::kMinidumpCPUArchitectureARM64 ||
                cpu_arch == crashpad::kMinidumpCPUArchitectureARM64Breakpad) &&
               ctx_loc.DataSize >= sizeof(crashpad::MinidumpContextARM64)) {
        crashpad::MinidumpContextARM64 ctx{};
        if (ReadPod(dmp, ctx_loc.Rva, &ctx) &&
            (ctx.context_flags & crashpad::kMinidumpContextARM64Control) ==
                    crashpad::kMinidumpContextARM64Control) {
            regs.sp = ctx.sp;
            regs.fp = ctx.fp;
        }
    } else if ((cpu_arch == crashpad::kMinidumpCPUArchitectureX86 ||
                cpu_arch == crashpad::kMinidumpCPUArchitectureX86Win64) &&
               ctx_loc.DataSize >= sizeof(crashpad::MinidumpContextX86)) {
        crashpad::MinidumpContextX86 ctx{};
        if (ReadPod(dmp, ctx_loc.Rva, &ctx) &&
            (ctx.context_flags & crashpad::kMinidumpContextX86Control) ==
                    crashpad::kMinidumpContextX86Control) {
            regs.sp = ctx.esp;
            regs.fp = ctx.ebp;
        }
    }
    return regs;
}

uint64_t ComputeArm64PtrauthAddressMask(uint16_t cpu_arch,
                                        const std::vector<AddressRange>& module_ranges) {
    if (cpu_arch != crashpad::kMinidumpCPUArchitectureARM64 &&
        cpu_arch != crashpad::kMinidumpCPUArchitectureARM64Breakpad) {
        return std::numeric_limits<uint64_t>::max();
    }
    // ARM64 (e.g. Apple Silicon arm64e dyld) stores Pointer Authentication
    // Codes in the upper bits of saved link registers (`lr`). Mirror Breakpad's
    // StackwalkerARM64::PtrauthStrip by smearing the highest loaded module end.
    uint64_t mask = 0;
    for (const AddressRange& r : module_ranges) {
        mask = std::max(mask, r.end);
    }
    if (mask == 0) {
        return std::numeric_limits<uint64_t>::max();
    }
    mask |= mask >> 1U;
    mask |= mask >> 2U;
    mask |= mask >> 4U;
    mask |= mask >> 8U;
    mask |= mask >> 16U;
    mask |= mask >> 32U;
    return mask;
}

std::optional<uint32_t> FindRootFrameEndOffset(const std::string& dmp, uint64_t stack_rva,
                                               uint64_t stack_start, uint32_t stack_size,
                                               uint64_t min_addr, uint64_t initial_fp,
                                               size_t ptr_bytes, uint16_t cpu_arch,
                                               const std::vector<AddressRange>& module_ranges) {
    if (module_ranges.empty()) {
        return std::nullopt;
    }
    const uint64_t ptrauth_mask = ComputeArm64PtrauthAddressMask(cpu_arch, module_ranges);
    const size_t frame_record_bytes = 2U * ptr_bytes;
    const uint64_t stack_end = stack_start + stack_size;
    uint64_t fp = initial_fp;
    for (size_t hop = 0; hop < kMaxFramePointerHops; ++hop) {
        if (fp < min_addr || fp < stack_start || fp > stack_end - frame_record_bytes ||
            (fp & (ptr_bytes - 1U)) != 0) {
            return std::nullopt;
        }
        uint64_t saved_fp = 0;
        uint64_t saved_pc = 0;
        const uint64_t frame_off = stack_rva + (fp - stack_start);
        if (!ReadTargetWord(dmp, frame_off, ptr_bytes, &saved_fp) ||
            !ReadTargetWord(dmp, frame_off + ptr_bytes, ptr_bytes, &saved_pc)) {
            return std::nullopt;
        }
        const uint64_t stripped_pc = saved_pc & ptrauth_mask;
        if (saved_fp == 0) {
            if (!IsAddressInRanges(stripped_pc, module_ranges) && (hop == 0 || stripped_pc != 0)) {
                return std::nullopt;
            }
            return static_cast<uint32_t>((fp - stack_start) + frame_record_bytes);
        }
        if (saved_fp <= fp || !IsAddressInRanges(stripped_pc, module_ranges)) {
            return std::nullopt;
        }
        fp = saved_fp;
    }
    return std::nullopt;
}

bool IsPrintableOrWhitespaceByte(uint8_t b) {
    return (b >= kFirstPrintableAscii && b != kAsciiDel) || b == '\t' || b == '\n' || b == '\r';
}

bool IsTerminalControlByte(uint8_t b) {
    // Common ANSI/readline/termios escapes in PS1, LS_COLORS, LESS_TERMCAP_*.
    return b == 0x01U || b == 0x02U || b == 0x07U || b == 0x08U || b == 0x0BU || b == 0x0CU ||
           b == 0x1BU;
}

bool StartsWithEnvVarAssignment(const uint8_t* data, size_t len) {
    if (len < 2U) {
        return false;
    }
    const unsigned char first = data[0];
    if (!absl::ascii_isalpha(first) && first != '_') {
        return false;
    }
    for (size_t i = 1U; i < len; ++i) {
        const unsigned char ch = data[i];
        if (ch == '=') {
            return true;
        }
        if (!absl::ascii_isalnum(ch) && ch != '_') {
            return false;
        }
    }
    return false;
}

bool IsValidExecStringSlice(const uint8_t* data, size_t len, bool* has_equals) {
    *has_equals = false;
    if (len == 0) {
        return false;
    }
    const bool is_env_assignment = StartsWithEnvVarAssignment(data, len);
    size_t printable_count = 0;
    for (size_t i = 0; i < len; ++i) {
        const uint8_t b = data[i];
        if (b == '=') {
            *has_equals = true;
        }
        if (IsPrintableOrWhitespaceByte(b)) {
            ++printable_count;
            continue;
        }
        if (!IsTerminalControlByte(b) && !is_env_assignment) {
            return false;
        }
    }
    return is_env_assignment || printable_count * 2U >= len;
}

bool IsExecStringBoundary(const std::string& dmp, uint64_t stack_rva, uint64_t stack_start,
                          uint64_t str_addr_start, uint64_t ptr) {
    if (ptr == str_addr_start) {
        return true;
    }
    const uint64_t rel = ptr - stack_start;
    return rel > 0 && dmp[stack_rva + rel - 1U] == '\0';
}

bool StringAtOffsetContainsEquals(const std::string& dmp, uint64_t stack_rva, uint64_t stack_size,
                                  uint64_t rel_off) {
    for (uint64_t pos = rel_off; pos < stack_size; ++pos) {
        const char ch = dmp[stack_rva + pos];
        if (ch == '\0') {
            return false;
        }
        if (ch == '=') {
            return true;
        }
    }
    return false;
}

bool IsValidExecPtrFirstByte(uint8_t first_byte, bool allow_empty) {
    if (first_byte == 0) {
        return allow_empty;
    }
    return IsPrintableOrWhitespaceByte(first_byte) || IsTerminalControlByte(first_byte);
}

bool MatchesArgvEnvpTableAtOffset(const std::string& dmp, uint64_t stack_rva, uint64_t stack_start,
                                  uint64_t stack_end, uint64_t aligned_high,
                                  uint64_t str_addr_start, bool has_env_equals, size_t ptr_bytes,
                                  uint64_t off) {
    const uint32_t stack_size = static_cast<uint32_t>(stack_end - stack_start);
    uint64_t argc = 0;
    if (!ReadTargetWord(dmp, stack_rva + off, ptr_bytes, &argc) || argc == 0 ||
        argc > kMaxExecVectorEntries || off + (argc + 3ULL) * ptr_bytes > aligned_high) {
        return false;
    }

    const uint64_t min_str_addr = stack_start + off + (argc + 3ULL) * ptr_bytes;
    uint64_t max_ptr = 0;
    for (uint64_t i = 0; i < argc; ++i) {
        uint64_t arg_ptr = 0;
        if (!ReadTargetWord(dmp, stack_rva + off + (i + 1ULL) * ptr_bytes, ptr_bytes, &arg_ptr) ||
            arg_ptr < min_str_addr || arg_ptr >= stack_end ||
            !IsExecStringBoundary(dmp, stack_rva, stack_start, str_addr_start, arg_ptr)) {
            return false;
        }
        const auto first_byte = static_cast<uint8_t>(dmp[stack_rva + (arg_ptr - stack_start)]);
        if (!IsValidExecPtrFirstByte(first_byte, /*allow_empty=*/i > 0)) {
            return false;
        }
        max_ptr = std::max(max_ptr, arg_ptr);
    }

    uint64_t argv_null = 1ULL;
    if (!ReadTargetWord(dmp, stack_rva + off + (argc + 1ULL) * ptr_bytes, ptr_bytes, &argv_null) ||
        argv_null != 0) {
        return false;
    }

    bool saw_env_null = false;
    bool saw_env_equals = false;
    uint64_t env_count = 0;
    uint64_t env_off = off + (argc + 2ULL) * ptr_bytes;
    for (; env_count <= kMaxExecVectorEntries && env_off + ptr_bytes <= aligned_high;
         ++env_count, env_off += ptr_bytes) {
        uint64_t env_ptr = 0;
        if (!ReadTargetWord(dmp, stack_rva + env_off, ptr_bytes, &env_ptr)) {
            return false;
        }
        if (env_ptr == 0) {
            saw_env_null = true;
            break;
        }
        if (env_count == kMaxExecVectorEntries ||
            env_ptr < stack_start + env_off + 2U * ptr_bytes || env_ptr >= stack_end ||
            !IsExecStringBoundary(dmp, stack_rva, stack_start, str_addr_start, env_ptr)) {
            return false;
        }
        const auto env_first = static_cast<uint8_t>(dmp[stack_rva + (env_ptr - stack_start)]);
        if (!IsValidExecPtrFirstByte(env_first, /*allow_empty=*/true)) {
            return false;
        }
        if (!saw_env_equals &&
            StringAtOffsetContainsEquals(dmp, stack_rva, stack_size, env_ptr - stack_start)) {
            saw_env_equals = true;
        }
        max_ptr = std::max(max_ptr, env_ptr);
    }

    return saw_env_null && (argc + env_count >= 2U) && (!has_env_equals || saw_env_equals) &&
           max_ptr >= str_addr_start;
}

std::optional<uint32_t> FindArgvVectorStartOffset(const std::string& dmp, uint64_t stack_rva,
                                                  uint64_t stack_start, uint64_t stack_end,
                                                  uint64_t sp_off, uint64_t string_area_off,
                                                  bool has_env_equals, size_t ptr_bytes) {
    const uint64_t str_addr_start = stack_start + string_area_off;
    const uint64_t align_mask = ~(static_cast<uint64_t>(ptr_bytes) - 1ULL);
    const uint64_t aligned_high = string_area_off & align_mask;
    const uint64_t min_aligned = (sp_off + ptr_bytes - 1ULL) & align_mask;
    const uint64_t window_low = aligned_high > kMaxArgEnvPointerScan.Bytes()
                                        ? aligned_high - kMaxArgEnvPointerScan.Bytes()
                                        : 0;
    const uint64_t scan_low = std::max(min_aligned, window_low);
    if (aligned_high < scan_low + 3U * ptr_bytes) {
        return std::nullopt;
    }

    // Scan top-down from `aligned_high` so the kernel's initial argc/argv/envp
    // table near stack top is matched before any live call frames below it.
    for (uint64_t off = aligned_high - 3U * ptr_bytes;; off -= ptr_bytes) {
        if (MatchesArgvEnvpTableAtOffset(dmp, stack_rva, stack_start, stack_end, aligned_high,
                                         str_addr_start, has_env_equals, ptr_bytes, off)) {
            return static_cast<uint32_t>(off);
        }
        if (off < scan_low + ptr_bytes) {
            break;
        }
    }
    return std::nullopt;
}

struct ExecStackTrimCandidate {
    uint32_t offset = 0;
    bool verified_argv_vector = false;
};

std::optional<ExecStackTrimCandidate> FindExecArgEnvTrimOffset(
        const std::string& dmp, uint64_t stack_rva, uint64_t stack_start, uint32_t stack_size,
        uint64_t sp_off, size_t ptr_bytes, uint32_t platform_id) {
    if (stack_size <= sp_off + kMinExecStackHeadroomBytes) {
        return std::nullopt;
    }
    // On macOS, Crashpad captures VM_MEMORY_STACK up to the 16 KiB page-aligned
    // top while XNU's exec_copyout_strings fills strings bottom-up, leaving up
    // to a page (or several pages) of trailing NUL bytes above apple[]/envp[].
    const size_t max_top_zero_pad = (platform_id == crashpad::kMinidumpOSMacOSX)
                                            ? static_cast<size_t>(kMaxMacStackTopZeroPad.Bytes())
                                            : kMaxStackTopZeroPadBytes;
    const auto* bytes = reinterpret_cast<const uint8_t*>(dmp.data() + stack_rva);
    size_t pos = stack_size;
    size_t zero_pad = 0;
    while (pos > sp_off && bytes[pos - 1U] == 0 && zero_pad < max_top_zero_pad) {
        --pos;
        ++zero_pad;
    }
    if (pos <= sp_off || zero_pad == 0 || (zero_pad >= max_top_zero_pad && bytes[pos - 1U] == 0)) {
        return std::nullopt;
    }

    const size_t strings_top_off = pos;
    size_t string_area_off = pos;
    size_t num_strings = 0;
    bool has_env_equals = false;
    while (pos > sp_off) {
        size_t consecutive_nuls = 0;
        while (pos > sp_off && bytes[pos - 1U] == 0 && consecutive_nuls < kMaxInterStringNulBytes) {
            --pos;
            ++consecutive_nuls;
        }
        if (pos <= sp_off || bytes[pos - 1U] == 0) {
            break;
        }
        const size_t str_end = pos;
        while (pos > sp_off && bytes[pos - 1U] != 0) {
            --pos;
        }
        if (pos == sp_off && bytes[pos] != 0) {
            break;
        }
        bool local_equals = false;
        if (!IsValidExecStringSlice(bytes + pos, str_end - pos, &local_equals)) {
            break;
        }
        string_area_off = pos;
        ++num_strings;
        has_env_equals = has_env_equals || local_equals;
    }

    if (num_strings < 2U ||
        (!has_env_equals && strings_top_off - string_area_off < kMinExecStringBytesWithoutEquals) ||
        string_area_off <= sp_off) {
        return std::nullopt;
    }

    if (auto argv_vec_off =
                FindArgvVectorStartOffset(dmp, stack_rva, stack_start, stack_start + stack_size,
                                          sp_off, string_area_off, has_env_equals, ptr_bytes)) {
        return ExecStackTrimCandidate{*argv_vec_off, /*verified_argv_vector=*/true};
    }
    return ExecStackTrimCandidate{static_cast<uint32_t>(string_area_off),
                                  /*verified_argv_vector=*/false};
}

bool IsPosixPlatform(uint32_t platform_id) {
    return platform_id == crashpad::kMinidumpOSLinux ||
           platform_id == crashpad::kMinidumpOSAndroid ||
           platform_id == crashpad::kMinidumpOSMacOSX;
}

bool IsLinuxOrAndroidPlatform(uint32_t platform_id) {
    return platform_id == crashpad::kMinidumpOSLinux || platform_id == crashpad::kMinidumpOSAndroid;
}

void UpdateMatchingMemoryListSize(std::string* dmp,
                                  const std::optional<IndexedStream>& mem_list_stream,
                                  uint64_t target_addr, RVA target_rva, uint32_t new_size) {
    if (!mem_list_stream.has_value() || IsEmptyLocation(mem_list_stream->location) ||
        mem_list_stream->location.DataSize < sizeof(uint32_t)) {
        return;
    }
    const MINIDUMP_LOCATION_DESCRIPTOR& loc = mem_list_stream->location;
    uint32_t count = 0;
    if (!ReadPod(*dmp, loc.Rva, &count)) {
        return;
    }
    const uint64_t ranges_bytes = static_cast<uint64_t>(count) * sizeof(MINIDUMP_MEMORY_DESCRIPTOR);
    const size_t header_bytes = (loc.DataSize == kMemoryListAlignedHeaderBytes + ranges_bytes)
                                        ? kMemoryListAlignedHeaderBytes
                                        : sizeof(uint32_t);
    const uint64_t ranges_off = static_cast<uint64_t>(loc.Rva) + header_bytes;
    if (!HasBounds(dmp->size(), ranges_off, ranges_bytes)) {
        return;
    }
    for (uint32_t i = 0; i < count; ++i) {
        const uint64_t desc_off =
                ranges_off + static_cast<uint64_t>(i) * sizeof(MINIDUMP_MEMORY_DESCRIPTOR);
        MINIDUMP_MEMORY_DESCRIPTOR desc{};
        if (!ReadPod(*dmp, desc_off, &desc)) {
            continue;
        }
        if (desc.StartOfMemoryRange == target_addr && desc.Memory.Rva == target_rva) {
            desc.Memory.DataSize = new_size;
            WritePod(dmp, desc_off, desc);
        }
    }
}

std::optional<uint32_t> SelectPosixMainThreadIndex(const std::vector<MINIDUMP_THREAD>& threads,
                                                   uint32_t platform_id,
                                                   std::optional<uint32_t> process_id) {
    if (threads.empty()) {
        return std::nullopt;
    }
    if (process_id.has_value()) {
        for (uint32_t i = 0; i < threads.size(); ++i) {
            if (threads[i].ThreadId == *process_id) {
                return i;
            }
        }
        // On Linux/Android, the main thread's kernel TID equals ProcessId; if no
        // thread matches a known ProcessId, ProcessReaderLinux omitted the main
        // thread and threads[0] is a worker thread.
        if (IsLinuxOrAndroidPlatform(platform_id)) {
            return std::nullopt;
        }
    }
    return uint32_t{0};
}

// Zeroes the POSIX main-thread `argv`/`environ`/`auxv` tail above the root call
// frame and shrinks `(*threads)[main]` plus its MemoryListStream descriptor.
void TrimPosixMainThreadStack(std::string* dmp, uint64_t threads_off,
                              const std::optional<IndexedStream>& mem_list_stream,
                              const MINIDUMP_SYSTEM_INFO& sys_info,
                              std::optional<uint32_t> process_id,
                              const std::vector<AddressRange>& module_ranges,
                              std::vector<MINIDUMP_THREAD>* threads) {
    if (threads->empty() || !IsPosixPlatform(sys_info.PlatformId)) {
        return;
    }

    const std::optional<uint32_t> main_idx =
            SelectPosixMainThreadIndex(*threads, sys_info.PlatformId, process_id);
    if (!main_idx.has_value()) {
        return;
    }

    MINIDUMP_THREAD& main_th = (*threads)[*main_idx];
    if (main_th.Stack.Memory.Rva == 0 || main_th.Stack.Memory.DataSize == 0) {
        return;
    }

    const size_t ptr_bytes = PointerBytesForArch(sys_info.ProcessorArchitecture);
    const uint64_t stack_start = main_th.Stack.StartOfMemoryRange;
    const uint32_t stack_size = main_th.Stack.Memory.DataSize;
    const RVA stack_rva = main_th.Stack.Memory.Rva;
    const ThreadFrameRegs regs =
            ReadThreadFrameRegs(*dmp, sys_info.ProcessorArchitecture, main_th.ThreadContext);
    const uint64_t sp_addr =
            (regs.sp.has_value() && *regs.sp >= stack_start && *regs.sp < stack_start + stack_size)
                    ? *regs.sp
                    : stack_start;
    const uint64_t sp_off = sp_addr - stack_start;

    const std::optional<ExecStackTrimCandidate> exec_trim = FindExecArgEnvTrimOffset(
            *dmp, stack_rva, stack_start, stack_size, sp_off, ptr_bytes, sys_info.PlatformId);
    std::optional<uint32_t> trim_off;
    if (exec_trim.has_value()) {
        trim_off = exec_trim->offset;
    }
    if ((!exec_trim.has_value() || !exec_trim->verified_argv_vector) && regs.fp.has_value()) {
        if (auto fp_off = FindRootFrameEndOffset(*dmp, stack_rva, stack_start, stack_size, sp_addr,
                                                 *regs.fp, ptr_bytes,
                                                 sys_info.ProcessorArchitecture, module_ranges)) {
            if (*fp_off >= sp_off && *fp_off < stack_size) {
                trim_off = trim_off.has_value() ? std::min(*trim_off, *fp_off) : *fp_off;
            }
        }
    }

    if (!trim_off.has_value() || *trim_off >= stack_size || *trim_off < sp_off) {
        return;
    }

    std::memset(dmp->data() + stack_rva + *trim_off, 0, stack_size - *trim_off);
    const uint32_t kept_size =
            *trim_off > 0 ? *trim_off
                          : std::min<uint32_t>(stack_size, static_cast<uint32_t>(ptr_bytes));
    main_th.Stack.Memory.DataSize = kept_size;
    WritePod(dmp, threads_off + static_cast<uint64_t>(*main_idx) * sizeof(MINIDUMP_THREAD),
             main_th);
    UpdateMatchingMemoryListSize(dmp, mem_list_stream, stack_start, stack_rva, kept_size);
}

bool CollectThreadStacksAndScrubMainStack(std::string* dmp,
                                          const std::optional<IndexedStream>& thread_list_stream,
                                          const std::optional<IndexedStream>& mem_list_stream,
                                          const std::optional<MINIDUMP_SYSTEM_INFO>& sys_info,
                                          std::optional<uint32_t> process_id,
                                          const std::vector<AddressRange>& module_ranges,
                                          std::vector<AddressRange>* stack_ranges_out) {
    stack_ranges_out->clear();
    if (!thread_list_stream.has_value()) {
        return true;
    }
    uint32_t count = 0;
    uint64_t threads_off = 0;
    if (!ValidateCountedTableLocation(*dmp, "ThreadListStream", thread_list_stream->location,
                                      sizeof(MINIDUMP_THREAD), &count, &threads_off)) {
        return false;
    }

    std::vector<MINIDUMP_THREAD> threads(count);
    for (uint32_t i = 0; i < count; ++i) {
        if (!ReadPod(*dmp, threads_off + static_cast<uint64_t>(i) * sizeof(MINIDUMP_THREAD),
                     &threads[i])) {
            return false;
        }
        const MINIDUMP_THREAD& th = threads[i];
        if (th.Stack.Memory.DataSize == 0) {
            continue;
        }
        if (th.Stack.Memory.Rva == 0 ||
            !HasBounds(dmp->size(), th.Stack.Memory.Rva, th.Stack.Memory.DataSize) ||
            th.Stack.StartOfMemoryRange >
                    std::numeric_limits<uint64_t>::max() - th.Stack.Memory.DataSize) {
            LOG(WARNING) << "Failed to scrub minidump ThreadListStream: thread " << i
                         << " stack at RVA 0x" << std::hex << th.Stack.Memory.Rva << std::dec
                         << " (size " << th.Stack.Memory.DataSize << ") exceeds file size "
                         << dmp->size()
                         << "; rejecting minidump so unverified bytes are not uploaded.";
            return false;
        }
    }

    if (sys_info.has_value()) {
        TrimPosixMainThreadStack(dmp, threads_off, mem_list_stream, *sys_info, process_id,
                                 module_ranges, &threads);
    }
    for (const MINIDUMP_THREAD& th : threads) {
        if (th.Stack.Memory.DataSize != 0) {
            stack_ranges_out->push_back({th.Stack.StartOfMemoryRange,
                                         th.Stack.StartOfMemoryRange + th.Stack.Memory.DataSize});
        }
    }
    return true;
}

bool IsContainedInRanges(uint64_t start, uint64_t size, const std::vector<AddressRange>& ranges) {
    return std::ranges::any_of(ranges, [start, size](const AddressRange& r) {
        return start >= r.start && start <= r.end && size <= r.end - start;
    });
}

// Drops every MemoryListStream region that is not fully contained in a thread
// stack or a loaded module image. Crashpad saves ~512 bytes around every
// register value (CaptureMemory::PointedToByContext) and, on Windows, the PEB,
// process parameters and environment block. Those slices can land in QEMU
// guest RAM or host buffers holding user data, so only stacks (needed for
// unwinding) and module images (code and globals) are uploaded.
bool DropUnattributedMemoryRegions(std::string* dmp,
                                   const std::optional<IndexedStream>& mem_list_stream,
                                   const std::vector<AddressRange>& stack_ranges,
                                   const std::vector<AddressRange>& module_ranges) {
    if (!mem_list_stream.has_value() || IsEmptyLocation(mem_list_stream->location)) {
        return true;
    }
    const MINIDUMP_LOCATION_DESCRIPTOR& loc = mem_list_stream->location;
    uint32_t count = 0;
    if (loc.Rva == 0 || loc.DataSize < sizeof(uint32_t) ||
        !HasBounds(dmp->size(), loc.Rva, loc.DataSize) || !ReadPod(*dmp, loc.Rva, &count)) {
        LOG(WARNING) << "Failed to scrub minidump MemoryListStream: RVA 0x" << std::hex << loc.Rva
                     << std::dec << " (size " << loc.DataSize << ") exceeds file size "
                     << dmp->size() << "; rejecting minidump so unverified bytes are not uploaded.";
        return false;
    }
    const uint64_t ranges_bytes = static_cast<uint64_t>(count) * sizeof(MINIDUMP_MEMORY_DESCRIPTOR);
    const size_t header_bytes = (loc.DataSize == kMemoryListAlignedHeaderBytes + ranges_bytes)
                                        ? kMemoryListAlignedHeaderBytes
                                        : sizeof(uint32_t);
    const uint64_t ranges_off = static_cast<uint64_t>(loc.Rva) + header_bytes;
    if (loc.DataSize < header_bytes + ranges_bytes ||
        !HasBounds(dmp->size(), ranges_off, ranges_bytes)) {
        LOG(WARNING) << "Failed to scrub minidump MemoryListStream: " << count << " descriptors ("
                     << ranges_bytes << " bytes) at RVA 0x" << std::hex << loc.Rva << std::dec
                     << " exceed stream size " << loc.DataSize << " or file size " << dmp->size()
                     << "; rejecting minidump so unverified bytes are not uploaded.";
        return false;
    }

    uint32_t kept_count = 0;
    for (uint32_t i = 0; i < count; ++i) {
        MINIDUMP_MEMORY_DESCRIPTOR desc{};
        ReadPod(*dmp, ranges_off + static_cast<uint64_t>(i) * sizeof(MINIDUMP_MEMORY_DESCRIPTOR),
                &desc);
        if (desc.Memory.DataSize == 0) {
            continue;
        }
        if (desc.Memory.Rva == 0 ||
            !HasBounds(dmp->size(), desc.Memory.Rva, desc.Memory.DataSize) ||
            desc.StartOfMemoryRange > std::numeric_limits<uint64_t>::max() - desc.Memory.DataSize) {
            LOG(WARNING) << "Failed to scrub minidump MemoryListStream: descriptor " << i
                         << " at RVA 0x" << std::hex << desc.Memory.Rva << std::dec << " (size "
                         << desc.Memory.DataSize << ") exceeds file size " << dmp->size()
                         << "; rejecting minidump so unverified bytes are not uploaded.";
            return false;
        }
        if (!IsContainedInRanges(desc.StartOfMemoryRange, desc.Memory.DataSize, stack_ranges) &&
            !IsContainedInRanges(desc.StartOfMemoryRange, desc.Memory.DataSize, module_ranges)) {
            std::memset(dmp->data() + desc.Memory.Rva, 0, desc.Memory.DataSize);
            continue;
        }
        // Compact surviving descriptors so Breakpad's MinidumpMemoryList::Read() never sees
        // DataSize == 0 or a stream DataSize that disagrees with the count.
        WritePod(
                dmp,
                ranges_off + static_cast<uint64_t>(kept_count) * sizeof(MINIDUMP_MEMORY_DESCRIPTOR),
                desc);
        ++kept_count;
    }
    if (kept_count == count) {
        return true;
    }
    const uint64_t kept_bytes =
            static_cast<uint64_t>(kept_count) * sizeof(MINIDUMP_MEMORY_DESCRIPTOR);
    std::memset(dmp->data() + ranges_off + kept_bytes, 0, ranges_bytes - kept_bytes);
    WritePod(dmp, loc.Rva, kept_count);

    MINIDUMP_DIRECTORY dir_entry{};
    if (!ReadPod(*dmp, mem_list_stream->dir_entry_offset, &dir_entry)) {
        return false;
    }
    dir_entry.Location.DataSize = static_cast<uint32_t>(header_bytes + kept_bytes);
    WritePod(dmp, mem_list_stream->dir_entry_offset, dir_entry);
    return true;
}

bool ReadEntireStream(crashpad::FileReaderInterface* reader, std::string* out) {
    if (reader == nullptr || !reader->SeekSet(0)) {
        LOG(WARNING) << "Failed to scrub minidump: input FileReaderInterface is null or failed to "
                        "seek to offset 0; rejecting minidump.";
        return false;
    }
    out->clear();
    char chunk[kReadChunkSize.Bytes()];
    while (true) {
        const crashpad::FileOperationResult n = reader->Read(chunk, sizeof(chunk));
        if (n < 0) {
            LOG(WARNING) << "Failed to scrub minidump: FileReaderInterface::Read failed after "
                         << out->size() << " bytes; rejecting minidump.";
            return false;
        }
        if (n == 0) {
            break;
        }
        out->append(chunk, static_cast<size_t>(n));
    }
    return true;
}

bool IndexMinidumpStreams(const std::string& dmp, const MINIDUMP_HEADER& header,
                          StreamLocations* locs) {
    for (uint32_t i = 0; i < header.NumberOfStreams; ++i) {
        const uint64_t entry_off =
                header.StreamDirectoryRva + static_cast<uint64_t>(i) * sizeof(MINIDUMP_DIRECTORY);
        MINIDUMP_DIRECTORY entry{};
        if (!ReadPod(dmp, entry_off, &entry)) {
            LOG(WARNING) << "Failed to scrub minidump: stream directory entry " << i << " at RVA 0x"
                         << std::hex << entry_off << std::dec << " exceeds file size " << dmp.size()
                         << "; rejecting minidump.";
            return false;
        }
        const IndexedStream indexed{entry.Location, entry_off};
        switch (entry.StreamType) {
        case crashpad::kMinidumpStreamTypeSystemInfo:
            locs->system_info = indexed;
            break;
        case crashpad::kMinidumpStreamTypeMiscInfo:
            locs->misc_info = indexed;
            break;
        case crashpad::kMinidumpStreamTypeCrashpadInfo:
            locs->crashpad_info = indexed;
            break;
        case crashpad::kMinidumpStreamTypeModuleList:
            locs->module_list = indexed;
            break;
        case crashpad::kMinidumpStreamTypeUnloadedModuleList:
            locs->unloaded_module_list = indexed;
            break;
        case crashpad::kMinidumpStreamTypeThreadList:
            locs->thread_list = indexed;
            break;
        case crashpad::kMinidumpStreamTypeMemoryList:
            locs->memory_list = indexed;
            break;
        default:
            break;
        }
    }
    return true;
}

bool ParseSystemInfoStream(const std::string& dmp,
                           const std::optional<IndexedStream>& sys_info_stream,
                           bool require_present,
                           std::optional<MINIDUMP_SYSTEM_INFO>* sys_info_out) {
    *sys_info_out = std::nullopt;
    if (!sys_info_stream.has_value() || IsEmptyLocation(sys_info_stream->location)) {
        if (require_present) {
            LOG(WARNING) << "Failed to scrub minidump: SystemInfoStream is missing while thread or "
                            "memory streams are present; rejecting minidump so OS-specific PII "
                            "scrubbing cannot be bypassed.";
            return false;
        }
        return true;
    }
    const MINIDUMP_LOCATION_DESCRIPTOR& loc = sys_info_stream->location;
    if (loc.Rva == 0 || loc.DataSize < sizeof(MINIDUMP_SYSTEM_INFO) ||
        !HasBounds(dmp.size(), loc.Rva, loc.DataSize)) {
        LOG(WARNING) << "Failed to scrub minidump SystemInfoStream: RVA 0x" << std::hex << loc.Rva
                     << std::dec << " (size " << loc.DataSize << ", min required "
                     << sizeof(MINIDUMP_SYSTEM_INFO) << ") exceeds file size " << dmp.size()
                     << "; rejecting minidump so unverified bytes are not uploaded.";
        return false;
    }
    MINIDUMP_SYSTEM_INFO parsed{};
    if (!ReadPod(dmp, loc.Rva, &parsed)) {
        return false;
    }
    *sys_info_out = parsed;
    return true;
}

bool ParseMiscProcessId(const std::string& dmp,
                        const std::optional<IndexedStream>& misc_info_stream,
                        std::optional<uint32_t>* process_id_out) {
    *process_id_out = std::nullopt;
    if (!misc_info_stream.has_value() || IsEmptyLocation(misc_info_stream->location)) {
        return true;
    }
    const MINIDUMP_LOCATION_DESCRIPTOR& loc = misc_info_stream->location;
    if (loc.Rva == 0 || loc.DataSize < sizeof(MINIDUMP_MISC_INFO) ||
        !HasBounds(dmp.size(), loc.Rva, loc.DataSize)) {
        LOG(WARNING) << "Failed to scrub minidump MiscInfoStream: RVA 0x" << std::hex << loc.Rva
                     << std::dec << " (size " << loc.DataSize << ", min required "
                     << sizeof(MINIDUMP_MISC_INFO) << ") exceeds file size " << dmp.size()
                     << "; rejecting minidump so unverified bytes are not uploaded.";
        return false;
    }
    MINIDUMP_MISC_INFO misc{};
    if (!ReadPod(dmp, loc.Rva, &misc)) {
        return false;
    }
    if ((misc.Flags1 & MINIDUMP_MISC1_PROCESS_ID) != 0 && misc.ProcessId != 0) {
        *process_id_out = misc.ProcessId;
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
        LOG(WARNING) << "Failed to scrub minidump: sanitized_out StringFile pointer is null.";
        return false;
    }
    std::string dmp;
    if (!ReadEntireStream(reader, &dmp)) {
        return false;
    }

    MINIDUMP_HEADER header{};
    if (!ReadPod(dmp, 0, &header) || header.Signature != MINIDUMP_SIGNATURE) {
        LOG(WARNING) << "Failed to scrub minidump: invalid or truncated MINIDUMP_HEADER (file_size="
                     << dmp.size() << ", signature=0x" << std::hex << header.Signature << std::dec
                     << ", expected 0x" << std::hex << MINIDUMP_SIGNATURE << std::dec
                     << "); rejecting minidump.";
        return false;
    }

    const uint64_t dir_bytes =
            static_cast<uint64_t>(header.NumberOfStreams) * sizeof(MINIDUMP_DIRECTORY);
    if (!HasBounds(dmp.size(), header.StreamDirectoryRva, dir_bytes)) {
        LOG(WARNING) << "Failed to scrub minidump: StreamDirectoryRva 0x" << std::hex
                     << header.StreamDirectoryRva << std::dec << " (" << header.NumberOfStreams
                     << " streams, " << dir_bytes << " bytes) exceeds file size " << dmp.size()
                     << "; rejecting minidump.";
        return false;
    }

    StreamLocations locs;
    if (!IndexMinidumpStreams(dmp, header, &locs)) {
        return false;
    }

    const bool has_os_dependent_streams =
            (locs.thread_list.has_value() && !IsEmptyLocation(locs.thread_list->location)) ||
            (locs.memory_list.has_value() && !IsEmptyLocation(locs.memory_list->location));
    std::optional<MINIDUMP_SYSTEM_INFO> sys_info;
    std::optional<uint32_t> process_id;
    if (!ParseSystemInfoStream(dmp, locs.system_info, has_os_dependent_streams, &sys_info) ||
        !ParseMiscProcessId(dmp, locs.misc_info, &process_id)) {
        return false;
    }

    if (locs.crashpad_info.has_value() &&
        !ScrubCrashpadInfoStream(&dmp, locs.crashpad_info->location)) {
        return false;
    }

    std::vector<AddressRange> module_ranges;
    if (locs.module_list.has_value() &&
        !ScrubModuleListStream(&dmp, locs.module_list->location, &module_ranges)) {
        return false;
    }
    if (locs.unloaded_module_list.has_value() &&
        !ScrubUnloadedModuleListStream(&dmp, locs.unloaded_module_list->location)) {
        return false;
    }

    std::vector<AddressRange> stack_ranges;
    if (!CollectThreadStacksAndScrubMainStack(&dmp, locs.thread_list, locs.memory_list, sys_info,
                                              process_id, module_ranges, &stack_ranges) ||
        !DropUnattributedMemoryRegions(&dmp, locs.memory_list, stack_ranges, module_ranges)) {
        return false;
    }

    sanitized_out->SetString(dmp);
    return sanitized_out->SeekSet(0);
}

}  // namespace android::crashreport
