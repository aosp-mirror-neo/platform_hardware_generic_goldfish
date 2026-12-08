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

namespace android::base {

// Exit code returned by immediate intentional termination requests (such as
// gRPC VmRunState::TERMINATE, StopVmRequest::TERMINATE, and gRPC idle timeout)
// so the parent launcher can distinguish intentional unbuffered self-termination
// from external kills or crashes.
inline constexpr int kExitCodeTerminatedByRpc = 79;

// Terminates the current process immediately with `exit_code` without running
// C++ static destructors, atexit handlers, stdio flushes (avoiding deadlocks on
// wedged stream locks or full pipes), or Crashpad crash reporting.
[[noreturn]] void TerminateCurrentProcessImmediate(int exit_code);

}  // namespace android::base
