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

#include "configure_drives.h"

#include <algorithm>
#include <array>

#include "absl/log/log.h"
#include "absl/status/status.h"
#include "absl/strings/str_cat.h"

#include "android/status/status_macros.h"
#include "goldfish/fsimage/exfat.h"
#include "goldfish/fsimage/ext4.h"
#include "goldfish/fsimage/qcow2.h"
#include "goldfish/storage/storage_capacity.h"
#include "user_data_drive.h"

namespace android::goldfish::internal {

namespace {
fs::path getWritableImgPath(const Avd& avd, Avd::ImageType user_image_type) {
    return avd.GetContentPath() / Avd::GetImageFilename(user_image_type);
}

fs::path to_qcow2(fs::path base) {
    return base.concat(".qcow2");
}

bool hasImgOrValidQcow2(const fs::path& img_path) {
    return base::file::is_file(img_path) ||
           ::goldfish::fsimage::IsValidQcow2Image(to_qcow2(img_path));
}

bool IsValidUserdataImage(const fs::path& img_path) {
    namespace fsi = ::goldfish::fsimage;
    return fsi::IsExt4FileImage(img_path) ||
           fsi::IsValidQcow2Image(img_path, /*allow_empty_backing_path=*/true);
}

bool HasValidUserdataImgOrQcow2(const fs::path& img_path) {
    if (base::file::is_file(img_path)) {
        return IsValidUserdataImage(img_path);
    }

    return ::goldfish::fsimage::IsValidQcow2Image(to_qcow2(img_path));
}

absl::Status DeleteInvalidUserdataImg(const fs::path& userdata_path) {
    LOG(WARNING) << "Deleting invalid userdata image '" << userdata_path.string()
                 << "' (neither a valid ext4 image with magic 0xef53 at offset 0x438 nor a "
                    "valid qcow2 image).";
    if (const absl::Status status = base::file::rm(userdata_path); !status.ok()) {
        return absl::InternalError(absl::StrCat(
                "Failed to delete invalid userdata image '", userdata_path.string(),
                "' (neither a valid ext4 image with magic 0xef53 at offset 0x438 nor a valid "
                "qcow2 image): ",
                status.message(), ". Check file permissions or remove the file manually."));
    }
    base::file::rm(to_qcow2(userdata_path)).IgnoreError();
    return absl::OkStatus();
}

absl::Status DeleteStubUserdataImg(const fs::path& userdata_path,
                                   const android::base::StorageCapacity size) {
    LOG(WARNING) << "Deleting small uninitialized userdata image '" << userdata_path.string()
                 << "' (" << size
                 << ", < 1 GiB, with no qcow2 overlay) so a fresh userdata image can be created.";
    if (const absl::Status status = base::file::rm(userdata_path); !status.ok()) {
        return absl::InternalError(absl::StrCat(
                "Failed to delete small uninitialized userdata image '", userdata_path.string(),
                "': ", status.message(), ". Check file permissions or remove the file manually."));
    }
    return absl::OkStatus();
}

absl::Status DeleteInvalidUserdataImgs(const Avd& avd) {
    // Device Manager copies a small prebuilt ext4 userdata.img (e.g., 550 MiB on API 24-27)
    // without ADB keys into the AVD directory. QEMU-now never uses userdata.img (it uses
    // userdata-qemu.img), and QEMU-next always creates userdata.img at >= 6 GiB (see
    // getDataSize()). When no qcow2 overlay exists yet, delete such a small ext4 userdata.img so
    // we recreate it with ADB keys and full partition size.
    constexpr android::base::StorageCapacity kMinUserdataImgSize(
            1, android::base::StorageCapacity::Unit::kGiB);
    constexpr std::array<Avd::ImageType, 2> kUserdataImageTypes = {
        Avd::ImageType::USERDATA_OLD,
        Avd::ImageType::USERDATA,
    };
    for (const Avd::ImageType image_type : kUserdataImageTypes) {
        const fs::path img_path = getWritableImgPath(avd, image_type);
        if (!base::file::is_file(img_path)) {
            continue;
        }
        if (::goldfish::fsimage::IsExt4FileImage(img_path)) {
            if (image_type == Avd::ImageType::USERDATA && !base::file::exists(to_qcow2(img_path))) {
                const absl::StatusOr<android::base::StorageCapacity> size =
                        base::file::file_size(img_path);
                if (size.ok() && *size < kMinUserdataImgSize) {
                    RETURN_IF_ERROR(DeleteStubUserdataImg(img_path, *size));
                }
            }
        } else if (!::goldfish::fsimage::IsValidQcow2Image(img_path,
                                                           /*allow_empty_backing_path=*/true)) {
            RETURN_IF_ERROR(DeleteInvalidUserdataImg(img_path));
        }
    }
    return absl::OkStatus();
}

fs::path getUserdataImgPath(const Avd& avd) {
    fs::path path = getWritableImgPath(avd, Avd::ImageType::USERDATA_OLD);
    if (!HasValidUserdataImgOrQcow2(path)) {
        path = getWritableImgPath(avd, Avd::ImageType::USERDATA);
    }
    return path;
}

fs::path getQcow2Path(const Avd& avd, Avd::ImageType user_image_type) {
    return to_qcow2(getWritableImgPath(avd, user_image_type));
}

uint64_t getDataSize(const Avd& avd, const AndroidOptions& opts) {
    // studio avd manager does not allow user to change partition size, set a
    // lower limit to 6GB.
    constexpr uint64_t kMinPlaystoreImageSize = 6ULL * 1024 * 1024 * 1024;
    uint64_t data_size = avd.Hw().disk_dataPartition_size.Bytes();
    if (opts.partition_size != nullptr) {
        uint64_t size_mib;
        if (absl::SimpleAtoi(opts.partition_size, &size_mib)) {
            data_size = size_mib * 1024 * 1024;
        } else {
            LOG(ERROR) << "Failed to parse -partition-size flag: " << opts.partition_size;
        }
    }
    return std::max(data_size, kMinPlaystoreImageSize);
}

std::unique_ptr<PciDevice> MakeDrive(std::string id, std::string pci_address, const bool rw,
                                     fs::path backing_image, fs::path qcow_image,
                                     const uint64_t backing_image_create_size,
                                     std::optional<fs::path> backing_image_create_src_dir,
                                     const CpuDevice& cpu_device) {
    if (rw) {
        if (backing_image_create_size) {
            if (backing_image_create_src_dir) {
                return std::make_unique<WritableDirectoryDrive>(
                        std::move(id), std::move(pci_address), std::move(backing_image),
                        std::move(qcow_image), *std::move(backing_image_create_src_dir),
                        backing_image_create_size, cpu_device);
            } else {
                return std::make_unique<BlankWritableDrive>(
                        std::move(id), std::move(pci_address), std::move(backing_image),
                        std::move(qcow_image), backing_image_create_size, cpu_device);
            }
        } else {
            return std::make_unique<WritableImgDrive>(std::move(id), std::move(pci_address),
                                                      std::move(backing_image),
                                                      std::move(qcow_image), cpu_device);
        }
    } else {
        return std::make_unique<RoDrive>(std::move(id), std::move(pci_address),
                                         std::move(backing_image), cpu_device);
    }
}

struct SdCardConfig {
    fs::path backing_image;
    fs::path qcow2_image;
    bool backing_image_missing = false;
};

absl::StatusOr<SdCardConfig> GetSdCardConfig(const Avd& avd, const AndroidOptions& opts) {
    const bool has_sdcard_option = opts.sdcard != nullptr && opts.sdcard[0] != '\0';
    if (fs::path sdcard_path(has_sdcard_option ? opts.sdcard : avd.Hw().sdcard_path.c_str());
        !sdcard_path.empty()) {
        if (!base::file::is_file(sdcard_path)) {
            return absl::NotFoundError(
                    absl::StrCat("SD card backing path is invalid: ", sdcard_path.string()));
        }
        return SdCardConfig{
            .backing_image = std::move(sdcard_path),
            .qcow2_image = getWritableImgPath(avd, Avd::ImageType::SDCARD_EXTRNL_QCOW2),
        };
    }

    SdCardConfig cfg;
    cfg.backing_image = getWritableImgPath(avd, Avd::ImageType::SDCARD);
    if (!hasImgOrValidQcow2(cfg.backing_image)) {
        cfg.backing_image = getWritableImgPath(avd, Avd::ImageType::SDCARD_EMU);
        cfg.backing_image_missing = !hasImgOrValidQcow2(cfg.backing_image);
    }

    cfg.qcow2_image = to_qcow2(cfg.backing_image);
    return cfg;
}

}  // namespace

absl::StatusOr<std::vector<std::unique_ptr<PciDevice>>> getDiskConfigs(
        const Avd& avd, const AndroidOptions& opts, const UserPaths& user_paths,
        const CpuDevice& cpu_device) {
    const auto& sys_img_paths = avd.GetSystemImagePaths();

    RETURN_IF_ERROR(DeleteInvalidUserdataImgs(avd));

    const auto userdata_path = getUserdataImgPath(avd);
    uint64_t userdata_create_size = 0;
    std::optional<fs::path> userdata_src_dir;
    if (!HasValidUserdataImgOrQcow2(userdata_path)) {
        ASSIGN_OR_RETURN(userdata_src_dir,
                         prepareUserdataSrcDir(avd, sys_img_paths.data_dir, user_paths));
        userdata_create_size = getDataSize(avd, opts);
    }

    const bool rw_sys = opts.writable_system;
    if (rw_sys) {
        LOG(WARNING) << "System image is writable";
    }

    std::vector<std::unique_ptr<PciDevice>> drives;
    const auto add_drive = [&drives, &cpu_device](
                                   std::string id, std::string pci_address, bool rw,
                                   fs::path image_path, fs::path qcow_path,
                                   uint64_t image_create_size = 0,
                                   std::optional<fs::path> image_create_src_dir = std::nullopt) {
        drives.push_back(MakeDrive(std::move(id), std::move(pci_address), rw, std::move(image_path),
                                   std::move(qcow_path), image_create_size,
                                   std::move(image_create_src_dir), cpu_device));
    };

    const auto add_null_drive = [&drives](std::string id, std::string pci_address) {
        drives.push_back(std::make_unique<NullDrive>(std::move(id), std::move(pci_address)));
    };

    if (avd.Arch() == Avd::CpuArchitecture::kArm && avd.ApiLevel() > 0 && avd.ApiLevel() < 29) {
        // Pre-dynamic-partition ARM guests enumerate virtio-mmio block devices
        // in reverse QEMU command-line order (/dev/block/vda is the last drive
        // added, /dev/block/vdb is second-to-last, etc.).
        if (avd.Hw().hw_sdCard) {
            ASSIGN_OR_RETURN(auto sdcard_config, GetSdCardConfig(avd, opts));
            if (sdcard_config.backing_image_missing) {
                using ::goldfish::fsimage::CreateEmptyExFATImage;

                RETURN_IF_ERROR(CreateEmptyExFATImage(sdcard_config.backing_image,
                                                      avd.Hw().sdcard_size, {.label = "EMULATOR"}));

                base::file::rm(sdcard_config.qcow2_image).IgnoreError();
            }

            add_drive("sdcard", "08.0", true, std::move(sdcard_config.backing_image),
                      std::move(sdcard_config.qcow2_image));
        }
        if (!sys_img_paths.vendor_image.empty()) {
            add_drive("vendor", "07.0", /*rw=*/rw_sys, sys_img_paths.vendor_image,
                      getQcow2Path(avd, Avd::ImageType::VENDOR));
        }
        if (!sys_img_paths.encryption_key_image.empty()) {
            add_drive("encrypt", "06.0", /*rw=*/true, sys_img_paths.encryption_key_image,
                      getQcow2Path(avd, Avd::ImageType::ENCRYPTIONKEY));
        }
        add_drive("userdata", "05.0", /*rw=*/true, userdata_path, to_qcow2(userdata_path),
                  userdata_create_size, std::move(userdata_src_dir));
        if (avd.ApiLevel() < 28) {
            const auto cache_path = getWritableImgPath(avd, Avd::ImageType::CACHE);
            uint64_t cache_create_size = 0;
            if (!hasImgOrValidQcow2(cache_path)) {
                constexpr uint64_t kDefaultCachePartitionSize = 66ULL * 1024 * 1024;
                cache_create_size = kDefaultCachePartitionSize;
            }
            add_drive("cache", "04.0", /*rw=*/true, cache_path, to_qcow2(cache_path),
                      cache_create_size);
        } else {
            // Placeholder drive to preserve /dev/block/vd* device ordering expected by fstab.ranchu
            // (system=vda, cache=vdb, userdata=vdc, encrypt=vdd, vendor=vde, sdcard=vdf).
            add_null_drive("cache", "04.0");
        }
        add_drive("system", "03.0", /*rw=*/rw_sys, sys_img_paths.system_image,
                  getQcow2Path(avd, Avd::ImageType::SYSTEM));
        return drives;
    }

    const bool is_arm = avd.Arch() == Avd::CpuArchitecture::kArm;
    // On ARM, virtio-mmio transports live at 0x0a000000 + i * 0x200 (`virtio-mmio-bus.0`..`31`).
    // Pin each drive to its explicit virtio-mmio bus so omitting `sdcard` when `hw.sdCard=no`
    // keeps `encrypt` at 0x0a003c00 (`/dev/block/platform/a003c00.virtio_mmio/by-name/metadata`)
    // and `/dev/block/vdc` at `/data`, without attaching a phantom read-only 1 GiB `null-co`
    // `/dev/block/vdf` that Android's `vold` exposes as an unformattable adoptable `disk:253,80`
    // (b/593248618).
    const auto drive_addr = [is_arm](std::string_view pci_addr,
                                     std::string_view arm_mmio_bus) -> std::string {
        return std::string(is_arm ? arm_mmio_bus : pci_addr);
    };

    if (avd.Hw().hw_sdCard) {
        ASSIGN_OR_RETURN(auto sdcard_config, GetSdCardConfig(avd, opts));
        if (sdcard_config.backing_image_missing) {
            using ::goldfish::fsimage::CreateEmptyExFATImage;

            RETURN_IF_ERROR(CreateEmptyExFATImage(sdcard_config.backing_image, avd.Hw().sdcard_size,
                                                  {.label = "EMULATOR"}));

            base::file::rm(sdcard_config.qcow2_image).IgnoreError();
        }

        add_drive("sdcard", drive_addr("08.0", "virtio-mmio-bus.31"), true,
                  std::move(sdcard_config.backing_image), std::move(sdcard_config.qcow2_image));
    }

    // Encryption must be at 0x0a003c00 (`virtio-mmio-bus.30`) on ARM to match
    // "/dev/block/platform/a003c00.virtio_mmio/by-name/metadata".
    if (sys_img_paths.encryption_key_image.empty()) {
        add_null_drive("encrypt", drive_addr("06.0", "virtio-mmio-bus.30"));
    } else {
        add_drive("encrypt", drive_addr("06.0", "virtio-mmio-bus.30"), /*rw=*/true,
                  sys_img_paths.encryption_key_image,
                  getQcow2Path(avd, Avd::ImageType::ENCRYPTIONKEY));
    }
    add_drive("system", drive_addr("03.0", "virtio-mmio-bus.29"), /*rw=*/rw_sys,
              sys_img_paths.system_image, getQcow2Path(avd, Avd::ImageType::SYSTEM));
    add_drive("userdata", drive_addr("05.0", "virtio-mmio-bus.28"), /*rw=*/true, userdata_path,
              to_qcow2(userdata_path), userdata_create_size, std::move(userdata_src_dir));
    if (sys_img_paths.vendor_image.empty()) {
        add_null_drive("vendor", drive_addr("07.0", "virtio-mmio-bus.27"));
    } else {
        add_drive("vendor", drive_addr("07.0", "virtio-mmio-bus.27"), /*rw=*/rw_sys,
                  sys_img_paths.vendor_image, getQcow2Path(avd, Avd::ImageType::VENDOR));
    }
    if (avd.ApiLevel() > 0 && avd.ApiLevel() < 28) {
        const auto cache_path = getWritableImgPath(avd, Avd::ImageType::CACHE);
        uint64_t cache_create_size = 0;
        if (!hasImgOrValidQcow2(cache_path)) {
            constexpr uint64_t kDefaultCachePartitionSize = 66ULL * 1024 * 1024;
            cache_create_size = kDefaultCachePartitionSize;
        }
        add_drive("cache", drive_addr("04.0", "virtio-mmio-bus.26"), /*rw=*/true, cache_path,
                  to_qcow2(cache_path), cache_create_size);
    } else {
        // Placeholder drive to preserve /dev/block/vd* device ordering expected by fstab.ranchu.
        add_null_drive("cache", drive_addr("04.0", "virtio-mmio-bus.26"));
    }

    return drives;
}

}  // namespace android::goldfish::internal

namespace android::goldfish {

// It runs before getDiskConfigs and it cannot mutate the AVD
bool IsUserdataNew(const Avd& avd) {
    const fs::path userdata_path = internal::getUserdataImgPath(avd);
    return !internal::HasValidUserdataImgOrQcow2(userdata_path) ||
           !::goldfish::fsimage::IsValidQcow2Image(internal::to_qcow2(userdata_path));
}

}  // namespace android::goldfish
