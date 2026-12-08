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

#include <filesystem>
#include <string_view>

#include "absl/status/statusor.h"
#include "goldfish/base/unique_handle.h"

namespace android::base::file {

// Owns a uniquely named private temporary directory and recursively deletes it
// when destroyed or move-assigned.
class ScopedTempDir {
  public:
    // Atomically creates a uniquely named private directory
    // `<temp_root>/<prefix>-<pid>-<16hex>` (`0700` on POSIX, protected
    // owner-only DACL on Windows) inside an existing `temp_root` directory via
    // `CreatePrivateDirExclusive()`.
    [[nodiscard]] static absl::StatusOr<ScopedTempDir> Create(
            const std::filesystem::path& temp_root, std::string_view prefix);

    ScopedTempDir() = default;
    ~ScopedTempDir() = default;

    ScopedTempDir(ScopedTempDir&& other) noexcept = default;
    ScopedTempDir& operator=(ScopedTempDir&& other) noexcept = default;
    ScopedTempDir(const ScopedTempDir&) = delete;
    ScopedTempDir& operator=(const ScopedTempDir&) = delete;

    const std::filesystem::path& Path() const noexcept { return path_; }

  private:
    struct TempDirDeleter {
        std::filesystem::path path;
        void operator()(bool) const noexcept;
    };
    using TempDirHandle = ::goldfish::base::UniqueHandle<bool, false, TempDirDeleter>;

    explicit ScopedTempDir(std::filesystem::path path);

    std::filesystem::path path_;
    TempDirHandle handle_;
};

}  // namespace android::base::file
