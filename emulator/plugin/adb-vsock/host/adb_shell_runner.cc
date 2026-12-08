// Copyright 2026 The Android Open Source Project
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.
#include "goldfish/adb/adb_shell_runner.h"

#include <atomic>
#include <optional>
#include <utility>

#include "absl/log/log.h"
#include "goldfish/adb/adb_host_server.h"
#include "goldfish/async/libuv_event_loop.h"
#include "goldfish/async/threaded_event_loop.h"

namespace goldfish::adb {

// Only touched on the worker loop thread, except `stopped`.
struct AdbShellRunner::State {
    RunCommandFn run_command;
    async::EventLoop* loop = nullptr;  // Outlives every task (see ~AdbShellRunner).
    std::atomic<bool> stopped{false};

    std::deque<Job> queue;
    std::optional<Job> running;
    // Set when a job with the running job's coalesce key is queued behind it.
    bool running_superseded = false;
};

AdbShellRunner::AdbShellRunner(int32_t serial_number)
        : AdbShellRunner(
                  [serial_number](const std::string& command) {
                      return AdbHostServer::runShellCommand(command, serial_number);
                  },
                  std::shared_ptr<async::EventLoop>(
                          async::ThreadedEventLoop::Create(async::LibuvEventLoop::Create()))) {}

AdbShellRunner::AdbShellRunner(RunCommandFn run_command, std::shared_ptr<async::EventLoop> loop)
        : state_(std::make_shared<State>()), loop_(std::move(loop)) {
    state_->run_command = std::move(run_command);
    state_->loop = loop_.get();
}

AdbShellRunner::~AdbShellRunner() {
    // Tasks still queued on a shared loop return at once; an owned loop drops them when it
    // stops. Either way the loop outlives the tasks' use of state_->loop.
    state_->stopped = true;
    loop_.reset();
}

void AdbShellRunner::Run(std::vector<std::string> commands, RetryPolicy retry,
                         std::string coalesce_key, DoneFn on_done) {
    std::vector<CommandFn> fns;
    fns.reserve(commands.size());
    for (auto& command : commands) {
        fns.push_back([command = std::move(command)]() { return command; });
    }
    RunDeferred(std::move(fns), retry, std::move(coalesce_key), std::move(on_done));
}

void AdbShellRunner::RunDeferred(std::vector<CommandFn> commands, RetryPolicy retry,
                                 std::string coalesce_key, DoneFn on_done) {
    if (loop_ == nullptr) {
        LOG(WARNING) << "Dropping ADB shell commands: no worker event loop.";
        return;
    }
    Job job{
            .commands = std::move(commands),
            .retry = retry,
            .coalesce_key = std::move(coalesce_key),
            .on_done = std::move(on_done),
    };
    auto status = loop_->Post(
            [state = state_, job = std::move(job)]() mutable {
                if (state->stopped) {
                    return;
                }
                if (!job.coalesce_key.empty()) {
                    for (auto it = state->queue.begin(); it != state->queue.end();) {
                        if (it->coalesce_key == job.coalesce_key) {
                            if (it->on_done) {
                                it->on_done(absl::CancelledError("superseded"));
                            }
                            it = state->queue.erase(it);
                        } else {
                            ++it;
                        }
                    }
                    if (state->running && state->running->coalesce_key == job.coalesce_key) {
                        state->running_superseded = true;
                    }
                }
                state->queue.push_back(std::move(job));
                if (!state->running) {
                    StartNext(state);
                }
            },
            "AdbShellRunner::Run");
    if (!status.ok()) {
        LOG(WARNING) << "Dropping ADB shell commands: " << status;
    }
}

void AdbShellRunner::StartNext(const std::shared_ptr<State>& state) {
    if (state->queue.empty()) {
        state->running.reset();
        return;
    }
    state->running = std::move(state->queue.front());
    state->queue.pop_front();
    state->running_superseded = false;
    RunCommand(state, 0, 0);
}

void AdbShellRunner::RunCommand(const std::shared_ptr<State>& state, size_t index, int attempt) {
    if (state->stopped || !state->running) {
        return;
    }
    const Job& job = *state->running;
    if (index >= job.commands.size()) {
        // Every command ran: the job is done even if a newer one arrived meanwhile.
        Finish(state, absl::OkStatus());
        return;
    }
    if (state->running_superseded) {
        Finish(state, absl::CancelledError("superseded"));
        return;
    }
    const absl::Status status = state->run_command(job.commands[index]());
    if (state->stopped) {
        return;  // Destroyed during the ADB round trip: no callbacks, no follow-up tasks.
    }
    absl::Status posted;
    if (status.ok()) {
        // Posted rather than called so a Run() queued meanwhile (e.g. a newer display mode)
        // gets to supersede this job before its next command.
        posted = state->loop->Post([state, next = index + 1]() { RunCommand(state, next, 0); },
                                   "AdbShellRunner::Next");
    } else if (absl::IsUnauthenticated(status) || absl::IsDeadlineExceeded(status) ||
               attempt + 1 >= job.retry.attempts) {
        Finish(state, status);
        return;
    } else {
        posted = state->loop->Post(
                [state, index, attempt]() { RunCommand(state, index, attempt + 1); },
                job.retry.delay, "AdbShellRunner::Retry");
    }
    if (!posted.ok()) {
        Finish(state, posted);
    }
}

void AdbShellRunner::Finish(const std::shared_ptr<State>& state, const absl::Status& status) {
    if (state->stopped) {
        return;
    }
    Job job = std::move(*state->running);
    state->running.reset();
    if (job.on_done) {
        job.on_done(status);
    }
    StartNext(state);
}

}  // namespace goldfish::adb
