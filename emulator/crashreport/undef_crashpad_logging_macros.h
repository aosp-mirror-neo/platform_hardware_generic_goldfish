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

// Include after Crashpad headers and before Abseil logging/check headers so
// Crashpad's mini_chromium/base/logging.h macros do not collide under
// -Werror,-Wmacro-redefined or swallow Windows logs.
// IWYU pragma: always_keep

#undef LOG
#undef LOG_IF
#undef VLOG
#undef PLOG
#undef PLOG_IF
#undef DLOG
#undef DLOG_IF
#undef DVLOG
#undef CHECK
#undef PCHECK
#undef DCHECK
#undef DPCHECK
#undef CHECK_EQ
#undef CHECK_NE
#undef CHECK_LE
#undef CHECK_LT
#undef CHECK_GE
#undef CHECK_GT
#undef DCHECK_EQ
#undef DCHECK_NE
#undef DCHECK_LE
#undef DCHECK_LT
#undef DCHECK_GE
#undef DCHECK_GT
