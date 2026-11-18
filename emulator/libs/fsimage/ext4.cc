// Copyright 2014 The Android Open Source Project
//
// This software is licensed under the terms of the GNU General Public
// License version 2, as published by the Free Software Foundation, and
// may be copied, distributed, and modified under those terms.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License for more details.

#include "goldfish/fsimage/ext4.h"

#include <array>
#include <cstdint>
#include <fstream>
#include <ios>

#include "absl/strings/str_format.h"

#include "goldfish/file/file.h"
#include "make_ext4fs.h"

namespace goldfish::fsimage {

namespace {

using android::base::StorageCapacity;

// The primary ext4 superblock follows 1024 bytes of group 0 padding, with s_magic (0xEF53
// little-endian) at offset 0x38 within the superblock (file byte offset 0x438 = 1080).
constexpr std::streamoff kExt4SuperblockOffset = 1024;
constexpr std::streamoff kExt4MagicOffsetInSuperblock = 0x38;
constexpr std::streamoff kExt4MagicOffset = kExt4SuperblockOffset + kExt4MagicOffsetInSuperblock;
static_assert(kExt4MagicOffset == 0x438);
constexpr std::array<uint8_t, 2> kExt4SuperMagicLe = {0x53U, 0xEFU};

absl::Status CreateExt4ImageFromDirImpl(const fs::path& image, const fs::path* src_dir,
                                        const StorageCapacity size,
                                        const std::string& mount_point) {
    const int ret = ::make_ext4fs_from_dir(image.string().c_str(),
                                           src_dir ? src_dir->string().c_str() : nullptr,
                                           size.Bytes(), mount_point.c_str(), -1);
    if (ret) {
        if (src_dir) {
            return absl::InternalError(absl::StrFormat(
                    "Failed to create an Ext4 image from '%s' in '%s' of size %d bytes, ret=%d",
                    src_dir->string(), image.string(), size.Bytes(), ret));
        } else {
            return absl::InternalError(absl::StrFormat(
                    "Failed to create an empty Ext4 image '%s' of size %d bytes, ret=%d",
                    image.string(), size.Bytes(), ret));
        }
    }

    return absl::OkStatus();
}

}  // namespace

bool IsExt4FileImage(const fs::path& path) {
    if (!android::base::file::is_file(path)) {
        return false;
    }

    std::ifstream ifs(path, std::ios_base::binary);
    if (!ifs.good() || !ifs.seekg(kExt4MagicOffset)) {
        return false;
    }

    std::array<uint8_t, kExt4SuperMagicLe.size()> magic_bytes = {};
    if (!ifs.read(reinterpret_cast<char*>(magic_bytes.data()),
                  static_cast<std::streamsize>(magic_bytes.size()))) {
        return false;
    }

    return magic_bytes == kExt4SuperMagicLe;
}

absl::Status CreateEmptyExt4Image(const fs::path& image, const StorageCapacity size,
                                  const std::string& mount_point) {
    return CreateExt4ImageFromDirImpl(image, nullptr, size, mount_point);
}

absl::Status CreateExt4ImageFromDir(const fs::path& image, const fs::path& src_dir,
                                    const StorageCapacity size, const std::string& mount_point) {
    return CreateExt4ImageFromDirImpl(image, &src_dir, size, mount_point);
}

}  // namespace goldfish::fsimage
