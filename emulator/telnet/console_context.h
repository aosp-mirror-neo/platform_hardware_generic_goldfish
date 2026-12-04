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
#pragma once

#include <chrono>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/synchronization/mutex.h"

#include "android/emulation/control/emulator_grpc_client.h"
#include "android/status/status_macros.h"
#include "emulator_controller.grpc.pb.h"
#include "hypervisor_service.grpc.pb.h"
#include "line_command_handler.h"
#include "screen_recording_service.grpc.pb.h"
#include "snapshot_service.grpc.pb.h"

namespace goldfish::telnet {

struct DiscoveredEmulator {
    std::filesystem::path discovery_file;
    absl::flat_hash_map<std::string, std::string> properties;
};

/**
 * @brief Context for legacy console command handlers.
 */
struct ConsoleContext : public LineCommandHandler::Context {
    using ClientProvider = std::function<absl::StatusOr<
            std::shared_ptr<android::emulation::control::BlockingEmulatorGrpcClient>>()>;

    explicit ConsoleContext(int port, ClientProvider client_provider,
                            std::filesystem::path discovery_directory)
            : port_(port)
            , client_provider_(std::move(client_provider))
            , discovery_directory_(std::move(discovery_directory)) {}

    static absl::StatusOr<std::shared_ptr<android::emulation::control::BlockingEmulatorGrpcClient>>
    CreateClient(int port, const std::filesystem::path& discovery_directory);

    absl::StatusOr<std::shared_ptr<android::emulation::control::BlockingEmulatorGrpcClient>>
    Client();

    int Port() const { return port_; }

    virtual absl::StatusOr<
            std::unique_ptr<android::emulation::control::EmulatorController::StubInterface>>
    EmulatorControllerStub() {
        ASSIGN_OR_RETURN(auto client, Client());
        return client->Stub<android::emulation::control::EmulatorController>();
    }

    virtual absl::StatusOr<std::unique_ptr<
            android::emulation::control::incubating::ScreenRecording::StubInterface>>
    ScreenRecordingStub() {
        ASSIGN_OR_RETURN(auto client, Client());
        return client->Stub<android::emulation::control::incubating::ScreenRecording>();
    }

    static constexpr std::chrono::milliseconds kDefaultGrpcDeadline =
            std::chrono::milliseconds(500);
    static constexpr std::chrono::milliseconds kCrashDispatchDelay = std::chrono::milliseconds(50);

    virtual absl::StatusOr<
            std::unique_ptr<android::emulation::control::SnapshotService::StubInterface>>
    SnapshotStub() {
        ASSIGN_OR_RETURN(auto client, Client());
        return client->Stub<android::emulation::control::SnapshotService>();
    }

    virtual absl::StatusOr<
            std::unique_ptr<android::emulation::v2::HypervisorService::StubInterface>>
    HypervisorStub() {
        ASSIGN_OR_RETURN(auto client, Client());
        return client->Stub<android::emulation::v2::HypervisorService>();
    }

    absl::StatusOr<std::unique_ptr<grpc::ClientContext>> NewContext() {
        return NewContext(std::chrono::system_clock::now() + kDefaultGrpcDeadline);
    }

    virtual absl::StatusOr<std::unique_ptr<grpc::ClientContext>> NewContext(
            std::chrono::time_point<std::chrono::system_clock> deadline) {
        ASSIGN_OR_RETURN(auto client, Client());
        ASSIGN_OR_RETURN(auto context, client->NewContext());
        context->set_deadline(deadline);
        return context;
    }

    virtual absl::StatusOr<std::vector<std::filesystem::path>> DiscoverRunningEmulators();

    virtual absl::StatusOr<DiscoveredEmulator> DiscoverEmulatorWithProperties(
            const absl::flat_hash_map<std::string, std::string>& props);

    static void SendCrashRequest(
            android::emulation::v2::HypervisorService::StubInterface* hypervisor,
            grpc::ClientContext* hypervisor_context,
            android::emulation::control::EmulatorController::StubInterface* controller,
            grpc::ClientContext* controller_context) {
        if (hypervisor != nullptr && hypervisor_context != nullptr) {
            android::emulation::v2::StopVmRequest request;
            request.set_mode(android::emulation::v2::StopVmRequest::CRASH);
            request.set_reason("Crash requested via telnet console");
            android::emulation::v2::VmState response;
            const grpc::Status status = hypervisor->StopVm(hypervisor_context, request, &response);
            if (status.ok() || status.error_code() == grpc::StatusCode::UNAVAILABLE) {
                return;
            }
        }
        if (controller != nullptr && controller_context != nullptr) {
            android::emulation::control::VmRunState request;
            request.set_state(android::emulation::control::VmRunState::INTERNAL_ERROR);
            google::protobuf::Empty response;
            (void)controller->setVmState(controller_context, request, &response);
        }
    }

    // Triggers an immediate crash of the emulator instance via Crashpad so a
    // minidump is generated.
    virtual void TriggerCrash() {
        auto hypervisor_stub = HypervisorStub();
        auto controller_stub = EmulatorControllerStub();
        if (!hypervisor_stub.ok() && !controller_stub.ok()) {
            return;
        }
        const auto deadline =
                std::chrono::system_clock::now() + kCrashDispatchDelay + kDefaultGrpcDeadline;
        absl::StatusOr<std::unique_ptr<grpc::ClientContext>> hypervisor_ctx =
                absl::UnavailableError("Hypervisor stub unavailable");
        if (hypervisor_stub.ok()) {
            hypervisor_ctx = NewContext(deadline);
        }
        absl::StatusOr<std::unique_ptr<grpc::ClientContext>> controller_ctx =
                absl::UnavailableError("EmulatorController stub unavailable");
        if (controller_stub.ok()) {
            controller_ctx = NewContext(deadline);
        }
        if (!hypervisor_ctx.ok() && !controller_ctx.ok()) {
            return;
        }
        std::thread([hypervisor = hypervisor_stub.ok() ? *std::move(hypervisor_stub) : nullptr,
                     hypervisor_context =
                             hypervisor_ctx.ok() ? *std::move(hypervisor_ctx) : nullptr,
                     controller = controller_stub.ok() ? *std::move(controller_stub) : nullptr,
                     controller_context =
                             controller_ctx.ok() ? *std::move(controller_ctx) : nullptr]() mutable {
            std::this_thread::sleep_for(kCrashDispatchDelay);
            SendCrashRequest(hypervisor.get(), hypervisor_context.get(), controller.get(),
                             controller_context.get());
        }).detach();
    }

  private:
    int port_;
    ClientProvider client_provider_;
    std::filesystem::path discovery_directory_;
    std::shared_ptr<android::emulation::control::BlockingEmulatorGrpcClient> client_
            ABSL_GUARDED_BY(mutex_);
    absl::Mutex mutex_;
};

}  // namespace goldfish::telnet
