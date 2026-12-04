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

#include <memory>

#include "absl/time/clock_interface.h"

#include "android/crashreport/hang_detector.h"
#include "android/goldfish/qemu_vm_operations.h"
#include "android/goldfish/vm_interface.h"
#include "emulator/plugin/vminterface/snapshot_thp_guard.h"
#include "goldfish/async/event_loop.h"

namespace android {
namespace goldfish {

// Package-private factory that lets tests inject fake THP operations.
std::unique_ptr<VmOperations> CreateQemuVmOperationsWithThpOps(
        ::goldfish::async::EventLoop* event_loop, ::goldfish::async::EventLoop* qemu_loop,
        QemuSnapshotConfig snapshot_config, ::android::crashreport::HangDetector* hang_detector,
        absl::Clock& clock, SnapshotThpOps thp_ops);

}  // namespace goldfish
}  // namespace android
