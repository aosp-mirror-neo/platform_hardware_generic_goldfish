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

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <memory>
#include <string>
#include <vector>

#include "absl/status/status.h"
#include "absl/synchronization/mutex.h"
#include "absl/synchronization/notification.h"
#include "absl/time/clock.h"
#include "absl/time/time.h"
#include "goldfish/async/libuv_event_loop.h"
#include "goldfish/async/threaded_event_loop.h"

namespace goldfish::adb {
namespace {

using ::testing::ElementsAre;

class AdbShellRunnerTest : public ::testing::Test {
  protected:
    void SetUp() override {
        loop_ = async::ThreadedEventLoop::Create(async::LibuvEventLoop::Create());
        ASSERT_NE(loop_, nullptr);
        runner_ = std::make_unique<AdbShellRunner>(
                [this](const std::string& command) {
                    const absl::MutexLock lock(&mu_);
                    commands_.push_back(command);
                    if (fail_next_ > 0) {
                        --fail_next_;
                        return next_failure_;
                    }
                    return absl::OkStatus();
                },
                loop_);
    }

    void TearDown() override {
        runner_.reset();  // Before the shared loop.
        loop_.reset();
    }

    std::vector<std::string> Commands() {
        const absl::MutexLock lock(&mu_);
        return commands_;
    }

    void FailNext(int count, absl::Status status) {
        const absl::MutexLock lock(&mu_);
        fail_next_ = count;
        next_failure_ = std::move(status);
    }

    static AdbShellRunner::DoneFn Capture(absl::Status* out, absl::Notification* done) {
        return [out, done](const absl::Status& status) {
            *out = status;
            done->Notify();
        };
    }

    static constexpr AdbShellRunner::RetryPolicy kRetry{.attempts = 3,
                                                        .delay = absl::Milliseconds(1)};
    // Long enough for the jobs queued right after a failing one to land during its retry wait.
    static constexpr AdbShellRunner::RetryPolicy kSlowRetry{.attempts = 3,
                                                            .delay = absl::Milliseconds(200)};

    absl::Mutex mu_;
    std::vector<std::string> commands_ ABSL_GUARDED_BY(mu_);
    int fail_next_ ABSL_GUARDED_BY(mu_) = 0;
    absl::Status next_failure_ ABSL_GUARDED_BY(mu_);
    std::shared_ptr<async::EventLoop> loop_;
    std::unique_ptr<AdbShellRunner> runner_;
};

TEST_F(AdbShellRunnerTest, RunsCommandsInOrderAcrossJobs) {
    absl::Status first, second;
    absl::Notification first_done, second_done;
    runner_->Run({"a", "b"}, kRetry, "", Capture(&first, &first_done));
    runner_->Run({"c"}, kRetry, "", Capture(&second, &second_done));

    ASSERT_TRUE(second_done.WaitForNotificationWithTimeout(absl::Seconds(5)));
    ASSERT_TRUE(first_done.HasBeenNotified());
    EXPECT_TRUE(first.ok()) << first;
    EXPECT_TRUE(second.ok()) << second;
    EXPECT_THAT(Commands(), ElementsAre("a", "b", "c"));
}

TEST_F(AdbShellRunnerTest, RetriesWhileGuestIsUnreachable) {
    FailNext(2, absl::UnavailableError("adbd not up"));
    absl::Status status;
    absl::Notification done;
    runner_->Run({"a", "b"}, kRetry, "", Capture(&status, &done));

    ASSERT_TRUE(done.WaitForNotificationWithTimeout(absl::Seconds(5)));
    EXPECT_TRUE(status.ok()) << status;
    EXPECT_THAT(Commands(), ElementsAre("a", "a", "a", "b"));
}

TEST_F(AdbShellRunnerTest, GivesUpAfterTheConfiguredAttempts) {
    FailNext(3, absl::UnavailableError("adbd not up"));
    absl::Status status;
    absl::Notification done;
    runner_->Run({"a", "b"}, kRetry, "", Capture(&status, &done));

    ASSERT_TRUE(done.WaitForNotificationWithTimeout(absl::Seconds(5)));
    EXPECT_TRUE(absl::IsUnavailable(status)) << status;
    EXPECT_THAT(Commands(), ElementsAre("a", "a", "a"));
}

TEST_F(AdbShellRunnerTest, UnauthorizedAbortsWithoutRetrying) {
    FailNext(1, absl::UnauthenticatedError("unauthorized"));
    absl::Status status;
    absl::Notification done;
    runner_->Run({"a", "b"}, kRetry, "", Capture(&status, &done));

    ASSERT_TRUE(done.WaitForNotificationWithTimeout(absl::Seconds(5)));
    EXPECT_TRUE(absl::IsUnauthenticated(status)) << status;
    EXPECT_THAT(Commands(), ElementsAre("a"));
}

TEST_F(AdbShellRunnerTest, DeadlineExceededAbortsWithoutRetrying) {
    FailNext(1, absl::DeadlineExceededError("timed out draining shell output"));
    absl::Status status;
    absl::Notification done;
    runner_->Run({"a", "b"}, kRetry, "", Capture(&status, &done));

    ASSERT_TRUE(done.WaitForNotificationWithTimeout(absl::Seconds(5)));
    EXPECT_TRUE(absl::IsDeadlineExceeded(status)) << status;
    EXPECT_THAT(Commands(), ElementsAre("a"));
}

TEST_F(AdbShellRunnerTest, CoalesceKeyKeepsOnlyTheLatestQueuedJob) {
    // Block the worker on the first job's retries so the next jobs queue up behind it.
    FailNext(2, absl::UnavailableError("adbd not up"));
    absl::Status blocker, stale, latest, other;
    absl::Notification blocker_done, stale_done, latest_done, other_done;
    runner_->Run({"blocker"}, kSlowRetry, "", Capture(&blocker, &blocker_done));
    runner_->Run({"mode 1", "density 1"}, kRetry, "mode", Capture(&stale, &stale_done));
    runner_->Run({"other"}, kRetry, "", Capture(&other, &other_done));
    runner_->Run({"mode 2", "density 2"}, kRetry, "mode", Capture(&latest, &latest_done));

    ASSERT_TRUE(latest_done.WaitForNotificationWithTimeout(absl::Seconds(5)));
    ASSERT_TRUE(stale_done.HasBeenNotified());
    EXPECT_TRUE(absl::IsCancelled(stale)) << stale;
    EXPECT_TRUE(blocker.ok()) << blocker;
    EXPECT_TRUE(other.ok()) << other;
    EXPECT_TRUE(latest.ok()) << latest;
    EXPECT_THAT(Commands(),
                ElementsAre("blocker", "blocker", "blocker", "other", "mode 2", "density 2"));
}

TEST_F(AdbShellRunnerTest, CoalesceKeyStopsARunningJobBeforeItsNextCommand) {
    // The running job's first command is retrying when the replacement arrives.
    FailNext(2, absl::UnavailableError("adbd not up"));
    absl::Status stale, latest;
    absl::Notification stale_done, latest_done;
    runner_->Run({"mode 1", "density 1"}, kSlowRetry, "mode", Capture(&stale, &stale_done));
    runner_->Run({"mode 2", "density 2"}, kRetry, "mode", Capture(&latest, &latest_done));

    ASSERT_TRUE(latest_done.WaitForNotificationWithTimeout(absl::Seconds(5)));
    EXPECT_TRUE(absl::IsCancelled(stale)) << stale;
    EXPECT_TRUE(latest.ok()) << latest;
    const auto commands = Commands();
    ASSERT_GE(commands.size(), 2U);
    EXPECT_EQ(commands[commands.size() - 2], "mode 2");
    EXPECT_EQ(commands.back(), "density 2");
    EXPECT_THAT(commands, ::testing::Not(::testing::Contains("density 1")));
}

TEST_F(AdbShellRunnerTest, DestructionDropsPendingJobsWithoutCallingBack) {
    // The first job is retrying; the second is queued behind it. Destroying the runner (before
    // the shared loop) must drop both quietly: no DoneFn call, no crash, no late command.
    FailNext(3, absl::UnavailableError("adbd not up"));
    bool called = false;
    runner_->Run({"a"}, kSlowRetry, "", [&called](const absl::Status&) { called = true; });
    runner_->Run({"b"}, kRetry, "", [&called](const absl::Status&) { called = true; });
    absl::SleepFor(absl::Milliseconds(50));  // Let the first attempt run.
    ASSERT_THAT(Commands(), ElementsAre("a"));

    runner_.reset();
    absl::SleepFor(absl::Milliseconds(300));  // Past the retry delay.
    EXPECT_FALSE(called);
    EXPECT_THAT(Commands(), ElementsAre("a"));
}

TEST(AdbShellRunnerOwnedLoopTest, DestructionWithOwnedLoopStopsTheWorker) {
    absl::Mutex mu;
    std::vector<std::string> commands ABSL_GUARDED_BY(mu);
    {
        AdbShellRunner runner(
                [&](const std::string& command) {
                    const absl::MutexLock lock(&mu);
                    commands.push_back(command);
                    return absl::UnavailableError("adbd not up");
                },
                std::shared_ptr<async::EventLoop>(
                        async::ThreadedEventLoop::Create(async::LibuvEventLoop::Create())));
        runner.Run({"a"},
                   AdbShellRunner::RetryPolicy{.attempts = 100, .delay = absl::Milliseconds(20)},
                   "", nullptr);
        absl::SleepFor(absl::Milliseconds(50));
    }
    const size_t after_destruction = [&] {
        const absl::MutexLock lock(&mu);
        return commands.size();
    }();
    absl::SleepFor(absl::Milliseconds(100));
    const absl::MutexLock lock(&mu);
    EXPECT_GE(after_destruction, 1U);
    EXPECT_EQ(commands.size(), after_destruction);  // No retries after destruction.
}

}  // namespace
}  // namespace goldfish::adb
