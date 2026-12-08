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
#include "android/process/terminate_self.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <cstdio>
#include <cstdlib>

namespace android::base {
namespace {

TEST(TerminateSelfTest, ExitsImmediatelyWithRpcExitCodeAndSkipsAtexit) {
#ifdef GTEST_HAS_DEATH_TEST
    EXPECT_EXIT(
            {
                std::atexit([]() {
                    std::fprintf(stderr, "ATEXIT_RAN\n");
                    std::fflush(stderr);
                });
                std::fprintf(stderr, "TERMINATING_NOW\n");
                std::fflush(stderr);
                TerminateCurrentProcessImmediate(kExitCodeTerminatedByRpc);
            },
            ::testing::ExitedWithCode(kExitCodeTerminatedByRpc),
            ::testing::AllOf(::testing::HasSubstr("TERMINATING_NOW"),
                             ::testing::Not(::testing::HasSubstr("ATEXIT_RAN"))));
#else
    GTEST_SKIP() << "Death tests are not supported on this platform.";
#endif
}

TEST(TerminateSelfTest, ExitsImmediatelyWithCustomExitCode) {
#ifdef GTEST_HAS_DEATH_TEST
    EXPECT_EXIT(TerminateCurrentProcessImmediate(42), ::testing::ExitedWithCode(42), "");
#else
    GTEST_SKIP() << "Death tests are not supported on this platform.";
#endif
}

}  // namespace
}  // namespace android::base
