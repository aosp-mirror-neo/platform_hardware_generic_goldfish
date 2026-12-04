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

#ifdef _WIN32
#include <cstdlib>
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace android::base {

[[noreturn]] void TerminateCurrentProcessImmediate(int exit_code) {
#ifdef _WIN32
    // TerminateProcess bypasses DllMain(DLL_PROCESS_DETACH) and loader-lock
    // teardown; std::_Exit satisfies [[noreturn]] for the compiler.
    ::TerminateProcess(::GetCurrentProcess(), static_cast<UINT>(exit_code));
    std::_Exit(exit_code);
#else
    ::_exit(exit_code);
#endif
}

}  // namespace android::base
