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

#include "scoped_temp_dir.h"

#include <cstdint>
#include <filesystem>
#include <string_view>
#include <utility>

#include "absl/log/log.h"
#include "absl/random/random.h"
#include "absl/status/status.h"
#include "absl/strings/str_format.h"

#include "android/base/system.h"
#include "goldfish/file/file.h"

namespace android::goldfish {

ScopedTempDir::ScopedTempDir(std::filesystem::path path) : path_(std::move(path)) {}

ScopedTempDir::~ScopedTempDir() {
    Reset();
}

ScopedTempDir::ScopedTempDir(ScopedTempDir&& other) noexcept
        : path_(std::exchange(other.path_, {})) {}

ScopedTempDir& ScopedTempDir::operator=(ScopedTempDir&& other) noexcept {
    if (this != &other) {
        Reset();
        path_ = std::exchange(other.path_, {});
    }
    return *this;
}

void ScopedTempDir::Reset() noexcept {
    if (!path_.empty()) {
        if (auto status = android::base::file::rm_recursive(path_); !status.ok()) {
            LOG(WARNING) << "Failed to remove temporary directory " << path_ << ": " << status;
        }
        path_.clear();
    }
}

// static
absl::StatusOr<ScopedTempDir> ScopedTempDir::Create(std::string_view prefix) {
    const std::filesystem::path temp_root = android::base::System::Get()->GetTempDir();
    auto wrap_error = [&temp_root](const absl::Status& s) {
        return absl::Status(
                s.code(),
                absl::StrFormat(
                        "Failed to create temporary directory under '%s': %s. Check write "
                        "permissions and free disk space for '%s' (configured via ANDROID_TMP or "
                        "TEMP/TMP).",
                        temp_root.string(), s.message(), temp_root.string()));
    };

    if (!android::base::file::exists(temp_root)) {
        if (const absl::Status s = android::base::file::mkdir_recursive(temp_root, 0700); !s.ok()) {
            return wrap_error(s);
        }
    }

    const int pid = android::base::System::GetCurrentProcessPid();
    absl::BitGen bitgen;
    constexpr int kMaxAttempts = 32;
    absl::Status last_error = absl::InternalError("Exhausted temporary directory name attempts");
    for (int attempt = 0; attempt < kMaxAttempts; ++attempt) {
        const uint64_t suffix = absl::Uniform<uint64_t>(bitgen);
        std::filesystem::path candidate =
                temp_root / absl::StrFormat("%s-%d-%016x", prefix, pid, suffix);
        last_error = android::base::file::mkdir(candidate, 0700);
        if (last_error.ok()) {
            return ScopedTempDir(std::move(candidate));
        }
        if (!android::base::file::exists(candidate)) {
            return wrap_error(last_error);
        }
    }
    return wrap_error(last_error);
}

}  // namespace android::goldfish
