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

#include "absl/log/log.h"

#include "android/base/system.h"
#include "android/goldfish/constants.h"
#include "android/process/command.h"
#include "goldfish/file/file.h"

namespace android::goldfish {
namespace {

constexpr std::string_view kNoTrampolineEnvVar = "AEMU_NO_TRAMPOLINE";

bool DefinitelyNotPhone(const android::goldfish::Avd& avd) {
    auto device_type = avd.GetDeviceType();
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

    std::vector<std::string> qemu2_args;
    qemu2_args.reserve(args.size() + 1);

    qemu2_args.push_back(qemu2_binary_path.string());
    qemu2_args.insert(qemu2_args.end(), args.begin(), args.end());
    before_exec();
    android::base::System::Get()->EnvSet(std::string(kNoTrampolineEnvVar), "1");
    android::base::Command::Create(qemu2_args).Replace().Execute();
    return absl::InternalError("Trampoline to legacy emulator failed for unknown reason");
}

}  // namespace android::goldfish
