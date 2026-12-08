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

#include <csignal>
#include <cstdint>
#ifdef _WIN32
#include <limits>
#include <optional>
#endif

#include "android/process/terminate_self.h"
#ifdef _WIN32
#include "uv.h"  // Defines SIGKILL, SIGQUIT, and SIGHUP on Windows.
#endif

namespace android::goldfish {
namespace {

#ifdef _WIN32
std::optional<uint32_t> AsWindowsExitDword(int64_t exit_status) {
    if (exit_status < std::numeric_limits<int32_t>::min() ||
        exit_status > std::numeric_limits<uint32_t>::max()) {
        return std::nullopt;
    }
    return static_cast<uint32_t>(exit_status);
}

bool IsWindowsCrashNtStatus(uint32_t exit_code) {
    switch (exit_code) {
    case 0xC0000005U:  // STATUS_ACCESS_VIOLATION (also used by CrashReporter::Die)
    case 0xC0000006U:  // STATUS_IN_PAGE_ERROR
    case 0xC000001DU:  // STATUS_ILLEGAL_INSTRUCTION
    case 0xC0000025U:  // STATUS_NONCONTINUABLE_EXCEPTION
    case 0xC0000026U:  // STATUS_INVALID_DISPOSITION
    case 0xC000008CU:  // STATUS_ARRAY_BOUNDS_EXCEEDED
    case 0xC000008DU:  // STATUS_FLOAT_DENORMAL_OPERAND
    case 0xC000008EU:  // STATUS_FLOAT_DIVIDE_BY_ZERO
    case 0xC000008FU:  // STATUS_FLOAT_INEXACT_RESULT
    case 0xC0000090U:  // STATUS_FLOAT_INVALID_OPERATION
    case 0xC0000091U:  // STATUS_FLOAT_OVERFLOW
    case 0xC0000092U:  // STATUS_FLOAT_STACK_CHECK
    case 0xC0000093U:  // STATUS_FLOAT_UNDERFLOW
    case 0xC0000094U:  // STATUS_INTEGER_DIVIDE_BY_ZERO
    case 0xC0000095U:  // STATUS_INTEGER_OVERFLOW
    case 0xC0000096U:  // STATUS_PRIVILEGED_INSTRUCTION
    case 0xC00000FDU:  // STATUS_STACK_OVERFLOW
    case 0xC00002B4U:  // STATUS_FLOAT_MULTIPLE_FAULTS (x64 SSE/AVX)
    case 0xC00002B5U:  // STATUS_FLOAT_MULTIPLE_TRAPS (x64 SSE/AVX)
    case 0xC0000374U:  // STATUS_HEAP_CORRUPTION
    case 0xC0000409U:  // STATUS_STACK_BUFFER_OVERRUN / FAST_FAIL_FATAL_APP_EXIT (UCRT abort)
    case 0xC0000417U:  // STATUS_INVALID_CRUNTIME_PARAMETER
    case 0xC000041DU:  // STATUS_FATAL_USER_CALLBACK_EXCEPTION
    case 0xC0000420U:  // STATUS_ASSERTION_FAILURE
    case 0xC0000602U:  // STATUS_FAIL_FAST_EXCEPTION
    case 0xE06D7363U:  // Unhandled MSVC C++ exception
    case 0x80000001U:  // STATUS_GUARD_PAGE_VIOLATION
    case 0x80000002U:  // STATUS_DATATYPE_MISALIGNMENT
    case 0x80000003U:  // STATUS_BREAKPOINT
    case 0x40000015U:  // STATUS_FATAL_APP_EXIT
    case 0xFFFF7001U:  // crashpad::kTerminationCodeCrashNoDump
    case 0xFFFF7002U:  // crashpad::kTerminationCodeSnapshotFailed
    case 0xFFFF7003U:  // crashpad::kTerminationCodeNotConnectedToHandler
        return true;
    default:
        return false;
    }
}
#else
bool IsPosixCrashSignal(int term_signal) {
    switch (term_signal) {
    case SIGSEGV:
    case SIGABRT:
    case SIGILL:
    case SIGFPE:
#ifdef SIGBUS
    case SIGBUS:
#endif
#ifdef SIGTRAP
    case SIGTRAP:
#endif
#ifdef SIGSYS
    case SIGSYS:
#endif
        return true;
    default:
        return false;
    }
}
#endif

}  // namespace

int NormalizeKillSignalForChild(int signum) {
#ifdef _WIN32
    switch (signum) {
    case SIGTERM:
    case SIGKILL:
    case SIGINT:
        return signum;
    default:
        return SIGTERM;
    }
#else
    return signum;
#endif
}

bool ShouldCheckMinidumpForExit(int64_t exit_status, [[maybe_unused]] int term_signal) {
#ifdef _WIN32
    return exit_status != 0 && exit_status != android::base::kExitCodeTerminatedByRpc;
#else
    return term_signal != 0 ||
           (exit_status != 0 && exit_status != android::base::kExitCodeTerminatedByRpc);
#endif
}

bool IsConfirmedCrashExit(const ExitClassificationInput& input) {
    if (!ShouldCheckMinidumpForExit(input.exit_status, input.term_signal)) {
        return false;
    }
    if (input.has_minidump) {
        return true;
    }
#ifdef _WIN32
    const auto dword = AsWindowsExitDword(input.exit_status);
    return dword.has_value() && IsWindowsCrashNtStatus(*dword);
#else
    return input.term_signal != 0 && IsPosixCrashSignal(input.term_signal);
#endif
}

}  // namespace android::goldfish
