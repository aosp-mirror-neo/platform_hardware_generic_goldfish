/* Copyright 2026 The Android Open Source Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 * http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include "goldfish/parsing/utf16.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <ios>
#include <string>
#include <string_view>

#include "goldfish/parsing/utf8_iterator.h"

namespace goldfish::parsing {
namespace {

using namespace std::string_literals;
using namespace std::string_view_literals;

// U+FFFD REPLACEMENT CHARACTER encoded as UTF-8.
const std::string kUtf8Replacement = "\xEF\xBF\xBD";

constexpr char32_t kFirstHighSurrogate = 0xD800;
constexpr char32_t kFirstLowSurrogate = 0xDC00;
constexpr char32_t kLastLowSurrogate = 0xDFFF;
constexpr char32_t kFirstSupplementaryCodePoint = 0x10000;
constexpr char32_t kLastCodePoint = 0x10FFFF;
constexpr unsigned kSurrogatePayloadBits = 10;
constexpr char32_t kSurrogatePayloadMask = 0x3FF;

// Every code point except the 2,048 surrogates.
constexpr size_t kScalarValueCount = 1'112'064;
// 128 one-byte, 1,920 two-byte, 61,440 three-byte and 1,048,576 four-byte
// sequences.
constexpr size_t kAllScalarValuesUtf8Size = 4'382'592;

// Returns every Unicode scalar value in order.
std::u32string AllScalarValues() {
    std::u32string scalars;
    scalars.reserve(kScalarValueCount);
    for (char32_t code_point = 0; code_point <= kLastCodePoint; ++code_point) {
        if (code_point < kFirstHighSurrogate || code_point > kLastLowSurrogate) {
            scalars.push_back(code_point);
        }
    }
    return scalars;
}

// Encodes scalar values as UTF-16 without using the code under test.
std::u16string EncodeUtf16(std::u32string_view scalars) {
    std::u16string utf16;
    for (const char32_t scalar : scalars) {
        if (scalar < kFirstSupplementaryCodePoint) {
            utf16.push_back(static_cast<char16_t>(scalar));
            continue;
        }
        const char32_t offset = scalar - kFirstSupplementaryCodePoint;
        utf16.push_back(
                static_cast<char16_t>(kFirstHighSurrogate + (offset >> kSurrogatePayloadBits)));
        utf16.push_back(
                static_cast<char16_t>(kFirstLowSurrogate + (offset & kSurrogatePayloadMask)));
    }
    return utf16;
}

// Decodes UTF-8 with utf8proc, which rejects overlong and surrogate sequences.
std::u32string DecodeUtf8(std::string_view utf8) {
    std::u32string code_points;
    Utf8Iterator next_code_point(utf8);
    for (int32_t value = next_code_point(); value >= 0; value = next_code_point()) {
        code_points.push_back(static_cast<char32_t>(value));
    }
    return code_points;
}

// Compares long strings without printing megabytes of text on failure.
template <typename String>
testing::AssertionResult SameContents(const String& actual, const String& expected) {
    const auto [actual_it, expected_it] =
            std::mismatch(actual.begin(), actual.end(), expected.begin(), expected.end());
    if (actual_it == actual.end() && expected_it == expected.end()) {
        return testing::AssertionSuccess();
    }
    return testing::AssertionFailure()
           << "first difference at index " << (actual_it - actual.begin()) << " (sizes "
           << actual.size() << " and " << expected.size() << ")";
}

TEST(Utf16Test, EmptyInputsStayEmpty) {
    EXPECT_EQ(Utf16ToUtf8(u""), "");
    EXPECT_EQ(Utf8ToUtf16(""), u"");
}

TEST(Utf16Test, AsciiPathsRoundTrip) {
    EXPECT_EQ(Utf16ToUtf8(u"C:\\Users\\alice\\.android\\avd\\Pixel.ini"),
              "C:\\Users\\alice\\.android\\avd\\Pixel.ini");
    EXPECT_EQ(Utf8ToUtf16("/home/alice/.android/avd/Pixel.ini"),
              u"/home/alice/.android/avd/Pixel.ini");
}

TEST(Utf16Test, NonAsciiBmpTextRoundTrips) {
    // "C:\Users\täst_中文" mixes two-byte and three-byte UTF-8 sequences.
    const std::string utf8 = "C:\\Users\\t\xC3\xA4st_\xE4\xB8\xAD\xE6\x96\x87";
    const std::u16string utf16 = u"C:\\Users\\t\u00E4st_\u4E2D\u6587";
    EXPECT_EQ(Utf16ToUtf8(utf16), utf8);
    EXPECT_EQ(Utf8ToUtf16(utf8), utf16);
}

TEST(Utf16Test, SupplementaryCodePointsUseSurrogatePairs) {
    // "avd_🚀": U+1F680 is one four-byte UTF-8 sequence and one surrogate pair.
    const std::string utf8 = "avd_\xF0\x9F\x9A\x80";
    const std::u16string utf16 = u"avd_\xD83D\xDE80";
    EXPECT_EQ(Utf8ToUtf16(utf8), utf16);
    EXPECT_EQ(Utf16ToUtf8(utf16), utf8);
}

TEST(Utf16Test, BoundaryCodePointsRoundTrip) {
    // Code points where the UTF-8 length changes, either side of the surrogate
    // range, and the last code point.
    const std::string utf8 =
            "\x7F\xC2\x80"                  // U+007F, U+0080
            "\xDF\xBF\xE0\xA0\x80"          // U+07FF, U+0800
            "\xED\x9F\xBF\xEE\x80\x80"      // U+D7FF, U+E000
            "\xEF\xBF\xBF\xF0\x90\x80\x80"  // U+FFFF, U+10000
            "\xF4\x8F\xBF\xBF";             // U+10FFFF
    const std::u16string utf16 =
            u"\x7F\x80"
            u"\x7FF\x800"
            u"\xD7FF\xE000"
            u"\xFFFF\xD800\xDC00"
            u"\xDBFF\xDFFF";
    EXPECT_EQ(Utf8ToUtf16(utf8), utf16);
    EXPECT_EQ(Utf16ToUtf8(utf16), utf8);
}

TEST(Utf16Test, ByteOrderMarkAndReplacementCharacterPassThrough) {
    // A leading U+FEFF is kept as text, and a U+FFFD that is already in the
    // input comes out unchanged.
    EXPECT_EQ(Utf8ToUtf16("\xEF\xBB\xBF\xEF\xBF\xBD"), u"\xFEFF\xFFFD");
    EXPECT_EQ(Utf16ToUtf8(u"\xFEFF\xFFFD"), "\xEF\xBB\xBF\xEF\xBF\xBD");
}

TEST(Utf16Test, EveryScalarValueRoundTrips) {
    // One string with every scalar value catches boundary and bit-shift bugs
    // anywhere in the code space.
    const std::u32string scalars = AllScalarValues();
    ASSERT_EQ(scalars.size(), kScalarValueCount);
    const std::u16string utf16 = EncodeUtf16(scalars);

    const std::string utf8 = Utf16ToUtf8(utf16);
    EXPECT_EQ(utf8.size(), kAllScalarValuesUtf8Size);
    EXPECT_TRUE(SameContents(DecodeUtf8(utf8), scalars));
    EXPECT_TRUE(SameContents(Utf8ToUtf16(utf8), utf16));
}

TEST(Utf16Test, UnpairedSurrogatesBecomeReplacementCharacter) {
    // A high surrogate at the end, a lone low surrogate, and a high surrogate
    // followed by a character that is not a low surrogate.
    EXPECT_EQ(Utf16ToUtf8(u"a\xD83D"), "a" + kUtf8Replacement);
    EXPECT_EQ(Utf16ToUtf8(u"\xDE80"
                          u"z"),
              kUtf8Replacement + "z");
    EXPECT_EQ(Utf16ToUtf8(u"\xD83D"
                          u"z"),
              kUtf8Replacement + "z");
}

TEST(Utf16Test, ConsecutiveAndReversedSurrogatesDoNotPair) {
    // An unpaired high surrogate must not swallow the valid pair after it.
    EXPECT_EQ(Utf16ToUtf8(u"\xD83D\xD83D\xDE80"), kUtf8Replacement + "\xF0\x9F\x9A\x80");
    // Two low surrogates, and a low surrogate before a high surrogate.
    EXPECT_EQ(Utf16ToUtf8(u"\xDC00\xDC00"), kUtf8Replacement + kUtf8Replacement);
    EXPECT_EQ(Utf16ToUtf8(u"\xDE80\xD83D"), kUtf8Replacement + kUtf8Replacement);
}

TEST(Utf16Test, EveryLoneSurrogateBecomesReplacementCharacter) {
    for (char32_t surrogate = kFirstHighSurrogate; surrogate <= kLastLowSurrogate; ++surrogate) {
        std::u16string utf16 = u"a";
        utf16.push_back(static_cast<char16_t>(surrogate));
        utf16.push_back(u'z');
        EXPECT_EQ(Utf16ToUtf8(utf16), "a" + kUtf8Replacement + "z")
                << "surrogate 0x" << std::hex << static_cast<uint32_t>(surrogate);
    }
}

TEST(Utf16Test, InvalidUtf8BytesBecomeReplacementCharacters) {
    // A truncated two-byte sequence, a stray continuation byte, and a
    // surrogate code point encoded as UTF-8.
    EXPECT_EQ(Utf8ToUtf16("a\xC3"), u"a\uFFFD");
    EXPECT_EQ(Utf8ToUtf16("\x80"
                          "z"),
              u"\uFFFDz");
    EXPECT_EQ(Utf8ToUtf16("\xED\xA0\x80"), u"\uFFFD\uFFFD\uFFFD");
}

TEST(Utf16Test, MalformedUtf8SequencesBecomeReplacementCharacters) {
    // Overlong encodings of U+0000.
    EXPECT_EQ(Utf8ToUtf16("\xC0\x80"), u"\uFFFD\uFFFD");
    EXPECT_EQ(Utf8ToUtf16("\xE0\x80\x80"), u"\uFFFD\uFFFD\uFFFD");
    EXPECT_EQ(Utf8ToUtf16("\xF0\x80\x80\x80"), u"\uFFFD\uFFFD\uFFFD\uFFFD");
    // U+110000 is past the last code point, so no surrogate pair is built.
    EXPECT_EQ(Utf8ToUtf16("\xF4\x90\x80\x80"), u"\uFFFD\uFFFD\uFFFD\uFFFD");
    // Truncated three- and four-byte sequences. Decoding resumes at the next
    // byte, so the following text survives.
    EXPECT_EQ(Utf8ToUtf16("\xE4\xB8"
                          "z"),
              u"\uFFFD\uFFFDz");
    EXPECT_EQ(Utf8ToUtf16("\xF0\x9F\x9A"), u"\uFFFD\uFFFD\uFFFD");
    // A low surrogate encoded as UTF-8.
    EXPECT_EQ(Utf8ToUtf16("\xED\xBF\xBF"), u"\uFFFD\uFFFD\uFFFD");
}

TEST(Utf16Test, EmbeddedNulIsKept) {
    EXPECT_EQ(Utf16ToUtf8(u"a\0z"sv), "a\0z"s);
    EXPECT_EQ(Utf8ToUtf16("a\0z"sv), u"a\0z"s);
}

}  // namespace
}  // namespace goldfish::parsing
