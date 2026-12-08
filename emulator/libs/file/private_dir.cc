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

#include "goldfish/file/private_dir.h"

#ifdef _WIN32
#if defined(UNICODE) || defined(_UNICODE)
#error We rely on UTF-8 codepage in the manifest
#endif
#define WIN32_LEAN_AND_MEAN 1
#include <windows.h>
#undef ERROR
// clang-format off
#include <aclapi.h>
#include <sddl.h>
// clang-format on

#include <algorithm>
#include <cstdint>
#include <string_view>

#include "absl/strings/match.h"

#include "android/base/scoped_file_handle.h"
#include "android/base/scoped_local_mem.h"
#include "android/base/win32_security.h"
#include "android/base/win32_utils.h"
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#ifdef __linux__
#include <cstdint>
#include <fstream>
#endif

#include "absl/strings/str_cat.h"

#include "android/base/eintr_wrapper.h"
#include "goldfish/file/scoped_fd.h"
#endif

#include <filesystem>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_format.h"

namespace android::base::file {
namespace {

namespace fs = std::filesystem;

bool IsPathSeparator(char ch) noexcept {
#ifdef _WIN32
    return ch == '\\' || ch == '/';
#else
    return ch == '/';
#endif
}

}  // namespace

fs::path StripTrailingSeparators(const fs::path& path) {
    std::string s = path.string();
#ifdef _WIN32
    const size_t min_len = std::max<size_t>(1U, path.root_path().string().size());
#else
    const size_t min_len = 1U;
#endif
    bool changed = true;
    while (changed) {
        changed = false;
        while (s.size() > min_len && IsPathSeparator(s.back())) {
            s.pop_back();
            changed = true;
        }
        if (s.size() >= min_len + 1U && s.back() == '.' && IsPathSeparator(s[s.size() - 2U])) {
            s.pop_back();
            changed = true;
        }
    }
    return fs::path(std::move(s));
}

namespace {

#ifndef _WIN32
constexpr mode_t kPrivateDirMode = 0700;
constexpr mode_t kAllPermissionAndSpecialBits = 07777;
constexpr mode_t kStickySystemTempMode = 01777;

bool IsSystemTempRootPath(const fs::path& clean_root) {
    return clean_root == "/tmp" || clean_root == "/private/tmp" || clean_root == "/var/tmp";
}

#ifdef __linux__
uid_t GetLinuxOverflowUid() {
    static const uid_t kOverflowUid = []() -> uid_t {
        std::ifstream f("/proc/sys/fs/overflowuid");
        unsigned int val = 65534U;
        if (f >> val) {
            return static_cast<uid_t>(val);
        }
        return static_cast<uid_t>(65534U);
    }();
    return kOverflowUid;
}

// Returns true when this process runs in a Linux user namespace that leaves
// both host uid 0 and `/proc/sys/fs/overflowuid` unmapped (for example,
// Bazel's linux-sandbox), causing kernel-reported ownership of host root-owned
// paths to appear as `/proc/sys/fs/overflowuid`.
bool IsHostRootUnmappedInUserNs() {
    static const bool kUnmapped = []() -> bool {
        const uint64_t overflow_uid = static_cast<uint64_t>(GetLinuxOverflowUid());
        std::ifstream uid_map("/proc/self/uid_map");
        uint64_t inside_start = 0;
        uint64_t outside_start = 0;
        uint64_t length = 0;
        bool has_entries = false;
        while (uid_map >> inside_start >> outside_start >> length) {
            has_entries = true;
            if (length == 0) {
                continue;
            }
            if (outside_start == 0) {
                return false;
            }
            if (overflow_uid >= inside_start && overflow_uid - inside_start < length) {
                return false;
            }
        }
        return has_entries && uid_map.eof();
    }();
    return kUnmapped;
}
#endif

bool IsTrustedSystemPosixUid(uid_t uid) {
    if (uid == 0) {
        return true;
    }
#ifdef __linux__
    if (IsHostRootUnmappedInUserNs() && uid == GetLinuxOverflowUid()) {
        return true;
    }
#endif
    return false;
}

bool IsTrustedSystemStickyOwner(uid_t uid, const fs::path& clean_root) {
    return IsSystemTempRootPath(clean_root) && IsTrustedSystemPosixUid(uid);
}

bool IsCanonicalPosixSystemSymlinkPath(const fs::path& clean_path) {
    return clean_path == "/tmp" || clean_path == "/var" || clean_path == "/etc" ||
           clean_path == "/var/tmp" || clean_path == "/var/run";
}

bool IsAllowedPosixSystemSymlink(uid_t link_uid, const fs::path& clean_path) {
    // Allow genuine host-root symlinks (for example `/buildbot` on macOS CI
    // bots) when running unprivileged: non-root users cannot create uid-0
    // symlinks, and the resolved target directory is still validated below.
    if (link_uid == 0 && ::geteuid() != 0) {
        return true;
    }
    if (!IsTrustedSystemPosixUid(link_uid)) {
        return false;
    }
    return IsCanonicalPosixSystemSymlinkPath(clean_path);
}

absl::Status PosixErrnoToCreateDirStatus(int err, const fs::path& clean) {
    const std::string context = absl::StrCat("Failed to mkdir '", clean.string(), "'");
    if (err == EEXIST || err == EISDIR) {
        return absl::AlreadyExistsError(absl::ErrnoToStatus(err, context).message());
    }
    if (err == ENOTDIR) {
        return absl::FailedPreconditionError(absl::ErrnoToStatus(err, context).message());
    }
    return absl::ErrnoToStatus(err, context);
}

ScopedFd OpenPosixDirNoFollow(int parent_fd, const char* name, bool allow_traverse_only) {
    ScopedFd fd(HANDLE_EINTR(
            ::openat(parent_fd, name, O_RDONLY | O_NOFOLLOW | O_DIRECTORY | O_CLOEXEC)));
    if (fd.ok() || !allow_traverse_only || errno != EACCES) {
        return fd;
    }
#if defined(O_PATH)
    return ScopedFd(
            HANDLE_EINTR(::openat(parent_fd, name, O_PATH | O_NOFOLLOW | O_DIRECTORY | O_CLOEXEC)));
#elif defined(O_SEARCH)
    return ScopedFd(HANDLE_EINTR(
            ::openat(parent_fd, name, O_SEARCH | O_NOFOLLOW | O_DIRECTORY | O_CLOEXEC)));
#else
    return fd;
#endif
}

bool IsTrustedPosixAncestorOwner(const struct stat& st, [[maybe_unused]] const fs::path& ancestor,
                                 [[maybe_unused]] bool allow_overflow_uid) {
    if (st.st_uid == ::geteuid() || st.st_uid == 0) {
        return true;
    }
#ifdef __linux__
    if (!allow_overflow_uid || !IsHostRootUnmappedInUserNs() ||
        st.st_uid != GetLinuxOverflowUid()) {
        return false;
    }
    // Outside canonical sticky temp roots, refuse world-writable overflowuid
    // directories even if sticky.
    return IsSystemTempRootPath(ancestor) || (st.st_mode & S_IWOTH) == 0;
#else
    return false;
#endif
}

absl::Status ValidateOpenedPosixAncestor(const struct stat& st, const fs::path& ancestor,
                                         const fs::path& target_clean, bool allow_overflow_uid) {
    if (!S_ISDIR(st.st_mode)) {
        return absl::FailedPreconditionError(
                absl::StrFormat("Ancestor '%s' of private directory '%s' is not a directory",
                                ancestor.string(), target_clean.string()));
    }
    if (!IsTrustedPosixAncestorOwner(st, ancestor, allow_overflow_uid)) {
        return absl::FailedPreconditionError(absl::StrFormat(
                "Refusing to traverse untrusted ancestor directory '%s' (uid=%u) "
                "for private directory '%s'",
                ancestor.string(), static_cast<unsigned>(st.st_uid), target_clean.string()));
    }
    if (st.st_uid != ::geteuid() && (st.st_mode & S_IWOTH) != 0 && (st.st_mode & S_ISVTX) == 0) {
        return absl::FailedPreconditionError(absl::StrFormat(
                "Refusing to traverse world-writable non-sticky ancestor '%s' (mode=%04o) for "
                "private directory '%s'",
                ancestor.string(), static_cast<unsigned>(st.st_mode & kAllPermissionAndSpecialBits),
                target_clean.string()));
    }
    return absl::OkStatus();
}

absl::Status ValidateAndTightenOpenedPosixLeaf(int leaf_fd, const struct stat& st,
                                               const fs::path& clean_root) {
    if (clean_root == "/") {
        return absl::FailedPreconditionError(
                "Refusing to use root directory '/' as private directory");
    }
    if (!S_ISDIR(st.st_mode)) {
        return absl::FailedPreconditionError(
                absl::StrFormat("Path '%s' exists and is not a directory", clean_root.string()));
    }
    const mode_t mode_bits = st.st_mode & kAllPermissionAndSpecialBits;
    if (st.st_uid == ::geteuid()) {
        if (IsSystemTempRootPath(clean_root) && mode_bits == kStickySystemTempMode) {
            return absl::OkStatus();
        }
        if (mode_bits == kPrivateDirMode) {
            return absl::OkStatus();
        }
        if (::fchmod(leaf_fd, kPrivateDirMode) != 0) {
            const int err = errno;
            return absl::ErrnoToStatus(err,
                                       absl::StrFormat("Failed to chmod directory '%s' to %04o",
                                                       clean_root.string(), kPrivateDirMode));
        }
        return absl::OkStatus();
    }
    if (mode_bits == kStickySystemTempMode && IsTrustedSystemStickyOwner(st.st_uid, clean_root)) {
        return absl::OkStatus();
    }
    return absl::FailedPreconditionError(absl::StrFormat(
            "Refusing to use untrusted directory '%s' (uid=%u, mode=%04o)", clean_root.string(),
            static_cast<unsigned>(st.st_uid), static_cast<unsigned>(mode_bits)));
}

absl::Status VerifyParentSafeForLeafRepair(int parent_fd, const fs::path& current_path) {
    struct stat parent_st{};
    if (::fstat(parent_fd, &parent_st) != 0) {
        const int err = errno;
        return absl::ErrnoToStatus(
                err, absl::StrCat("Failed to fstat parent of '", current_path.string(), "'"));
    }
    const bool non_sticky = (parent_st.st_mode & S_ISVTX) == 0;
    const bool writable_by_others = (parent_st.st_mode & (S_IWGRP | S_IWOTH)) != 0;
    if (!S_ISDIR(parent_st.st_mode) || (non_sticky && writable_by_others)) {
        return absl::FailedPreconditionError(absl::StrFormat(
                "Refusing to repair unreadable directory '%s' inside non-sticky "
                "group- or world-writable parent (mode=%04o)",
                current_path.string(),
                static_cast<unsigned>(parent_st.st_mode & kAllPermissionAndSpecialBits)));
    }
    return absl::OkStatus();
}

absl::Status ChmodUnreadablePosixLeaf(int parent_fd, const std::string& name,
                                      const fs::path& current_path, struct stat* out_lst) {
#if defined(__linux__) && defined(O_PATH)
    ScopedFd path_fd(HANDLE_EINTR(
            ::openat(parent_fd, name.c_str(), O_PATH | O_NOFOLLOW | O_DIRECTORY | O_CLOEXEC)));
    if (!path_fd.ok()) {
        const int err = errno;
        if (err == ELOOP || err == ENOTDIR) {
            return absl::FailedPreconditionError(absl::StrFormat(
                    "Path '%s' is a symlink or not a directory", current_path.string()));
        }
        return absl::ErrnoToStatus(
                err, absl::StrCat("Failed to open directory '", current_path.string(), "'"));
    }
    if (::fstat(path_fd.get(), out_lst) != 0) {
        const int err = errno;
        return absl::ErrnoToStatus(err,
                                   absl::StrCat("Failed to fstat '", current_path.string(), "'"));
    }
    if (!S_ISDIR(out_lst->st_mode) || out_lst->st_uid != ::geteuid() ||
        (out_lst->st_mode & S_IRUSR) != 0) {
        return absl::PermissionDeniedError(absl::StrCat(
                "Failed to open directory '", current_path.string(), "' to tighten permissions"));
    }
    // Pinning via O_PATH and chmodding /proc/self/fd/<fd> targets the verified
    // directory inode directly without re-resolving `name` under `parent_fd`.
    const std::string proc_fd_path = absl::StrCat("/proc/self/fd/", path_fd.get());
    if (::chmod(proc_fd_path.c_str(), kPrivateDirMode) == 0) {
        return absl::OkStatus();
    }
    if (const int err = errno; err != ENOENT) {
        return absl::ErrnoToStatus(err, absl::StrFormat("Failed to chmod directory '%s' to %04o",
                                                        current_path.string(), kPrivateDirMode));
    }
    if (::fchmodat(parent_fd, name.c_str(), kPrivateDirMode, 0) != 0) {
        const int err = errno;
        return absl::ErrnoToStatus(err, absl::StrFormat("Failed to chmod directory '%s' to %04o",
                                                        current_path.string(), kPrivateDirMode));
    }
    return absl::OkStatus();
#else
    if (::fstatat(parent_fd, name.c_str(), out_lst, AT_SYMLINK_NOFOLLOW) != 0) {
        const int err = errno;
        return absl::ErrnoToStatus(err,
                                   absl::StrCat("Failed to fstatat '", current_path.string(), "'"));
    }
    if (!S_ISDIR(out_lst->st_mode) || out_lst->st_uid != ::geteuid() ||
        (out_lst->st_mode & S_IRUSR) != 0) {
        return absl::PermissionDeniedError(absl::StrCat(
                "Failed to open directory '", current_path.string(), "' to tighten permissions"));
    }
#ifdef __APPLE__
    constexpr int kFchmodatFlags = AT_SYMLINK_NOFOLLOW;
#else
    constexpr int kFchmodatFlags = 0;
#endif
    if (::fchmodat(parent_fd, name.c_str(), kPrivateDirMode, kFchmodatFlags) != 0) {
        const int err = errno;
        return absl::ErrnoToStatus(err, absl::StrFormat("Failed to chmod directory '%s' to %04o",
                                                        current_path.string(), kPrivateDirMode));
    }
    return absl::OkStatus();
#endif
}

absl::StatusOr<ScopedFd> RepairUnreadablePosixLeaf(int parent_fd, const std::string& name,
                                                   const fs::path& current_path) {
    // Pre-existing directories created by the legacy decimal `744` (`01350`,
    // `d-wxr-x--T`) mode lack owner read permission (`S_IRUSR`), so
    // `openat(O_RDONLY)` fails with `EACCES`. Only repair inside a safe parent,
    // chmod without following symlinks, then verify the reopened inode matches.
    if (const absl::Status parent_status = VerifyParentSafeForLeafRepair(parent_fd, current_path);
        !parent_status.ok()) {
        return parent_status;
    }
    struct stat lst{};
    if (const absl::Status chmod_status =
                ChmodUnreadablePosixLeaf(parent_fd, name, current_path, &lst);
        !chmod_status.ok()) {
        return chmod_status;
    }
    ScopedFd fd(HANDLE_EINTR(
            ::openat(parent_fd, name.c_str(), O_RDONLY | O_NOFOLLOW | O_DIRECTORY | O_CLOEXEC)));
    if (!fd.ok()) {
        const int err = errno;
        return absl::ErrnoToStatus(err, absl::StrCat("Failed to open tightened directory '",
                                                     current_path.string(), "'"));
    }
    struct stat fd_st{};
    if (::fstat(fd.get(), &fd_st) != 0) {
        const int err = errno;
        return absl::ErrnoToStatus(err, absl::StrCat("Failed to fstat tightened directory '",
                                                     current_path.string(), "'"));
    }
    const bool valid = S_ISDIR(fd_st.st_mode) && fd_st.st_dev == lst.st_dev &&
                       fd_st.st_ino == lst.st_ino && fd_st.st_uid == ::geteuid() &&
                       (fd_st.st_mode & kAllPermissionAndSpecialBits) == kPrivateDirMode;
    if (!valid) {
        return absl::FailedPreconditionError(
                absl::StrFormat("Directory '%s' changed unexpectedly while tightening permissions",
                                current_path.string()));
    }
    return fd;
}

absl::StatusOr<ScopedFd> OpenAllowedSystemSymlinkOrError(int parent_fd, const std::string& name,
                                                         const fs::path& current_path,
                                                         const fs::path& target_clean,
                                                         bool is_leaf) {
    struct stat lst{};
    if (::fstatat(parent_fd, name.c_str(), &lst, AT_SYMLINK_NOFOLLOW) != 0) {
        const int err = errno;
        return absl::ErrnoToStatus(err,
                                   absl::StrCat("Failed to fstatat '", current_path.string(), "'"));
    }
    if (!S_ISLNK(lst.st_mode)) {
        if (is_leaf) {
            return absl::FailedPreconditionError(absl::StrFormat(
                    "Path '%s' exists and is not a directory", current_path.string()));
        }
        return absl::FailedPreconditionError(
                absl::StrFormat("Ancestor '%s' of private directory '%s' is not a directory",
                                current_path.string(), target_clean.string()));
    }
    const bool allowed = is_leaf ? IsTrustedSystemStickyOwner(lst.st_uid, current_path)
                                 : IsAllowedPosixSystemSymlink(lst.st_uid, current_path);
    if (!allowed) {
        if (is_leaf) {
            return absl::FailedPreconditionError(absl::StrFormat(
                    "Refusing to use symlink '%s' as private directory", current_path.string()));
        }
        return absl::FailedPreconditionError(absl::StrFormat(
                "Refusing to traverse symlink '%s' while preparing private directory '%s'",
                current_path.string(), target_clean.string()));
    }
    ScopedFd fd(
            HANDLE_EINTR(::openat(parent_fd, name.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC)));
    if (!fd.ok()) {
        const int err = errno;
        return absl::ErrnoToStatus(
                err, absl::StrCat("Failed to open directory '", current_path.string(), "'"));
    }
    return fd;
}

absl::StatusOr<ScopedFd> CreateAndOpenPosixStep(int parent_fd, const std::string& name,
                                                const fs::path& current_path, bool is_leaf) {
    bool created_here = false;
    if (::mkdirat(parent_fd, name.c_str(), kPrivateDirMode) == 0) {
        created_here = true;
    } else if (const int mkdir_err = errno; mkdir_err != EEXIST) {
        return PosixErrnoToCreateDirStatus(mkdir_err, current_path);
    }
    ScopedFd fd = OpenPosixDirNoFollow(parent_fd, name.c_str(),
                                       /*allow_traverse_only=*/!is_leaf && !created_here);
    if (!fd.ok()) {
        const int open_err = errno;
        if (open_err == ELOOP || open_err == ENOTDIR) {
            return absl::FailedPreconditionError(absl::StrFormat(
                    "Path '%s' changed into a symlink or non-directory during creation",
                    current_path.string()));
        }
        return absl::ErrnoToStatus(open_err, absl::StrCat("Failed to open created directory '",
                                                          current_path.string(), "'"));
    }
    if (!created_here || is_leaf) {
        return fd;
    }
    // Strip any inherited setgid bit on newly created intermediate directories.
    struct stat st{};
    if (::fstat(fd.get(), &st) != 0) {
        const int err = errno;
        return absl::ErrnoToStatus(err, absl::StrCat("Failed to fstat created directory '",
                                                     current_path.string(), "'"));
    }
    if (st.st_uid != ::geteuid() ||
        (st.st_mode & kAllPermissionAndSpecialBits) == kPrivateDirMode) {
        return fd;
    }
    if (::fchmod(fd.get(), kPrivateDirMode) != 0) {
        const int err = errno;
        return absl::ErrnoToStatus(err, absl::StrFormat("Failed to chmod directory '%s' to %04o",
                                                        current_path.string(), kPrivateDirMode));
    }
    return fd;
}

absl::StatusOr<ScopedFd> RecoverPosixOpenError(int parent_fd, int open_err, const std::string& name,
                                               const fs::path& current_path,
                                               const fs::path& target_clean, bool is_leaf) {
    if (open_err == ENOENT) {
        return CreateAndOpenPosixStep(parent_fd, name, current_path, is_leaf);
    }
    if (open_err == ELOOP || open_err == ENOTDIR) {
        return OpenAllowedSystemSymlinkOrError(parent_fd, name, current_path, target_clean,
                                               is_leaf);
    }
    if (open_err == EACCES && is_leaf) {
        return RepairUnreadablePosixLeaf(parent_fd, name, current_path);
    }
    return absl::ErrnoToStatus(
            open_err, absl::StrCat("Failed to open directory '", current_path.string(), "'"));
}

absl::StatusOr<ScopedFd> StepPosixPrivateDir(int parent_fd, const std::string& name,
                                             const fs::path& current_path,
                                             const fs::path& target_clean, bool is_leaf,
                                             bool& allow_overflow_uid_ancestor) {
    ScopedFd fd = OpenPosixDirNoFollow(parent_fd, name.c_str(), /*allow_traverse_only=*/!is_leaf);
    if (!fd.ok()) {
        const int open_err = errno;
        auto recovered = RecoverPosixOpenError(parent_fd, open_err, name, current_path,
                                               target_clean, is_leaf);
        if (!recovered.ok()) {
            return recovered.status();
        }
        if (open_err == EACCES && is_leaf) {
            return recovered;
        }
        fd = *std::move(recovered);
    }

    struct stat st{};
    if (::fstat(fd.get(), &st) != 0) {
        const int err = errno;
        return absl::ErrnoToStatus(err,
                                   absl::StrCat("Failed to fstat '", current_path.string(), "'"));
    }
    if (is_leaf) {
        const absl::Status status = ValidateAndTightenOpenedPosixLeaf(fd.get(), st, current_path);
        if (!status.ok()) {
            return status;
        }
        return fd;
    }
    const absl::Status status = ValidateOpenedPosixAncestor(st, current_path, target_clean,
                                                            allow_overflow_uid_ancestor);
    if (!status.ok()) {
        return status;
    }
    if (st.st_uid == ::geteuid() || IsSystemTempRootPath(current_path)) {
        allow_overflow_uid_ancestor = false;
    }
    return fd;
}

absl::Status EnsurePosixPrivateDir(const fs::path& clean) {
    std::error_code ec;
    fs::path abs_clean = fs::absolute(clean, ec);
    if (ec) {
        return absl::ErrnoToStatus(ec.value(),
                                   absl::StrCat("Failed to resolve path '", clean.string(), "'"));
    }
    abs_clean = StripTrailingSeparators(abs_clean);

    std::vector<std::string> components;
    for (const fs::path& part : abs_clean.relative_path()) {
        if (part.empty() || part == ".") {
            continue;
        }
        components.push_back(part.string());
    }

    if (components.empty()) {
        return absl::FailedPreconditionError(
                "Refusing to use root directory '/' as private directory");
    }

    ScopedFd cur_fd(HANDLE_EINTR(::open("/", O_RDONLY | O_DIRECTORY | O_CLOEXEC)));
    if (!cur_fd.ok()) {
        return absl::ErrnoToStatus(errno, "Failed to open root directory '/'");
    }

    fs::path current_path("/");
    bool allow_overflow_uid_ancestor = true;
    for (size_t i = 0; i < components.size(); ++i) {
        const std::string& name = components[i];
        current_path = (name == "..") ? current_path.parent_path() : (current_path / name);
        const bool is_leaf = (i + 1 == components.size());
        auto next_fd = StepPosixPrivateDir(cur_fd.get(), name, current_path, clean, is_leaf,
                                           allow_overflow_uid_ancestor);
        if (!next_fd.ok()) {
            return next_fd.status();
        }
        cur_fd = *std::move(next_fd);
    }
    return absl::OkStatus();
}
#else   // _WIN32
class Win32PrivateDirSecurity {
  public:
    absl::Status Init() {
        auto pacl = android::base::Win32Security::SetPrivateDacl(&sd_);
        if (!pacl.ok()) {
            return pacl.status();
        }
        pacl_ = *std::move(pacl);
        sa_.nLength = sizeof(SECURITY_ATTRIBUTES);
        sa_.lpSecurityDescriptor = &sd_;
        sa_.bInheritHandle = FALSE;
        return absl::OkStatus();
    }

    SECURITY_ATTRIBUTES* Attributes() noexcept { return &sa_; }
    PACL Dacl() noexcept { return static_cast<PACL>(pacl_.get()); }

  private:
    SECURITY_DESCRIPTOR sd_{};
    android::base::ScopedLocalMem pacl_;
    SECURITY_ATTRIBUTES sa_{};
};

absl::Status Win32ErrorToCreateDirStatus(DWORD err, const std::string& clean_str,
                                         std::string_view op = "CreateDirectoryA") {
    const std::string msg = absl::StrFormat("Failed to %s '%s': %s", op, clean_str,
                                            android::base::Win32Utils::getErrorString(err));
    switch (err) {
    case ERROR_ALREADY_EXISTS:
    case ERROR_FILE_EXISTS:
        return absl::AlreadyExistsError(msg);
    case ERROR_PATH_NOT_FOUND:
    case ERROR_FILE_NOT_FOUND:
        return absl::NotFoundError(msg);
    case ERROR_ACCESS_DENIED:
        return absl::PermissionDeniedError(msg);
    default:
        return absl::InternalError(msg);
    }
}

absl::StatusOr<std::vector<uint8_t>> GetCurrentTokenOwnerSid() {
    HANDLE token_raw = nullptr;
    if (!::OpenProcessToken(::GetCurrentProcess(), TOKEN_QUERY, &token_raw)) {
        return absl::InternalError(
                absl::StrFormat("Failed to open process token: %s",
                                android::base::Win32Utils::getErrorString(::GetLastError())));
    }
    android::base::ScopedFileHandle token(token_raw);
    DWORD size = 0;
    if (!::GetTokenInformation(token.get(), TokenOwner, nullptr, 0, &size) &&
        ::GetLastError() != ERROR_INSUFFICIENT_BUFFER) {
        return absl::InternalError(
                absl::StrFormat("Failed to query TokenOwner size: %s",
                                android::base::Win32Utils::getErrorString(::GetLastError())));
    }
    std::vector<uint8_t> buffer(size);
    if (!::GetTokenInformation(token.get(), TokenOwner, buffer.data(), size, &size)) {
        return absl::InternalError(
                absl::StrFormat("Failed to get TokenOwner: %s",
                                android::base::Win32Utils::getErrorString(::GetLastError())));
    }
    const auto* token_owner = reinterpret_cast<const TOKEN_OWNER*>(buffer.data());
    const DWORD sid_len = ::GetLengthSid(token_owner->Owner);
    std::vector<uint8_t> sid(sid_len);
    if (!::CopySid(sid_len, sid.data(), token_owner->Owner)) {
        return absl::InternalError(
                absl::StrFormat("Failed to copy TokenOwner SID: %s",
                                android::base::Win32Utils::getErrorString(::GetLastError())));
    }
    return sid;
}

absl::StatusOr<std::vector<uint8_t>> GetBuiltinAdminsSid() {
    std::vector<uint8_t> sid(SECURITY_MAX_SID_SIZE);
    DWORD size = static_cast<DWORD>(sid.size());
    if (!::CreateWellKnownSid(WinBuiltinAdministratorsSid, nullptr, sid.data(), &size)) {
        return absl::InternalError(
                absl::StrFormat("Failed to create BuiltinAdministrators SID: %s",
                                android::base::Win32Utils::getErrorString(::GetLastError())));
    }
    sid.resize(size);
    return sid;
}

class Win32TrustedOwnerSids {
  public:
    absl::Status Init() {
        auto user = android::base::Win32Security::GetCurrentUserSid();
        if (!user.ok()) {
            return user.status();
        }
        auto token_owner = GetCurrentTokenOwnerSid();
        if (!token_owner.ok()) {
            return token_owner.status();
        }
        auto local_system = android::base::Win32Security::GetLocalSystemSid();
        if (!local_system.ok()) {
            return local_system.status();
        }
        auto admins = GetBuiltinAdminsSid();
        if (!admins.ok()) {
            return admins.status();
        }
        PSID trusted_installer_raw = nullptr;
        constexpr const char* kTrustedInstallerSid =
                "S-1-5-80-956008885-3418522649-1831038044-1853292631-2271478464";
        if (!::ConvertStringSidToSidA(kTrustedInstallerSid, &trusted_installer_raw)) {
            return absl::InternalError(
                    absl::StrFormat("Failed to create TrustedInstaller SID: %s",
                                    android::base::Win32Utils::getErrorString(::GetLastError())));
        }
        user_sid_ = *std::move(user);
        token_owner_sid_ = *std::move(token_owner);
        system_sid_ = *std::move(local_system);
        admins_sid_ = *std::move(admins);
        trusted_installer_sid_ = android::base::ScopedLocalMem(trusted_installer_raw);
        return absl::OkStatus();
    }

    bool IsTrustedLeafOwner(PSID owner_sid) const {
        if (owner_sid == nullptr || !::IsValidSid(owner_sid)) {
            return false;
        }
        return ::EqualSid(owner_sid, const_cast<uint8_t*>(user_sid_.data())) ||
               ::EqualSid(owner_sid, const_cast<uint8_t*>(token_owner_sid_.data())) ||
               ::EqualSid(owner_sid, const_cast<uint8_t*>(system_sid_.data()));
    }

    bool IsTrustedAncestorOwner(PSID owner_sid) const {
        if (IsTrustedLeafOwner(owner_sid)) {
            return true;
        }
        if (owner_sid == nullptr || !::IsValidSid(owner_sid)) {
            return false;
        }
        return ::EqualSid(owner_sid, const_cast<uint8_t*>(admins_sid_.data())) ||
               ::EqualSid(owner_sid, trusted_installer_sid_.get());
    }

  private:
    std::vector<uint8_t> user_sid_;
    std::vector<uint8_t> token_owner_sid_;
    std::vector<uint8_t> system_sid_;
    std::vector<uint8_t> admins_sid_;
    android::base::ScopedLocalMem trusted_installer_sid_;
};

absl::StatusOr<std::string> GetWin32FinalPath(HANDLE handle, const std::string& label) {
    const DWORD needed =
            ::GetFinalPathNameByHandleA(handle, nullptr, 0, FILE_NAME_NORMALIZED | VOLUME_NAME_NT);
    if (needed == 0) {
        return Win32ErrorToCreateDirStatus(::GetLastError(), label, "GetFinalPathNameByHandleA");
    }
    // `GetFinalPathNameByHandleA(handle, nullptr, 0, ...)` returns the byte
    // length excluding the trailing NUL on Windows, so reserve +1 for the NUL.
    const DWORD capacity = needed + 1U;
    std::string buf(static_cast<size_t>(capacity), '\0');
    const DWORD written = ::GetFinalPathNameByHandleA(handle, buf.data(), capacity,
                                                      FILE_NAME_NORMALIZED | VOLUME_NAME_NT);
    if (written == 0) {
        return Win32ErrorToCreateDirStatus(::GetLastError(), label, "GetFinalPathNameByHandleA");
    }
    if (written >= capacity) {
        return absl::FailedPreconditionError(
                absl::StrFormat("Directory '%s' changed while resolving final path", label));
    }
    buf.resize(static_cast<size_t>(written));
    while (buf.size() > 1U && IsPathSeparator(buf.back())) {
        buf.pop_back();
    }
    return buf;
}

absl::Status VerifyWin32HandleOwner(HANDLE handle, const Win32TrustedOwnerSids& trusted_sids,
                                    const std::string& current_str, const std::string& target_str,
                                    bool is_leaf) {
    PSID owner_sid = nullptr;
    PSECURITY_DESCRIPTOR sd_raw = nullptr;
    const DWORD sec_err = ::GetSecurityInfo(handle, SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION,
                                            &owner_sid, nullptr, nullptr, nullptr, &sd_raw);
    if (sec_err != ERROR_SUCCESS) {
        return Win32ErrorToCreateDirStatus(sec_err, current_str, "GetSecurityInfo");
    }
    android::base::ScopedLocalMem sd_mem(sd_raw);

    const bool ok = is_leaf ? trusted_sids.IsTrustedLeafOwner(owner_sid)
                            : trusted_sids.IsTrustedAncestorOwner(owner_sid);
    if (!ok) {
        if (is_leaf) {
            return absl::FailedPreconditionError(absl::StrFormat(
                    "Refusing to use directory '%s' owned by another user", current_str));
        }
        return absl::FailedPreconditionError(absl::StrFormat(
                "Refusing to traverse untrusted ancestor directory '%s' for private directory '%s'",
                current_str, target_str));
    }
    return absl::OkStatus();
}

absl::Status TightenWin32LeafHandle(HANDLE dir_handle, const BY_HANDLE_FILE_INFORMATION& info,
                                    PACL private_dacl, const std::string& clean_str) {
    if ((info.dwFileAttributes & FILE_ATTRIBUTE_READONLY) != 0) {
        FILE_BASIC_INFO basic_info{};
        if (!::GetFileInformationByHandleEx(dir_handle, FileBasicInfo, &basic_info,
                                            sizeof(basic_info))) {
            return Win32ErrorToCreateDirStatus(::GetLastError(), clean_str,
                                               "GetFileInformationByHandleEx");
        }
        basic_info.FileAttributes &= ~static_cast<DWORD>(FILE_ATTRIBUTE_READONLY);
        if (basic_info.FileAttributes == 0) {
            basic_info.FileAttributes = FILE_ATTRIBUTE_NORMAL;
        }
        if (!::SetFileInformationByHandle(dir_handle, FileBasicInfo, &basic_info,
                                          sizeof(basic_info))) {
            return Win32ErrorToCreateDirStatus(::GetLastError(), clean_str,
                                               "SetFileInformationByHandle");
        }
    }
    const DWORD set_dacl_err =
            ::SetSecurityInfo(dir_handle, SE_FILE_OBJECT,
                              DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION,
                              nullptr, nullptr, private_dacl, nullptr);
    if (set_dacl_err != ERROR_SUCCESS) {
        return Win32ErrorToCreateDirStatus(set_dacl_err, clean_str, "SetSecurityInfo");
    }
    return absl::OkStatus();
}

absl::StatusOr<android::base::ScopedFileHandle> OpenOrCreateWin32DirHandle(
        const std::string& current_str, DWORD desired_access, SECURITY_ATTRIBUTES* sa) {
    android::base::ScopedFileHandle handle(::CreateFileA(
            current_str.c_str(), desired_access,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
            FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    if (handle.ok()) {
        return handle;
    }
    const DWORD open_err = ::GetLastError();
    if (open_err != ERROR_FILE_NOT_FOUND && open_err != ERROR_PATH_NOT_FOUND) {
        return Win32ErrorToCreateDirStatus(open_err, current_str, "open directory");
    }
    if (::CreateDirectoryA(current_str.c_str(), sa) == 0) {
        const DWORD create_err = ::GetLastError();
        if (create_err != ERROR_ALREADY_EXISTS) {
            return Win32ErrorToCreateDirStatus(create_err, current_str);
        }
    }
    handle = android::base::ScopedFileHandle(::CreateFileA(
            current_str.c_str(), desired_access,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
            FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    if (!handle.ok()) {
        return Win32ErrorToCreateDirStatus(::GetLastError(), current_str, "open created directory");
    }
    return handle;
}

absl::Status VerifyWin32HandleAnchoredToParent(HANDLE parent_handle,
                                               const std::string& expected_parent_final,
                                               const std::string& child_final,
                                               const std::string& current_str) {
    auto parent_final_now = GetWin32FinalPath(parent_handle, current_str);
    if (!parent_final_now.ok()) {
        return parent_final_now.status();
    }
    if (!absl::EqualsIgnoreCase(*parent_final_now, expected_parent_final)) {
        return absl::FailedPreconditionError(
                absl::StrFormat("Ancestor directory changed while preparing '%s'", current_str));
    }
    const std::string child_parent =
            StripTrailingSeparators(fs::path(child_final).parent_path()).string();
    if (!absl::EqualsIgnoreCase(child_parent, *parent_final_now)) {
        return absl::FailedPreconditionError(absl::StrFormat(
                "Directory '%s' resolved outside its validated parent directory", current_str));
    }
    return absl::OkStatus();
}

struct Win32ValidatedStep {
    android::base::ScopedFileHandle handle;
    std::string final_path;
};

absl::StatusOr<Win32ValidatedStep> StepWin32PrivateDir(
        const fs::path& current_path, const std::string& target_str, bool is_leaf,
        Win32PrivateDirSecurity& security, const Win32TrustedOwnerSids& trusted_sids,
        const std::vector<android::base::ScopedFileHandle>& held_handles,
        const std::vector<std::string>& held_final_paths) {
    const std::string current_str = current_path.string();
    const DWORD access =
            is_leaf ? (READ_CONTROL | WRITE_DAC | FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES)
                    : (READ_CONTROL | FILE_READ_ATTRIBUTES);
    auto handle = OpenOrCreateWin32DirHandle(current_str, access, security.Attributes());
    if (!handle.ok()) {
        return handle.status();
    }
    BY_HANDLE_FILE_INFORMATION info{};
    if (!::GetFileInformationByHandle(handle->get(), &info)) {
        return Win32ErrorToCreateDirStatus(::GetLastError(), current_str,
                                           "GetFileInformationByHandle");
    }
    if ((info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
        return absl::FailedPreconditionError(
                is_leaf ? absl::StrFormat("Refusing to use symlink or reparse point '%s' as "
                                          "private directory",
                                          current_str)
                        : absl::StrFormat("Refusing to traverse symlink or reparse point '%s' "
                                          "while preparing private directory '%s'",
                                          current_str, target_str));
    }
    if ((info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0) {
        return absl::FailedPreconditionError(
                is_leaf ? absl::StrFormat("Path '%s' exists and is not a directory", current_str)
                        : absl::StrFormat("Ancestor '%s' of private directory '%s' is not a "
                                          "directory",
                                          current_str, target_str));
    }
    auto cur_final = GetWin32FinalPath(handle->get(), current_str);
    if (!cur_final.ok()) {
        return cur_final.status();
    }
    if (!held_handles.empty()) {
        const absl::Status anchor_status = VerifyWin32HandleAnchoredToParent(
                held_handles.back().get(), held_final_paths.back(), *cur_final, current_str);
        if (!anchor_status.ok()) {
            return anchor_status;
        }
    }
    const absl::Status owner_status =
            VerifyWin32HandleOwner(handle->get(), trusted_sids, current_str, target_str, is_leaf);
    if (!owner_status.ok()) {
        return owner_status;
    }
    if (is_leaf) {
        const absl::Status tighten_status =
                TightenWin32LeafHandle(handle->get(), info, security.Dacl(), current_str);
        if (!tighten_status.ok()) {
            return tighten_status;
        }
    }
    return Win32ValidatedStep{*std::move(handle), *std::move(cur_final)};
}

void PopWin32HeldStep(std::vector<android::base::ScopedFileHandle>& held_handles,
                      std::vector<std::string>& held_final_paths) {
    if (!held_handles.empty()) {
        held_handles.pop_back();
        held_final_paths.pop_back();
    }
}

absl::Status EnsureWin32PrivateDir(const fs::path& clean) {
    Win32PrivateDirSecurity security;
    if (const absl::Status s = security.Init(); !s.ok()) {
        return s;
    }
    Win32TrustedOwnerSids trusted_sids;
    if (const absl::Status s = trusted_sids.Init(); !s.ok()) {
        return s;
    }

    std::error_code ec;
    fs::path abs_clean = fs::absolute(clean, ec);
    const std::string clean_str = clean.string();
    if (ec) {
        return absl::InternalError(
                absl::StrFormat("Failed to resolve path '%s': %s", clean_str, ec.message()));
    }
    abs_clean = StripTrailingSeparators(abs_clean);

    std::vector<std::string> components;
    for (const fs::path& part : abs_clean.relative_path()) {
        if (part.empty() || part == ".") {
            continue;
        }
        components.push_back(part.string());
    }
    if (components.empty()) {
        return absl::FailedPreconditionError(
                absl::StrFormat("Refusing to use root path '%s' as private directory", clean_str));
    }

    const fs::path root_path = abs_clean.root_path();
    fs::path current_path = root_path;
    std::vector<android::base::ScopedFileHandle> held_handles;
    std::vector<std::string> held_final_paths;
    for (size_t i = 0; i < components.size(); ++i) {
        const std::string& name = components[i];
        const bool is_leaf = (i + 1 == components.size());
        if (name == "..") {
            current_path = current_path.parent_path();
            PopWin32HeldStep(held_handles, held_final_paths);
        } else {
            current_path /= name;
        }
        if (name == ".." && !is_leaf) {
            continue;
        }
        if (name == ".." && current_path == root_path) {
            return absl::FailedPreconditionError(absl::StrFormat(
                    "Refusing to use root path '%s' as private directory", clean_str));
        }
        if (name == "..") {
            PopWin32HeldStep(held_handles, held_final_paths);
        }
        auto step = StepWin32PrivateDir(current_path, clean_str, is_leaf, security, trusted_sids,
                                        held_handles, held_final_paths);
        if (!step.ok()) {
            return step.status();
        }
        held_handles.push_back(std::move(step->handle));
        held_final_paths.push_back(std::move(step->final_path));
    }
    return absl::OkStatus();
}
#endif  // _WIN32

}  // namespace

absl::Status EnsurePrivateDir(const fs::path& dir) noexcept {
    if (dir.empty()) {
        return absl::InvalidArgumentError("Directory path is empty");
    }
    const fs::path clean = StripTrailingSeparators(dir);
#ifndef _WIN32
    return EnsurePosixPrivateDir(clean);
#else
    return EnsureWin32PrivateDir(clean);
#endif
}

absl::Status CreatePrivateDirExclusive(const fs::path& dir) noexcept {
    if (dir.empty()) {
        return absl::InvalidArgumentError("Directory path is empty");
    }
    const fs::path clean = StripTrailingSeparators(dir);
#ifndef _WIN32
    if (::mkdir(clean.c_str(), kPrivateDirMode) == 0) {
        return absl::OkStatus();
    }
    return PosixErrnoToCreateDirStatus(errno, clean);
#else
    Win32PrivateDirSecurity security;
    if (const absl::Status s = security.Init(); !s.ok()) {
        return s;
    }
    const std::string clean_str = clean.string();
    if (::CreateDirectoryA(clean_str.c_str(), security.Attributes()) != 0) {
        return absl::OkStatus();
    }
    return Win32ErrorToCreateDirStatus(::GetLastError(), clean_str);
#endif
}

}  // namespace android::base::file
