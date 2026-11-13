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

namespace android::goldfish {

/**
 * Owns a uniquely named temporary directory created under the system temporary
 * root (`android::base::System::Get()->GetTempDir()`, configured via
 * `ANDROID_TMP`, `TEMP`/`TMP`, or `/tmp` on POSIX) and recursively deletes it
 * when destroyed or overwritten.
 */
class ScopedTempDir {
  public:
    /**
     * Creates a new private (`0700`) temporary directory named
     * `<prefix>-<pid>-<random>` inside `System::Get()->GetTempDir()`.
     */
    static absl::StatusOr<ScopedTempDir> Create(std::string_view prefix);

    ScopedTempDir() = default;
    ~ScopedTempDir();

    ScopedTempDir(ScopedTempDir&& other) noexcept;
    ScopedTempDir& operator=(ScopedTempDir&& other) noexcept;
    ScopedTempDir(const ScopedTempDir&) = delete;
    ScopedTempDir& operator=(const ScopedTempDir&) = delete;

    const std::filesystem::path& Path() const noexcept { return path_; }

  private:
    explicit ScopedTempDir(std::filesystem::path path);
    void Reset() noexcept;

    std::filesystem::path path_;
};

}  // namespace android::goldfish
