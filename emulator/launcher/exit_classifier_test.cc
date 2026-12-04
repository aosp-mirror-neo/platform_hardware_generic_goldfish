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

#include "exit_classifier.h"

#include <gtest/gtest.h>

#include <csignal>
#ifdef _WIN32
#include <cstdint>
#include <ios>
#endif

#include "android/process/terminate_self.h"
#ifdef _WIN32
#include "uv.h"  // Defines SIGKILL, SIGQUIT, and SIGHUP on Windows.
#endif

namespace android::goldfish {
namespace {

#ifdef _WIN32
TEST(ExitClassifierTest, WindowsExitCodesDistinguishCrashesFromKillsAndErrors) {
    EXPECT_FALSE(IsConfirmedCrashExit({.exit_status = 0, .term_signal = 0}));
    EXPECT_FALSE(IsConfirmedCrashExit({.exit_status = 1, .term_signal = 0}));
    // libuv on Windows sets exit_status = 1 and term_signal = signum on uv_process_kill.
    EXPECT_FALSE(IsConfirmedCrashExit({.exit_status = 1, .term_signal = SIGTERM}));
    EXPECT_FALSE(IsConfirmedCrashExit({.exit_status = 1, .term_signal = SIGKILL}));

    // Ctrl+C / Ctrl+Break codes must NOT count as crashes.
    for (const uint32_t ctrl_code : {0xC000013AU, 0x40010005U, 0x40010008U}) {
        EXPECT_FALSE(IsConfirmedCrashExit(
                {.exit_status = static_cast<int64_t>(ctrl_code), .term_signal = 0}))
                << "Code: 0x" << std::hex << ctrl_code;
    }

    // Signed 32-bit sign-extension of NTSTATUS values and non-zero libuv term_signal
    // (when a real crash races with Kill()) must still classify as a crash.
    EXPECT_TRUE(IsConfirmedCrashExit(
            {.exit_status = static_cast<int64_t>(static_cast<int32_t>(0xC0000005U)),
             .term_signal = 0}));
    EXPECT_TRUE(IsConfirmedCrashExit(
            {.exit_status = static_cast<int64_t>(0xC0000005U), .term_signal = SIGTERM}));

    // A clean ExitProcess(0) racing with Kill() must not classify as a crash even with a minidump.
    EXPECT_FALSE(
            IsConfirmedCrashExit({.exit_status = 0, .term_signal = SIGTERM, .has_minidump = true}));
    EXPECT_FALSE(ShouldCheckMinidumpForExit(0, SIGTERM));

    const uint32_t crash_codes[] = {
        0xC0000005U,  // STATUS_ACCESS_VIOLATION
        0xC000001DU,  // STATUS_ILLEGAL_INSTRUCTION
        0xC0000094U,  // STATUS_INTEGER_DIVIDE_BY_ZERO
        0xC00000FDU,  // STATUS_STACK_OVERFLOW
        0xC00002B4U,  // STATUS_FLOAT_MULTIPLE_FAULTS
        0xC00002B5U,  // STATUS_FLOAT_MULTIPLE_TRAPS
        0xC0000374U,  // STATUS_HEAP_CORRUPTION
        0xC0000409U,  // STATUS_STACK_BUFFER_OVERRUN / FAST_FAIL_FATAL_APP_EXIT
        0xC0000417U,  // STATUS_INVALID_CRUNTIME_PARAMETER
        0xC0000420U,  // STATUS_ASSERTION_FAILURE
        0xC0000602U,  // STATUS_FAIL_FAST_EXCEPTION
        0xE06D7363U,  // Unhandled MSVC C++ exception
        0x80000001U,  // STATUS_GUARD_PAGE_VIOLATION
        0x80000003U,  // STATUS_BREAKPOINT
        0x40000015U,  // STATUS_FATAL_APP_EXIT
    };
    for (const uint32_t code : crash_codes) {
        EXPECT_TRUE(
                IsConfirmedCrashExit({.exit_status = static_cast<int64_t>(code), .term_signal = 0}))
                << "NTSTATUS: 0x" << std::hex << code;
    }
    // Out-of-range 64-bit exit_status values must not truncate into a fake 32-bit NTSTATUS.
    EXPECT_FALSE(
            IsConfirmedCrashExit({.exit_status = (1LL << 32) | 0xC0000005LL, .term_signal = 0}));
}

TEST(ExitClassifierTest, WindowsCrashpadTerminationCodesCountAsConfirmedCrash) {
    const uint32_t crashpad_codes[] = {
        0xFFFF7001U,  // crashpad::kTerminationCodeCrashNoDump
        0xFFFF7002U,  // crashpad::kTerminationCodeSnapshotFailed
        0xFFFF7003U,  // crashpad::kTerminationCodeNotConnectedToHandler
    };
    for (const uint32_t code : crashpad_codes) {
        EXPECT_TRUE(
                IsConfirmedCrashExit({.exit_status = static_cast<int64_t>(code), .term_signal = 0}))
                << "Crashpad code: 0x" << std::hex << code;
        EXPECT_TRUE(IsConfirmedCrashExit(
                {.exit_status = static_cast<int64_t>(static_cast<int32_t>(code)),
                 .term_signal = 0}))
                << "Signed Crashpad code: 0x" << std::hex << code;
    }
}

TEST(ExitClassifierTest, NormalizesUnsupportedWindowsChildKillSignalsToSigterm) {
    EXPECT_EQ(NormalizeKillSignalForChild(SIGTERM), SIGTERM);
    EXPECT_EQ(NormalizeKillSignalForChild(SIGKILL), SIGKILL);
    EXPECT_EQ(NormalizeKillSignalForChild(SIGINT), SIGINT);
    EXPECT_EQ(NormalizeKillSignalForChild(SIGQUIT), SIGTERM);
    EXPECT_EQ(NormalizeKillSignalForChild(SIGHUP), SIGTERM);
    EXPECT_EQ(NormalizeKillSignalForChild(21 /* SIGBREAK */), SIGTERM);
}
#else
TEST(ExitClassifierTest, PosixCleanAndErrorExitsAreNotCrashes) {
    EXPECT_FALSE(IsConfirmedCrashExit({.exit_status = 0, .term_signal = 0}));
    EXPECT_FALSE(IsConfirmedCrashExit({.exit_status = 1, .term_signal = 0}));
    EXPECT_FALSE(IsConfirmedCrashExit({.exit_status = 127, .term_signal = 0}));
}

TEST(ExitClassifierTest, PosixFaultAndAbortSignalsCountAsConfirmedCrash) {
    const int crash_signals[] = {
        SIGSEGV, SIGABRT, SIGILL, SIGFPE,
#ifdef SIGBUS
        SIGBUS,
#endif
#ifdef SIGTRAP
        SIGTRAP,
#endif
#ifdef SIGSYS
        SIGSYS,
#endif
    };

    for (const int sig : crash_signals) {
        EXPECT_TRUE(IsConfirmedCrashExit({.exit_status = 0, .term_signal = sig}))
                << "Signal: " << sig;
    }
}

TEST(ExitClassifierTest, PosixExternalKillSignalsAreNotCrashes) {
    const int kill_signals[] = {
        SIGTERM, SIGINT, SIGKILL, SIGHUP, SIGQUIT,
    };

    for (const int sig : kill_signals) {
        EXPECT_FALSE(IsConfirmedCrashExit({.exit_status = 0, .term_signal = sig}))
                << "Signal: " << sig;
    }
}

TEST(ExitClassifierTest, PreservesPosixChildKillSignals) {
    EXPECT_EQ(NormalizeKillSignalForChild(SIGHUP), SIGHUP);
    EXPECT_EQ(NormalizeKillSignalForChild(SIGINT), SIGINT);
}
#endif

TEST(ExitClassifierTest, RpcTerminationExitCodeIsNotCrash) {
    EXPECT_FALSE(ShouldCheckMinidumpForExit(0, 0));
    EXPECT_FALSE(ShouldCheckMinidumpForExit(android::base::kExitCodeTerminatedByRpc, 0));
    EXPECT_TRUE(ShouldCheckMinidumpForExit(1, 0));
    EXPECT_FALSE(IsConfirmedCrashExit({.exit_status = android::base::kExitCodeTerminatedByRpc}));
    EXPECT_FALSE(IsConfirmedCrashExit(
            {.exit_status = android::base::kExitCodeTerminatedByRpc, .has_minidump = true}));
}

TEST(ExitClassifierTest, LocalMinidumpOverridesNonZeroExitToCrashWithoutOverridingCleanExit) {
    EXPECT_FALSE(IsConfirmedCrashExit({.exit_status = 0, .term_signal = 0, .has_minidump = true}));
    EXPECT_TRUE(IsConfirmedCrashExit({.exit_status = 3, .term_signal = 0, .has_minidump = true}));
    EXPECT_TRUE(
            IsConfirmedCrashExit({.exit_status = 1, .term_signal = SIGTERM, .has_minidump = true}));
}

}  // namespace
}  // namespace android::goldfish
