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
#pragma once

#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "absl/status/status.h"
#include "absl/time/time.h"
#include "goldfish/async/event_loop.h"

namespace goldfish::adb {

/**
 * @brief Runs guest shell commands over the host ADB server from one background worker.
 *
 * Jobs (a list of commands) run strictly one after the other, in the order they were queued, so
 * callers never block on an ADB round trip and commands that depend on each other (e.g. a
 * display mode switch followed by the matching density change) are applied in order. A command
 * that cannot reach the guest yet (adbd not up after boot or a snapshot load, ADB server not
 * running) is retried per the job's RetryPolicy with delayed event loop tasks, never by
 * sleeping; an ADB authorization failure aborts the job at once.
 *
 * Jobs can be coalesced with a key: queuing a job with a key cancels every queued job with the
 * same key and stops a running one before its next command (each command is a separate loop
 * task), so only the most recent request (e.g. the latest display mode) is applied when
 * requests arrive faster than ADB serves them. "In order" is the order the commands are handed
 * to adbd; ADB only reports that adbd accepted a command, not its result.
 *
 * Nothing but the worker thread touches the queue, so there are no locks; the object may be
 * destroyed from any other thread. Jobs still queued or retrying at that point are dropped
 * without their DoneFn being called.
 */
class AdbShellRunner {
  public:
    /** @brief Runs a shell command on the guest; see AdbHostServer::runShellCommand. */
    using RunCommandFn = std::function<absl::Status(const std::string& command)>;
    /**
     * @brief Receives the final status of a job on the worker: OK, the last command failure,
     * or kCancelled when a job with the same coalesce key superseded it.
     */
    using DoneFn = std::function<void(const absl::Status&)>;
    /** @brief Produces a command right before each attempt, for time-sensitive arguments. */
    using CommandFn = std::function<std::string()>;

    /** @brief How often a command that cannot reach the guest yet is retried. */
    struct RetryPolicy {
        int attempts = 1;
        absl::Duration delay = absl::ZeroDuration();
    };

    /** @brief Retries for commands sent right after boot or a snapshot load, while adbd comes up. */
    static constexpr RetryPolicy kBootRetry{.attempts = 20, .delay = absl::Milliseconds(500)};
    /** @brief Retries for commands sent to a running guest, e.g. a display mode switch. */
    static constexpr RetryPolicy kQuickRetry{.attempts = 10, .delay = absl::Milliseconds(200)};

    /**
     * @brief Creates a runner for the emulator instance with `serial_number` (see
     * AdbHostServer::runShellCommand) with its own worker thread.
     */
    explicit AdbShellRunner(int32_t serial_number);

    /**
     * @brief Creates a runner that executes commands through `run_command` on `loop`, for tests
     * or to share a worker.
     */
    AdbShellRunner(RunCommandFn run_command, std::shared_ptr<async::EventLoop> loop);

    ~AdbShellRunner();

    AdbShellRunner(const AdbShellRunner&) = delete;
    AdbShellRunner& operator=(const AdbShellRunner&) = delete;

    /**
     * @brief Queues `commands` to run in order.
     *
     * @param commands The shell commands; a failing command ends the job.
     * @param retry How to retry a command while the guest is unreachable.
     * @param coalesce_key If non-empty, replaces queued or running jobs with the same key.
     * @param on_done Optional, called on the worker with the job's final status.
     */
    void Run(std::vector<std::string> commands, RetryPolicy retry, std::string coalesce_key,
             DoneFn on_done);

    /**
     * @brief Same as Run() with commands produced right before each attempt (a distinct name:
     * a braced list of string literals would otherwise be ambiguous between the two).
     */
    void RunDeferred(std::vector<CommandFn> commands, RetryPolicy retry, std::string coalesce_key,
                     DoneFn on_done);

  private:
    struct Job {
        std::vector<CommandFn> commands;
        RetryPolicy retry;
        std::string coalesce_key;
        DoneFn on_done;
    };
    struct State;

    static void StartNext(const std::shared_ptr<State>& state);
    static void RunCommand(const std::shared_ptr<State>& state, size_t index, int attempt);
    static void Finish(const std::shared_ptr<State>& state, const absl::Status& status);

    std::shared_ptr<State> state_;
    std::shared_ptr<async::EventLoop> loop_;
};

}  // namespace goldfish::adb
