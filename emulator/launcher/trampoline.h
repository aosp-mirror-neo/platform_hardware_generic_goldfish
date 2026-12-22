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

#pragma once

#include <filesystem>
#include <string>
#include <vector>

#include "absl/functional/function_ref.h"
#include "absl/status/status.h"

#include "android/goldfish/avd.h"

namespace android::goldfish {

bool ShouldTrampolineToQemu2(const absl::StatusOr<std::unique_ptr<android::goldfish::Avd>>& avd);

/**
 * @brief Translates launcher CLI arguments before trampolining to legacy QEMU2 (`qemu-now`).
 *
 * Scans arguments up to the first `-qemu` separator (passing `-qemu` and all subsequent
 * arguments verbatim). Strips every `-tag <value>` pair so unmodified legacy `qemu-now` does
 * not reject it; a trailing `-tag` with no following value before `-qemu` is left untouched.
 * If any `-tag <value>` pair before `-qemu` has value `Studio`, strips `-no-window` before
 * `-qemu` and ensures `-qt-hide-window` is present without duplicating it (keeping legacy
 * `qemu-now` on the Qt binary with host GPU rather than the headless binary). For non-`Studio`
 * tags, leaves `-no-window` untouched. When no `-tag <value>` pair appears before `-qemu`,
 * returns @p args unchanged.
 *
 * @param args Launcher command-line arguments (excluding `argv[0]`).
 * @return Translated argument list suitable for legacy `emulator`.
 */
std::vector<std::string> TranslateQemu2Args(const std::vector<std::string>& args);

absl::Status TrampolineToQemu2(const fs::path& launcher_directory, std::vector<std::string> args,
                               absl::FunctionRef<void()> before_exec);

}  // namespace android::goldfish
