// Copyright 2024 The Android Open Source Project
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

#include "android/goldfish/avd.h"

#include <array>
#include <cctype>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <regex>
#include <string>
#include <utility>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "absl/log/log.h"
#include "absl/status/status.h"
#include "absl/strings/ascii.h"
#include "absl/strings/match.h"
#include "absl/strings/numbers.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_format.h"
#include "absl/strings/str_split.h"
#include "absl/strings/string_view.h"
#include "absl/time/clock.h"
#include "absl/time/time.h"

#include "android/base/system.h"
#include "android/goldfish/hardware_config.h"
#include "android/goldfish/ini_file.h"
#include "android/goldfish/input_paths.h"
#include "android/goldfish/memory_config.h"
#include "android/status/status_macros.h"
#include "avd_keys.h"
#include "goldfish/file/file.h"
#include "goldfish/file/file_lock.h"
#include "goldfish/file/scoped_temp_dir.h"
#include "goldfish/fsimage/qcow2.h"
#include "goldfish/fsimage/shallow_copy.h"
#include "goldfish/snapshot/snapshot_store.h"
#include "host-common/constants.h"

/* technical note on how all of this is supposed to work:
 *
 * Each AVD corresponds to a "content directory" that is used to
 * store persistent disk images and configuration files. Most remarkable
 * are:
 *
 * - a "config.ini" file used to hold configuration information for the
 *   AVD
 *
 * - mandatory user data image ("userdata.img") and cache image ("cache.img")
 *
 * - optional mutable system image ("system.img"), kernel image
 *   ("kernel-qemu") and read-only ramdisk ("ramdisk.img")
 *
 * When starting up an AVD, the emulator looks for relevant disk images
 * in the content directory. If it doesn't find a given image there, it
 * will try to search in the list of system directories listed in the
 * 'config.ini' file through one of the following (key,value) pairs:
 *
 *    images.sysdir.1 = <first search path>
 *    images.sysdir.2 = <second search path>
 *
 * The search paths can be absolute, or relative to the root SDK installation
 * path (which is determined from the emulator program's location, or from the
 * ANDROID_SDK_ROOT environment variable).
 *
 * Individual image disk search patch can be over-riden on the command-line
 * with one of the usual options.
 */
namespace android::goldfish {

namespace {

const std::string_view kImageFileNames[static_cast<int>(Avd::ImageType::AVD_IMAGE_MAX)] = {
#define _AVD_IMG(x, y, z) y,
    AVD_IMAGE_LIST
#undef _AVD_IMG
};

struct ApiLevelInfo {
    std::string_view dessert_name;
    std::string_view full_name;
};

const absl::flat_hash_map<int, ApiLevelInfo> kApiLevelInfo = {
    {10, {.dessert_name = "Gingerbread", .full_name = "2.3.3 (Gingerbread) - API 10 (Rev 2)"}},
    {14,
     {.dessert_name = "Ice Cream Sandwich",
      .full_name = "4.0 (Ice Cream Sandwich) - API 14 (Rev 4)"}},
    {15,
     {.dessert_name = "Ice Cream Sandwich",
      .full_name = "4.0.3 (Ice Cream Sandwich) - API 15 (Rev 5)"}},
    {16, {.dessert_name = "Jelly Bean", .full_name = "4.1 (Jelly Bean) - API 16 (Rev 5)"}},
    {17, {.dessert_name = "Jelly Bean", .full_name = "4.2 (Jelly Bean) - API 17 (Rev 3)"}},
    {18, {.dessert_name = "Jelly Bean", .full_name = "4.3 (Jelly Bean) - API 18 (Rev 3)"}},
    {19, {.dessert_name = "KitKat", .full_name = "4.4 (KitKat) - API 19 (Rev 4)"}},
    {20, {.dessert_name = "KitKat", .full_name = "4.4 (KitKat Wear) - API 20 (Rev 2)"}},
    {21, {.dessert_name = "Lollipop", .full_name = "5.0 (Lollipop) - API 21 (Rev 2)"}},
    {22, {.dessert_name = "Lollipop", .full_name = "5.1 (Lollipop) - API 22 (Rev 2)"}},
    {23, {.dessert_name = "Marshmallow", .full_name = "6.0 (Marshmallow) - API 23 (Rev 1)"}},
    {24, {.dessert_name = "Nougat", .full_name = "7.0 (Nougat) - API 24"}},
    {25, {.dessert_name = "Nougat", .full_name = "7.1 (Nougat) - API 25"}},
    {26, {.dessert_name = "Oreo", .full_name = "8.0 (Oreo) - API 26"}},
    {27, {.dessert_name = "Oreo", .full_name = "8.1 (Oreo) - API 27"}},
    {28, {.dessert_name = "Pie", .full_name = "9.0 (Pie) - API 28"}},
    {29, {.dessert_name = "Q", .full_name = "10.0 (Q) - API 29"}},
    {30, {.dessert_name = "R", .full_name = "11.0 (R) - API 30"}},
    {31, {.dessert_name = "S", .full_name = "12.0 (S) - API 31"}},
    {32, {.dessert_name = "Sv2", .full_name = "12.0 (S) - API 32"}},
    {33, {.dessert_name = "Tiramisu", .full_name = "13.0 (T) - API 33"}},
    {34, {.dessert_name = "UpsideDownCake", .full_name = "14.0 (U) - API 34"}},
    {35, {.dessert_name = "VanillaIceCream", .full_name = "15.0 (V) - API 35"}},
    {36, {.dessert_name = "Baklava", .full_name = "16 (B) - API 36"}},
    {37, {.dessert_name = "CinnamonBun", .full_name = "17 (C) - API 37"}},
};

std::string ExtractApiLevelStr(std::string_view target) {
    if (target.empty()) {
        return "";
    }
    if (absl::StartsWith(target, "android-")) {
        return std::string(target.substr(8));
    }
    size_t first = target.find(':');
    if (first != std::string_view::npos) {
        size_t second = target.find(':', first + 1);
        if (second != std::string_view::npos) {
            return std::string(target.substr(second + 1));
        }
    }
    return std::string(target);
}

std::string_view GetApiDessertName(int api_level) {
    auto it = kApiLevelInfo.find(api_level);
    if (it != kApiLevelInfo.end()) {
        return it->second.dessert_name;
    }
    return "";
}

std::string GetFullApiName(int api_level, std::string_view api_level_str = {}) {
    if (api_level < 0 || api_level > 99) {
        return "Unknown API version";
    }

    auto it = kApiLevelInfo.find(api_level);
    if (it != kApiLevelInfo.end()) {
        std::string_view full = it->second.full_name;
        std::string search_str = absl::StrFormat("API %d", api_level);
        size_t pos = full.find(search_str);
        if (pos != std::string_view::npos && !api_level_str.empty()) {
            std::string_view prefix = full.substr(0, pos);
            return absl::StrCat(prefix, "API ", api_level_str);
        }
        return std::string(full);
    }

    if (!api_level_str.empty()) {
        return absl::StrCat("API ", api_level_str);
    }
    return absl::StrFormat("API %d", api_level);
}

int GetApiLevelFromDessertName(std::string_view dessert_name) {
    for (const auto& [api_level, info] : kApiLevelInfo) {
        if (info.dessert_name == dessert_name) {
            return api_level;
        }
    }
    return Avd::kUnknownApiLevel;
}

int GetApiLevelFromLetter(char letter) {
    const char letter_upper = absl::ascii_toupper(letter);
    for (const auto& [api_level, info] : kApiLevelInfo) {
        if (absl::ascii_toupper(info.dessert_name[0]) == letter_upper) {
            return api_level;
        }
    }
    return Avd::kUnknownApiLevel;
}

std::string GetIconForDeviceType(DeviceType flavor) {
    switch (flavor) {
    case DeviceType::kPhone:
        return "📱";  // 📱 (Smartphone)
    case DeviceType::kTv:
        return "📺";  // 📺 (Television)
    case DeviceType::kWear:
        return "⌚️";  // ⌚️ (Smartwatch)
    case DeviceType::kAndroidAuto:
        return "🚗";  // 🚗 (Car)
    case DeviceType::kDesktop:
        return "🖥️";  // 🖥️ (Desktop computer)
    case DeviceType::kXr:
        return "🥽";  // 🥽 (XR headset)
    case DeviceType::kGlasses:
        return "👓";  // 👓 (Glasses)
    default:
        return "🤷";  // 🤷 (Unknown)
    }
}

struct BuildProp {
    std::string Abi() const { return build_ini.GetString("ro.product.cpu.abi", "unknown"); }
    Avd::CpuArchitecture Arch() const {
        auto abi = Abi();
        if (abi == "x86_64" || abi == "x86") {
            return Avd::CpuArchitecture::kX86;
        } else if (abi == "arm64-v8a") {
            return Avd::CpuArchitecture::kArm;
        } else {
            return Avd::CpuArchitecture::kUnknown;
        }
    }

    int ApiLevel() const {
        int level = build_ini.GetInt("ro.system.build.version.sdk", Avd::kUnknownApiLevel);
        if (level == Avd::kUnknownApiLevel) {
            level = build_ini.GetInt("ro.build.version.sdk", Avd::kUnknownApiLevel);
        }
        return level;
    }

    std::string Sdk() const { return build_ini.GetString("ro.build.version.sdk", "unknown"); }
    std::string SdkFull() const { return build_ini.GetString("ro.build.version.sdk_full", ""); }
    std::string Number() const {
        return build_ini.GetString("ro.build.version.incremental", "unknown");
    }

    std::string Id() const { return build_ini.GetString("ro.build.id", "unknown"); }
    std::string Fingerprint() const {
        using namespace std::literals;
        constexpr auto kProps = std::array{
            "ro.build.fingerprint"sv, "ro.system.build.fingerprint"sv, "ro.build.display.id"sv};

        for (const auto& prop : kProps) {
            if (auto v = build_ini.GetString(prop, ""sv); !v.empty()) {
                return v;
            }
        }
        return ""s;
    }
    int64_t Timestamp() const { return build_ini.GetInt64("ro.build.date.utc", 0); }

    std::string Type() const {
        using namespace std::literals;
        for (const auto prop : {"ro.build.type"sv, "ro.system.build.type"sv}) {
            if (std::string v = build_ini.GetString(prop); !v.empty()) {
                return v;
            }
        }
        const std::string flavor = build_ini.GetString("ro.build.flavor");
        for (const auto suffix : {"-userdebug"sv, "-eng"sv, "-user"sv}) {
            if (absl::EndsWith(flavor, suffix)) {
                return std::string(suffix.substr(1));
            }
        }
        const std::string fingerprint = Fingerprint();
        for (const auto token : {":userdebug/"sv, ":eng/"sv, ":user/"sv}) {
            if (absl::StrContains(fingerprint, token)) {
                return std::string(token.substr(1, token.size() - 2));
            }
        }
        return "unknown";
    }

    std::string Flavor() const { return build_ini.GetString("ro.build.flavor", "unknown"); }

    std::string ProductName() const {
        using namespace std::literals;
        // TODO(whollins): Should we check flavor first?
        constexpr auto kProps =
                std::array{"ro.product.name"sv, "ro.product.system.name"sv, "ro.build.flavor"sv};

        for (const auto& prop : kProps) {
            if (auto build = build_ini.GetString(prop); !build.empty()) {
                return build;
            }
        }
        return {};
    }

    std::string VendorProperty(std::string_view key, std::string_view default_value = {}) const {
        return vendor_build_ini.GetString(key, default_value);
    }

    IniFile build_ini;
    IniFile vendor_build_ini;
};

bool IsAvdSessionLockFile(const fs::path& filename) {
    return filename ==
                   base::file::ScopedFileLock::LockPathForTarget(CORE_HARDWARE_INI).filename() ||
           filename == base::file::ScopedFileLock::LockPathForTarget(SNAPSHOT_LOCK).filename() ||
           filename == MULTIINSTANCE_LOCK;
}

bool ShouldPreserveOnWipeData(const fs::path& filename) {
    // sdcard.img is created by Android Studio, keep it.
    constexpr std::string_view kSdCardImg = "sdcard.img";
    return IsAvdSessionLockFile(filename) || filename == CORE_CONFIG_INI || filename == kSdCardImg;
}

DeviceType ResolveDeviceType(const BuildProp& build_prop, const IniFile& config_ini) {
    using namespace std::literals;
    constexpr auto kFlavorMap = std::array{
        std::pair{"phone"sv, DeviceType::kPhone},     std::pair{"atv"sv, DeviceType::kTv},
        std::pair{"wear"sv, DeviceType::kWear},       std::pair{"aw"sv, DeviceType::kWear},
        std::pair{"car"sv, DeviceType::kAndroidAuto}, std::pair{"pc"sv, DeviceType::kDesktop},
        std::pair{"desktop"sv, DeviceType::kDesktop}, std::pair{"xr"sv, DeviceType::kXr},
        std::pair{"glasses"sv, DeviceType::kGlasses}};

    const std::string product_name = build_prop.ProductName();
    const std::string flavor = build_prop.Flavor();
    for (const auto& [key, val] : kFlavorMap) {
        if (product_name.contains(key) || flavor.contains(key)) {
            return val;
        }
    }

    constexpr auto kTagIdMap = std::array{
        std::pair{"tv"sv, DeviceType::kTv},
        std::pair{"wear"sv, DeviceType::kWear},
        std::pair{"automotive"sv, DeviceType::kAndroidAuto},
        std::pair{"desktop"sv, DeviceType::kDesktop},
        std::pair{"chromeos"sv, DeviceType::kDesktop},
        std::pair{"xr"sv, DeviceType::kXr},
        std::pair{"glasses"sv, DeviceType::kGlasses},
        std::pair{"google_apis"sv, DeviceType::kPhone},
        std::pair{"google_atd"sv, DeviceType::kPhone},
        std::pair{"aosp_atd"sv, DeviceType::kPhone},
        std::pair{"default"sv, DeviceType::kPhone},
    };

    const std::string tag_id = config_ini.GetString("tag.id", "");
    for (const auto& [key, val] : kTagIdMap) {
        if (tag_id.contains(key)) {
            return val;
        }
    }
    return DeviceType::kUnknown;
}

bool ShouldSkipInReadOnlyOverlay(const fs::path& filename, const fs::path& vmstate_filename) {
    return IsAvdSessionLockFile(filename) || filename == CORE_HARDWARE_INI ||
           filename == vmstate_filename ||
           absl::EqualsIgnoreCase(filename.extension().string(), ".lock");
}

// Populates an ephemeral -read-only directory with stacked QCoW2 overlays and
// copied configuration files via `ShallowCopyDirectory`, skipping locks,
// hardware-qemu.ini, and snapshots.
absl::Status PopulateReadOnlyOverlayDir(const fs::path& src_dir, const fs::path& dst_dir) {
    auto wrap_error = [&](const absl::Status& s, const fs::path& base_dir) {
        return absl::Status(
                s.code(),
                absl::StrFormat(
                        "Failed to populate -read-only session directory '%s' from AVD directory "
                        "'%s': %s. Free disk space in the temporary directory, or launch without "
                        "-read-only (with -wipe-data if base disk overlays are corrupt).",
                        dst_dir.string(), base_dir.string(), s.message()));
    };

    const absl::StatusOr<fs::path> abs_src_dir = base::file::make_absolute(src_dir);
    if (!abs_src_dir.ok()) {
        return wrap_error(abs_src_dir.status(), src_dir);
    }
    const fs::path norm_src_dir = abs_src_dir->lexically_normal();
    const fs::path vmstate_filename =
            ::goldfish::snapshot::FileSnapshotStore({}, /*snapshot_version=*/0)
                    .VmStateImage()
                    .filename();
    if (const absl::Status s = ::goldfish::fsimage::ShallowCopyDirectory(
                norm_src_dir, dst_dir,
                [&](const fs::path& src_path, const fs::file_type type) {
                    return type == fs::file_type::regular &&
                           !ShouldSkipInReadOnlyOverlay(src_path.filename(), vmstate_filename);
                });
        !s.ok()) {
        return wrap_error(s, norm_src_dir);
    }

    // ShallowCopyDirectory intentionally skips raw .img files and only stacks
    // overlays onto existing .qcow2 files. However, a newly created Studio AVD
    // (e.g., mksdcard-generated sdcard.img before first boot) or an AVD after
    // Studio's "Wipe Data" action (which deletes .qcow2 overlays while keeping
    // sdcard.img / userdata.img) legitimately has known mutable disk .img files
    // with no .qcow2 yet. Wrap any such unwrapped base disk .img in a .qcow2
    // overlay so configure_drives attaches the base image instead of ignoring
    // sdcard.img or formatting a fresh 6 GiB userdata.img inside dst_dir.
    constexpr std::array<Avd::ImageType, 5> kLocalMutableDisks = {
        Avd::ImageType::USERDATA_OLD, Avd::ImageType::USERDATA, Avd::ImageType::SDCARD,
        Avd::ImageType::SDCARD_EMU,   Avd::ImageType::CACHE,
    };
    for (const Avd::ImageType disk : kLocalMutableDisks) {
        const fs::path img_name = Avd::GetImageFilename(disk);
        const fs::path src_img = norm_src_dir / img_name;
        if (!base::file::is_file(src_img)) {
            continue;
        }
        fs::path qcow2_name = img_name;
        qcow2_name.concat(".qcow2");
        const fs::path dst_qcow2 = dst_dir / qcow2_name;
        if (!base::file::exists(dst_qcow2)) {
            if (const absl::Status s = ::goldfish::fsimage::CreateQcow2Overlay(dst_qcow2, src_img);
                !s.ok()) {
                return wrap_error(s, norm_src_dir);
            }
        }
    }
    return absl::OkStatus();
}

}  // namespace

class FileBackedAvd : public Avd {
  public:
    FileBackedAvd(std::string name, std::string id, CpuArchitecture arch,
                  android::goldfish::DeviceType device_type, SystemImagePaths system_image_paths,
                  IniFile config_ini, BuildProp build, HardwareConfig hw_cfg, fs::path content_path,
                  std::optional<absl::Time> creation_time)
            : name_(std::move(name))
            , id_(std::move(id))
            , arch_(arch)
            , device_type_(device_type)
            , system_image_paths_(std::move(system_image_paths))
            , config_ini_(std::move(config_ini))
            , build_ini_(std::move(build))
            , hw_cfg_(std::move(hw_cfg))
            , content_path_(std::move(content_path))
            , creation_time_(creation_time) {}

    std::string Name() const override { return name_; }
    const SystemImagePaths& GetSystemImagePaths() const override { return system_image_paths_; }
    fs::path GetContentPath() const override { return content_path_; }
    std::optional<absl::Time> CreationTime() const override { return creation_time_; }
    const HardwareConfig& Hw() const override { return hw_cfg_; }

    absl::Status PrepareWritableState(const AvdWritableOptions& options) override {
        if (read_only_temp_dir_.has_value()) {
            return absl::FailedPreconditionError(absl::StrFormat(
                    "Read-only session directory '%s' is already initialized for AVD '%s'",
                    content_path_.string(), name_));
        }

        if (options.read_only) {
            ASSIGN_OR_RETURN(
                    auto tmp_dir,
                    base::file::ScopedTempDir::Create(options.tmp_directory, "android-emu-ro"));
            fs::path target_dir = tmp_dir.Path();
            if (base::file::is_dir(content_path_)) {
                RETURN_IF_ERROR(PopulateReadOnlyOverlayDir(content_path_, target_dir));
            }
            RETURN_IF_ERROR(PrepareContentDirectory(target_dir, options));
            content_path_ = std::move(target_dir);
            read_only_temp_dir_ = std::move(tmp_dir);
            return absl::OkStatus();
        }

        return PrepareContentDirectory(content_path_, options);
    }

    android_studio::EmulatorAvdInfo::EmulatorAvdImageKind ImageKind() const override {
        const std::string flavor = BuildFlavor();
        std::string tag_id = config_ini_.GetString("tag.id", "");
        if (tag_id.empty()) {
            tag_id = config_ini_.GetString("tag.ids", "");
        }

        bool is_playstore = config_ini_.GetBool("PlayStore.enabled", false) ||
                            (tag_id.find("playstore") != std::string::npos) ||
                            (flavor.find("playstore") != std::string::npos);
        if (is_playstore) {
            return android_studio::EmulatorAvdInfo::PLAY_STORE_KIND;
        }

        bool is_atd = (tag_id.find("atd") != std::string::npos ||
                       flavor.find("atd") != std::string::npos);
        bool is_google = (tag_id.find("google_apis") != std::string::npos) ||
                         (flavor.find("google_apis") != std::string::npos);
        if (is_google) {
            return is_atd ? android_studio::EmulatorAvdInfo::GOOGLE_ATD
                          : android_studio::EmulatorAvdInfo::GOOGLE;
        }
        return is_atd ? android_studio::EmulatorAvdInfo::AOSP_ATD
                      : android_studio::EmulatorAvdInfo::AOSP;
    }

    std::string DisplayName() const override {
        return config_ini_.GetString("avd.ini.displayname", Name());
    }
    std::string SkinName() const override { return config_ini_.GetString("skin.name", ""); }
    int ForcedTrampolineVersion() const override {
        return config_ini_.GetInt("trampoline.force_version", 0);
    }
    std::string Id() const override { return id_; }

    CpuArchitecture Arch() const override { return arch_; }

    std::string Abi() const override { return build_ini_.Abi(); }

    int ApiLevel() const override {
        // TODO Maybe check config_ini_.GetString("target") e.g. android-36.1 against build_ini_
        // ro.system.build.version.sdk_full.
        return build_ini_.ApiLevel();
    }

    std::string BuildSdk() const override { return build_ini_.Sdk(); }
    std::string BuildSdkFull() const override { return build_ini_.SdkFull(); }
    std::string BuildId() const override { return build_ini_.Id(); }
    std::string BuildFingerprint() const override { return build_ini_.Fingerprint(); }
    int64_t BuildTimestamp() const override { return build_ini_.Timestamp(); }
    std::string BuildType() const override { return build_ini_.Type(); }
    std::string BuildFlavor() const override { return build_ini_.Flavor(); }
    std::string BuildProductName() const override { return build_ini_.ProductName(); }
    std::string BuildNumber() const override { return build_ini_.Number(); }
    std::string VendorProperty(std::string_view key,
                               std::string_view default_value) const override {
        return build_ini_.VendorProperty(key, default_value);
    }

    std::string Dessert() const override { return std::string(GetApiDessertName(ApiLevel())); }

    std::string ApiDescription() const override {
        std::string target = config_ini_.GetString("target", "");
        std::string api_level_str = ExtractApiLevelStr(target);
        return GetFullApiName(ApiLevel(), api_level_str);
    }

    absl::StatusOr<std::optional<int>> GetLastRunQemuVersion() const override {
        auto qemu_version_path = GetContentPath() / AVD_QEMU_VERSION_FILENAME;
        if (!base::file::exists(qemu_version_path)) {
            // File does not exist, not an error
            return std::nullopt;
        }

        std::ifstream ifs(qemu_version_path);
        if (!ifs.is_open()) {
            return absl::PermissionDeniedError(
                    absl::StrCat("Could not open file for reading: ", qemu_version_path.string()));
        }

        std::string file_content;
        ifs >> file_content;

        int value = 0;
        if (file_content.empty() || !absl::SimpleAtoi(file_content, &value)) {
            // File is empty, or invalid
            return absl::InvalidArgumentError(
                    absl::StrCat("File content '", file_content, "' is not a valid integer."));
        }

        return value;
    }

    absl::Status SetLastRunQemuVersion(int version) override {
        auto qemu_version_path = GetContentPath() / AVD_QEMU_VERSION_FILENAME;
        std::ofstream ofs(qemu_version_path, std::ios::trunc);
        if (!ofs.is_open()) {
            return absl::InternalError(
                    absl::StrCat("Failed to open file for writing: ", qemu_version_path.string()));
        }

        ofs << version;
        if (!ofs.good()) {
            return absl::InternalError(
                    absl::StrCat("Failed to write into file: ", qemu_version_path.string()));
        }

        return absl::OkStatus();
    }

    android::goldfish::DeviceType DeviceType() const override { return device_type_; }

    std::vector<Avd::SnapshotInfo> ListSnapshots(ImageInspector inspector) const override {
        std::vector<Avd::SnapshotInfo> result;
        fs::path snapshots_dir = GetContentPath() / "snapshots";
        if (!android::base::file::is_dir(snapshots_dir)) {
            return result;
        }

        auto entries = android::base::file::scan_dir(snapshots_dir);
        for (const auto& snap_path : entries) {
            if (!android::base::file::is_dir(snap_path)) {
                continue;
            }
            Avd::SnapshotInfo info;
            info.name = snap_path.filename().string();
            info.path = snap_path;

            fs::path pb_path = snap_path / "snapshot.pb";
            if (android::base::file::exists(pb_path)) {
                info.has_snapshot_pb = true;
            }

            fs::path ram_path = snap_path / "ram.bin";
            if (!android::base::file::exists(ram_path)) {
                ram_path = snap_path / "ram.qcow2";
            }
            if (android::base::file::exists(ram_path)) {
                info.has_ram_file = true;
            }

            int64_t total_bytes = 0;
            absl::Time latest_time = absl::InfinitePast();
            auto snap_files = android::base::file::scan_dir_recursive(snap_path);
            for (const auto& f : snap_files) {
                if (android::base::file::is_file(f)) {
                    auto sz = android::base::file::file_size(f);
                    if (sz.ok()) {
                        total_bytes += sz->Bytes();
                    }
                    auto mtime = android::base::file::last_write_time(f);
                    if (mtime.ok() && *mtime > latest_time) {
                        latest_time = *mtime;
                    }
                }
            }
            info.size_bytes = total_bytes;
            if (latest_time != absl::InfinitePast()) {
                info.last_modified =
                        absl::FormatTime("%Y-%m-%d %H:%M:%S", latest_time, absl::LocalTimeZone());
            }

            if (inspector) {
                std::string img_info_accum;
                auto files_in_snap = android::base::file::scan_dir(snap_path);
                for (const auto& f : files_in_snap) {
                    std::string ext = f.extension().string();
                    if (ext == ".qcow2") {
                        std::string img_info = inspector(f);
                        if (!img_info.empty()) {
                            absl::StrAppend(&img_info_accum, "   Image [", f.filename().string(),
                                            "]:\n");
                            for (const auto line : absl::StrSplit(img_info, '\n')) {
                                if (!line.empty()) {
                                    absl::StrAppend(&img_info_accum, "     ", line, "\n");
                                }
                            }
                        }
                    }
                }
                info.image_info = std::move(img_info_accum);
            }
            result.push_back(std::move(info));
        }

        // Inspect root AVD content directory for .qcow2 images: the disk
        // overlays (userdata.img.qcow2, ...) and the VM-state image
        // snapshots.qcow2 that holds every snapshot's guest RAM and device
        // state (b/576262656).
        if (inspector) {
            fs::path content_dir = GetContentPath();
            const fs::path vmstate_image =
                    ::goldfish::snapshot::FileSnapshotStore(content_dir, /*snapshot_version=*/0)
                            .VmStateImage();
            if (android::base::file::is_dir(content_dir)) {
                auto root_files = android::base::file::scan_dir(content_dir);
                for (const auto& f : root_files) {
                    if (f.extension().string() == ".qcow2") {
                        std::string img_info = inspector(f);
                        if (!img_info.empty()) {
                            Avd::SnapshotInfo info;
                            info.name = absl::StrCat(
                                    f == vmstate_image ? "VM State Image: " : "Disk Image: ",
                                    f.filename().string());
                            info.path = f;
                            auto sz = android::base::file::file_size(f);
                            if (sz.ok()) {
                                info.size_bytes = sz->Bytes();
                            }
                            auto mtime = android::base::file::last_write_time(f);
                            if (mtime.ok()) {
                                info.last_modified = absl::FormatTime("%Y-%m-%d %H:%M:%S", *mtime,
                                                                      absl::LocalTimeZone());
                            }
                            std::string formatted_info;
                            for (const auto line : absl::StrSplit(img_info, '\n')) {
                                if (!line.empty()) {
                                    absl::StrAppend(&formatted_info, "     ", line, "\n");
                                }
                            }
                            info.image_info = std::move(formatted_info);
                            result.push_back(std::move(info));
                        }
                    }
                }
            }
        }

        return result;
    }

    std::string Details(const bool verbose) const override {
        if (verbose) {
            auto icon = GetIconForDeviceType(DeviceType());
            return absl::StrFormat("%s (%s) %s api: %d arch: %s res: %4dx%4d build: %s flavor: %s",
                                   Id(), DisplayName(), icon, ApiLevel(), Abi(),
                                   hw_cfg_.hw_lcd_width, hw_cfg_.hw_lcd_height, BuildNumber(),
                                   BuildFlavor());
        }
        return name_;
    }

  private:
    absl::Status PrepareContentDirectory(const fs::path& target_dir,
                                         const AvdWritableOptions& options) {
        const absl::string_view dir_label =
                options.read_only ? "read-only session directory" : "AVD content directory";
        if (!base::file::is_dir(target_dir)) {
            if (!base::file::exists(target_dir)) {
                if (auto s = base::file::mkdir_recursive(target_dir, 0755); !s.ok()) {
                    return absl::Status(
                            s.code(),
                            absl::StrFormat("Could not create %s for AVD '%s' at '%s': %s",
                                            dir_label, name_, target_dir.string(), s.message()));
                }
            } else {
                return absl::InvalidArgumentError(
                        absl::StrFormat("The %s for AVD '%s' exists but is not a directory: %s",
                                        dir_label, name_, target_dir.string()));
            }
        }

        if (!base::file::can_read(target_dir)) {
            return absl::PermissionDeniedError(absl::StrFormat(
                    "The %s for AVD '%s' exists but is not readable: %s. Check directory "
                    "permissions.",
                    dir_label, name_, target_dir.string()));
        }

        if (!base::file::can_write(target_dir)) {
            return absl::PermissionDeniedError(absl::StrFormat(
                    "The %s for AVD '%s' exists but is not writable: %s. Check directory "
                    "permissions.",
                    dir_label, name_, target_dir.string()));
        }

        if (!options.read_only && options.wipe_data) {
            LOG(WARNING) << "Performing factory reset: clearing AVD for an initial cold boot";
            for (const auto& entry : base::file::scan_dir(target_dir)) {
                if (ShouldPreserveOnWipeData(entry.filename())) {
                    continue;
                }
                if (auto s = base::file::rm_recursive(entry); !s.ok()) {
                    LOG(ERROR) << "Factory reset failed: unable to remove AVD file "
                               << entry.string() << " - " << s;
                    return absl::InternalError("AVD wipe data failed");
                }
            }
        }

        if (options.verbose) {
            LOG(INFO) << "Listing avd content directory (" << target_dir << "):";
            for (const auto& path : base::file::scan_dir_recursive(target_dir)) {
                LOG(INFO) << "    " << path.lexically_relative(target_dir).string();
            }
        }

        // Save to CORE_HARDWARE_INI as well; embedded UI and tools expect it.
        const fs::path hw_path = target_dir / CORE_HARDWARE_INI;
        IniFile hw_config(hw_path);
        hw_cfg_.Write(&hw_config);
        if (!hw_config.WriteDiscardingEmpty()) {
            return absl::InternalError(
                    absl::StrCat("Failed to write hardware config: ", hw_path.string()));
        }
        return absl::OkStatus();
    }

    std::string name_;  // AVD config name (`-avd <name>` / `<name>.ini`), returned by `avd name`.
    std::string id_;    // Per-launch instance ID (`-id <id>`, or `name_`), returned by `avd id`.
    CpuArchitecture arch_;
    android::goldfish::DeviceType device_type_;

    SystemImagePaths system_image_paths_;
    IniFile config_ini_;
    BuildProp build_ini_;
    HardwareConfig hw_cfg_;

    std::optional<base::file::ScopedTempDir> read_only_temp_dir_;
    fs::path content_path_;  // Usually ~/.android/avd/<name>.avd/ (or ephemeral -read-only dir in
                             // read_only_temp_dir_)
    std::optional<absl::Time> creation_time_;
};

namespace {
std::optional<absl::Time> ResolveAvdCreationTime(const fs::path& content_path,
                                                 const fs::path& root_ini_path) {
    absl::StatusOr<absl::Time> time = base::file::creation_time(content_path);
    if (!time.ok()) {
        // When file birth time is unavailable (e.g. Linux glibc 2.17 sysroot),
        // fall back to `<name>.ini`, which is written at AVD creation and
        // untouched across boots, `-read-only`, and `-wipe-data`.
        time = base::file::last_write_time(root_ini_path);
    }
    if (!time.ok() || *time <= absl::UnixEpoch()) {
        return std::nullopt;
    }
    return *time;
}

// Check that an AVD name is valid.
bool CheckAvdName(const std::string& name) {
    const int len = static_cast<int>(strspn(name.c_str(),
                                            "ABCDEFGHIJKLMNOPQRSTUVWXYZ"
                                            "abcdefghijklmnopqrstuvwxyz"
                                            "0123456789_.-"));
    return (name.size() == len);
}

template <typename T>
absl::StatusOr<T> ConvertSysImgStatus(absl::StatusOr<T> s) {
    if (!s.ok()) {
        return absl::InvalidArgumentError(absl::StrCat("Sysimg file error: ", s.status()));
    }
    return s;
}

constexpr std::string_view kLcdWidthKey = "hw.lcd.width";
constexpr std::string_view kLcdHeightKey = "hw.lcd.height";
constexpr std::string_view kDisplaylessKey = "hw.displayless";
constexpr std::string_view kNoSkin = "_no_skin";
constexpr std::string_view kLayoutFile = "layout";
constexpr std::string_view kSkinsDir = "skins";

struct NumericSkinSpec {
    std::string_view key;
    std::string value;
    int width = 0;
    int height = 0;
};

Avd::CpuArchitecture ParseArch(const IniFile& config_ini) {
    auto abi = config_ini.GetString("abi.type", "unknown");
    if (absl::StrContains(abi, "x86")) {
        return Avd::CpuArchitecture::kX86;
    }

    if (absl::StrContains(abi, "arm")) {
        return Avd::CpuArchitecture::kArm;
    }

    return Avd::CpuArchitecture::kUnknown;
}

bool ParseSkinDimensions(const std::string& spec, int* width, int* height) {
    return std::sscanf(spec.c_str(), "%dx%d", width, height) == 2;
}

bool HasSkinLayout(const fs::path& skin_dir, std::string_view skin_name) {
    if (base::file::is_file(skin_dir / kLayoutFile)) {
        return true;
    }
    return absl::StrContains(skin_name, "_fold") &&
           base::file::is_file(skin_dir / kPixelFoldDefaultSkinName / kLayoutFile);
}

bool HasOnDiskSkinPath(const UserPaths& user_paths, const fs::path& skin_path,
                       std::string_view skin_name) {
    if (skin_path.is_absolute()) {
        return HasSkinLayout(skin_path, skin_name);
    }
    return HasSkinLayout(user_paths.sdk_directory / skin_path, skin_name);
}

bool HasOnDiskSkinName(const fs::path& config_dir, const fs::path& content_path,
                       const SystemImagePaths& system_image_paths, std::string_view skin_name) {
    if (HasSkinLayout(config_dir / kSkinsDir / skin_name, skin_name) ||
        HasSkinLayout(content_path / kSkinsDir / skin_name, skin_name)) {
        return true;
    }
    return !system_image_paths.skins_dir.empty() &&
           HasSkinLayout(system_image_paths.skins_dir / skin_name, skin_name);
}

std::optional<NumericSkinSpec> ResolveNumericSkinSpec(const UserPaths& user_paths,
                                                      const fs::path& config_dir,
                                                      const fs::path& content_path,
                                                      const SystemImagePaths& system_image_paths,
                                                      const IniFile& config_ini) {
    const std::string skin_name = config_ini.GetString(kSkinName, "");
    const std::string skin_path = config_ini.GetString(kSkinPath, "");
    if (!skin_path.empty() && skin_path != kNoSkin) {
        if (HasOnDiskSkinPath(user_paths, skin_path, skin_name)) {
            return std::nullopt;
        }
        int width = 0;
        int height = 0;
        if (ParseSkinDimensions(skin_path, &width, &height)) {
            return NumericSkinSpec{
                .key = kSkinPath, .value = skin_path, .width = width, .height = height};
        }
    }
    if (skin_name.empty() || skin_name == kNoSkin) {
        return std::nullopt;
    }
    if (HasOnDiskSkinName(config_dir, content_path, system_image_paths, skin_name)) {
        return std::nullopt;
    }
    int width = 0;
    int height = 0;
    if (ParseSkinDimensions(skin_name, &width, &height)) {
        return NumericSkinSpec{
            .key = kSkinName, .value = skin_name, .width = width, .height = height};
    }
    return std::nullopt;
}

absl::Status CheckSkinMatchesLcd(const AndroidOptions& opts, const UserPaths& user_paths,
                                 const fs::path& content_path,
                                 const SystemImagePaths& system_image_paths,
                                 const IniFile& config_ini) {
    if (opts.skin != nullptr || config_ini.GetBool(kDisplaylessKey, false)) {
        return absl::OkStatus();
    }

    const fs::path config_path = !config_ini.GetBackingFile().empty()
                                         ? config_ini.GetBackingFile()
                                         : (content_path / "config.ini");
    const bool has_lcd_width = config_ini.HasKey(kLcdWidthKey);
    const bool has_lcd_height = config_ini.HasKey(kLcdHeightKey);
    if (has_lcd_width != has_lcd_height) {
        const std::string_view set_key = has_lcd_width ? kLcdWidthKey : kLcdHeightKey;
        const std::string_view missing_key = has_lcd_width ? kLcdHeightKey : kLcdWidthKey;
        return absl::InvalidArgumentError(absl::StrFormat(
                "Incomplete display size in %s: %s=%s is set but %s is missing. "
                "Set both hw.lcd.width and hw.lcd.height.",
                config_path.string(), set_key, config_ini.GetString(set_key, ""), missing_key));
    }

    int lcd_width = 0;
    int lcd_height = 0;
    if (has_lcd_width) {
        lcd_width = config_ini.GetInt(kLcdWidthKey, 0);
        lcd_height = config_ini.GetInt(kLcdHeightKey, 0);
        if (lcd_width <= 0 || lcd_height <= 0) {
            return absl::InvalidArgumentError(absl::StrFormat(
                    "Invalid display size in %s: hw.lcd.width=%s, hw.lcd.height=%s. "
                    "Both dimensions must be positive integers.",
                    config_path.string(), config_ini.GetString(kLcdWidthKey, ""),
                    config_ini.GetString(kLcdHeightKey, "")));
        }
    }

    const auto skin_spec = ResolveNumericSkinSpec(user_paths, config_path.parent_path(),
                                                  content_path, system_image_paths, config_ini);
    if (!skin_spec.has_value()) {
        return absl::OkStatus();
    }
    if (skin_spec->width <= 0 || skin_spec->height <= 0) {
        return absl::InvalidArgumentError(absl::StrFormat(
                "Invalid display size in %s: %s=%s. Both dimensions must be positive integers.",
                config_path.string(), skin_spec->key, skin_spec->value));
    }
    if (!has_lcd_width) {
        return absl::OkStatus();
    }

    const bool same_orientation =
            (skin_spec->width == lcd_width && skin_spec->height == lcd_height);
    const bool rotated_orientation =
            (skin_spec->width == lcd_height && skin_spec->height == lcd_width);
    if (same_orientation || rotated_orientation) {
        return absl::OkStatus();
    }

    return absl::InvalidArgumentError(absl::StrFormat(
            "Inconsistent display size in %s: %s=%s does not match hw.lcd.width=%d, "
            "hw.lcd.height=%d. To use %dx%d, set skin.name and skin.path to %dx%d or delete "
            "both lines. To use %dx%d, set hw.lcd.width=%d and hw.lcd.height=%d.",
            config_path.string(), skin_spec->key, skin_spec->value, lcd_width, lcd_height,
            lcd_width, lcd_height, lcd_width, lcd_height, skin_spec->width, skin_spec->height,
            skin_spec->width, skin_spec->height));
}

absl::Status ApplyMultiDisplayCliOption(std::string_view spec, HardwareConfig& hw_cfg) {
    constexpr int kMaxCliSecondaryDisplayId = 3;
    constexpr int kMaxCliDisplayDimension = 8192;
    const std::vector<std::string_view> tokens =
            absl::StrSplit(spec, absl::ByAnyChar(", \t"), absl::SkipEmpty());
    if (tokens.empty() || tokens.size() % 5 != 0) {
        return absl::InvalidArgumentError(absl::StrFormat(
                "Invalid -multidisplay value '%s': expected comma-separated 5-tuples "
                "'id,width,height,dpi,flag'",
                spec));
    }

    hw_cfg.hw_display1_width = 0;
    hw_cfg.hw_display1_height = 0;
    hw_cfg.hw_display1_density = 0;
    hw_cfg.hw_display1_flag = 0;
    hw_cfg.hw_display2_width = 0;
    hw_cfg.hw_display2_height = 0;
    hw_cfg.hw_display2_density = 0;
    hw_cfg.hw_display2_flag = 0;
    hw_cfg.hw_display3_width = 0;
    hw_cfg.hw_display3_height = 0;
    hw_cfg.hw_display3_density = 0;
    hw_cfg.hw_display3_flag = 0;

    bool seen_ids[kMaxCliSecondaryDisplayId + 1] = {};
    for (size_t i = 0; i < tokens.size(); i += 5) {
        int id = 0;
        int width = 0;
        int height = 0;
        int dpi = 0;
        int flag = 0;
        if (!absl::SimpleAtoi(tokens[i], &id) || !absl::SimpleAtoi(tokens[i + 1], &width) ||
            !absl::SimpleAtoi(tokens[i + 2], &height) || !absl::SimpleAtoi(tokens[i + 3], &dpi) ||
            !absl::SimpleAtoi(tokens[i + 4], &flag)) {
            return absl::InvalidArgumentError(absl::StrFormat(
                    "Invalid -multidisplay value '%s': non-integer field in 5-tuple starting at "
                    "'%s'",
                    spec, tokens[i]));
        }
        if (id < 1 || id > kMaxCliSecondaryDisplayId) {
            return absl::InvalidArgumentError(
                    absl::StrFormat("Invalid -multidisplay display id %d in '%s': expected 1..%d",
                                    id, spec, kMaxCliSecondaryDisplayId));
        }
        if (seen_ids[id]) {
            return absl::InvalidArgumentError(
                    absl::StrFormat("Duplicate -multidisplay display id %d in '%s'", id, spec));
        }
        seen_ids[id] = true;
        if (width < 1 || width > kMaxCliDisplayDimension || height < 1 ||
            height > kMaxCliDisplayDimension) {
            return absl::InvalidArgumentError(absl::StrFormat(
                    "Invalid -multidisplay dimensions %dx%d for display %d in '%s': expected "
                    "1..%d",
                    width, height, id, spec, kMaxCliDisplayDimension));
        }
        if (dpi <= 0 || flag < 0) {
            return absl::InvalidArgumentError(absl::StrFormat(
                    "Invalid -multidisplay dpi=%d flag=%d for display %d in '%s': dpi must be > 0 "
                    "and flag must be >= 0",
                    dpi, flag, id, spec));
        }
        switch (id) {
        case 1:
            hw_cfg.hw_display1_width = width;
            hw_cfg.hw_display1_height = height;
            hw_cfg.hw_display1_density = dpi;
            hw_cfg.hw_display1_flag = flag;
            break;
        case 2:
            hw_cfg.hw_display2_width = width;
            hw_cfg.hw_display2_height = height;
            hw_cfg.hw_display2_density = dpi;
            hw_cfg.hw_display2_flag = flag;
            break;
        case 3:
            hw_cfg.hw_display3_width = width;
            hw_cfg.hw_display3_height = height;
            hw_cfg.hw_display3_density = dpi;
            hw_cfg.hw_display3_flag = flag;
            break;
        default:
            break;
        }
    }
    return absl::OkStatus();
}
absl::StatusOr<std::unique_ptr<Avd>> FromSysDirs(const AndroidOptions& opts,
                                                 const android::goldfish::UserPaths& user_paths,
                                                 const std::string& name, IniFile config_ini,
                                                 fs::path content_path,
                                                 SystemImagePaths system_image_paths,
                                                 std::optional<absl::Time> creation_time) {
    IniFile build_ini(system_image_paths.build_properties);
    if (!build_ini.Read()) {
        return absl::InternalError(absl::StrCat("Unable to parse build properties file: ",
                                                system_image_paths.build_properties.string()));
    }
    IniFile vendor_build_ini(system_image_paths.vendor_build_properties);
    if (!system_image_paths.vendor_build_properties.empty()) {
        if (!vendor_build_ini.Read()) {
            VLOG(1) << "Unable to parse vendor build properties file: "
                    << system_image_paths.vendor_build_properties.string();
        }
    }
    BuildProp build_wrapper{
        .build_ini = std::move(build_ini),
        .vendor_build_ini = std::move(vendor_build_ini),
    };

    // Will be unknown under android build.
    auto arch = ParseArch(config_ini);
    // Check arch against build.
    if (auto build_arch = build_wrapper.Arch(); arch == Avd::CpuArchitecture::kUnknown) {
        if (build_arch != Avd::CpuArchitecture::kUnknown) {
            arch = build_arch;
            VLOG(1) << "avd arch inferred from build.prop";
        } else {
            return absl::InvalidArgumentError("Unable to detect avd architecture");
        }
    } else if (arch != build_arch) {
        return absl::InvalidArgumentError(absl::StrCat(
                "Architecture mismatch: The AVD configuration (abi.type in config.ini) is ", arch,
                " but the system image (ro.product.cpu.abi in build.prop) is ", build_arch,
                ". Please ensure the system image matches the AVD."));
    }

    RETURN_IF_ERROR(
            CheckSkinMatchesLcd(opts, user_paths, content_path, system_image_paths, config_ini));

    HardwareConfig hw_cfg;
    hw_cfg.Load(config_ini);

    // Resolution fallback: If dimensions are missing from config.ini,
    // try to resolve them from a "magic" skin (e.g., "1080x1920").
    if (!config_ini.HasKey(kLcdWidthKey) && !config_ini.HasKey(kLcdHeightKey)) {
        const fs::path config_dir = !config_ini.GetBackingFile().empty()
                                            ? config_ini.GetBackingFile().parent_path()
                                            : content_path;
        if (const auto skin_spec = ResolveNumericSkinSpec(user_paths, config_dir, content_path,
                                                          system_image_paths, config_ini);
            skin_spec.has_value() && skin_spec->width > 0 && skin_spec->height > 0) {
            hw_cfg.hw_lcd_width = skin_spec->width;
            hw_cfg.hw_lcd_height = skin_spec->height;
            LOG(INFO) << "Launcher: Resolved missing hw.lcd.width/height from " << skin_spec->key
                      << ": " << skin_spec->width << "x" << skin_spec->height;
        }
    }

    // TODO also load skin hardware.ini if present?

    if (opts.camera_back && *opts.camera_back) {
        hw_cfg.hw_camera_back = opts.camera_back;
    }
    if (opts.camera_front && *opts.camera_front) {
        hw_cfg.hw_camera_front = opts.camera_front;
    }
    // `-sdcard <file>` attaches an SD card even when config.ini doesn't set hw.sdCard=yes, like the
    // classic emulator. Record it in the hardware config so hardware-qemu.ini and the snapshot
    // compatibility checks (which compare hw_sdCard) agree with the drives that are attached.
    if (opts.sdcard != nullptr && *opts.sdcard != '\0') {
        hw_cfg.hw_sdCard = true;
        hw_cfg.sdcard_path = opts.sdcard;
    }
    if (opts.multidisplay && *opts.multidisplay) {
        RETURN_IF_ERROR(ApplyMultiDisplayCliOption(opts.multidisplay, hw_cfg));
    }

    const std::string id = (opts.id != nullptr && *opts.id != '\0') ? opts.id : name;
    hw_cfg.avd_name = name;
    hw_cfg.avd_id = id;

    hw_cfg.ApplyDefaults(user_paths.sdk_directory, user_paths.avd_directory);
    const DeviceType device_type = ResolveDeviceType(build_wrapper, config_ini);
    RETURN_IF_ERROR(
            MemoryConfig::FinalizeRamAndHeapSize(hw_cfg, build_wrapper.ApiLevel(), device_type));

    return std::make_unique<FileBackedAvd>(
            name, id, arch, device_type, std::move(system_image_paths), std::move(config_ini),
            std::move(build_wrapper), std::move(hw_cfg), std::move(content_path), creation_time);
}

}  // namespace

// static
std::vector<std::string> Avd::List(const fs::path& avd_directory) {
    std::vector<std::string> avds;
    auto pattern = std::regex(".*\\.ini");

    for (const auto& entry : base::file::scan_dir(avd_directory)) {
        const auto& filename = entry.filename().string();

        // Simple pattern matching
        if (std::regex_match(filename, pattern)) {
            std::string name = filename;
            name.erase(name.size() - 4);
            if (CheckAvdName(name)) {
                avds.push_back(name);
            }
        }
    }
    return avds;
}

// static
absl::StatusOr<std::unique_ptr<Avd>> Avd::Load(const Options& options) {
    if (!options.android_build_out.empty()) {
        return FromAndroidBuild(options);
    }
    return FromName(options);
}

// static
absl::StatusOr<std::unique_ptr<Avd>> Avd::FromName(const Options& options) {
    const auto& opts = options.opts;
    const auto& user_paths = options.user_paths;
    const auto& name = options.name;

    auto ini_path = user_paths.avd_directory / (name + ".ini");

    if (!base::file::exists(ini_path) || !base::file::can_read(ini_path)) {
        std::string home_search_dir =
                (fs::path("$HOME") / ".android" / "avd").make_preferred().string();
        std::string sdk_home_search_dir =
                (fs::path("$ANDROID_SDK_HOME") / "avd").make_preferred().string();

        std::string env_name = "HOME";
        std::string search_dir = home_search_dir;
        if (!android::base::System::Get()->EnvGet("ANDROID_AVD_HOME").empty()) {
            env_name = "ANDROID_AVD_HOME";
            search_dir = "$ANDROID_AVD_HOME";
        } else if (!android::base::System::Get()->EnvGet("ANDROID_SDK_HOME").empty()) {
            env_name = "ANDROID_SDK_HOME";
            search_dir = sdk_home_search_dir;
        }

        return absl::NotFoundError(absl::StrFormat(
                "%s is defined but there is no file %s.ini in %s\n"
                "(Note: Directories are searched in the order $ANDROID_AVD_HOME, %s and %s)",
                env_name, name, search_dir, sdk_home_search_dir, home_search_dir));
    }

    LOG(INFO) << "Parsing AVD: " << ini_path.string();
    auto ini = std::make_unique<IniFile>(ini_path);
    if (!ini->Read()) {
        return absl::InternalError(absl::StrCat("Unable to parse ini file: ", ini_path.string()));
    }

    fs::path original_content_path;
    if (auto abs_content_path = fs::path(ini->Get<std::string>("path", ""));
        base::file::exists(abs_content_path)) {
        original_content_path = abs_content_path;
    } else if (auto rel_content_path =
                       user_paths.user_directory / ini->Get<std::string>("path.rel", "");
               base::file::exists(rel_content_path)) {
        original_content_path = rel_content_path;
    } else {
        return absl::NotFoundError(absl::StrCat("AVD content directory not found: abs - ",
                                                abs_content_path.string(), " rel - ",
                                                rel_content_path.string()));
    }

    if (!base::file::can_read(original_content_path)) {
        return absl::PermissionDeniedError(
                absl::StrCat("AVD content directory exists but is not readable: ",
                             original_content_path.string()));
    }

    if (!base::file::is_dir(original_content_path)) {
        return absl::InvalidArgumentError(
                absl::StrCat("AVD content directory exists but is not a directory: ",
                             original_content_path.string()));
    }

    auto config_ini_path = original_content_path / CORE_CONFIG_INI;
    if (!base::file::exists(config_ini_path) || !base::file::can_read(config_ini_path)) {
        return absl::NotFoundError(absl::StrCat(
                "Unable to parse ", name, ", no access to config: ", config_ini_path.string()));
    }

    IniFile config_ini(config_ini_path);
    if (!config_ini.Read()) {
        return absl::InternalError(
                absl::StrCat("Unable to parse config ini file: ", config_ini_path.string()));
    }

    fs::path sysdir_override = options.sysdir_override;
    if (sysdir_override.empty() && opts.sysdir != nullptr) {
        sysdir_override = fs::path(opts.sysdir);
    }

    std::vector<fs::path> sys_image_search_paths;
    if (!sysdir_override.empty()) {
        sys_image_search_paths.push_back(std::move(sysdir_override));
    } else {
        for (int n = 0; n < kMaxSearchPaths; n++) {
            if (const std::string s = config_ini.GetString(absl::StrCat(kSearchPrefix, n), "");
                !s.empty()) {
                sys_image_search_paths.push_back(user_paths.sdk_directory / s);
            }
        }
    }

    ASSIGN_OR_RETURN(auto system_image_paths,
                     ConvertSysImgStatus(ResolveSystemImagePaths(sys_image_search_paths, opts,
                                                                 /*android_build=*/false)));

    const std::optional<absl::Time> creation_time =
            ResolveAvdCreationTime(original_content_path, ini_path);
    fs::path content_path = !options.content_override.empty() ? options.content_override
                                                              : std::move(original_content_path);
    return FromSysDirs(opts, user_paths, name, std::move(config_ini), std::move(content_path),
                       std::move(system_image_paths), creation_time);
}

// static
absl::StatusOr<std::unique_ptr<Avd>> Avd::FromAndroidBuild(const Options& options) {
    const auto& opts = options.opts;
    const auto& user_paths = options.user_paths;
    const auto& name = options.name;
    const auto& android_build_out = options.android_build_out;

    fs::path content_path = !options.content_override.empty() ? options.content_override
                                                              : (android_build_out / "avd.tmp");

    std::vector<fs::path> sys_image_search_paths{
        android_build_out,
        // build.prop is under system dir.
        android_build_out / "system",
    };
    auto config_ini_path = android_build_out / CORE_CONFIG_INI;
    android::goldfish::IniFile config_ini(config_ini_path);
    if (!config_ini.Read()) {
        // It's ok if it's missing.
        LOG(WARNING) << "Optional config.ini not found for android build at: "
                     << config_ini_path.string()
                     << " this means that you now will get an inferred avd config";
    }

    ASSIGN_OR_RETURN(auto system_image_paths,
                     ConvertSysImgStatus(ResolveSystemImagePaths(sys_image_search_paths, opts,
                                                                 /*android_build=*/true)));

    return FromSysDirs(opts, user_paths, name, std::move(config_ini), std::move(content_path),
                       std::move(system_image_paths), /*creation_time=*/std::nullopt);
}

// static
fs::path Avd::GetImageFilename(Avd::ImageType img_type) {
    return kImageFileNames[static_cast<uint8_t>(img_type)];
}

}  // namespace android::goldfish
