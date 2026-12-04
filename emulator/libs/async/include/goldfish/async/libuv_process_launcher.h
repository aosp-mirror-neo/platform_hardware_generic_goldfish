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

#include <memory>

#include "absl/status/statusor.h"

#include "goldfish/async/launch_config.h"
#include "goldfish/async/libuv_event_loop.h"
#include "goldfish/async/process_launcher.h"

namespace goldfish::async {

class UvProcessLauncher : public ProcessLauncher {
  public:
    explicit UvProcessLauncher(LibuvEventLoop& event_loop);

    // Must be called on `event_loop`'s thread.
    absl::StatusOr<std::unique_ptr<ManagedProcess>> Launch(const LaunchConfig& config,
                                                           ExitCallback exit_cb) override;

    // Must be called on `event_loop`'s thread.
    void ForgetProcess(const ManagedProcess& process) override;

  private:
    LibuvEventLoop& event_loop_;
};

}  // namespace goldfish::async
