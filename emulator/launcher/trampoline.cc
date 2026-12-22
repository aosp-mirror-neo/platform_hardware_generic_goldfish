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

#include "trampoline.h"

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

#include "absl/log/log.h"
#include "absl/status/status.h"
#include "absl/strings/str_cat.h"

#include "android/base/system.h"
#include "android/goldfish/constants.h"
#include "android/process/command.h"
#include "goldfish/file/file.h"

namespace android::goldfish {
namespace {

constexpr std::string_view kNoTrampolineEnvVar = "AEMU_NO_TRAMPOLINE";

bool DefinitelyNotPhone(const android::goldfish::Avd& avd) {
    auto device_type = avd.DeviceType();
    return device_type != android::goldfish::DeviceType::kPhone &&
           device_type != android::goldfish::DeviceType::kUnknown;
}

}  // namespace

bool ShouldTrampolineToQemu2(const absl::StatusOr<std::unique_ptr<android::goldfish::Avd>>& avd) {
    if (!android::base::System::Get()->EnvGet(kNoTrampolineEnvVar).empty()) {
        VLOG(1) << "Not trampolining as AEMU_NO_TRAMPOLINE is set";
        return false;
    }

    if (!avd.ok()) {
        // For now, we let the legacy emulator have another go at parsing it.
        VLOG(1) << "Trampolining as failed to load AVD: " << avd.status();
        return true;
    }

    if (auto forced_version = (*avd)->ForcedTrampolineVersion(); forced_version == 2) {
        VLOG(1) << "Trampolining as force trampoline qemu version is 2";
        return true;
    } else if (forced_version >= 10) {
        VLOG(1) << "Not trampolining as force trampoline qemu version is 10 or greater";
        return false;
    }

    if (DefinitelyNotPhone(**avd)) {
        VLOG(1) << "Trampolining as device type is not phone";
        return true;
    }

    const int api_level = (*avd)->ApiLevel();
    if (api_level < kMinSupportedApiLevel) {
        VLOG(1) << "Trampolining as api level is less than " << kMinSupportedApiLevel;
        return true;
    }

    VLOG(1) << "Not trampolining as no other conditions are met";
    return false;
}

std::vector<std::string> TranslateQemu2Args(const std::vector<std::string>& args) {
    constexpr std::string_view kTagFlag = "-tag";
    constexpr std::string_view kStudioTag = "Studio";
    constexpr std::string_view kNoWindowFlag = "-no-window";
    constexpr std::string_view kQtHideWindowFlag = "-qt-hide-window";
    constexpr std::string_view kQemuFlag = "-qemu";

    // Stop scanning at `-qemu`; everything from `-qemu` onward is passed verbatim.
    size_t scan_end = args.size();
    for (size_t i = 0; i < args.size(); ++i) {
        if (args[i] == kQemuFlag) {
            scan_end = i;
            break;
        }
    }

    bool has_tag = false;
    bool has_studio_tag = false;
    bool has_qt_hide_window = false;
    for (size_t i = 0; i < scan_end; ++i) {
        if (args[i] == kTagFlag && i + 1 < scan_end) {
            has_tag = true;
            if (args[i + 1] == kStudioTag) {
                has_studio_tag = true;
            }
            ++i;
        } else if (args[i] == kQtHideWindowFlag) {
            has_qt_hide_window = true;
        }
    }

    if (!has_tag) {
        return args;
    }

    std::vector<std::string> translated;
    translated.reserve(args.size());
    for (size_t i = 0; i < scan_end; ++i) {
        if (args[i] == kTagFlag && i + 1 < scan_end) {
            ++i;
            continue;
        }
        if (has_studio_tag && args[i] == kNoWindowFlag) {
            continue;
        }
        translated.push_back(args[i]);
    }

    if (has_studio_tag && !has_qt_hide_window) {
        translated.emplace_back(kQtHideWindowFlag);
    }

    translated.insert(translated.end(), args.begin() + static_cast<std::ptrdiff_t>(scan_end),
                      args.end());
    return translated;
}

absl::Status TrampolineToQemu2(const fs::path& launcher_directory, std::vector<std::string> args,
                               absl::FunctionRef<void()> before_exec) {
#ifdef _WIN32
    constexpr std::string_view kEmulatorBinary = "emulator.exe";
#else
    constexpr std::string_view kEmulatorBinary = "emulator";
#endif
    const fs::path qemu2_binary_path =
            launcher_directory.parent_path().parent_path() / "emulator" / kEmulatorBinary;
    LOG(WARNING) << "Trampolining to legacy emulator: " << qemu2_binary_path.string();
    if (!android::base::file::exists(qemu2_binary_path)) {
        return absl::NotFoundError(
                absl::StrCat("Legacy emulator binary not found at ", qemu2_binary_path.string(),
                             ". Please install the 'emulator' package using sdkmanager: "
                             "`sdkmanager --install emulator` or via Android Studio SDK Manager."));
    }
    if (!android::base::file::can_exec(qemu2_binary_path)) {
        return absl::PermissionDeniedError(absl::StrCat(
                "Cannot execute legacy emulator binary at ", qemu2_binary_path.string(),
                ". Verify file permissions (e.g., `chmod +x`, on POSIX systems) or reinstall "
                "the package via `sdkmanager --install emulator`."));
    }

    const std::vector<std::string> translated_args = TranslateQemu2Args(args);
    std::vector<std::string> qemu2_args;
    qemu2_args.reserve(translated_args.size() + 1);

    qemu2_args.push_back(qemu2_binary_path.string());
    qemu2_args.insert(qemu2_args.end(), translated_args.begin(), translated_args.end());
    before_exec();
    android::base::System::Get()->EnvSet(std::string(kNoTrampolineEnvVar), "1");
    android::base::Command::Create(qemu2_args).Replace().Execute();
    return absl::InternalError("Trampoline to legacy emulator failed for unknown reason");
}

}  // namespace android::goldfish
