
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

#include "disk_drive.h"

#include <filesystem>
#include <string_view>

#include "absl/log/log.h"
#include "absl/status/status.h"
#include "absl/strings/str_cat.h"

#include "android/goldfish/avd.h"
#include "android/goldfish/hardware_config.h"
#include "android/status/status_macros.h"
#include "goldfish/file/file.h"
#include "goldfish/fsimage/ext4.h"
#include "goldfish/fsimage/qcow2.h"

namespace android::goldfish {

namespace {
std::string getDeviceParam(const Avd& avd, std::string_view diskId, std::string_view addr) {
    switch (avd.Arch()) {
    case Avd::CpuArchitecture::kArm:
        // Note that this isn't actually a pci device, oh well.
        if (addr.starts_with("virtio-mmio-bus.")) {
            return absl::StrCat("virtio-blk-device,bus=", addr, ",drive=", diskId);
        }
        return absl::StrCat("virtio-blk-device,drive=", diskId);
    case Avd::CpuArchitecture::kX86:
        return absl::StrCat("virtio-blk-pci,addr=", addr, ",drive=", diskId);
    case Avd::CpuArchitecture::kRiscV:
    case Avd::CpuArchitecture::kUnknown:
    default:
        return {};
    }
}

// `fs_config` rules in `ext4_utils` key off the guest mount point (`"data/..."`
// for the `userdata` block device, e.g. `"data/misc/adb"` -> 0770 system:shell).
std::string getExt4MountPoint(std::string_view disk_id) {
    return disk_id == "userdata" ? "data" : std::string(disk_id);
}

// Offloads virtio-blk processing onto the dedicated `disk-iothread` AioContext
// when kernel-level ioeventfd is active (KVM). Non-KVM accelerators disable
// ioeventfd via `VirtioIoeventfdConfig`, and QEMU's `virtio-blk` requires
// `ioeventfd=on` when `iothread` is set.
std::string_view GetIothreadDeviceSuffix(const CpuDevice& cpu_device) {
    if (ShouldUseDiskIothread(cpu_device)) {
        return ",iothread=disk-iothread";
    }
    return {};
}

}  // namespace

bool ShouldUseDiskIothread(const CpuDevice& cpu_device) {
    return cpu_device.accelerator() == "kvm";
}

std::vector<std::string> NullDrive::getQemuParameters(const EmulatorConfig& emulator) const {
    const Avd& avd = emulator.avd();
    return {"-device", getDeviceParam(avd, id(), addr()), "-blockdev",
            absl::StrCat("driver=null-co,node-name=", id(), ",read-only=on,read-zeroes=on")};
}

absl::Status RoDrive::initialize(const EmulatorConfig& emulator) {
    if (!base::file::is_file(mImagePath)) {
        return absl::InvalidArgumentError(absl::StrCat(
                "Unable to initialize drive as image isn't a file: ", mImagePath.string()));
    }
    if (!base::file::can_read(mImagePath)) {
        return absl::InvalidArgumentError(absl::StrCat(
                "Unable to initialize drive as image file can't be read: ", mImagePath.string()));
    }
    return absl::OkStatus();
}

std::vector<std::string> RoDrive::getQemuParameters(const EmulatorConfig& emulator) const {
    const Avd& avd = emulator.avd();
    return {
        "-device",
        absl::StrCat(getDeviceParam(avd, id(), addr()), GetIothreadDeviceSuffix(cpu_device_)),
        "-blockdev",
        absl::StrCat("driver=raw,node-name=", id(), ",read-only=on,file.driver=file,file.filename=",
                     EscapeQemuOptionValue(mImagePath.string()), ",file.locking=off")};
}

std::vector<std::string> Qcow2Drive::getQemuParameters(const EmulatorConfig& emulator) const {
    return {"-device",
            absl::StrCat(getDeviceParam(emulator.avd(), id(), addr()), ",write-cache=on",
                         GetIothreadDeviceSuffix(cpu_device_)),
            "-blockdev",
            absl::StrCat("driver=qcow2,node-name=", id(), ",file.driver=file,file.filename=",
                         EscapeQemuOptionValue(qcow2_image_.string()),
                         ",overlap-check=none,cache.direct=off,cache.no-flush=on")};
}

absl::Status Qcow2Drive::MakeQcow2(const bool wipe) const {
    if (wipe && base::file::exists(qcow2_image_)) {
        LOG(WARNING) << "Deleting a qcow2 file on '" << id() << "': " << qcow2_image_;
        base::file::rm(qcow2_image_).IgnoreError();
    }

    if (wipe || !::goldfish::fsimage::IsValidQcow2Image(qcow2_image_)) {
        LOG(INFO) << "Creating a qcow2 file on '" << id() << "': " << qcow2_image_ << " for "
                  << backing_image_;
        return ::goldfish::fsimage::CreateQcow2Overlay(qcow2_image_, backing_image_);
    }

    return absl::OkStatus();
}

absl::Status WritableImgDrive::initialize(const EmulatorConfig& emulator) {
    return MakeQcow2(/*wipe=*/false);
}

absl::Status BlankWritableDrive::initialize(const EmulatorConfig& emulator) {
    if (::goldfish::fsimage::IsValidQcow2Image(qcow2_image_)) {
        return absl::OkStatus();
    }

    if (!base::file::exists(backing_image_)) {
        LOG(INFO) << "Preparing empty drive '" << id() << "': " << backing_image_;
        RETURN_IF_ERROR(::goldfish::fsimage::CreateEmptyExt4Image(backing_image_, size_,
                                                                  getExt4MountPoint(id())));
    }

    return MakeQcow2(/*wipe=*/true);
}

absl::Status WritableDirectoryDrive::initialize(const EmulatorConfig& emulator) {
    if (::goldfish::fsimage::IsValidQcow2Image(qcow2_image_)) {
        return absl::OkStatus();
    }

    if (!base::file::exists(backing_image_)) {
        LOG(INFO) << "Preparing non empty drive '" << id() << "': " << backing_image_
                  << " from src directory " << src_directory_;
        RETURN_IF_ERROR(::goldfish::fsimage::CreateExt4ImageFromDir(
                backing_image_, src_directory_, size_, getExt4MountPoint(id())));
    }

    return MakeQcow2(/*wipe=*/true);
}

}  // namespace android::goldfish
