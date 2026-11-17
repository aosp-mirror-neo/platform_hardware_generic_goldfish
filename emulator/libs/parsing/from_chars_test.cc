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

#include "goldfish/parsing/from_chars.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <string_view>

namespace goldfish::parsing {
namespace {

TEST(FromCharsTest, ParsesDecimalAndHexStringViewSlicesWithoutDereferencingEnd) {
    constexpr std::string_view kRange = "200000000-280000000";
    const size_t dash = kRange.find('-');
    ASSERT_NE(dash, std::string_view::npos);

    EXPECT_EQ(FromChars<uint64_t>(kRange.substr(0, dash), 16), 0x200000000ULL);
    EXPECT_EQ(FromChars<uint64_t>(kRange.substr(dash + 1U), 16), 0x280000000ULL);
    EXPECT_EQ(FromChars<int>("42", 10), 42);
    EXPECT_EQ(FromChars<uint64_t>("", 16), std::nullopt);
    EXPECT_EQ(FromChars<uint64_t>("12zz", 16), std::nullopt);
    EXPECT_EQ(FromChars<uint8_t>("999", 10), std::nullopt);
}

TEST(FromCharsTest, ParsesFloatingPointStringViewSlices) {
    constexpr std::string_view kCsv = "3.5,bad";
    EXPECT_EQ(FromCharsF<double>(kCsv.substr(0, 3U)), 3.5);
    EXPECT_EQ(FromCharsF<float>(kCsv.substr(0, 3U)), 3.5F);
    EXPECT_EQ(FromCharsF<double>(""), std::nullopt);
    EXPECT_EQ(FromCharsF<double>(kCsv.substr(4U)), std::nullopt);
}

}  // namespace
}  // namespace goldfish::parsing
