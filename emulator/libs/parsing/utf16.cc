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

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

#include "goldfish/parsing/utf8_iterator.h"
#include "utf8proc.h"

namespace goldfish::parsing {
namespace {

constexpr char32_t kReplacementCharacter = 0xFFFDU;
constexpr char32_t kMaxBmpCodePoint = 0xFFFFU;
constexpr char32_t kFirstSupplementaryCodePoint = 0x10000U;
constexpr char16_t kFirstHighSurrogate = 0xD800U;
constexpr char16_t kLastHighSurrogate = 0xDBFFU;
constexpr char16_t kFirstLowSurrogate = 0xDC00U;
constexpr char16_t kLastLowSurrogate = 0xDFFFU;
constexpr unsigned kSurrogatePayloadBits = 10U;
constexpr char32_t kSurrogatePayloadMask = 0x3FFU;
constexpr size_t kMaxUtf8BytesPerCodePoint = 4U;

bool IsHighSurrogate(char16_t unit) {
    return unit >= kFirstHighSurrogate && unit <= kLastHighSurrogate;
}

bool IsLowSurrogate(char16_t unit) {
    return unit >= kFirstLowSurrogate && unit <= kLastLowSurrogate;
}

void AppendUtf8(char32_t code_point, std::string& out) {
    std::array<utf8proc_uint8_t, kMaxUtf8BytesPerCodePoint> bytes{};
    const utf8proc_ssize_t size =
            utf8proc_encode_char(static_cast<utf8proc_int32_t>(code_point), bytes.data());
    out.append(reinterpret_cast<const char*>(bytes.data()), static_cast<size_t>(size));
}

}  // namespace

std::string Utf16ToUtf8(std::u16string_view utf16) {
    std::string utf8;
    utf8.reserve(utf16.size());
    for (size_t i = 0; i < utf16.size(); ++i) {
        const char16_t unit = utf16[i];
        char32_t code_point = unit;
        if (IsHighSurrogate(unit) && i + 1 < utf16.size() && IsLowSurrogate(utf16[i + 1])) {
            const auto high_bits = static_cast<char32_t>(unit - kFirstHighSurrogate);
            const auto low_bits = static_cast<char32_t>(utf16[i + 1] - kFirstLowSurrogate);
            code_point = kFirstSupplementaryCodePoint +
                         ((high_bits << kSurrogatePayloadBits) | low_bits);
            ++i;
        } else if (IsHighSurrogate(unit) || IsLowSurrogate(unit)) {
            code_point = kReplacementCharacter;
        }
        AppendUtf8(code_point, utf8);
    }
    return utf8;
}

std::u16string Utf8ToUtf16(std::string_view utf8) {
    std::u16string utf16;
    utf16.reserve(utf8.size());
    Utf8Iterator next_code_point(utf8);
    for (int32_t value = next_code_point(); value >= 0; value = next_code_point()) {
        const auto code_point = static_cast<char32_t>(value);
        if (code_point <= kMaxBmpCodePoint) {
            utf16.push_back(static_cast<char16_t>(code_point));
            continue;
        }
        const char32_t offset = code_point - kFirstSupplementaryCodePoint;
        utf16.push_back(
                static_cast<char16_t>(kFirstHighSurrogate + (offset >> kSurrogatePayloadBits)));
        utf16.push_back(
                static_cast<char16_t>(kFirstLowSurrogate + (offset & kSurrogatePayloadMask)));
    }
    return utf16;
}

}  // namespace goldfish::parsing
