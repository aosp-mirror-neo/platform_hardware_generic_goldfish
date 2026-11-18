// Copyright (C) 2024 The Android Open Source Project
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
#include "goldfish/storage/storage_capacity.h"

#include <charconv>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>
#include <system_error>

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/ascii.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"

namespace android::base {

namespace {

absl::StatusOr<unsigned> UnitShift(const StorageCapacity::Unit unit) {
    switch (unit) {
    case StorageCapacity::Unit::kB:
        return 0U;
    case StorageCapacity::Unit::kKiB:
        return 10U;
    case StorageCapacity::Unit::kMiB:
        return 20U;
    case StorageCapacity::Unit::kGiB:
        return 30U;
    case StorageCapacity::Unit::kTiB:
        return 40U;
    }
    return absl::InvalidArgumentError(absl::StrCat("Unsupported storage capacity default unit: ",
                                                   static_cast<unsigned>(unit)));
}

absl::StatusOr<unsigned> ParseUnitShift(const std::string_view suffix,
                                        const std::string_view full_str,
                                        const StorageCapacity::Unit default_unit) {
    if (suffix.empty()) {
        return UnitShift(default_unit);
    }
    if (absl::EqualsIgnoreCase(suffix, "b")) {
        return 0U;
    }

    unsigned shift = 0U;
    switch (absl::ascii_tolower(static_cast<unsigned char>(suffix[0]))) {
    case 'k':
        shift = 10U;
        break;
    case 'm':
        shift = 20U;
        break;
    case 'g':
        shift = 30U;
        break;
    case 't':
        shift = 40U;
        break;
    default:
        return absl::InvalidArgumentError(absl::StrCat("Unknown label in: ", full_str));
    }

    const std::string_view tail = suffix.substr(1);
    if (!tail.empty() && !absl::EqualsIgnoreCase(tail, "b") &&
        !absl::EqualsIgnoreCase(tail, "ib")) {
        return absl::InvalidArgumentError(absl::StrCat("Unknown label in: ", full_str));
    }

    return shift;
}

absl::StatusOr<uint64_t> ParseFromString(const std::string_view str,
                                         const StorageCapacity::Unit default_unit) {
    uint64_t result = 0U;
    const char* const begin = str.data();
    const char* const end = begin + str.size();

    auto [ptr, ec] = std::from_chars(begin, end, result, 10);
    if (ec == std::errc::invalid_argument) {
        return absl::InvalidArgumentError(absl::StrCat("Invalid number: ", str));
    }
    if (ec == std::errc::result_out_of_range) {
        return absl::InvalidArgumentError(absl::StrCat("Number out of range: ", str));
    }
    if (ec != std::errc{}) {
        return absl::UnknownError(absl::StrCat("Unknown error for: ", str));
    }

    const std::string_view suffix(ptr, static_cast<size_t>(end - ptr));
    absl::StatusOr<unsigned> shift = ParseUnitShift(suffix, str, default_unit);
    if (!shift.ok()) {
        return shift.status();
    }

    if (*shift > 0U) {
        if (result > (std::numeric_limits<uint64_t>::max() >> *shift)) {
            return absl::InvalidArgumentError(absl::StrCat("Number out of range: ", str));
        }
        result <<= *shift;
    }

    return result;
}

}  // namespace

std::string StorageCapacity::String() const {
    constexpr unsigned kShiftT = 40U;
    constexpr unsigned kShiftG = 30U;
    constexpr unsigned kShiftM = 20U;
    constexpr unsigned kShiftK = 10U;

    const auto is_multiple_of = [](const ValueType value, const unsigned shift) -> ValueType {
        constexpr ValueType kOne = 1ULL;
        const ValueType n = value >> shift;
        if (n != 0U && (value & ((kOne << shift) - 1ULL)) == 0U) {
            return n;
        }
        return 0U;
    };

    if (const ValueType n = is_multiple_of(bytes_, kShiftT); n != 0U) {
        return absl::StrCat(n, "T");
    }
    if (const ValueType n = is_multiple_of(bytes_, kShiftG); n != 0U) {
        return absl::StrCat(n, "G");
    }
    if (const ValueType n = is_multiple_of(bytes_, kShiftM); n != 0U) {
        return absl::StrCat(n, "M");
    }
    if (const ValueType n = is_multiple_of(bytes_, kShiftK); n != 0U) {
        return absl::StrCat(n, "K");
    }

    return absl::StrCat(bytes_, "B");
}

absl::StatusOr<StorageCapacity> StorageCapacity::Parse(const std::string_view str) {
    return Parse(str, Unit::kB);
}

absl::StatusOr<StorageCapacity> StorageCapacity::Parse(const std::string_view str,
                                                       const Unit default_unit) {
    absl::StatusOr<uint64_t> parsed_bytes = ParseFromString(str, default_unit);
    if (!parsed_bytes.ok()) {
        return parsed_bytes.status();
    }
    return StorageCapacity(*parsed_bytes);
}

}  // namespace android::base
