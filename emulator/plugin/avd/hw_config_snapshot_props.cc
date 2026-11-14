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

#include "hw_config_snapshot_props.h"

#include <cstdint>
#include <string>
#include <string_view>

#include "absl/log/log.h"
#include "absl/status/status.h"

#include "goldfish/archive/collections/string.h"

namespace goldfish::avd {
namespace {

using android::goldfish::HardwareConfig;
using android::goldfish::StorageCapacity;

// Host-specific properties that aren't saved with the snapshot. When the AVD moves to a different
// location its paths (such as disk_systemPartition_initPath or disk_systemPartition_path) change,
// which is a typical use case and shouldn't invalidate the snapshot. The first-boot properties are
// deprecated, and the SDK root and AVD home don't describe the device either. Most remaining
// properties (all the hw_* ones and the sizes) matter.
bool IsExcludedProp(std::string_view name) {
    return name.find("path") != std::string_view::npos ||
           name.find("Path") != std::string_view::npos || name.find("firstboot") == 0 ||
           name == "android_sdk_root" || name == "android_sdk_home" || name == "android_avd_home";
}

// Properties that name the AVD instance rather than describe its hardware. They are saved
// with the snapshot but not compared on load, so a snapshot stays loadable under a different
// `-id` (e.g. Gradle Managed Devices restoring a shared snapshot under per-instance `-id`
// values) or AVD name (e.g. a snapshot copied to another AVD together with
// `-feature AllowSnapshotMigration`).
bool IsInstanceIdentityProp(std::string_view name) {
    return name == "avd_id" || name == "avd_name";
}

class HwCfgWriterVisitor {
  public:
    explicit HwCfgWriterVisitor(archive::IWriter& writer) : writer_(writer) {}

    void operator()(const char* name, bool val) { Write(name, val); }
    void operator()(const char* name, int32_t val) { Write(name, val); }
    void operator()(const char* name, const std::string& val) { Write(name, val); }
    void operator()(const char* name, double val) { Write(name, val); }
    void operator()(const char* name, const StorageCapacity& val) {
        Write(name, static_cast<uint64_t>(val.Bytes()));
    }

  private:
    template <typename T>
    void Write(const char* name, const T& val) {
        if (IsExcludedProp(name)) {
            LOG(INFO) << "Not saving HWCFG: " << name << " (excluded)";
            return;
        }
        writer_ << val;
        LOG(INFO) << "Saving HWCFG: " << name << "=" << val;
    }

    archive::IWriter& writer_;
};

class HwCfgReaderVisitor {
  public:
    explicit HwCfgReaderVisitor(archive::IReader& reader) : reader_(reader) {}

    void operator()(const char* name, bool val) { Check(name, val); }
    void operator()(const char* name, int32_t val) { Check(name, val); }
    void operator()(const char* name, const std::string& val) { Check(name, val); }
    void operator()(const char* name, double val) { Check(name, val); }
    void operator()(const char* name, const StorageCapacity& val) {
        Check(name, static_cast<uint64_t>(val.Bytes()));
    }

    bool ok() const { return ok_; }
    bool stream_ok() const { return stream_ok_; }

  private:
    template <typename T>
    void Check(const char* name, const T& val) {
        if (!stream_ok_ || IsExcludedProp(name)) return;
        T loaded{};
        if (const absl::Status s = archive::ReadValue(reader_, loaded); !s.ok()) {
            LOG(WARNING) << "Could not load the '" << name << "' property: " << s;
            ok_ = false;
            stream_ok_ = false;
            return;
        }
        // Instance identity properties are read to keep the stream layout, but not compared.
        if (IsInstanceIdentityProp(name)) return;
        if (loaded != val) {
            LOG(WARNING) << "Property mismatch: " << name << " (loaded: " << loaded
                         << ", expected: " << val << ")";
            ok_ = false;
        }
    }

    archive::IReader& reader_;
    bool ok_ = true;
    bool stream_ok_ = true;
};

}  // namespace

void SaveHwConfigProps(archive::IWriter& writer, const HardwareConfig& hw) {
    HwCfgWriterVisitor visitor(writer);
    hw.Accept(visitor);
}

absl::Status VerifyHwConfigProps(archive::IReader& reader, const HardwareConfig& hw) {
    HwCfgReaderVisitor visitor(reader);
    hw.Accept(visitor);
    if (!visitor.stream_ok()) {
        return absl::DataLossError("Failed to read hardware config properties from snapshot");
    }
    if (!visitor.ok()) {
        return absl::FailedPreconditionError("Hardware config mismatch in snapshot");
    }
    return absl::OkStatus();
}

}  // namespace goldfish::avd
