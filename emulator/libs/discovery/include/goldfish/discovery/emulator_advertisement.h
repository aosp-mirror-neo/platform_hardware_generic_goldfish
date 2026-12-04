// Copyright (C) 2020 The Android Open Source Project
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
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"

namespace goldfish::discovery {

namespace fs = std::filesystem;

using EmulatorProperties = absl::flat_hash_map<std::string, std::string>;
using LivenessChecker = std::function<bool(fs::path, fs::path)>;

/// Discovers all active emulator discovery files in @p discovery_directory,
/// excluding this process's own discovery file.
///
/// Read-only: does not create, modify, remove, or garbage-collect any files.
///
/// @param discovery_directory Directory to scan for discovery files.
/// @param liveness_checker Optional predicate checking whether a candidate entry belongs to a
///                         live emulator. Uses the default OS process check when null.
/// @return Paths to active emulator discovery files, or an error if scanning fails.
absl::StatusOr<std::vector<fs::path>> DiscoverRunningEmulators(
        const fs::path& discovery_directory, const LivenessChecker& liveness_checker = nullptr);

/// Discovers the first active emulator discovery file in @p discovery_directory
/// whose properties match all key-value pairs in @p props.
///
/// Read-only: does not create, modify, remove, or garbage-collect any files.
///
/// @param props Key-value properties to match.
/// @param discovery_directory Directory to scan for discovery files.
/// @param liveness_checker Optional predicate checking whether a candidate entry belongs to a
///                         live emulator. Uses the default OS process check when null.
/// @return Path to the matching discovery file, or an error if not found or scanning fails.
absl::StatusOr<fs::path> DiscoverEmulatorWithProperties(
        const EmulatorProperties& props, const fs::path& discovery_directory,
        const LivenessChecker& liveness_checker = nullptr);

/// RAII owner for this emulator process's discovery file (`pid_<pid>.ini`) and
/// per-PID JWK directory.
///
/// Construct this class only when the current process is an emulator creating
/// and owning its own discovery artifacts; `Create()` does not create
/// `pid_<pid>.ini` on disk until `Write()` is called (allowing callers such as
/// the gRPC server to create a JWK directory first and advertise once the
/// listening port is known). Destroying the instance removes whichever of this
/// process's discovery artifacts exist and garbage-collects stale entries. For
/// read-only discovery queries, call DiscoverRunningEmulators() or
/// DiscoverEmulatorWithProperties() directly.
class EmulatorAdvertisement {
  private:
    struct Passkey {
        explicit Passkey() = default;
    };

  public:
    /// Validates that @p discovery_directory is a non-empty existing directory
    /// and returns an RAII advertiser bound to it. Does not write
    /// `pid_<pid>.ini` until `Write()` is called.
    ///
    /// @param discovery_directory Directory where `pid_<pid>.ini` and `<pid>/` are stored.
    /// @param liveness_checker Optional predicate used during garbage collection to keep live
    ///                         emulators. Uses the default OS process check when null.
    /// @return An RAII `EmulatorAdvertisement`, or an error if @p discovery_directory is invalid.
    static absl::StatusOr<std::unique_ptr<EmulatorAdvertisement>> Create(
            std::filesystem::path discovery_directory, LivenessChecker liveness_checker = nullptr);

    /// Internal constructor restricted to Create() via Passkey.
    explicit EmulatorAdvertisement(Passkey, std::filesystem::path discovery_directory,
                                   std::filesystem::path location,
                                   std::filesystem::path pid_directory,
                                   LivenessChecker liveness_checker);

    /// Removes this process's discovery artifacts and garbage-collects stale
    /// entries from dead emulator processes.
    ~EmulatorAdvertisement();

    EmulatorAdvertisement(EmulatorAdvertisement&&) = delete;
    EmulatorAdvertisement& operator=(EmulatorAdvertisement&&) = delete;
    EmulatorAdvertisement(const EmulatorAdvertisement&) = delete;
    EmulatorAdvertisement& operator=(const EmulatorAdvertisement&) = delete;

    /**
     * @brief Writes the ini file to the predefined location.
     * @param props Key-value properties to write to the discovery file.
     * @return absl::OkStatus() if the write was successful, error otherwise.
     */
    [[nodiscard]] absl::Status Write(const EmulatorProperties& props) const;

    /**
     * @brief Creates the JWK directory in the discovery sub-folder for this process.
     * @param token The securely generated token prefix.
     * @return The path to the created JWK directory, or an error if creation fails.
     */
    absl::StatusOr<std::filesystem::path> CreateJwkDirectory(std::string_view token) const;

  private:
    int GarbageCollect() const;
    absl::Status Remove() const;

    LivenessChecker liveness_checker_;
    fs::path shared_directory_;
    fs::path location_;
    fs::path pid_directory_;
};

}  // namespace goldfish::discovery
