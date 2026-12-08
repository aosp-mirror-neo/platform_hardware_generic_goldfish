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

#pragma once

#include <filesystem>
#include <string>

#include "android/goldfish/ini_file.h"
#include "goldfish/storage/storage_capacity.h"

namespace android::goldfish {

namespace fs = std::filesystem;

using base::StorageCapacity;

class HardwareConfig {
  public:
    HardwareConfig();
    ~HardwareConfig() = default;

    void ApplyDefaults(const fs::path& sdk_root_path, const fs::path& avd_home_path);
    void Load(const IniFile& ini);

    // this is needed as studio embedded ui expects a file called 'hardware-qemu.ini'
    // that is similar to config.ini but has more finalized values, such as sdk root
    void Write(IniFile* ini) const;

    // Formats a diskSize property for ini/status serialization. Properties whose
    // default unit is MiB (such as hw.ramSize and vm.heapSize) serialize as bare
    // MiB integers when MiB-aligned to preserve compatibility with existing readers.
    static std::string FormatDiskSize(StorageCapacity value, StorageCapacity::Unit default_unit);

    template <typename Visitor>
    void Accept(Visitor& visitor) const {
#define HWCFG_BOOL(n, s, d, a, t) visitor(#n, n);
#define HWCFG_INT(n, s, d, a, t) visitor(#n, n);
#define HWCFG_STRING(n, s, d, a, t) visitor(#n, n);
#define HWCFG_DOUBLE(n, s, d, a, t) visitor(#n, n);
#define HWCFG_DISKSIZE(n, s, d, a, t, u) visitor(#n, n);
#include "avd/hw-config-defs.h"
    }

#define HWCFG_BOOL(n, s, d, a, t) bool n;
#define HWCFG_INT(n, s, d, a, t) int32_t n;
#define HWCFG_STRING(n, s, d, a, t) std::string n;
#define HWCFG_DOUBLE(n, s, d, a, t) double n;
#define HWCFG_DISKSIZE(n, s, d, a, t, u) StorageCapacity n;

#include "avd/hw-config-defs.h"
};

}  // namespace android::goldfish
