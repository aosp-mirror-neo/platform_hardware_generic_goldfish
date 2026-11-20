

// Copyright (C) 2024 The Android Open Source Project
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

#include "user_data_drive.h"

#include <array>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>

#include "absl/cleanup/cleanup.h"
#include "absl/log/log.h"
#include "absl/status/status.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"

#include "android/goldfish/avd.h"
#include "android/goldfish/constants.h"
#include "android/status/status_macros.h"
#include "goldfish/adb/adbkey.h"
#include "goldfish/file/file.h"
#include "goldfish/storage/storage_capacity.h"

namespace android::goldfish {

namespace fs = std::filesystem;

namespace {
constexpr std::array<std::string_view, 3> kFallbackFoldDirs = {
    "pixel_10_pro_fold",
    "pixel_9_pro_fold",
    "pixel_fold",
};

bool usesFoldableUserdataConfig(std::string_view device_name) {
    return absl::StartsWith(device_name, "pixel_fold") || device_name == "generic pixel_fold" ||
           device_name == "foldable_4_3" || device_name == "foldable_1_1" ||
           device_name == "resizable" ||
           (absl::StartsWith(device_name, "pixel_") && absl::EndsWith(device_name, "_fold"));
}

std::optional<fs::path> findFoldableConfigDir(const fs::path& init_data,
                                              std::string_view device_name) {
    // Prefer the exact device profile directory (e.g. misc/pixel_10_pro_fold,
    // misc/pixel_9_pro_fold, misc/pixel_fold), then fall back across known
    // Pixel Fold config directories when a newer device runs on an older image.
    // Generic (non-fold) system images ship none of these, so return
    // std::nullopt when absent rather than failing AVD startup.
    const fs::path misc_dir = init_data / "misc";
    if (!device_name.empty()) {
        const fs::path exact = misc_dir / device_name;
        if (base::file::is_dir(exact)) {
            return exact;
        }
    }
    for (std::string_view dir_name : kFallbackFoldDirs) {
        const fs::path candidate = misc_dir / dir_name;
        if (base::file::is_dir(candidate)) {
            return candidate;
        }
    }
    return std::nullopt;
}

absl::Status prepareFoldableConfigs(const fs::path& scratch_dir, const fs::path& init_data,
                                    const fs::path& src_dir) {
    const fs::path dst_dir = scratch_dir / "system";
    RETURN_IF_ERROR(base::file::mkdir_recursive(dst_dir, 0755));

    LOG(INFO) << "Copying from " << src_dir << " to " << dst_dir;
    std::error_code ec;
    fs::copy(src_dir, dst_dir, fs::copy_options::recursive | fs::copy_options::overwrite_existing,
             ec);
    if (ec) {
        return absl::InternalError(absl::StrCat("Failed to copy ", src_dir.string(), " to ",
                                                dst_dir.string(), ": ", ec.message()));
    }

    // Some profile-specific directories (e.g. misc/pixel_fold2) omit
    // extra_feature.xml; supplement it from a fallback fold directory when
    // available so hinge_angle feature declarations are preserved.
    const fs::path dst_extra_feature = dst_dir / "extra_feature.xml";
    if (!base::file::exists(dst_extra_feature)) {
        const fs::path misc_dir = init_data / "misc";
        for (std::string_view dir_name : kFallbackFoldDirs) {
            const fs::path fallback_extra_feature = misc_dir / dir_name / "extra_feature.xml";
            if (base::file::exists(fallback_extra_feature)) {
                fs::copy_file(fallback_extra_feature, dst_extra_feature,
                              fs::copy_options::overwrite_existing, ec);
                if (ec) {
                    return absl::InternalError(
                            absl::StrCat("Failed to copy ", fallback_extra_feature.string(), " to ",
                                         dst_extra_feature.string(), ": ", ec.message()));
                }
                break;
            }
        }
    }

    return absl::OkStatus();
}

absl::Status prepareAdbkeys(const fs::path& scratch_dir, const UserPaths& user_paths) {
    if (absl::StatusOr<std::string> key = ::goldfish::adb::ResolveHostAdbPublicKey(
                user_paths.user_directory, user_paths.sdk_directory,
                user_paths.is_shared_user_directory);
        key.ok()) {
        // Permissions match system/core/rootdir/init.usb.rc (mode 0750 for
        // /data/misc/adb and 0640 for /data/misc/adb/adb_keys).
        const fs::path guest_adb_dir = scratch_dir / "misc" / "adb";
        RETURN_IF_ERROR(base::file::mkdir_recursive(guest_adb_dir, 0750));
        RETURN_IF_ERROR(base::file::chmod(guest_adb_dir, 0750));

        const fs::path guest_adb_key_path = guest_adb_dir / "adb_keys";
        std::ofstream ofs(guest_adb_key_path, std::ios::out | std::ios::binary | std::ios::trunc);
        if (!ofs) {
            return absl::InternalError(
                    absl::StrCat("Failed to open guest ADB key file for writing: ",
                                 guest_adb_key_path.string()));
        }
        ofs << *key << '\n';
        ofs.close();
        if (!ofs) {
            return absl::InternalError(absl::StrCat("Failed to write guest ADB key file: ",
                                                    guest_adb_key_path.string()));
        }
        RETURN_IF_ERROR(base::file::chmod(guest_adb_key_path, 0640));
        LOG(INFO) << "Successfully initialized " << guest_adb_key_path.string();
    } else {
        LOG(WARNING) << "No ADB public key available to pass to the guest (" << key.status()
                     << "). Guest ADB connections may be unauthorized; resolve the issue "
                        "and restart the emulator.";
    }

    return absl::OkStatus();
}
}  // namespace

absl::StatusOr<std::optional<fs::path>> prepareUserdataSrcDir(const Avd& avd,
                                                              const fs::path& init_data,
                                                              const UserPaths& user_paths) {
    const int avd_api_level = avd.ApiLevel();

    bool needs_data_files = false;
    std::optional<fs::path> foldable_cfg_dir;

    if (!init_data.empty()) {
        if (!base::file::is_dir(init_data)) {
            return absl::InvalidArgumentError(absl::StrCat(
                    "data partition initialization path is not a directory: ", init_data.string()));
        }

        needs_data_files = !base::file::exists(init_data / "empty_data_disk");
        const std::string_view device_name = avd.Hw().hw_device_name;
        if (avd.Hw().hw_sensor_hinge && usesFoldableUserdataConfig(device_name) &&
            (avd_api_level >= kMinFoldableApiLevel)) {
            foldable_cfg_dir = findFoldableConfigDir(init_data, device_name);
            if (!foldable_cfg_dir) {
                LOG(WARNING) << "No foldable userdata config directory found under "
                             << (init_data / "misc") << " for device '" << device_name
                             << "'; skipping foldable userdata initialization.";
            }
        }
    }

    const bool needs_adb_key_files =
            (avd_api_level > 0) && (avd_api_level < kAdbKeysInBootconfigApiLevel);

    const bool needs_data_dir =
            needs_data_files || needs_adb_key_files || foldable_cfg_dir.has_value();
    if (!needs_data_dir) {
        return std::nullopt;
    }

    const fs::path scratch_dir = avd.GetContentPath() / "data.tmp";
    RETURN_IF_ERROR(base::file::rm_recursive(scratch_dir));
    RETURN_IF_ERROR(base::file::mkdir_recursive(scratch_dir, 0755));

    absl::Cleanup cleanup_scratch = [&scratch_dir]() {
        android::base::file::rm_recursive(scratch_dir).IgnoreError();
    };

    if (needs_data_files) {
        RETURN_IF_ERROR(base::file::cp_recursive(init_data, scratch_dir, /*overwrite=*/true));
    }

    if (needs_adb_key_files) {
        RETURN_IF_ERROR(prepareAdbkeys(scratch_dir, user_paths));
    }

    if (foldable_cfg_dir) {
        RETURN_IF_ERROR(prepareFoldableConfigs(scratch_dir, init_data, *foldable_cfg_dir));
    }

    const fs::path data_dir = avd.GetContentPath() / "data";
    RETURN_IF_ERROR(base::file::rm_recursive(data_dir));
    RETURN_IF_ERROR(
            android::base::file::mv_file(scratch_dir, data_dir, /*fallback_to_copy_rm=*/false));

    std::move(cleanup_scratch).Cancel();
    return data_dir;
}

}  // namespace android::goldfish
