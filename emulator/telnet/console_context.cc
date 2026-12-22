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
#include "console_context.h"

#include <grpcpp/grpcpp.h>

#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "absl/log/log.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"

#include "android/goldfish/ini_file.h"
#include "android/status/status_macros.h"
#include "goldfish/discovery/emulator_advertisement.h"

namespace goldfish::telnet {

using android::goldfish::IniFile;

absl::StatusOr<std::shared_ptr<android::emulation::control::BlockingEmulatorGrpcClient>>
ConsoleContext::CreateClient(int port, const std::filesystem::path& discovery_directory) {
    auto client = android::emulation::control::EmulatorGrpcClientBuilder()
                          .ForDiscoveredEmulator({{"port.serial", std::to_string(port)}},
                                                 discovery_directory)
                          .BuildBlocking();
    if (!client.ok()) {
        LOG(ERROR) << "Failed to build gRPC client for emulator on serial port " << port << ": "
                   << client.status()
                   << ". Verify that the emulator discovery file exists and is readable.";
        return client.status();
    }

    VLOG(1) << "Connecting to gRPC server for emulator on serial port " << port << "...";
    if (auto status = (*client)->Connect(absl::Seconds(2)); !status.ok()) {
        LOG(ERROR) << "Failed to connect to gRPC server for emulator on serial port " << port
                   << " within 2s: " << status
                   << ". Verify that the emulator gRPC controller service is running.";
        return status;
    }

    VLOG(1) << "Successfully connected to gRPC server for emulator on serial port " << port << ".";
    return *std::move(client);
}

absl::StatusOr<std::shared_ptr<android::emulation::control::BlockingEmulatorGrpcClient>>
ConsoleContext::Client() {
    if (client_provider_) {
        return client_provider_();
    }

    const absl::MutexLock lock(mutex_);
    if (client_) {
        return client_;
    }

    ASSIGN_OR_RETURN(client_, CreateClient(port_, discovery_directory_));
    return client_;
}

absl::StatusOr<std::vector<std::filesystem::path>> ConsoleContext::DiscoverRunningEmulators() {
    return discovery::DiscoverRunningEmulators(discovery_directory_);
}

absl::StatusOr<DiscoveredEmulator> ConsoleContext::DiscoverEmulatorWithProperties(
        const absl::flat_hash_map<std::string, std::string>& props) {
    auto discovered = DiscoverRunningEmulators();
    if (!discovered.ok()) return discovered.status();

    absl::StatusOr<DiscoveredEmulator> result = absl::NotFoundError("No matching emulator found");
    for (const auto& discovery_file : *discovered) {
        IniFile ini(discovery_file);
        if (!ini.Read()) continue;

        bool match = true;
        for (const auto& [key, val] : props) {
            match = match && ini.HasKey(key) && ini.GetString(key) == val;
        }
        if (match) {
            if (result.ok()) {
                return absl::FailedPreconditionError("Multiple matching emulators found");
            }
            DiscoveredEmulator candidate;
            candidate.discovery_file = discovery_file;
            for (const auto& entry : ini) {
                candidate.properties[entry.first] = entry.second;
            }
            result = std::move(candidate);
        }
    }
    return result;
}

}  // namespace goldfish::telnet
