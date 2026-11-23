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
#include "android/control/interceptor/idle_interceptor.h"

#include <gtest/gtest.h>

#include <chrono>
#include <memory>

#include "absl/time/simulated_clock.h"
#include "absl/time/time.h"

#include "android/process/terminate_self.h"
#include "goldfish/async/testing/test_event_loop.h"

namespace android::control::interceptor {
namespace {

using ::goldfish::async::testing::TestEventLoop;
using ::grpc::experimental::Interceptor;

class IdleInterceptorTest : public ::testing::Test {
  protected:
    void SetUp() override {
        clock_.AdvanceTime(absl::Seconds(1000));
        loop_ = TestEventLoop::Create("IdleTestLoop");
    }

    void TearDown() override { loop_.reset(); }

    absl::SimulatedClock clock_;
    std::unique_ptr<TestEventLoop> loop_;
};

TEST_F(IdleInterceptorTest, DoesNotTerminateBeforeTimeoutOrWhileRequestIsActive) {
    IdleInterceptorFactory factory(std::chrono::seconds(10), loop_.get(), clock_);

    // Before timeout elapses, CheckIdleTimeout is a no-op.
    clock_.AdvanceTime(absl::Seconds(5));
    EXPECT_TRUE(factory.CheckIdleTimeout());

    // Even past initial deadline, an active request suppresses idle shutdown.
    std::unique_ptr<Interceptor> active_rpc(factory.CreateServerInterceptor(nullptr));
    clock_.AdvanceTime(absl::Seconds(20));
    EXPECT_TRUE(factory.CheckIdleTimeout());
    EXPECT_TRUE(factory.CheckIdleTimeout());

    // Completing the RPC pushes the deadline out by timeout_ (now + 10s).
    active_rpc.reset();
    clock_.AdvanceTime(absl::Seconds(5));
    EXPECT_TRUE(factory.CheckIdleTimeout());
}

TEST_F(IdleInterceptorTest, DestructorCancelsRepeatingTimerBeforeEventLoopAdvances) {
    {
        IdleInterceptorFactory factory(std::chrono::seconds(5), loop_.get(), clock_);
    }
    // Advancing both the wall clock and the repeating timer schedule after
    // factory destruction must not invoke CheckIdleTimeout() on freed memory.
    clock_.AdvanceTime(absl::Seconds(30));
    loop_->AdvanceClock(absl::Seconds(5));
    loop_->AdvanceClock(absl::Seconds(5));
    loop_->AdvanceClock(absl::Seconds(5));
}

TEST_F(IdleInterceptorTest, NewRpcActivityResetsShutdownAttemptAfterInitialWarning) {
    IdleInterceptorFactory factory(std::chrono::seconds(10), loop_.get(), clock_);

    // First expired check records shutdown_attempt_ == 1 without terminating.
    clock_.AdvanceTime(absl::Seconds(11));
    EXPECT_TRUE(factory.CheckIdleTimeout());

    // New RPC activity resets shutdown_attempt_ back to 0 and refreshes the deadline.
    std::unique_ptr<Interceptor> rpc(factory.CreateServerInterceptor(nullptr));
    clock_.AdvanceTime(absl::Seconds(1));
    rpc.reset();

    // Next expired check after the RPC must again be treated as the first idle check
    // rather than immediately terminating the process.
    clock_.AdvanceTime(absl::Seconds(11));
    EXPECT_TRUE(factory.CheckIdleTimeout());

#ifdef GTEST_HAS_DEATH_TEST
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_EXIT(factory.CheckIdleTimeout(),
                ::testing::ExitedWithCode(::android::base::kExitCodeTerminatedByRpc), "");
#endif
}

TEST_F(IdleInterceptorTest, TerminatesProcessWithRpcExitCodeOnSecondIdleCheck) {
#ifdef GTEST_HAS_DEATH_TEST
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    IdleInterceptorFactory factory(std::chrono::seconds(10), loop_.get(), clock_);

    // First expired check logs a warning (attempt 0) without exiting.
    clock_.AdvanceTime(absl::Seconds(11));
    EXPECT_TRUE(factory.CheckIdleTimeout());

    // Second expired check (attempt 1) exits immediately with kExitCodeTerminatedByRpc.
    EXPECT_EXIT(factory.CheckIdleTimeout(),
                ::testing::ExitedWithCode(::android::base::kExitCodeTerminatedByRpc), "");
#else
    GTEST_SKIP() << "Death tests are not supported on this platform.";
#endif
}

TEST_F(IdleInterceptorTest, RepeatingTimerTriggersIdleCheckAndTermination) {
#ifdef GTEST_HAS_DEATH_TEST
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    IdleInterceptorFactory factory(std::chrono::seconds(10), loop_.get(), clock_);

    // First scheduled timer tick at t + 10s records attempt 0 without terminating.
    clock_.AdvanceTime(absl::Seconds(10));
    loop_->AdvanceClock(absl::Seconds(10));

    // Second scheduled timer tick at t + 20s terminates with kExitCodeTerminatedByRpc.
    EXPECT_EXIT(
            {
                clock_.AdvanceTime(absl::Seconds(10));
                loop_->AdvanceClock(absl::Seconds(10));
            },
            ::testing::ExitedWithCode(::android::base::kExitCodeTerminatedByRpc), "");
#else
    GTEST_SKIP() << "Death tests are not supported on this platform.";
#endif
}

}  // namespace
}  // namespace android::control::interceptor
