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
#include "goldfish/netsim/netsim_modem_client.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/functional/any_invocable.h"
#include "absl/log/log.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/ascii.h"
#include "absl/strings/str_cat.h"
#include "absl/synchronization/mutex.h"
#include "absl/time/time.h"

#include "android/emulation/control/absl_status_translate.h"
#include "android/emulation/control/simple_async_grpc.h"
#include "android/status/status_macros.h"
#include "emulator/telnet/netsim_connection_provider.h"
#include "goldfish/parsing/hexbin.h"
#include "netsim/common.pb.h"

namespace goldfish::netsim {

namespace {

using ::android::emulation::control::GrpcStatusToAbslStatus;
using ::goldfish::modem_simulator::IModemSimulatorClient;
using Call = IModemSimulatorClient::Call;
using CallDirection = IModemSimulatorClient::CallDirection;
using CallState = IModemSimulatorClient::CallState;
using CellInfo = IModemSimulatorClient::CellInfo;
using CellStandard = IModemSimulatorClient::CellStandard;
using CellStatus = IModemSimulatorClient::CellStatus;
using MeterStatus = IModemSimulatorClient::MeterStatus;
using SignalStrength = IModemSimulatorClient::SignalStrength;
using SimStatus = IModemSimulatorClient::SimStatus;

constexpr absl::Duration kDefaultRpcTimeout = absl::Seconds(2);
// How often ~NetsimModemClient warns while it waits for in-flight async RPCs to finish.
constexpr absl::Duration kAsyncShutdownWarningInterval = absl::Seconds(5);
constexpr uint32_t kUnknownBer = 99U;

class GrpcNetsimTransport final : public NetsimModemClient::Transport {
  public:
    absl::StatusOr<std::unique_ptr<::netsim::cell::CellService::StubInterface>> CellStub()
            override {
        ASSIGN_OR_RETURN(auto client, ::goldfish::telnet::NetsimConnectionProvider::GetClient());
        ASSIGN_OR_RETURN(auto stub, client->Stub<::netsim::cell::CellService>());
        return std::unique_ptr<::netsim::cell::CellService::StubInterface>(std::move(stub));
    }

    absl::StatusOr<std::unique_ptr<::netsim::frontend::FrontendService::StubInterface>>
    FrontendStub() override {
        ASSIGN_OR_RETURN(auto client, ::goldfish::telnet::NetsimConnectionProvider::GetClient());
        ASSIGN_OR_RETURN(auto stub, client->Stub<::netsim::frontend::FrontendService>());
        return std::unique_ptr<::netsim::frontend::FrontendService::StubInterface>(std::move(stub));
    }

    absl::StatusOr<std::unique_ptr<::grpc::ClientContext>> NewContext(
            absl::Duration timeout) override {
        ASSIGN_OR_RETURN(auto client, ::goldfish::telnet::NetsimConnectionProvider::GetClient());
        ASSIGN_OR_RETURN(auto context, client->NewContext());
        context->set_deadline(std::chrono::system_clock::now() +
                              absl::ToChronoMilliseconds(timeout));
        return context;
    }
};

CellInfo DefaultCellInfo() {
    return CellInfo{
        .identity =
                {
                    .operatorLong = "Android Virtual Operator",
                    .operatorShort = "Android",
                },
        .standard = CellStandard::LTE,
        .voiceStatus = CellStatus::HOME,
        .dataStatus = CellStatus::HOME,
        .signalStrength = SignalStrength::GREAT,
        .rssi = std::nullopt,
        .meterStatus = MeterStatus::METERED,
        .simStatus = SimStatus::PRESENT,
    };
}

// Maps abstract signal levels (0..4) to TS 27.007 RSSI indices (0..31) aligned with Android's
// default signal bar thresholds:
// 0 -> 0 (-113 dBm, 0 bars), 1 -> 5 (-103 dBm, 1 bar), 2 -> 10 (-93 dBm, 2 bars),
// 3 -> 15 (-83 dBm, 3 bars), 4 -> 31 (-51 dBm, 4 bars).
uint32_t SignalLevelToRssi(const SignalStrength level) {
    switch (level) {
    case SignalStrength::NONE_OR_UNKNOWN:
        return 0U;
    case SignalStrength::POOR:
        return 5U;
    case SignalStrength::MODERATE:
        return 10U;
    case SignalStrength::GOOD:
        return 15U;
    case SignalStrength::GREAT:
        return 31U;
    default:
        return 0U;
    }
}

::netsim::cell::RegistrationStatus ToNetsimRegistration(const CellStatus status) {
    switch (status) {
    case CellStatus::HOME:
        return ::netsim::cell::RegistrationStatus::REGISTERED_HOME;
    case CellStatus::ROAMING:
        return ::netsim::cell::RegistrationStatus::ROAMING;
    case CellStatus::SEARCHING:
        return ::netsim::cell::RegistrationStatus::SEARCHING;
    case CellStatus::DENIED:
        return ::netsim::cell::RegistrationStatus::DENIED;
    case CellStatus::UNREGISTERED:
        return ::netsim::cell::RegistrationStatus::NOT_REGISTERED;
    case CellStatus::UNKNOWN:
    default:
        return ::netsim::cell::RegistrationStatus::UNKNOWN;
    }
}

CellStatus FromNetsimRegistration(const ::netsim::cell::RegistrationStatus status,
                                  const CellStatus fallback) {
    switch (status) {
    case ::netsim::cell::RegistrationStatus::REGISTERED_HOME:
    case ::netsim::cell::RegistrationStatus::SMS_ONLY_HOME:
        return CellStatus::HOME;
    case ::netsim::cell::RegistrationStatus::ROAMING:
    case ::netsim::cell::RegistrationStatus::SMS_ONLY_ROAMING:
        return CellStatus::ROAMING;
    case ::netsim::cell::RegistrationStatus::SEARCHING:
        return CellStatus::SEARCHING;
    case ::netsim::cell::RegistrationStatus::DENIED:
    case ::netsim::cell::RegistrationStatus::EMERGENCY:
        return CellStatus::DENIED;
    case ::netsim::cell::RegistrationStatus::NOT_REGISTERED:
        return CellStatus::UNREGISTERED;
    case ::netsim::cell::RegistrationStatus::UNKNOWN:
    default:
        return fallback;
    }
}

::netsim::cell::SetNetworkTechnology::RadioTechnology ToNetsimRadioTech(
        const CellStandard standard) {
    switch (standard) {
    case CellStandard::GSM:
    case CellStandard::HSCSD:
    case CellStandard::GPRS:
    case CellStandard::EDGE:
    case CellStandard::UMTS:
    case CellStandard::HSDPA:
        return ::netsim::cell::SetNetworkTechnology::GSM;
    case CellStandard::LTE:
        return ::netsim::cell::SetNetworkTechnology::LTE;
    case CellStandard::FULL:
    case CellStandard::NR_5G:
        return ::netsim::cell::SetNetworkTechnology::NR;
    case CellStandard::UNKNOWN:
    default:
        return ::netsim::cell::SetNetworkTechnology::UNKNOWN;
    }
}

CallState FromNetsimCallState(const ::netsim::cell::Call::State state) {
    switch (state) {
    case ::netsim::cell::Call::ACTIVE:
        return CallState::ACTIVE;
    case ::netsim::cell::Call::HOLDING:
        return CallState::HELD;
    case ::netsim::cell::Call::DIALING:
        return CallState::DIALING;
    case ::netsim::cell::Call::ALERTING:
        return CallState::ALERTING;
    case ::netsim::cell::Call::INCOMING:
        return CallState::INCOMING;
    case ::netsim::cell::Call::WAITING:
        return CallState::WAITING;
    case ::netsim::cell::Call::UNKNOWN:
    default:
        return CallState::UNSPECIFIED;
    }
}

// Mirrors netsimd's CallService::receive_hangup() bucket priority:
// ACTIVE / DIALING / ALERTING (3) > INCOMING / WAITING (2) > HOLDING (1).
int HangupBucketPriority(const ::netsim::cell::Call::State state) {
    switch (state) {
    case ::netsim::cell::Call::ACTIVE:
    case ::netsim::cell::Call::DIALING:
    case ::netsim::cell::Call::ALERTING:
        return 3;
    case ::netsim::cell::Call::INCOMING:
    case ::netsim::cell::Call::WAITING:
        return 2;
    case ::netsim::cell::Call::HOLDING:
        return 1;
    case ::netsim::cell::Call::UNKNOWN:
    default:
        return 0;
    }
}

CallDirection FromNetsimCallDirection(const ::netsim::cell::Call::Direction direction) {
    switch (direction) {
    case ::netsim::cell::Call::MOBILE_ORIGINATED:
        return CallDirection::OUTBOUND;
    case ::netsim::cell::Call::MOBILE_TERMINATED:
        return CallDirection::INBOUND;
    case ::netsim::cell::Call::DIR_UNKNOWN:
    default:
        return CallDirection::UNSPECIFIED;
    }
}

Call FromNetsimCall(const ::netsim::cell::Call& call) {
    return Call{
        .number = call.number(),
        .direction = FromNetsimCallDirection(call.direction()),
        .state = FromNetsimCallState(call.state()),
    };
}

bool IsPhoneNumberSeparator(const char ch) {
    return ch == ' ' || ch == '-' || ch == '(' || ch == ')' || ch == '.';
}

bool PhoneNumbersMatch(const std::string_view lhs, const std::string_view rhs) {
    if (lhs == rhs) {
        return true;
    }
    size_t i = 0;
    size_t j = 0;
    bool matched_char = false;
    while (i < lhs.size() || j < rhs.size()) {
        while (i < lhs.size() && IsPhoneNumberSeparator(lhs[i])) {
            ++i;
        }
        while (j < rhs.size() && IsPhoneNumberSeparator(rhs[j])) {
            ++j;
        }
        if (i == lhs.size() || j == rhs.size()) {
            return matched_char && i == lhs.size() && j == rhs.size();
        }
        if (lhs[i] != rhs[j]) {
            return false;
        }
        matched_char = true;
        ++i;
        ++j;
    }
    return matched_char;
}

const ::netsim::cell::Call* FindActiveCall(const ::netsim::cell::Cell& cell,
                                           const std::string_view number) {
    for (const auto& existing : cell.active_calls()) {
        if (PhoneNumbersMatch(existing.number(), number)) {
            return &existing;
        }
    }
    return nullptr;
}

bool IsOutboundDialingOrAlerting(const ::netsim::cell::Call::State state) {
    return state == ::netsim::cell::Call::DIALING || state == ::netsim::cell::Call::ALERTING;
}

// TODO(b/584956533, b/585574729): Once prebuilt netsimd includes ag/43772844 (mapping
// ChipError::InvalidArguments to grpc::StatusCode::INVALID_ARGUMENT instead of INTERNAL),
// check absl::IsInvalidArgument(status) directly.
bool IsNetsimValidationFailure(const absl::Status& status) {
    return absl::IsInvalidArgument(status) ||
           (absl::IsInternal(status) &&
            status.message().find("Invalid") != std::string_view::npos);
}

absl::StatusOr<std::optional<::netsim::cell::ExecuteCellRequest>> BuildUpdateCallRequest(
        const ::netsim::cell::Cell& current_cell, const ::netsim::cell::Call& matched,
        const Call& target) {
    if (matched.state() == ::netsim::cell::Call::UNKNOWN) {
        return absl::FailedPreconditionError(absl::StrCat(
                "Failed to update call for '", target.number,
                "': call state in netsimd is UNKNOWN, so its state cannot be transitioned from "
                "host. End the call on the Android device or retry once its state updates."));
    }
    ::netsim::cell::ExecuteCellRequest req;
    if (target.state == CallState::HELD) {
        if (matched.state() == ::netsim::cell::Call::HOLDING) {
            return std::nullopt;
        }
        if (matched.state() != ::netsim::cell::Call::ACTIVE) {
            return absl::FailedPreconditionError(absl::StrCat(
                    "Failed to place call '", target.number,
                    "' on hold: call is not in ACTIVE state yet (currently ringing or dialing). "
                    "Answer the call on the device before placing it on hold."));
        }
        for (const auto& existing : current_cell.active_calls()) {
            if (&existing != &matched && existing.state() == ::netsim::cell::Call::ACTIVE) {
                return absl::FailedPreconditionError(absl::StrCat(
                        "Failed to place call '", target.number,
                        "' on hold: another active call ('", existing.number(),
                        "') is also ACTIVE, and netsimd's RemoteHold does not target a specific "
                        "caller. End or hold the other call on the device first."));
            }
        }
        req.mutable_remote_hold()->set_on_hold(true);
        return req;
    }

    if (matched.state() == ::netsim::cell::Call::ACTIVE) {
        return std::nullopt;
    }
    if (matched.state() == ::netsim::cell::Call::HOLDING) {
        for (const auto& existing : current_cell.active_calls()) {
            if (&existing != &matched && existing.state() == ::netsim::cell::Call::HOLDING) {
                return absl::FailedPreconditionError(absl::StrCat(
                        "Failed to resume call '", target.number, "': another call ('",
                        existing.number(),
                        "') is also HELD, and netsimd's RemoteHold does not target a specific "
                        "caller. End or resume the other call on the device first."));
            }
        }
        req.mutable_remote_hold()->set_on_hold(false);
        return req;
    }
    if (IsOutboundDialingOrAlerting(matched.state())) {
        for (const auto& existing : current_cell.active_calls()) {
            if (&existing != &matched && IsOutboundDialingOrAlerting(existing.state())) {
                return absl::FailedPreconditionError(absl::StrCat(
                        "Failed to answer outbound call '", target.number,
                        "': another outbound call ('", existing.number(),
                        "') is also dialing/alerting, and netsimd's RemoteAnswer does not target "
                        "a specific caller. End the other call first."));
            }
        }
        req.mutable_remote_answer();
        return req;
    }
    return absl::FailedPreconditionError(
            absl::StrCat("Failed to activate incoming call '", target.number,
                         "' from host: incoming calls must be answered on the Android device."));
}

absl::Status GuestRadioNotReadyError(const std::string_view operation,
                                     const std::string_view avd_name) {
    return absl::FailedPreconditionError(absl::StrCat(
            "Failed to execute ", operation, " for AVD '", avd_name,
            "': no cellular chip is registered in netsimd yet because the guest radio HAL is "
            "still initializing. Wait for the Android device to finish booting and retry."));
}

absl::Status VerifyCanTerminateVoiceCall(const ::netsim::cell::Cell& cell,
                                         const std::string_view number) {
    const auto reg = cell.voice_registration();
    if (reg != ::netsim::cell::RegistrationStatus::REGISTERED_HOME &&
        reg != ::netsim::cell::RegistrationStatus::ROAMING) {
        return absl::FailedPreconditionError(absl::StrCat(
                "Failed to create incoming call for '", number,
                "': voice_registration=", ::netsim::cell::RegistrationStatus_Name(reg),
                " (expected REGISTERED_HOME or ROAMING). Set cell_status_voice to HOME or "
                "ROAMING via setCellInfo and retry."));
    }
    return absl::OkStatus();
}

absl::Status VerifyCanTerminateSms(const ::netsim::cell::Cell& cell) {
    const auto reg = cell.voice_registration();
    if (reg != ::netsim::cell::RegistrationStatus::REGISTERED_HOME &&
        reg != ::netsim::cell::RegistrationStatus::ROAMING) {
        return absl::FailedPreconditionError(absl::StrCat(
                "Failed to deliver incoming SMS: voice_registration=",
                ::netsim::cell::RegistrationStatus_Name(reg),
                " (expected REGISTERED_HOME or ROAMING). Disable airplane mode on the Android "
                "device and retry."));
    }
    return absl::OkStatus();
}

std::optional<uint32_t> FindCellularChipInDevices(
        const ::netsim::frontend::ListDeviceResponse& resp, const std::string_view avd_name) {
    for (const auto& device : resp.devices()) {
        if (device.name() != avd_name) {
            continue;
        }
        for (const auto& chip : device.chips()) {
            if (chip.kind() == ::netsim::common::ChipKind::CELLULAR) {
                return chip.id();
            }
        }
    }
    return std::nullopt;
}

std::optional<uint32_t> FindCellularChipInCellList(const ::netsim::cell::ListCellsResponse& resp,
                                                   const std::string_view avd_name) {
    if (resp.cells_size() == 1 || (avd_name.empty() && resp.cells_size() > 0)) {
        return resp.cells(0).id();
    }
    return std::nullopt;
}

std::vector<Call> ExtractCallsFromCell(const ::netsim::cell::Cell& cell) {
    std::vector<Call> calls;
    calls.reserve(static_cast<size_t>(cell.active_calls_size()));
    for (const auto& active : cell.active_calls()) {
        calls.push_back(FromNetsimCall(active));
    }
    return calls;
}

absl::StatusOr<uint32_t> DiscoverCellularChipId(NetsimModemClient::Transport& transport,
                                                const std::string_view avd_name) {
    std::optional<uint32_t> discovered_id;
    bool try_cell_list_fallback = avd_name.empty();

    if (!avd_name.empty()) {
        ASSIGN_OR_RETURN(auto frontend_stub, transport.FrontendStub());
        ASSIGN_OR_RETURN(auto context, transport.NewContext(kDefaultRpcTimeout));
        const ::google::protobuf::Empty req;
        ::netsim::frontend::ListDeviceResponse resp;
        const absl::Status status =
                GrpcStatusToAbslStatus(frontend_stub->ListDevice(context.get(), req, &resp));
        if (absl::IsUnimplemented(status)) {
            try_cell_list_fallback = true;
        } else if (!status.ok()) {
            return status;
        } else {
            discovered_id = FindCellularChipInDevices(resp, avd_name);
        }
    }

    if (!discovered_id.has_value() && try_cell_list_fallback) {
        ASSIGN_OR_RETURN(auto cell_stub, transport.CellStub());
        ASSIGN_OR_RETURN(auto context, transport.NewContext(kDefaultRpcTimeout));
        const ::netsim::cell::ListCellsRequest req;
        ::netsim::cell::ListCellsResponse resp;
        RETURN_IF_ERROR(GrpcStatusToAbslStatus(cell_stub->List(context.get(), req, &resp)));
        discovered_id = FindCellularChipInCellList(resp, avd_name);
    }

    if (!discovered_id.has_value()) {
        return absl::NotFoundError(
                absl::StrCat("No cellular chip registered in netsimd for AVD '", avd_name, "'."));
    }
    return *discovered_id;
}

}  // namespace

NetsimModemClient::NetsimModemClient(std::string avd_name)
        : NetsimModemClient(std::move(avd_name), std::make_unique<GrpcNetsimTransport>()) {}

NetsimModemClient::NetsimModemClient(std::string avd_name, std::unique_ptr<Transport> transport)
        : avd_name_(std::move(avd_name))
        , transport_(std::move(transport))
        , cell_info_(DefaultCellInfo()) {}

NetsimModemClient::~NetsimModemClient() {
    CancelPendingCalls();
    // In-flight gRPC callbacks use `this`, and the context deleters use active_async_contexts_,
    // so returning before they finish would be a use-after-free. Wait without a deadline:
    // cancelled RPCs complete promptly, and the periodic warning surfaces a stalled callback
    // (or self-destruction from inside a callback) in the logs.
    while (!active_async_contexts_.WaitUntilLibraryIsClear(
            absl::ToChronoMilliseconds(kAsyncShutdownWarningInterval))) {
        LOG(WARNING) << "Still waiting for cancelled netsimd RPCs of AVD '" << avd_name_
                     << "' to finish before destroying NetsimModemClient. A ListCallsAsync "
                        "callback is either blocked or destroying the client from inside itself; "
                        "check which lock or call it waits on.";
    }
}

absl::Status NetsimModemClient::ExecuteAction(const uint32_t chip_id,
                                              ::netsim::cell::ExecuteCellRequest request) {
    request.set_id(chip_id);
    ASSIGN_OR_RETURN(auto stub, transport_->CellStub());
    ASSIGN_OR_RETURN(auto context, transport_->NewContext(kDefaultRpcTimeout));
    ::google::protobuf::Empty response;
    return GrpcStatusToAbslStatus(stub->Execute(context.get(), request, &response));
}

absl::StatusOr<::netsim::cell::Cell> NetsimModemClient::FetchCell(const uint32_t chip_id) {
    ASSIGN_OR_RETURN(auto stub, transport_->CellStub());
    ASSIGN_OR_RETURN(auto context, transport_->NewContext(kDefaultRpcTimeout));
    ::netsim::cell::GetCellRequest request;
    request.set_id(chip_id);
    ::netsim::cell::Cell response;
    RETURN_IF_ERROR(GrpcStatusToAbslStatus(stub->Get(context.get(), request, &response)));
    return response;
}

void NetsimModemClient::EvictCachedChipId(const uint32_t chip_id) {
    const absl::MutexLock lock(mutex_);
    if (cached_chip_id_ == chip_id) {
        cached_chip_id_ = std::nullopt;
        pending_cell_info_sync_ = true;
        ++cell_info_generation_;
    }
}

absl::Status NetsimModemClient::ApplyCellInfoActions(const uint32_t chip_id,
                                                     const CellInfo& cell_info) {
    if (cell_info.standard != CellStandard::UNKNOWN) {
        ::netsim::cell::ExecuteCellRequest req;
        req.mutable_set_network_technology()->set_tech(ToNetsimRadioTech(cell_info.standard));
        RETURN_IF_ERROR(ExecuteAction(chip_id, std::move(req)));
    }
    if (cell_info.voiceStatus != CellStatus::UNKNOWN) {
        ::netsim::cell::ExecuteCellRequest req;
        req.mutable_set_voice_registration()->set_status(
                ToNetsimRegistration(cell_info.voiceStatus));
        RETURN_IF_ERROR(ExecuteAction(chip_id, std::move(req)));
    }
    if (cell_info.dataStatus != CellStatus::UNKNOWN) {
        ::netsim::cell::ExecuteCellRequest req;
        req.mutable_set_data_registration()->set_status(ToNetsimRegistration(cell_info.dataStatus));
        RETURN_IF_ERROR(ExecuteAction(chip_id, std::move(req)));
    }
    if (cell_info.rssi.has_value()) {
        ::netsim::cell::ExecuteCellRequest req;
        req.mutable_set_signal_strength()->set_rssi(static_cast<uint32_t>(*cell_info.rssi));
        req.mutable_set_signal_strength()->set_ber(kUnknownBer);
        RETURN_IF_ERROR(ExecuteAction(chip_id, std::move(req)));
    } else if (cell_info.signalStrength.has_value()) {
        ::netsim::cell::ExecuteCellRequest req;
        req.mutable_set_signal_strength()->set_rssi(SignalLevelToRssi(*cell_info.signalStrength));
        req.mutable_set_signal_strength()->set_ber(kUnknownBer);
        RETURN_IF_ERROR(ExecuteAction(chip_id, std::move(req)));
    }
    if (cell_info.simStatus != SimStatus::UNKNOWN) {
        ::netsim::cell::ExecuteCellRequest req;
        req.mutable_set_sim_status()->set_state((cell_info.simStatus == SimStatus::NOT_PRESENT)
                                                        ? ::netsim::cell::SetSimStatus::ABSENT
                                                        : ::netsim::cell::SetSimStatus::PRESENT);
        RETURN_IF_ERROR(ExecuteAction(chip_id, std::move(req)));
    }
    return absl::OkStatus();
}

absl::StatusOr<NetsimModemClient::ResolvedChip> NetsimModemClient::ResolveCellularChipId() {
    const auto sync_not_in_progress = +[](const bool* in_progress) { return !*in_progress; };

    std::optional<uint32_t> discovered_id;
    bool from_cache = false;
    {
        const absl::MutexLock lock(mutex_);
        mutex_.Await(absl::Condition(sync_not_in_progress, &cell_info_sync_in_progress_));
        if (cached_chip_id_.has_value() && !pending_cell_info_sync_) {
            return ResolvedChip{.chip_id = *cached_chip_id_, .from_cache = true};
        }
        if (cached_chip_id_.has_value()) {
            discovered_id = *cached_chip_id_;
            from_cache = true;
        }
    }

    if (!discovered_id.has_value()) {
        ASSIGN_OR_RETURN(discovered_id, DiscoverCellularChipId(*transport_, avd_name_));
    }

    bool sync_needed = false;
    CellInfo pending_info;
    uint64_t sync_generation = 0;
    {
        const absl::MutexLock lock(mutex_);
        mutex_.Await(absl::Condition(sync_not_in_progress, &cell_info_sync_in_progress_));
        if (cached_chip_id_.has_value()) {
            discovered_id = *cached_chip_id_;
            from_cache = true;
        }
        if (pending_cell_info_sync_) {
            sync_needed = true;
            cell_info_sync_in_progress_ = true;
            pending_info = cell_info_;
            sync_generation = cell_info_generation_;
        } else if (!cached_chip_id_.has_value()) {
            cached_chip_id_ = *discovered_id;
        }
    }

    if (sync_needed) {
        absl::Status sync_status = ApplyCellInfoActions(*discovered_id, pending_info);
        if (absl::IsInternal(sync_status)) {
            const absl::Status probe_status = FetchCell(*discovered_id).status();
            if (absl::IsNotFound(probe_status)) {
                sync_status = probe_status;
            }
        }
        bool retry_stale_cached_chip = false;
        {
            const absl::MutexLock lock(mutex_);
            cell_info_sync_in_progress_ = false;
            if (!sync_status.ok()) {
                if (cached_chip_id_ == *discovered_id) {
                    cached_chip_id_ = std::nullopt;
                }
                pending_cell_info_sync_ = true;
                retry_stale_cached_chip = from_cache && absl::IsNotFound(sync_status);
                if (!retry_stale_cached_chip) {
                    return sync_status;
                }
            } else if (cell_info_generation_ == sync_generation) {
                pending_cell_info_sync_ = false;
                cached_chip_id_ = *discovered_id;
            } else {
                pending_cell_info_sync_ = true;
            }
        }
        if (retry_stale_cached_chip) {
            return ResolveCellularChipId();
        }
    }

    return ResolvedChip{.chip_id = *discovered_id, .from_cache = from_cache};
}

absl::Status NetsimModemClient::WithCellularChip(
        absl::FunctionRef<absl::Status(uint32_t)> action_fn) {
    const auto run_with_chip = [this, &action_fn](const uint32_t chip_id) -> absl::Status {
        absl::Status status = action_fn(chip_id);
        if (absl::IsInternal(status)) {
            // CellService::execute maps ChipError::ChipNotFound to grpc::StatusCode::INTERNAL,
            // whereas CellService::get returns NOT_FOUND. Probe FetchCell so stale or vanished
            // chip IDs translate to NOT_FOUND and evict cached_chip_id_ without masking genuine
            // INTERNAL errors on an active chip.
            const absl::Status probe_status = FetchCell(chip_id).status();
            if (absl::IsNotFound(probe_status)) {
                status = probe_status;
            }
        }
        if (absl::IsNotFound(status)) {
            EvictCachedChipId(chip_id);
        }
        return status;
    };

    ASSIGN_OR_RETURN(const ResolvedChip resolved, ResolveCellularChipId());
    const absl::Status first_status = run_with_chip(resolved.chip_id);
    if (!absl::IsNotFound(first_status) || !resolved.from_cache) {
        return first_status;
    }
    ASSIGN_OR_RETURN(const ResolvedChip re_resolved, ResolveCellularChipId());
    return run_with_chip(re_resolved.chip_id);
}

absl::StatusOr<CellInfo> NetsimModemClient::SetCellInfo(const CellInfo& cell_info) {
    CellInfo merged;
    {
        const absl::MutexLock lock(mutex_);
        cell_info_.MergeFrom(cell_info);
        merged = cell_info_;
        ++cell_info_generation_;
    }

    const absl::Status status = WithCellularChip([this, &merged](const uint32_t chip_id) {
        return ApplyCellInfoActions(chip_id, merged);
    });
    if (!status.ok()) {
        const absl::MutexLock lock(mutex_);
        cached_chip_id_ = std::nullopt;
        pending_cell_info_sync_ = true;
        ++cell_info_generation_;
        if (absl::IsNotFound(status)) {
            return merged;
        }
        return status;
    }
    return GetCellInfo();
}

absl::StatusOr<CellInfo> NetsimModemClient::GetCellInfo() {
    ::netsim::cell::Cell live_cell;
    const absl::Status status = WithCellularChip([this, &live_cell](const uint32_t chip_id) {
        ASSIGN_OR_RETURN(live_cell, FetchCell(chip_id));
        return absl::OkStatus();
    });

    const absl::MutexLock lock(mutex_);
    if (absl::IsNotFound(status)) {
        return cell_info_;
    }
    RETURN_IF_ERROR(status);

    CellInfo result = cell_info_;
    result.voiceStatus =
            FromNetsimRegistration(live_cell.voice_registration(), cell_info_.voiceStatus);
    result.dataStatus =
            FromNetsimRegistration(live_cell.data_registration(), cell_info_.dataStatus);
    result.signalStrength =
            IModemSimulatorClient::RssiToSignalStrength(static_cast<int32_t>(live_cell.rssi()));
    result.rssi = std::nullopt;
    cell_info_ = result;
    return result;
}

absl::StatusOr<Call> NetsimModemClient::CreateCall(const Call& call) {
    if (call.number.empty()) {
        return absl::InvalidArgumentError(
                "Failed to create incoming call: caller phone number is empty. Provide a "
                "non-empty phone number in Call.number.");
    }
    if (call.direction == CallDirection::OUTBOUND) {
        return absl::InvalidArgumentError(
                absl::StrCat("Failed to create call for '", call.number,
                             "': netsimd only supports host-injected incoming calls. Omit "
                             "Call.direction or specify CallDirection::INBOUND."));
    }

    const absl::MutexLock call_lock(call_mutex_);
    std::optional<absl::Status> domain_error;
    Call created_call;
    const absl::Status status = WithCellularChip(
            [this, &call, &domain_error, &created_call](const uint32_t chip_id) -> absl::Status {
                domain_error = std::nullopt;
                ASSIGN_OR_RETURN(const auto before, FetchCell(chip_id));
                // ModemService keys calls by caller number (matching
                // ModemSimulatorClient::CreateCall), whereas netsimd's CallService::ring() appends
                // duplicate caller numbers and returns OK. Holding/resuming an existing call goes
                // through UpdateCall (RemoteHold), and call waiting with a different caller number
                // is unaffected.
                if (FindActiveCall(before, call.number) != nullptr) {
                    return absl::AlreadyExistsError(absl::StrCat(
                            "Failed to create incoming call for '", call.number,
                            "': an active call with this caller is already in progress. Use "
                            "updateCall to change its state or deleteCall to end it first."));
                }
                RETURN_IF_ERROR(VerifyCanTerminateVoiceCall(before, call.number));

                ::netsim::cell::ExecuteCellRequest req;
                req.mutable_incoming_call()->set_number(call.number);
                const absl::Status exec_status = ExecuteAction(chip_id, std::move(req));
                if (absl::IsInternal(exec_status)) {
                    const absl::Status probe_status = FetchCell(chip_id).status();
                    if (!probe_status.ok()) {
                        return probe_status;
                    }
                }
                if (IsNetsimValidationFailure(exec_status)) {
                    domain_error = absl::InvalidArgumentError(absl::StrCat(
                            "Failed to create incoming call for '", call.number,
                            "': netsimd rejected the phone number format. Provide a dialable "
                            "phone number (optional leading '+' followed by digits, '*', or "
                            "'#')."));
                    return absl::OkStatus();
                }
                if (absl::IsInternal(exec_status)) {
                    domain_error = exec_status;
                    return absl::OkStatus();
                }
                RETURN_IF_ERROR(exec_status);

                ASSIGN_OR_RETURN(const auto after, FetchCell(chip_id));
                if (const auto* active = FindActiveCall(after, call.number); active != nullptr) {
                    created_call = FromNetsimCall(*active);
                    return absl::OkStatus();
                }
                RETURN_IF_ERROR(VerifyCanTerminateVoiceCall(after, call.number));
                domain_error = absl::FailedPreconditionError(absl::StrCat(
                        "Failed to create incoming call for '", call.number,
                        "': netsimd did not admit the call (guest radio power may be off or "
                        "active call capacity is reached). Disable airplane mode on the Android "
                        "device or end existing calls and retry."));
                return absl::OkStatus();
            });
    if (absl::IsNotFound(status)) {
        return GuestRadioNotReadyError("createCall", avd_name_);
    }
    RETURN_IF_ERROR(status);
    if (domain_error.has_value()) {
        return *domain_error;
    }
    return created_call;
}

absl::StatusOr<Call> NetsimModemClient::UpdateCall(const Call& call) {
    if (call.state == CallState::UNSPECIFIED) {
        return absl::InvalidArgumentError(
                "Failed to update call: call state is CallState::UNSPECIFIED (0). Specify "
                "CallState::ACTIVE or CallState::HELD.");
    }
    if (call.number.empty()) {
        return absl::InvalidArgumentError(
                "Failed to update call: caller phone number is empty. Provide a non-empty "
                "phone number in Call.number.");
    }
    if (call.state != CallState::ACTIVE && call.state != CallState::HELD) {
        return absl::InvalidArgumentError(
                absl::StrCat("Failed to update call for '", call.number, "': requested state ",
                             static_cast<int>(call.state),
                             " is not supported by netsimd. Specify ACTIVE or HELD."));
    }

    const absl::MutexLock call_lock(call_mutex_);
    std::optional<absl::Status> domain_error;
    Call updated_call;
    const absl::Status status = WithCellularChip(
            [this, &call, &domain_error, &updated_call](const uint32_t chip_id) -> absl::Status {
                domain_error = std::nullopt;
                ASSIGN_OR_RETURN(const auto current_cell, FetchCell(chip_id));
                const ::netsim::cell::Call* matched = nullptr;
                size_t match_count = 0;
                for (const auto& existing : current_cell.active_calls()) {
                    if (PhoneNumbersMatch(existing.number(), call.number)) {
                        matched = &existing;
                        ++match_count;
                    }
                }
                if (matched == nullptr) {
                    domain_error = absl::NotFoundError(absl::StrCat(
                            "Failed to update call for '", call.number,
                            "': no active call found for this caller. Use createCall to start a "
                            "call first or listCalls to inspect active calls."));
                    return absl::OkStatus();
                }
                if (match_count > 1) {
                    return absl::FailedPreconditionError(absl::StrCat(
                            "Failed to update call for '", call.number,
                            "': multiple active calls (", match_count,
                            ") share this phone number, and netsimd call actions cannot "
                            "disambiguate duplicate numbers. End or manage the duplicate call on "
                            "the Android device first."));
                }

                ASSIGN_OR_RETURN(auto req, BuildUpdateCallRequest(current_cell, *matched, call));
                if (!req.has_value()) {
                    updated_call = FromNetsimCall(*matched);
                    return absl::OkStatus();
                }

                RETURN_IF_ERROR(ExecuteAction(chip_id, std::move(*req)));

                ASSIGN_OR_RETURN(const auto after, FetchCell(chip_id));
                const ::netsim::cell::Call* after_call = FindActiveCall(after, matched->number());
                if (after_call == nullptr) {
                    return absl::AbortedError(absl::StrCat(
                            "Failed to update call for '", call.number,
                            "': call was ended before the state transition completed."));
                }
                updated_call = FromNetsimCall(*after_call);
                if (updated_call.state != call.state) {
                    return absl::AbortedError(absl::StrCat(
                            "Failed to update call for '", call.number,
                            "': netsimd did not transition the call to the requested state."));
                }
                return absl::OkStatus();
            });
    if (absl::IsNotFound(status)) {
        return GuestRadioNotReadyError("updateCall", avd_name_);
    }
    RETURN_IF_ERROR(status);
    if (domain_error.has_value()) {
        return *domain_error;
    }
    return updated_call;
}

absl::Status NetsimModemClient::DeleteCall(const Call& call) {
    if (call.number.empty()) {
        return absl::InvalidArgumentError(
                "Failed to delete call: caller phone number is empty. Provide a non-empty "
                "phone number in Call.number.");
    }

    const absl::MutexLock call_lock(call_mutex_);
    std::optional<absl::Status> domain_error;
    const absl::Status status = WithCellularChip([this, &call, &domain_error](
                                                         const uint32_t chip_id) -> absl::Status {
        domain_error = std::nullopt;
        ASSIGN_OR_RETURN(const auto current_cell, FetchCell(chip_id));
        const ::netsim::cell::Call* matched = nullptr;
        size_t before_match_count = 0;
        int max_priority = 0;
        for (const auto& existing : current_cell.active_calls()) {
            const int priority = HangupBucketPriority(existing.state());
            max_priority = std::max(max_priority, priority);
            if (PhoneNumbersMatch(existing.number(), call.number)) {
                ++before_match_count;
                if (matched == nullptr || priority > HangupBucketPriority(matched->state())) {
                    matched = &existing;
                }
            }
        }
        if (matched == nullptr) {
            domain_error = absl::NotFoundError(
                    absl::StrCat("Failed to delete call for '", call.number,
                                 "': no active call found for this caller. Use listCalls to "
                                 "inspect active calls."));
            return absl::OkStatus();
        }

        // TODO(b/585574729): Delegate call-state validation and status mapping to netsimd once
        // ExecuteCellRequest's EndCall/RemoteHold/RemoteAnswer target a specific call/number and
        // CellService::execute returns granular gRPC status codes instead of OK/INTERNAL.
        const int target_priority = HangupBucketPriority(matched->state());
        if (target_priority == 0) {
            return absl::FailedPreconditionError(absl::StrCat(
                    "Failed to delete call for '", call.number,
                    "': call state in netsimd is UNKNOWN, so EndCall would not hang it up. "
                    "End the call on the Android device or retry once its state updates."));
        }
        for (const auto& existing : current_cell.active_calls()) {
            if (&existing != matched && HangupBucketPriority(existing.state()) == max_priority) {
                const bool same_bucket = (target_priority == max_priority);
                return absl::FailedPreconditionError(absl::StrCat(
                        "Failed to delete call for '", call.number,
                        "': netsimd's EndCall hangs up the highest-priority active call bucket "
                        "without caller targeting and would also drop call '",
                        existing.number(), "'. ",
                        same_bucket
                                ? std::string("netsimd cannot end these two calls individually "
                                              "from the host; end one on the Android device "
                                              "first.")
                                : absl::StrCat("End call '", existing.number(),
                                               "' first before deleting '", call.number, "'.")));
            }
        }

        ::netsim::cell::ExecuteCellRequest req;
        req.mutable_end_call();
        RETURN_IF_ERROR(ExecuteAction(chip_id, std::move(req)));

        ASSIGN_OR_RETURN(const auto after_cell, FetchCell(chip_id));
        size_t after_match_count = 0;
        for (const auto& remaining : after_cell.active_calls()) {
            if (PhoneNumbersMatch(remaining.number(), call.number)) {
                ++after_match_count;
            }
        }
        if (after_match_count >= before_match_count) {
            return absl::AbortedError(absl::StrCat(
                    "Failed to delete call for '", call.number,
                    "': call remained active after EndCall (a concurrent higher-priority call "
                    "may have absorbed the hangup). Retry deleteCall after inspecting listCalls."));
        }
        return absl::OkStatus();
    });
    if (absl::IsNotFound(status)) {
        return GuestRadioNotReadyError("deleteCall", avd_name_);
    }
    RETURN_IF_ERROR(status);
    if (domain_error.has_value()) {
        return *domain_error;
    }
    return absl::OkStatus();
}

absl::StatusOr<std::vector<Call>> NetsimModemClient::ListCalls() {
    std::optional<uint32_t> chip_id;
    {
        const absl::MutexLock lock(mutex_);
        chip_id = cached_chip_id_;
    }

    absl::StatusOr<::netsim::cell::Cell> live_cell;
    if (chip_id.has_value()) {
        live_cell = FetchCell(*chip_id);
        if (absl::IsNotFound(live_cell.status())) {
            EvictCachedChipId(*chip_id);
            chip_id = std::nullopt;
        } else if (!live_cell.ok()) {
            return live_cell.status();
        }
    }

    if (!chip_id.has_value()) {
        const absl::StatusOr<uint32_t> discovered = DiscoverCellularChipId(*transport_, avd_name_);
        if (absl::IsNotFound(discovered.status())) {
            return std::vector<Call>{};
        }
        RETURN_IF_ERROR(discovered.status());
        live_cell = FetchCell(*discovered);
        if (absl::IsNotFound(live_cell.status())) {
            return std::vector<Call>{};
        }
        RETURN_IF_ERROR(live_cell.status());
        {
            const absl::MutexLock lock(mutex_);
            if (!cached_chip_id_.has_value() && !cell_info_sync_in_progress_) {
                cached_chip_id_ = *discovered;
            }
        }
    }

    return ExtractCallsFromCell(*live_cell);
}

template <typename Response, typename StubInterfaceT, typename Request>
void NetsimModemClient::InvokeAsync(
        absl::StatusOr<std::unique_ptr<StubInterfaceT>> stub, const Request& request,
        void (StubInterfaceT::async_interface::*async_method)(::grpc::ClientContext*,
                                                              const Request*, Response*,
                                                              ::grpc::ClientUnaryReactor*),
        absl::AnyInvocable<void(absl::StatusOr<Response>) &&> callback) {
    if (!stub.ok()) {
        std::move(callback)(stub.status());
        return;
    }
    auto raw_context = transport_->NewContext(kDefaultRpcTimeout);
    if (!raw_context.ok()) {
        std::move(callback)(raw_context.status());
        return;
    }
    if (*raw_context == nullptr) {
        std::move(callback)(absl::InternalError(
                "Failed to execute async netsimd RPC: Transport::NewContext() returned a null "
                "ClientContext."));
        return;
    }
    std::shared_ptr<::grpc::ClientContext> context;
    bool cancelled = false;
    {
        const absl::MutexLock lock(mutex_);
        cancelled = async_calls_cancelled_;
        if (!cancelled) {
            context = active_async_contexts_.Acquire(*std::move(raw_context));
        }
    }
    if (cancelled) {
        // Invoked after releasing mutex_: the callback takes caller locks (such as
        // ModemServiceImpl::calls_mutex_) and may call back into this client.
        std::move(callback)(absl::CancelledError(
                "Failed to execute async netsimd RPC: CancelPendingCalls() cancelled all "
                "asynchronous calls because the client is shutting down."));
        return;
    }
    ::SimpleClientUnaryCall(
            *std::move(stub), std::move(context), request, async_method,
            [cb = std::move(callback)](const ::grpc::Status& status, Response&& resp) mutable {
                const absl::Status absl_status = GrpcStatusToAbslStatus(status);
                if (!absl_status.ok()) {
                    std::move(cb)(absl_status);
                    return;
                }
                std::move(cb)(std::move(resp));
            });
}

void NetsimModemClient::ListCallsAsync(ListCallsCallback callback) {
    std::optional<uint32_t> chip_id;
    {
        const absl::MutexLock lock(mutex_);
        chip_id = cached_chip_id_;
    }
    if (!chip_id.has_value()) {
        DiscoverAndFetchCallsAsync(std::move(callback));
        return;
    }
    const uint32_t cached_id = *chip_id;
    FetchCellAsync(cached_id, [this, cached_id, cb = std::move(callback)](
                                      absl::StatusOr<::netsim::cell::Cell> live_cell) mutable {
        if (absl::IsNotFound(live_cell.status())) {
            EvictCachedChipId(cached_id);
            DiscoverAndFetchCallsAsync(std::move(cb));
            return;
        }
        if (!live_cell.ok()) {
            std::move(cb)(live_cell.status());
            return;
        }
        std::move(cb)(ExtractCallsFromCell(*live_cell));
    });
}

void NetsimModemClient::DiscoverAndFetchCallsAsync(ListCallsCallback callback) {
    if (avd_name_.empty()) {
        ListCellsForCallsAsync(std::move(callback));
        return;
    }
    InvokeAsync<::netsim::frontend::ListDeviceResponse>(
            transport_->FrontendStub(), ::google::protobuf::Empty{},
            &::netsim::frontend::FrontendService::StubInterface::async_interface::ListDevice,
            [this, cb = std::move(callback)](
                    absl::StatusOr<::netsim::frontend::ListDeviceResponse> resp) mutable {
                if (absl::IsUnimplemented(resp.status())) {
                    ListCellsForCallsAsync(std::move(cb));
                    return;
                }
                if (!resp.ok()) {
                    std::move(cb)(resp.status());
                    return;
                }
                const auto id = FindCellularChipInDevices(*resp, avd_name_);
                if (!id.has_value()) {
                    std::move(cb)(std::vector<Call>{});
                    return;
                }
                FinalFetchAndCacheAsync(*id, std::move(cb));
            });
}

void NetsimModemClient::ListCellsForCallsAsync(ListCallsCallback callback) {
    InvokeAsync<::netsim::cell::ListCellsResponse>(
            transport_->CellStub(), ::netsim::cell::ListCellsRequest{},
            &::netsim::cell::CellService::StubInterface::async_interface::List,
            [this, cb = std::move(callback)](
                    absl::StatusOr<::netsim::cell::ListCellsResponse> resp) mutable {
                if (!resp.ok()) {
                    std::move(cb)(resp.status());
                    return;
                }
                const auto id = FindCellularChipInCellList(*resp, avd_name_);
                if (!id.has_value()) {
                    std::move(cb)(std::vector<Call>{});
                    return;
                }
                FinalFetchAndCacheAsync(*id, std::move(cb));
            });
}

void NetsimModemClient::FinalFetchAndCacheAsync(const uint32_t chip_id,
                                                ListCallsCallback callback) {
    FetchCellAsync(chip_id, [this, chip_id, final_cb = std::move(callback)](
                                    absl::StatusOr<::netsim::cell::Cell> live_cell) mutable {
        if (absl::IsNotFound(live_cell.status())) {
            std::move(final_cb)(std::vector<Call>{});
            return;
        }
        if (!live_cell.ok()) {
            std::move(final_cb)(live_cell.status());
            return;
        }
        {
            const absl::MutexLock lock(mutex_);
            if (!cached_chip_id_.has_value() && !cell_info_sync_in_progress_) {
                cached_chip_id_ = chip_id;
            }
        }
        std::move(final_cb)(ExtractCallsFromCell(*live_cell));
    });
}

void NetsimModemClient::FetchCellAsync(
        const uint32_t chip_id,
        absl::AnyInvocable<void(absl::StatusOr<::netsim::cell::Cell>) &&> callback) {
    ::netsim::cell::GetCellRequest request;
    request.set_id(chip_id);
    InvokeAsync<::netsim::cell::Cell>(
            transport_->CellStub(), request,
            &::netsim::cell::CellService::StubInterface::async_interface::Get, std::move(callback));
}

void NetsimModemClient::CancelPendingCalls() {
    {
        // Sticky, and set before cancelling: InvokeAsync() registers its context under mutex_, so
        // every RPC is either cancelled below or never started. Without the flag, later hops of
        // a discovery chain would start uncancelled RPCs and run into their deadlines.
        const absl::MutexLock lock(mutex_);
        async_calls_cancelled_ = true;
    }
    active_async_contexts_.ForEach([](::grpc::ClientContext* context) { context->TryCancel(); });
}

absl::Status NetsimModemClient::ReceiveSmsUtf8(const std::string_view sender,
                                               const std::string_view message) {
    if (sender.empty()) {
        return absl::InvalidArgumentError(
                "Failed to deliver SMS: sender address is empty. Provide a non-empty sender phone "
                "number or alphanumeric address.");
    }
    std::optional<absl::Status> domain_error;
    const absl::Status status = WithCellularChip(
            [this, sender, message, &domain_error](const uint32_t chip_id) -> absl::Status {
                domain_error = std::nullopt;
                ASSIGN_OR_RETURN(const auto cell, FetchCell(chip_id));
                RETURN_IF_ERROR(VerifyCanTerminateSms(cell));
                ::netsim::cell::ExecuteCellRequest req;
                auto* sms = req.mutable_receive_sms();
                sms->set_sender(std::string(sender));
                sms->set_text(std::string(message));
                const absl::Status exec_status = ExecuteAction(chip_id, std::move(req));
                if (absl::IsInternal(exec_status)) {
                    const absl::Status probe_status = FetchCell(chip_id).status();
                    if (!probe_status.ok()) {
                        return probe_status;
                    }
                }
                if (IsNetsimValidationFailure(exec_status)) {
                    domain_error = absl::InvalidArgumentError(absl::StrCat(
                            "Failed to deliver SMS from '", sender,
                            "': netsimd rejected the sender address format (",
                            exec_status.message(),
                            "). Provide a non-empty sender containing only ASCII letters, digits, "
                            "'+', '-', spaces, or parentheses."));
                    return absl::OkStatus();
                }
                if (absl::IsInternal(exec_status)) {
                    domain_error = exec_status;
                    return absl::OkStatus();
                }
                return exec_status;
            });
    if (absl::IsNotFound(status)) {
        return GuestRadioNotReadyError("receiveSms", avd_name_);
    }
    RETURN_IF_ERROR(status);
    if (domain_error.has_value()) {
        return *domain_error;
    }
    return absl::OkStatus();
}

absl::Status NetsimModemClient::ReceiveSmsEncoded(std::vector<uint8_t> binary) {
    if (binary.empty()) {
        return absl::InvalidArgumentError(
                "Failed to deliver encoded SMS PDU: PDU payload is empty. Provide a valid 3GPP TS "
                "23.040 SMS-DELIVER PDU prefixed by the SMSC length byte.");
    }
    const size_t sca_len = binary.front();
    if (1U + sca_len >= binary.size()) {
        return absl::InvalidArgumentError(
                absl::StrCat("Failed to deliver encoded SMS PDU: SMSC header length byte (",
                             sca_len, ") leaves 0 TPDU bytes in a ", binary.size(),
                             "-byte payload. Prefix raw TPDUs with '00' for the default SMSC."));
    }

    const std::string hex_pdu = absl::AsciiStrToUpper(::goldfish::parsing::BinToHex(binary));
    const absl::Status status = WithCellularChip([this, &hex_pdu](const uint32_t chip_id) {
        ASSIGN_OR_RETURN(const auto cell, FetchCell(chip_id));
        RETURN_IF_ERROR(VerifyCanTerminateSms(cell));
        ::netsim::cell::ExecuteCellRequest req;
        req.mutable_receive_pdu()->set_pdu(hex_pdu);
        return ExecuteAction(chip_id, std::move(req));
    });
    if (absl::IsNotFound(status)) {
        return GuestRadioNotReadyError("receiveSms", avd_name_);
    }
    return status;
}

absl::Status NetsimModemClient::UpdateClock() {
    // Netsim's cellular modem manages guest NITZ time synchronization automatically;
    // SetNetworkTimezone is unimplemented on netsimd's CellService.
    return absl::OkStatus();
}

}  // namespace goldfish::netsim
