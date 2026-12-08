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

#include "absl/status/status.h"

namespace android::base::file {

// Returns `path` with any trailing directory separators and `/.` segments
// stripped while preserving root paths such as `/` or `C:\`.
std::filesystem::path StripTrailingSeparators(const std::filesystem::path& path);

// Ensures `dir` exists as a non-symlink directory with owner-only permissions
// (`0700` on POSIX, protected owner-only DACL on Windows), creating any missing
// parent directories as private directories, tightening permissive owned
// directories, or accepting a trusted `01777` system temporary root such as
// `/tmp`.
[[nodiscard]] absl::Status EnsurePrivateDir(const std::filesystem::path& dir) noexcept;

// Atomically creates a new private directory at `dir` (`0700` on POSIX,
// protected owner-only DACL on Windows) inside an existing parent directory.
// Fails with `kAlreadyExists` if `dir` already exists (including as a symlink)
// and `kNotFound` if its parent directory does not exist.
[[nodiscard]] absl::Status CreatePrivateDirExclusive(const std::filesystem::path& dir) noexcept;

}  // namespace android::base::file
