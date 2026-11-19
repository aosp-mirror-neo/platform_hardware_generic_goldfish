// Copyright (C) 2026 The Android Open Source Project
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

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "gtest/gtest.h"

#include "android/base/bazel_info.h"
#include "goldfish/file/file.h"

namespace goldfish::media::testing {

inline std::vector<uint8_t> LoadTestDataFile(const std::string& name) {
    const std::string path = android::base::Bazel::RunfilesPath(
            absl::StrCat("goldfish+/emulator/plugin/media/testdata/", name));
    const absl::StatusOr<std::string> contents =
            android::base::file::read_whole_file(std::filesystem::path(path), /*binary=*/true);
    EXPECT_TRUE(contents.ok()) << "cannot read " << path << ": " << contents.status();
    if (!contents.ok()) {
        return {};
    }
    return std::vector<uint8_t>(contents->begin(), contents->end());
}

inline std::vector<std::vector<uint8_t>> SplitAnnexBNalus(const std::vector<uint8_t>& stream) {
    std::vector<size_t> starts;
    for (size_t i = 0; i + 3 <= stream.size(); ++i) {
        if (stream[i] == 0 && stream[i + 1] == 0 &&
            (stream[i + 2] == 1 ||
             (stream[i + 2] == 0 && i + 3 < stream.size() && stream[i + 3] == 1))) {
            starts.push_back(i);
            i += 2;
        }
    }
    std::vector<std::vector<uint8_t>> nalus;
    for (size_t k = 0; k < starts.size(); ++k) {
        const size_t end = k + 1 < starts.size() ? starts[k + 1] : stream.size();
        nalus.emplace_back(stream.begin() + static_cast<ptrdiff_t>(starts[k]),
                           stream.begin() + static_cast<ptrdiff_t>(end));
    }
    return nalus;
}

inline std::vector<std::vector<uint8_t>> SplitIvfPackets(const std::vector<uint8_t>& file) {
    std::vector<std::vector<uint8_t>> frames;
    EXPECT_GE(file.size(), 32U);
    if (file.size() < 32U) {
        return frames;
    }
    EXPECT_EQ(std::memcmp(file.data(), "DKIF", 4), 0);
    size_t off = 32;
    while (off + 12 <= file.size()) {
        uint32_t size = 0;
        std::memcpy(&size, file.data() + off, sizeof(size));
        off += 12;
        EXPECT_LE(off + size, file.size());
        if (off + size > file.size()) {
            break;
        }
        frames.emplace_back(file.begin() + static_cast<ptrdiff_t>(off),
                            file.begin() + static_cast<ptrdiff_t>(off + size));
        off += size;
    }
    return frames;
}

}  // namespace goldfish::media::testing
