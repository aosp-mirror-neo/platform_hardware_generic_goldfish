// Copyright 2026 The Android Open Source Project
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
#include <functional>

namespace android {
namespace goldfish {

// Returns true when the sysfs file at `path` (such as
// /sys/kernel/mm/transparent_hugepage/use_zero_page) can be read and its
// trimmed first line is "0".
bool HostDisablesThpZeroPage(const std::filesystem::path& path);

// Platform operations used by SnapshotThpGuard, injectable for unit tests.
struct SnapshotThpOps {
    // Returns true when the host disables the THP shared zero page.
    std::function<bool()> host_disables_thp_zero_page;

    // Queries the process's THP-disable flag (e.g. prctl(PR_GET_THP_DISABLE)).
    // Returns 0 if THP is enabled, >0 if already disabled, or <0 on error
    // (with errno set).
    std::function<int()> get_thp_disable;

    // Updates the process's THP-disable flag (e.g. prctl(PR_SET_THP_DISABLE)).
    // Returns 0 on success or -1 on error (with errno set).
    std::function<int(bool disable)> set_thp_disable;
};

// Returns the production platform operations: Linux sysfs + prctl on Linux,
// and no-ops on other platforms.
SnapshotThpOps DefaultSnapshotThpOps();

// Disables Linux Transparent Huge Pages (via PR_SET_THP_DISABLE) for the
// duration of a snapshot save or load when the host disables the THP shared
// zero page (/sys/kernel/mm/transparent_hugepage/use_zero_page == 0).
//
// On such hosts, even read faults on unmapped MADV_HUGEPAGE guest RAM allocate
// and zero real 2 MiB THPs. QEMU's snapshot load and save paths read every
// zero page via buffer_is_zero(), which otherwise faults the full configured
// guest RAM into physical THPs. Temporarily setting PR_SET_THP_DISABLE forces
// those read faults onto the shared 4 KiB ZERO_PAGE without altering VMA
// VM_HUGEPAGE flags, and restoring it afterward allows THP promotion of active
// guest pages to resume.
//
// Not thread-safe; callers must serialize Begin(), End(), and destruction
// (e.g. under QEMU's BQL and after unregistering progress callbacks).
class SnapshotThpGuard {
  public:
    SnapshotThpGuard();
    explicit SnapshotThpGuard(SnapshotThpOps ops);
    ~SnapshotThpGuard();

    SnapshotThpGuard(const SnapshotThpGuard&) = delete;
    SnapshotThpGuard& operator=(const SnapshotThpGuard&) = delete;

    // Disables THP for the current process if the host has THP zero pages
    // disabled and THP is not already disabled. Idempotent while active.
    void Begin();

    // Restores THP if Begin() disabled it. No-op if not active (including when
    // THP was already disabled by the caller before Begin()).
    void End();

    bool IsActive() const { return active_; }

  private:
    SnapshotThpOps ops_;
    bool active_{false};
};

}  // namespace goldfish
}  // namespace android
