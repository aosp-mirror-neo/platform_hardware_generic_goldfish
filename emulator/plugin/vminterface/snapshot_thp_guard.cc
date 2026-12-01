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
#include "emulator/plugin/vminterface/snapshot_thp_guard.h"

#include <cstddef>
#include <filesystem>
#include <string>
#include <string_view>
#include <utility>

#include "absl/log/log.h"
#include "absl/status/statusor.h"
#include "absl/strings/ascii.h"

#include "goldfish/file/file.h"

#if defined(__linux__)
#include <sys/prctl.h>

#include "android/base/eintr_wrapper.h"
#endif

namespace android {
namespace goldfish {
namespace {

#if defined(__linux__) && defined(PR_GET_THP_DISABLE) && defined(PR_SET_THP_DISABLE)
constexpr std::string_view kThpUseZeroPagePath =
        "/sys/kernel/mm/transparent_hugepage/use_zero_page";
#endif

}  // namespace

bool HostDisablesThpZeroPage(const std::filesystem::path& path) {
    const absl::StatusOr<std::string> contents =
            android::base::file::read_whole_file(path, /*binary=*/false);
    if (!contents.ok()) {
        return false;
    }
    const std::string_view full(*contents);
    const size_t newline = full.find('\n');
    const std::string_view first_line =
            newline == std::string_view::npos ? full : full.substr(0, newline);
    return absl::StripAsciiWhitespace(first_line) == "0";
}

SnapshotThpOps DefaultSnapshotThpOps() {
#if defined(__linux__) && defined(PR_GET_THP_DISABLE) && defined(PR_SET_THP_DISABLE)
    return SnapshotThpOps{
        .host_disables_thp_zero_page =
                []() {
                    return HostDisablesThpZeroPage(std::filesystem::path(kThpUseZeroPagePath));
                },
        .get_thp_disable = []() { return prctl(PR_GET_THP_DISABLE, 0, 0, 0, 0); },
        .set_thp_disable =
                [](bool disable) {
                    return HANDLE_EINTR(prctl(PR_SET_THP_DISABLE, disable ? 1UL : 0UL, 0, 0, 0));
                },
    };
#else
    return SnapshotThpOps{
        .host_disables_thp_zero_page = []() { return false; },
        .get_thp_disable = []() { return 0; },
        .set_thp_disable = [](bool /*disable*/) { return 0; },
    };
#endif
}

SnapshotThpGuard::SnapshotThpGuard() : SnapshotThpGuard(DefaultSnapshotThpOps()) {}

SnapshotThpGuard::SnapshotThpGuard(SnapshotThpOps ops) : ops_(std::move(ops)) {}

SnapshotThpGuard::~SnapshotThpGuard() {
    End();
}

void SnapshotThpGuard::Begin() {
    if (active_) {
        return;
    }
    if (!ops_.host_disables_thp_zero_page || !ops_.get_thp_disable || !ops_.set_thp_disable) {
        return;
    }
    if (!ops_.host_disables_thp_zero_page()) {
        return;
    }

    const int prior = ops_.get_thp_disable();
    if (prior < 0) {
        PLOG(WARNING) << "Failed to query process THP state (PR_GET_THP_DISABLE); "
                         "leaving THP unchanged";
        return;
    }
    if (prior != 0) {
        // Respect a caller-configured PR_SET_THP_DISABLE so End() does not
        // re-enable THP unexpectedly.
        return;
    }

    if (ops_.set_thp_disable(/*disable=*/true) != 0) {
        PLOG(WARNING) << "Failed to disable THP for snapshot (PR_SET_THP_DISABLE=1); "
                         "continuing snapshot with THP enabled";
        return;
    }
    active_ = true;
    VLOG(1) << "Disabled THP for in-flight snapshot because host THP zero page is disabled.";
}

void SnapshotThpGuard::End() {
    if (!active_) {
        return;
    }
    active_ = false;
    if (ops_.set_thp_disable && ops_.set_thp_disable(/*disable=*/false) != 0) {
        PLOG(WARNING) << "Failed to restore THP after snapshot (PR_SET_THP_DISABLE=0); "
                         "THP will remain disabled for this process";
        return;
    }
    VLOG(1) << "Restored process THP setting after snapshot.";
}

}  // namespace goldfish
}  // namespace android
