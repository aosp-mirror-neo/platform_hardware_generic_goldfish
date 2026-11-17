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

struct IndexedStream {
    MINIDUMP_LOCATION_DESCRIPTOR location{};
    uint64_t dir_entry_offset = 0;
};

struct StreamLocations {
    std::optional<IndexedStream> crashpad_info;
    std::optional<IndexedStream> module_list;
    std::optional<IndexedStream> unloaded_module_list;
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

bool ScrubModuleListStream(std::string* dmp, const MINIDUMP_LOCATION_DESCRIPTOR& loc) {
    uint32_t count = 0;
    uint64_t mods_off = 0;
    if (!ValidateCountedTableLocation(*dmp, "ModuleListStream", loc, sizeof(MINIDUMP_MODULE),
                                      &count, &mods_off)) {
        return false;
    }

    for (uint32_t i = 0; i < count; ++i) {
        const uint64_t entry_off = mods_off + static_cast<uint64_t>(i) * sizeof(MINIDUMP_MODULE);
        MINIDUMP_MODULE mod{};
        if (!ReadPod(*dmp, entry_off, &mod)) {
            return false;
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
        case crashpad::kMinidumpStreamTypeCrashpadInfo:
            locs->crashpad_info = indexed;
            break;
        case crashpad::kMinidumpStreamTypeModuleList:
            locs->module_list = indexed;
            break;
        case crashpad::kMinidumpStreamTypeUnloadedModuleList:
            locs->unloaded_module_list = indexed;
            break;
        default:
            break;
        }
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

    if (locs.crashpad_info.has_value() &&
        !ScrubCrashpadInfoStream(&dmp, locs.crashpad_info->location)) {
        return false;
    }

    if (locs.module_list.has_value() && !ScrubModuleListStream(&dmp, locs.module_list->location)) {
        return false;
    }
    if (locs.unloaded_module_list.has_value() &&
        !ScrubUnloadedModuleListStream(&dmp, locs.unloaded_module_list->location)) {
        return false;
    }

    sanitized_out->SetString(dmp);
    return sanitized_out->SeekSet(0);
}

}  // namespace android::crashreport
