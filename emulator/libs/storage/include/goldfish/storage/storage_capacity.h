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
#pragma once

#include <cstdint>
#include <iostream>
#include <string>
#include <string_view>

#include "absl/status/statusor.h"
#include "absl/strings/str_format.h"

namespace android::base {

/**
 * @brief Class representing storage capacity.
 */
class StorageCapacity {
  public:
    using ValueType = uint64_t;

    template <typename Sink>
    friend void AbslStringify(Sink& sink, const StorageCapacity& sc) {
        absl::Format(&sink, "%s", sc.String());
    }

    /**
     * @brief Enum for representing storage capacity units.
     */
    enum class Unit : uint8_t {
        kB,    ///< Bytes
        kKiB,  ///< Kibibytes (1024 B)
        kMiB,  ///< Mebibytes (1024 KiB)
        kGiB,  ///< Gibibytes (1024 MiB)
        kTiB   ///< Tebibytes (1024 GiB)
    };

    constexpr StorageCapacity() noexcept = default;

    /**
     * @brief Constructor taking bytes as input.
     * @param bytes The storage capacity in bytes.
     */
    constexpr StorageCapacity(ValueType bytes) noexcept : bytes_(bytes) {}  // NOLINT

    /**
     * @brief Constructor taking a raw value and unit for storage capacity.
     *
     * This constructor allows you to specify a raw value for storage capacity,
     * along with the units of that value. The internal representation will
     * be in bytes.
     *
     * @param bytes The raw numeric value representing the storage capacity.
     * @param unit The unit of the provided value (B, KiB, MiB, GiB, TiB).
     */
    constexpr StorageCapacity(ValueType bytes, Unit unit) noexcept {
        switch (unit) {
        case Unit::kB:
            bytes_ = bytes;
            break;
        case Unit::kKiB:
            bytes_ = bytes * 1024ULL;
            break;
        case Unit::kMiB:
            bytes_ = bytes * 1024ULL * 1024ULL;
            break;
        case Unit::kGiB:
            bytes_ = bytes * 1024ULL * 1024ULL * 1024ULL;
            break;
        case Unit::kTiB:
            bytes_ = bytes * 1024ULL * 1024ULL * 1024ULL * 1024ULL;
            break;
        default:
            bytes_ = bytes;
            break;
        }
    }

    /**
     * @brief Get the storage capacity in bytes.
     * @return The storage capacity in bytes.
     */
    constexpr ValueType Bytes() const noexcept { return bytes_; }

    /**
     * @brief Get the storage capacity truncated to kibibytes (1024 B).
     * @return The storage capacity in KiB.
     */
    constexpr ValueType KiB() const noexcept { return bytes_ >> 10U; }

    /**
     * @brief Get the storage capacity truncated to mebibytes (1024 KiB).
     * @return The storage capacity in MiB.
     */
    constexpr ValueType MiB() const noexcept { return bytes_ >> 20U; }

    /**
     * @brief Get the storage capacity truncated to gibibytes (1024 MiB).
     * @return The storage capacity in GiB.
     */
    constexpr ValueType GiB() const noexcept { return bytes_ >> 30U; }

    /**
     * @brief Get the storage capacity truncated to tebibytes (1024 GiB).
     * @return The storage capacity in TiB.
     */
    constexpr ValueType TiB() const noexcept { return bytes_ >> 40U; }

    /**
     * @brief Aligns the current storage capacity up to a multiple of the
     * provided alignment.
     *
     * If `align` is zero, returns `*this` unchanged.
     *
     * @param align The desired alignment (a StorageCapacity object).
     * @return A new StorageCapacity object with its capacity aligned.
     */
    constexpr StorageCapacity Align(StorageCapacity align) const noexcept {
        const ValueType align_bytes = align.Bytes();
        if (align_bytes == 0U) {
            return *this;
        }
        const ValueType rem = bytes_ % align_bytes;
        if (rem == 0U) {
            return *this;
        }
        return StorageCapacity(bytes_ + (align_bytes - rem));  // NOLINT
    }

    /**
     * @brief Stream insertion operator (<<) for outputting StorageCapacity
     * objects.
     *
     * @param os The output stream to write to.
     * @param capacity The StorageCapacity object to output.
     * @return A reference to the output stream.
     */
    friend std::ostream& operator<<(std::ostream& os, const StorageCapacity& capacity) {
        os << capacity.String();
        return os;
    }

    /**
     * @brief Returns a human-readable string representation of the storage
     * capacity.
     *
     * Automatically selects the most appropriate unit (B, K, M, G, T) for
     * display.
     *
     * @return A string representing the capacity.
     */
    std::string String() const;

    /**
     * @brief Parses a string representation of storage capacity, treating bare
     * numbers without a unit suffix as bytes.
     * @param str The string representation of storage capacity.
     * @return An absl::StatusOr containing the parsed storage capacity on
     * success, or an error status on failure.
     */
    static absl::StatusOr<StorageCapacity> Parse(std::string_view str);

    /**
     * @brief Parses a string representation of storage capacity, interpreting
     * bare numbers without a unit suffix in `default_unit`.
     * @param str The string representation of storage capacity.
     * @param default_unit The unit assumed when `str` has no unit suffix.
     * @return An absl::StatusOr containing the parsed storage capacity on
     * success, or an error status on failure.
     */
    static absl::StatusOr<StorageCapacity> Parse(std::string_view str, Unit default_unit);

    // Comparison operators
    constexpr bool operator==(const StorageCapacity& rhs) const noexcept {
        return bytes_ == rhs.bytes_;
    }
    constexpr bool operator!=(const StorageCapacity& rhs) const noexcept {
        return bytes_ != rhs.bytes_;
    }
    constexpr bool operator<(const StorageCapacity& rhs) const noexcept {
        return bytes_ < rhs.bytes_;
    }
    constexpr bool operator<=(const StorageCapacity& rhs) const noexcept {
        return bytes_ <= rhs.bytes_;
    }
    constexpr bool operator>(const StorageCapacity& rhs) const noexcept {
        return bytes_ > rhs.bytes_;
    }
    constexpr bool operator>=(const StorageCapacity& rhs) const noexcept {
        return bytes_ >= rhs.bytes_;
    }

    /**
     * @brief Multiplies a StorageCapacity object by a scalar value.
     *
     * @param scalar The scalar value to multiply by.
     * @return A new StorageCapacity object with the capacity multiplied.
     */
    constexpr StorageCapacity operator*(ValueType scalar) const noexcept {
        return StorageCapacity(bytes_ * scalar);  // NOLINT
    }

    /**
     * @brief Multiplies a scalar value by a StorageCapacity object.
     *
     * @param scalar The scalar value to multiply by.
     * @param rhs The StorageCapacity object to multiply.
     * @return A new StorageCapacity object with the capacity multiplied.
     */
    friend constexpr StorageCapacity operator*(ValueType scalar, StorageCapacity rhs) noexcept {
        return StorageCapacity(scalar * rhs.bytes_);  // NOLINT
    }

    /**
     * @brief Multiplies the current StorageCapacity by a scalar value
     * (in-place).
     *
     * @param scalar The scalar value to multiply by.
     * @return A reference to the modified StorageCapacity object (`*this`).
     */
    constexpr StorageCapacity& operator*=(ValueType scalar) noexcept {
        bytes_ *= scalar;
        return *this;
    }

    /**
     * @brief Adds two StorageCapacity objects.
     *
     * @param rhs The StorageCapacity object to add.
     * @return A new StorageCapacity object representing the sum of the
     * capacities.
     */
    constexpr StorageCapacity operator+(const StorageCapacity& rhs) const noexcept {
        return StorageCapacity(bytes_ + rhs.bytes_);  // NOLINT
    }

    /**
     * @brief Adds another StorageCapacity to the current one (in-place).
     *
     * @param rhs The StorageCapacity object to add.
     * @return A reference to the modified StorageCapacity object (`*this`).
     */
    constexpr StorageCapacity& operator+=(const StorageCapacity& rhs) noexcept {
        bytes_ += rhs.bytes_;
        return *this;
    }

    /**
     * @brief Subtracts another StorageCapacity from the current one (in-place),
     * saturating at 0 bytes on underflow.
     *
     * @param rhs The StorageCapacity object to subtract.
     * @return A reference to the modified StorageCapacity object (`*this`).
     */
    constexpr StorageCapacity& operator-=(const StorageCapacity& rhs) noexcept {
        bytes_ = (bytes_ >= rhs.bytes_) ? (bytes_ - rhs.bytes_) : 0U;
        return *this;
    }

    /**
     * @brief Subtracts two StorageCapacity objects, saturating at 0 bytes on
     * underflow.
     *
     * @param rhs The StorageCapacity object to subtract.
     * @return A new StorageCapacity object representing the difference between
     * the capacities (or 0_B if `rhs > *this`).
     */
    constexpr StorageCapacity operator-(const StorageCapacity& rhs) const noexcept {
        return StorageCapacity((bytes_ >= rhs.bytes_) ? (bytes_ - rhs.bytes_) : 0U);  // NOLINT
    }

  private:
    ValueType bytes_ = 0U;  ///< The storage capacity in bytes.
};

// User-defined literals
/**
 * @brief User-defined literal for bytes (B) following IEEE 1541.
 * @param value The value to convert to bytes.
 * @return StorageCapacity object representing the capacity in bytes.
 */
constexpr StorageCapacity operator""_B(unsigned long long value) noexcept {  // NOLINT
    return StorageCapacity(value);                                           // NOLINT
}

/**
 * @brief User-defined literal for kibibytes (KiB) following IEEE 1541.
 * @param value The value to convert to kibibytes.
 * @return StorageCapacity object representing the capacity in kibibytes.
 */
constexpr StorageCapacity operator""_KiB(unsigned long long value) noexcept {  // NOLINT
    return StorageCapacity(value, StorageCapacity::Unit::kKiB);                // NOLINT
}

/**
 * @brief User-defined literal for mebibytes (MiB) following IEEE 1541.
 * @param value The value to convert to mebibytes.
 * @return StorageCapacity object representing the capacity in mebibytes.
 */
constexpr StorageCapacity operator""_MiB(unsigned long long value) noexcept {  // NOLINT
    return StorageCapacity(value, StorageCapacity::Unit::kMiB);                // NOLINT
}

/**
 * @brief User-defined literal for gibibytes (GiB) following IEEE 1541.
 * @param value The value to convert to gibibytes.
 * @return StorageCapacity object representing the capacity in gibibytes.
 */
constexpr StorageCapacity operator""_GiB(unsigned long long value) noexcept {  // NOLINT
    return StorageCapacity(value, StorageCapacity::Unit::kGiB);                // NOLINT
}

/**
 * @brief User-defined literal for tebibytes (TiB) following IEEE 1541.
 * @param value The value to convert to tebibytes.
 * @return StorageCapacity object representing the capacity in tebibytes.
 */
constexpr StorageCapacity operator""_TiB(unsigned long long value) noexcept {  // NOLINT
    return StorageCapacity(value, StorageCapacity::Unit::kTiB);                // NOLINT
}

}  // namespace android::base

namespace goldfish::storage {

using ::android::base::StorageCapacity;
using ::android::base::operator""_B;
using ::android::base::operator""_KiB;
using ::android::base::operator""_MiB;
using ::android::base::operator""_GiB;
using ::android::base::operator""_TiB;

}  // namespace goldfish::storage
