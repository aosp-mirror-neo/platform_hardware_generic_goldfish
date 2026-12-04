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

#include <cstdint>
#include <limits>
#include <string_view>

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "gtest/gtest.h"

namespace android::base {
namespace {

constexpr StorageCapacity kConstexprBytes = 512_B;
constexpr StorageCapacity kConstexprKiB = 4_KiB;
constexpr StorageCapacity kConstexprMiB = 2_MiB;
constexpr StorageCapacity kConstexprGiB = 3_GiB;
constexpr StorageCapacity kConstexprTiB = 1_TiB;

static_assert(kConstexprBytes.Bytes() == 512ULL);
static_assert(kConstexprKiB.Bytes() == 4096ULL);
static_assert(kConstexprKiB.KiB() == 4ULL);
static_assert(kConstexprMiB.MiB() == 2ULL);
static_assert(kConstexprMiB.KiB() == 2048ULL);
static_assert(kConstexprGiB.GiB() == 3ULL);
static_assert(kConstexprGiB.MiB() == 3072ULL);
static_assert(kConstexprTiB.TiB() == 1ULL);
static_assert(kConstexprTiB.GiB() == 1024ULL);
static_assert((1_KiB + 3_KiB) == 4_KiB);
static_assert((2_MiB * 4ULL) == 8_MiB);
static_assert((4ULL * 2_MiB) == 8_MiB);
static_assert((5_MiB - 2_MiB) == 3_MiB);
static_assert((2_MiB - 5_MiB) == 0_B);
static_assert((1500_B).Align(1_KiB) == 2_KiB);
static_assert((1500_B).Align(0_B) == 1500_B);
static_assert(1_KiB < 1_MiB);
static_assert(goldfish::storage::StorageCapacity(64_MiB).MiB() == 64ULL);

TEST(StorageCapacityTest, ParseValidStrings) {
    absl::StatusOr<StorageCapacity> result = StorageCapacity::Parse("1024");
    absl::StatusOr<StorageCapacity> result_b = StorageCapacity::Parse("1024B");
    absl::StatusOr<StorageCapacity> result_kb = StorageCapacity::Parse("1024k");
    absl::StatusOr<StorageCapacity> result_kib = StorageCapacity::Parse("1024KiB");
    absl::StatusOr<StorageCapacity> result_mb = StorageCapacity::Parse("2m");
    absl::StatusOr<StorageCapacity> result_mib = StorageCapacity::Parse("2MiB");
    absl::StatusOr<StorageCapacity> result_gb = StorageCapacity::Parse("4G");
    absl::StatusOr<StorageCapacity> result_gib = StorageCapacity::Parse("4GiB");
    absl::StatusOr<StorageCapacity> result_tb = StorageCapacity::Parse("4T");
    absl::StatusOr<StorageCapacity> result_tib = StorageCapacity::Parse("4TiB");

    ASSERT_TRUE(result.ok());
    ASSERT_TRUE(result_b.ok());
    ASSERT_TRUE(result_kb.ok());
    ASSERT_TRUE(result_kib.ok());
    ASSERT_TRUE(result_mb.ok());
    ASSERT_TRUE(result_mib.ok());
    ASSERT_TRUE(result_gb.ok());
    ASSERT_TRUE(result_gib.ok());
    ASSERT_TRUE(result_tb.ok());
    ASSERT_TRUE(result_tib.ok());

    EXPECT_EQ(result->Bytes(), 1024ULL);
    EXPECT_EQ(result_b->Bytes(), 1024ULL);
    EXPECT_EQ(result_kb->Bytes(), 1024ULL * 1024ULL);
    EXPECT_EQ(result_kib->Bytes(), 1024ULL * 1024ULL);
    EXPECT_EQ(result_mb->Bytes(), 2ULL * 1024ULL * 1024ULL);
    EXPECT_EQ(result_mib->Bytes(), 2ULL * 1024ULL * 1024ULL);
    EXPECT_EQ(result_gb->Bytes(), 4ULL * 1024ULL * 1024ULL * 1024ULL);
    EXPECT_EQ(result_gib->Bytes(), 4ULL * 1024ULL * 1024ULL * 1024ULL);
    EXPECT_EQ(result_tb->Bytes(), 4ULL * 1024ULL * 1024ULL * 1024ULL * 1024ULL);
    EXPECT_EQ(result_tib->Bytes(), 4ULL * 1024ULL * 1024ULL * 1024ULL * 1024ULL);
}

TEST(StorageCapacityTest, ParseValidStringViewWithoutNullTerminate) {
    char str[] = {'8', 'k', 'b'};

    absl::StatusOr<StorageCapacity> result =
            StorageCapacity::Parse(std::string_view(str, sizeof(str)));

    ASSERT_TRUE(result.ok());
    EXPECT_EQ(result->Bytes(), 8ULL * 1024ULL);
}

TEST(StorageCapacityTest, ParseInvalidStrings) {
    absl::StatusOr<StorageCapacity> result_invalid = StorageCapacity::Parse("invalid");

    ASSERT_FALSE(result_invalid.ok());
    EXPECT_EQ(result_invalid.status().code(), absl::StatusCode::kInvalidArgument);
}

TEST(StorageCapacityTest, ParseRejectsTrailingGarbageAndShiftOverflow) {
    for (const std::string_view input : {"2Mfoo", "10Bbar", "8kbb", "3.14K", "123X"}) {
        absl::StatusOr<StorageCapacity> result = StorageCapacity::Parse(input);
        ASSERT_FALSE(result.ok()) << "Expected failure for input: " << input;
        EXPECT_EQ(result.status().code(), absl::StatusCode::kInvalidArgument);
    }

    absl::StatusOr<StorageCapacity> shift_overflow = StorageCapacity::Parse("16777216T");
    ASSERT_FALSE(shift_overflow.ok());
    EXPECT_EQ(shift_overflow.status().code(), absl::StatusCode::kInvalidArgument);

    absl::StatusOr<StorageCapacity> max_tib = StorageCapacity::Parse("16777215T");
    ASSERT_TRUE(max_tib.ok());
    EXPECT_EQ(max_tib->TiB(), 16777215ULL);
}

TEST(StorageCapacityTest, StringRepresentation) {
    EXPECT_EQ(StorageCapacity(1024ULL).String(), "1K");
    EXPECT_EQ(StorageCapacity(1024ULL * 1024ULL).String(), "1M");
    EXPECT_EQ(StorageCapacity(1024ULL * 1024ULL * 1024ULL).String(), "1G");
    EXPECT_EQ(StorageCapacity(2048ULL).String(), "2K");
    EXPECT_EQ(StorageCapacity(1ULL, StorageCapacity::Unit::kTiB).String(), "1T");
}

TEST(StorageCapacityTest, AlignMethod) {
    StorageCapacity capacity1(1500ULL);
    StorageCapacity alignment1(1024ULL);
    EXPECT_EQ(capacity1.Align(alignment1).Bytes(), 2048ULL);

    StorageCapacity capacity2(3000ULL);
    StorageCapacity alignment2(2048ULL);
    EXPECT_EQ(capacity2.Align(alignment2).Bytes(), 4096ULL);

    StorageCapacity capacity3(5000ULL);
    StorageCapacity alignment3(4096ULL);
    EXPECT_EQ(capacity3.Align(alignment3).Bytes(), 8192ULL);

    EXPECT_EQ(capacity1.Align(0_B), capacity1);

    const uint64_t high_aligned = std::numeric_limits<uint64_t>::max() - 4095ULL;
    const StorageCapacity high_unaligned(high_aligned - 16ULL);
    EXPECT_EQ(high_unaligned.Align(4_KiB).Bytes(), high_aligned);
}

TEST(StorageCapacityTest, UserDefinedLiteralsAndUnitAccessors) {
    StorageCapacity a = 8_B;
    StorageCapacity x = 1024_KiB;
    StorageCapacity y = 2_MiB;
    StorageCapacity z = 4_GiB;
    StorageCapacity t = 3_TiB;

    EXPECT_EQ(a.Bytes(), 8ULL);
    EXPECT_EQ(x.Bytes(), 1024ULL * 1024ULL);
    EXPECT_EQ(x.KiB(), 1024ULL);
    EXPECT_EQ(x.MiB(), 1ULL);
    EXPECT_EQ(y.Bytes(), 2ULL * 1024ULL * 1024ULL);
    EXPECT_EQ(y.MiB(), 2ULL);
    EXPECT_EQ(z.Bytes(), 4ULL * 1024ULL * 1024ULL * 1024ULL);
    EXPECT_EQ(z.GiB(), 4ULL);
    EXPECT_EQ(t.TiB(), 3ULL);
}

TEST(StorageCapacityTest, ArithmeticAndSaturatingSubtraction) {
    StorageCapacity cap = 4_MiB;
    cap += 2_MiB;
    EXPECT_EQ(cap, 6_MiB);

    cap *= 3ULL;
    EXPECT_EQ(cap, 18_MiB);
    EXPECT_EQ(2ULL * 4_GiB, 8_GiB);

    cap -= 8_MiB;
    EXPECT_EQ(cap, 10_MiB);

    EXPECT_EQ(2_MiB - 5_MiB, 0_B);
    cap -= 32_MiB;
    EXPECT_EQ(cap, 0_B);
}

TEST(StorageCapacityTest, ComparisonOperators) {
    StorageCapacity x = 1_KiB;
    StorageCapacity y = 1_MiB;
    StorageCapacity z = 2_MiB;

    EXPECT_EQ(x, StorageCapacity(1024ULL));
    EXPECT_EQ(y, StorageCapacity(1024ULL * 1024ULL));
    EXPECT_EQ(z, StorageCapacity(2ULL * 1024ULL * 1024ULL));

    EXPECT_NE(x, y);
    EXPECT_NE(y, z);
    EXPECT_NE(x, z);

    EXPECT_LT(x, y);
    EXPECT_LT(x, z);
    EXPECT_LT(y, z);

    EXPECT_LE(x, y);
    EXPECT_LE(x, z);
    EXPECT_LE(y, z);
    EXPECT_LE(y, y);

    EXPECT_GT(y, x);
    EXPECT_GT(z, x);
    EXPECT_GT(z, y);

    EXPECT_GE(y, x);
    EXPECT_GE(z, x);
    EXPECT_GE(z, y);
    EXPECT_GE(y, y);
}

TEST(StorageCapacityTest, InvalidNumberErrorMessage) {
    absl::StatusOr<StorageCapacity> result = StorageCapacity::Parse("abc");

    ASSERT_FALSE(result.ok());
    EXPECT_EQ(result.status().code(), absl::StatusCode::kInvalidArgument);
    EXPECT_EQ(result.status().message(), "Invalid number: abc");
}

TEST(StorageCapacityTest, NegativeNumberErrorMessage) {
    absl::StatusOr<StorageCapacity> result = StorageCapacity::Parse("-20");

    ASSERT_FALSE(result.ok());
    EXPECT_EQ(result.status().code(), absl::StatusCode::kInvalidArgument);
    EXPECT_EQ(result.status().message(), "Invalid number: -20");
}

TEST(StorageCapacityTest, NumberOutOfRangeErrorMessage) {
    absl::StatusOr<StorageCapacity> result =
            StorageCapacity::Parse("99999999999999999999999999999999999999");

    ASSERT_FALSE(result.ok());
    EXPECT_EQ(result.status().code(), absl::StatusCode::kInvalidArgument);
    EXPECT_EQ(result.status().message(),
              "Number out of range: 99999999999999999999999999999999999999");
}

TEST(StorageCapacityTest, UnknownLabelErrorMessage) {
    absl::StatusOr<StorageCapacity> result = StorageCapacity::Parse("123X");

    ASSERT_FALSE(result.ok());
    EXPECT_EQ(result.status().code(), absl::StatusCode::kInvalidArgument);
    EXPECT_EQ(result.status().message(), "Unknown label in: 123X");
}

TEST(StorageCapacityTest, ParseWithDefaultUnit) {
    absl::StatusOr<StorageCapacity> bare_mib =
            StorageCapacity::Parse("2048", StorageCapacity::Unit::kMiB);
    ASSERT_TRUE(bare_mib.ok());
    EXPECT_EQ(*bare_mib, 2048_MiB);

    absl::StatusOr<StorageCapacity> zero_mib =
            StorageCapacity::Parse("0", StorageCapacity::Unit::kMiB);
    ASSERT_TRUE(zero_mib.ok());
    EXPECT_EQ(*zero_mib, 0_B);

    absl::StatusOr<StorageCapacity> bare_kib =
            StorageCapacity::Parse("64", StorageCapacity::Unit::kKiB);
    ASSERT_TRUE(bare_kib.ok());
    EXPECT_EQ(*bare_kib, 64_KiB);

    absl::StatusOr<StorageCapacity> bare_gib =
            StorageCapacity::Parse("4", StorageCapacity::Unit::kGiB);
    ASSERT_TRUE(bare_gib.ok());
    EXPECT_EQ(*bare_gib, 4_GiB);

    absl::StatusOr<StorageCapacity> bare_tib =
            StorageCapacity::Parse("2", StorageCapacity::Unit::kTiB);
    ASSERT_TRUE(bare_tib.ok());
    EXPECT_EQ(*bare_tib, 2_TiB);

    // Explicit suffixes override default_unit.
    absl::StatusOr<StorageCapacity> explicit_b =
            StorageCapacity::Parse("1024B", StorageCapacity::Unit::kMiB);
    ASSERT_TRUE(explicit_b.ok());
    EXPECT_EQ(*explicit_b, 1024_B);

    absl::StatusOr<StorageCapacity> explicit_k =
            StorageCapacity::Parse("512K", StorageCapacity::Unit::kMiB);
    ASSERT_TRUE(explicit_k.ok());
    EXPECT_EQ(*explicit_k, 512_KiB);

    absl::StatusOr<StorageCapacity> explicit_m =
            StorageCapacity::Parse("256m", StorageCapacity::Unit::kMiB);
    ASSERT_TRUE(explicit_m.ok());
    EXPECT_EQ(*explicit_m, 256_MiB);

    absl::StatusOr<StorageCapacity> explicit_g =
            StorageCapacity::Parse("4G", StorageCapacity::Unit::kMiB);
    ASSERT_TRUE(explicit_g.ok());
    EXPECT_EQ(*explicit_g, 4_GiB);

    absl::StatusOr<StorageCapacity> explicit_gib =
            StorageCapacity::Parse("4GiB", StorageCapacity::Unit::kMiB);
    ASSERT_TRUE(explicit_gib.ok());
    EXPECT_EQ(*explicit_gib, 4_GiB);

    absl::StatusOr<StorageCapacity> explicit_t =
            StorageCapacity::Parse("1T", StorageCapacity::Unit::kMiB);
    ASSERT_TRUE(explicit_t.ok());
    EXPECT_EQ(*explicit_t, 1_TiB);
}

TEST(StorageCapacityTest, ParseWithDefaultUnitRejectsOverflowAndInvalidInput) {
    absl::StatusOr<StorageCapacity> overflow =
            StorageCapacity::Parse("16777216", StorageCapacity::Unit::kTiB);
    ASSERT_FALSE(overflow.ok());
    EXPECT_EQ(overflow.status().code(), absl::StatusCode::kInvalidArgument);

    absl::StatusOr<StorageCapacity> max_tib =
            StorageCapacity::Parse("16777215", StorageCapacity::Unit::kTiB);
    ASSERT_TRUE(max_tib.ok());
    EXPECT_EQ(max_tib->TiB(), 16777215ULL);

    for (const std::string_view input : {"", "-512", "1.5G", "2048MBx"}) {
        absl::StatusOr<StorageCapacity> result =
                StorageCapacity::Parse(input, StorageCapacity::Unit::kMiB);
        ASSERT_FALSE(result.ok()) << "Expected failure for input: " << input;
        EXPECT_EQ(result.status().code(), absl::StatusCode::kInvalidArgument);
    }
}

}  // namespace
}  // namespace android::base
