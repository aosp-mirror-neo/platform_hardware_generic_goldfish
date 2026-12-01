// Copyright (C) 2025 The Android Open Source Project
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
// http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS);
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#pragma once

// NOLINTBEGIN
#include <filesystem>
#include <memory>
#include <ostream>
#include <string>
#include <vector>

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/time/time.h"

#include "goldfish/storage/storage_capacity.h"

namespace fs = std::filesystem;

namespace android::base::file {

absl::StatusOr<fs::path> make_absolute(const fs::path& path) noexcept;
absl::StatusOr<fs::path> make_relative(const fs::path& path, const fs::path& base_path) noexcept;
absl::StatusOr<fs::path> make_canonical(const fs::path& path) noexcept;
absl::StatusOr<fs::path> read_symlink(const fs::path& path) noexcept;

bool exists(const fs::path& path) noexcept;

bool is_file(const fs::path& path) noexcept;
bool is_dir(const fs::path& path) noexcept;
bool is_link(const fs::path& path) noexcept;

bool can_read(const fs::path& path) noexcept;
bool can_write(const fs::path& path) noexcept;
bool can_exec(const fs::path& path) noexcept;

inline constexpr StorageCapacity kDiskPressureLimit = 2_GiB;

absl::StatusOr<StorageCapacity> file_size(const fs::path& path) noexcept;
absl::StatusOr<StorageCapacity> free_space(const fs::path& path) noexcept;
absl::StatusOr<absl::Time> last_write_time(const fs::path& path) noexcept;
// Returns the file or directory birth time when supported, `kNotFound` (or the
// OS errno status) when `path` cannot be accessed, and `kUnimplemented` when
// the OS or filesystem does not record creation times.
absl::StatusOr<absl::Time> creation_time(const fs::path& path) noexcept;

struct DirEntry {
    fs::path path;
    fs::file_type type = fs::file_type::none;

    // Compares `path` lexically and `type` by value.
    bool operator==(const DirEntry& other) const noexcept = default;
};

// Note: Loads all directory entries into memory at once.
// Not intended for very large directory structures.
// When `check_links` is true, populates `DirEntry::type` via `symlink_status`
// without following symlinks; when false, leaves `type` as `file_type::none`
// to avoid extra stat/lstat syscalls.
// When `strict` is true, returns an error on any directory-read or stat failure
// (other than concurrently removed entries); when false, logs warnings and skips
// unreadable entries/subdirectories on a best-effort basis.
absl::StatusOr<std::vector<DirEntry>> scan_dir_entries(const fs::path& dir_path,
                                                       bool check_links = true,
                                                       bool strict = true) noexcept;
absl::StatusOr<std::vector<DirEntry>> scan_dir_entries_recursive(const fs::path& dir_path,
                                                                 bool check_links,
                                                                 bool strict) noexcept;
std::vector<fs::path> scan_dir(const fs::path& dir_path) noexcept;
std::vector<fs::path> scan_dir_recursive(const fs::path& dir_path) noexcept;

absl::StatusOr<unsigned> mode(const fs::path& path) noexcept;

// TODO(b/465404199): Consider changing API to take mode as fs::perms instead of int.
absl::Status chmod(const fs::path& path, unsigned octalMode) noexcept;

absl::Status mkdir(const fs::path& path, unsigned octalMode) noexcept;
absl::Status mkdir_recursive(const fs::path& path, unsigned octalMode) noexcept;

absl::Status rm(const fs::path& path) noexcept;
absl::Status rm_recursive(const fs::path& path) noexcept;

absl::Status cp_file(const fs::path& from, const fs::path& to, bool overwrite) noexcept;
absl::Status cp_recursive(const fs::path& from, const fs::path& to, bool overwrite) noexcept;

absl::Status mv_file(const fs::path& from, const fs::path& to,
                     bool fallback_to_copy_rm = true) noexcept;

absl::Status touch(const fs::path& path) noexcept;

/**
 * @brief Opens a file for appending, creating it if it does not exist.
 *
 * Uses `std::filesystem::path` directly so non-ASCII paths are handled
 * consistently across Linux, macOS, and Windows.
 *
 * @param path Destination file path.
 * @param binary When true, opens the stream in binary mode (`std::ios::binary`).
 * @return A writable output stream positioned for appending on success, or an
 *         error status describing why @p path could not be opened.
 */
absl::StatusOr<std::unique_ptr<std::ostream>> open_append(const fs::path& path,
                                                          bool binary) noexcept;

absl::StatusOr<std::string> read_whole_file(const fs::path& path, bool binary) noexcept;

// NOLINTEND
}  // namespace android::base::file
