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

#include "goldfish/file/scoped_temp_dir.h"

#ifdef _WIN32
#include <windows.h>
#else
#include <unistd.h>
#endif

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <utility>

#include "absl/log/log.h"
#include "absl/random/random.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_format.h"

#include "goldfish/file/file.h"
#include "goldfish/file/private_dir.h"

namespace android::base::file {

namespace {

absl::Status AnnotateTempRootError(const absl::Status& status, std::string_view action,
                                   const std::filesystem::path& temp_root) {
    return absl::Status(
            status.code(),
            absl::StrFormat("Failed to %s '%s': %s. Check directory permissions and free disk "
                            "space.",
                            action, temp_root.string(), status.message()));
}

bool IsValidPrefix(std::string_view prefix) {
    return prefix.find('/') == std::string_view::npos &&
           prefix.find('\\') == std::string_view::npos &&
           prefix.find('\0') == std::string_view::npos && prefix != "." && prefix != "..";
}

}  // namespace

void ScopedTempDir::TempDirDeleter::operator()(bool) const noexcept {
    if (!path.empty()) {
        if (auto status = rm_recursive(path); !status.ok()) {
            LOG(WARNING) << "Failed to remove temporary directory " << path << ": " << status;
        }
    }
}

ScopedTempDir::ScopedTempDir(std::filesystem::path path)
        : path_(path), handle_(true, TempDirDeleter{std::move(path)}) {}

// static
absl::StatusOr<ScopedTempDir> ScopedTempDir::Create(const std::filesystem::path& temp_root,
                                                    std::string_view prefix) {
    if (temp_root.empty()) {
        return absl::InvalidArgumentError("Temporary root directory path is empty");
    }
    if (!IsValidPrefix(prefix)) {
        return absl::InvalidArgumentError(absl::StrFormat(
                "Invalid temporary directory prefix '%s' (must not be '.', '..', or contain "
                "path separators or NUL)",
                prefix));
    }

#ifdef _WIN32
    const auto pid = static_cast<unsigned long>(::GetCurrentProcessId());
#else
    const auto pid = static_cast<unsigned long>(::getpid());
#endif

    absl::BitGen bitgen;
    constexpr int kMaxAttempts = 32;
    for (int attempt = 0; attempt < kMaxAttempts; ++attempt) {
        const uint64_t suffix = absl::Uniform<uint64_t>(bitgen);
        const std::string leaf = prefix.empty()
                                         ? absl::StrFormat("%lu-%016x", pid, suffix)
                                         : absl::StrFormat("%s-%lu-%016x", prefix, pid, suffix);
        std::filesystem::path candidate = temp_root / leaf;
        const absl::Status status = CreatePrivateDirExclusive(candidate);
        if (status.ok()) {
            return ScopedTempDir(std::move(candidate));
        }
        if (!absl::IsAlreadyExists(status)) {
            return AnnotateTempRootError(status, "create temporary directory under", temp_root);
        }
    }
    return AnnotateTempRootError(
            absl::AlreadyExistsError(absl::StrFormat(
                    "Exhausted %d attempts to create a unique temporary directory", kMaxAttempts)),
            "create temporary directory under", temp_root);
}

}  // namespace android::base::file
