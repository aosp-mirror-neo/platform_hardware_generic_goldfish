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

#pragma once

#include <string>
#include <string_view>

namespace goldfish::parsing {

/**
 * @brief Converts UTF-16 code units to UTF-8.
 *
 * Surrogate pairs are combined into one code point. An unpaired surrogate is
 * replaced with U+FFFD, so the result is always valid UTF-8. NUL code units
 * are copied like any other character.
 *
 * @param utf16 The UTF-16 code units to convert.
 * @return The UTF-8 encoded text.
 */
std::string Utf16ToUtf8(std::u16string_view utf16);

/**
 * @brief Converts UTF-8 text to UTF-16 code units.
 *
 * Code points above U+FFFF become surrogate pairs. Each byte that does not
 * start a valid UTF-8 sequence is replaced with U+FFFD, as in Utf8Iterator.
 *
 * @param utf8 The UTF-8 text to convert.
 * @return The UTF-16 code units.
 */
std::u16string Utf8ToUtf16(std::string_view utf8);

}  // namespace goldfish::parsing
