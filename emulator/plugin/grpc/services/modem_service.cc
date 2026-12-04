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
#include "android/emulation/control/incubating/modem_service.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <utility>
#include <vector>

#include "absl/cleanup/cleanup.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "absl/synchronization/mutex.h"
#include "absl/time/time.h"

#include "android/emulation/control/absl_status_translate.h"
#include "goldfish/parsing/hexbin.h"

namespace android {
namespace emulation {
namespace control {
namespace incubating {

using ::goldfish::parsing::HexToBin;
using ClientType = ::goldfish::modem_simulator::IModemSimulatorClient;

namespace {

constexpr size_t kMaxSmsTextBytes = 1024;
constexpr int kMaxCallCacheRefreshAttempts = 8;

bool CallsEqual(const std::vector<ClientType::Call>& lhs,
                const std::vector<ClientType::Call>& rhs) {
    return std::equal(lhs.begin(), lhs.end(), rhs.begin(), rhs.end(),
                      [](const ClientType::Call& a, const ClientType::Call& b) {
                          return a.number == b.number && a.direction == b.direction &&
                                 a.state == b.state;
                      });
}
ClientType::CellStandard ToClient(const CellInfo::CellStandard cell_standard) {
    switch (cell_standard) {
    case CellInfo::CELL_STANDARD_UNKNOWN:
        return ClientType::CellStandard::UNKNOWN;
    case CellInfo::CELL_STANDARD_GSM:
        return ClientType::CellStandard::GSM;
    case CellInfo::CELL_STANDARD_HSCSD:
        return ClientType::CellStandard::HSCSD;
    case CellInfo::CELL_STANDARD_GPRS:
        return ClientType::CellStandard::GPRS;
    case CellInfo::CELL_STANDARD_EDGE:
        return ClientType::CellStandard::EDGE;
    case CellInfo::CELL_STANDARD_UMTS:
        return ClientType::CellStandard::UMTS;
    case CellInfo::CELL_STANDARD_HSDPA:
        return ClientType::CellStandard::HSDPA;
    case CellInfo::CELL_STANDARD_LTE:
        return ClientType::CellStandard::LTE;
    case CellInfo::CELL_STANDARD_FULL:
        return ClientType::CellStandard::FULL;
    case CellInfo::CELL_STANDARD_5G:
        return ClientType::CellStandard::NR_5G;
    default:
        return ClientType::CellStandard::UNKNOWN;
    }
}

CellInfo::CellStandard ToProto(const ClientType::CellStandard cell_standard) {
    switch (cell_standard) {
    case ClientType::CellStandard::UNKNOWN:
        return CellInfo::CELL_STANDARD_UNKNOWN;
    case ClientType::CellStandard::GSM:
        return CellInfo::CELL_STANDARD_GSM;
    case ClientType::CellStandard::HSCSD:
        return CellInfo::CELL_STANDARD_HSCSD;
    case ClientType::CellStandard::GPRS:
        return CellInfo::CELL_STANDARD_GPRS;
    case ClientType::CellStandard::EDGE:
        return CellInfo::CELL_STANDARD_EDGE;
    case ClientType::CellStandard::UMTS:
        return CellInfo::CELL_STANDARD_UMTS;
    case ClientType::CellStandard::HSDPA:
        return CellInfo::CELL_STANDARD_HSDPA;
    case ClientType::CellStandard::LTE:
        return CellInfo::CELL_STANDARD_LTE;
    case ClientType::CellStandard::FULL:
        return CellInfo::CELL_STANDARD_FULL;
    case ClientType::CellStandard::NR_5G:
        return CellInfo::CELL_STANDARD_5G;
    default:
        return CellInfo::CELL_STANDARD_UNKNOWN;
    }
}

ClientType::CellStatus ToClient(const CellInfo::CellStatus status) {
    switch (status) {
    case CellInfo::CELL_STATUS_UNKNOWN:
        return ClientType::CellStatus::UNKNOWN;
    case CellInfo::CELL_STATUS_HOME:
        return ClientType::CellStatus::HOME;
    case CellInfo::CELL_STATUS_ROAMING:
        return ClientType::CellStatus::ROAMING;
    case CellInfo::CELL_STATUS_SEARCHING:
        return ClientType::CellStatus::SEARCHING;
    case CellInfo::CELL_STATUS_DENIED:
        return ClientType::CellStatus::DENIED;
    case CellInfo::CELL_STATUS_UNREGISTERED:
        return ClientType::CellStatus::UNREGISTERED;
    default:
        return ClientType::CellStatus::UNKNOWN;
    }
}

CellInfo::CellStatus ToProto(const ClientType::CellStatus status) {
    switch (status) {
    case ClientType::CellStatus::UNKNOWN:
        return CellInfo::CELL_STATUS_UNKNOWN;
    case ClientType::CellStatus::HOME:
        return CellInfo::CELL_STATUS_HOME;
    case ClientType::CellStatus::ROAMING:
        return CellInfo::CELL_STATUS_ROAMING;
    case ClientType::CellStatus::SEARCHING:
        return CellInfo::CELL_STATUS_SEARCHING;
    case ClientType::CellStatus::DENIED:
        return CellInfo::CELL_STATUS_DENIED;
    case ClientType::CellStatus::UNREGISTERED:
        return CellInfo::CELL_STATUS_UNREGISTERED;
    default:
        return CellInfo::CELL_STATUS_UNKNOWN;
    }
}

ClientType::MeterStatus ToClient(const CellInfo::CellMeterStatus status) {
    switch (status) {
    case CellInfo::CELL_METER_STATUS_UNKNOWN:
        return ClientType::MeterStatus::UNKNOWN;
    case CellInfo::CELL_METER_STATUS_METERED:
        return ClientType::MeterStatus::METERED;
    case CellInfo::CELL_METER_STATUS_TEMPORARILY_NOT_METERED:
        return ClientType::MeterStatus::TEMPORARILY_NOT_METERED;
    default:
        return ClientType::MeterStatus::UNKNOWN;
    }
}

CellInfo::CellMeterStatus ToProto(const ClientType::MeterStatus status) {
    switch (status) {
    case ClientType::MeterStatus::UNKNOWN:
        return CellInfo::CELL_METER_STATUS_UNKNOWN;
    case ClientType::MeterStatus::METERED:
        return CellInfo::CELL_METER_STATUS_METERED;
    case ClientType::MeterStatus::TEMPORARILY_NOT_METERED:
        return CellInfo::CELL_METER_STATUS_TEMPORARILY_NOT_METERED;
    default:
        return CellInfo::CELL_METER_STATUS_UNKNOWN;
    }
}

ClientType::SimStatus ToClient(const CellInfo::CellSimStatus status) {
    switch (status) {
    case CellInfo::CELL_SIM_STATUS_UNKNOWN:
        return ClientType::SimStatus::UNKNOWN;
    case CellInfo::CELL_SIM_STATUS_NOT_PRESENT:
        return ClientType::SimStatus::NOT_PRESENT;
    case CellInfo::CELL_SIM_STATUS_PRESENT:
        return ClientType::SimStatus::PRESENT;
    default:
        return ClientType::SimStatus::UNKNOWN;
    }
}

CellInfo::CellSimStatus ToProto(const ClientType::SimStatus status) {
    switch (status) {
    case ClientType::SimStatus::UNKNOWN:
        return CellInfo::CELL_SIM_STATUS_UNKNOWN;
    case ClientType::SimStatus::NOT_PRESENT:
        return CellInfo::CELL_SIM_STATUS_NOT_PRESENT;
    case ClientType::SimStatus::PRESENT:
        return CellInfo::CELL_SIM_STATUS_PRESENT;
    default:
        return CellInfo::CELL_SIM_STATUS_UNKNOWN;
    }
}

ClientType::SignalStrength ToClient(const CellSignalStrength::CellSignalLevel level) {
    switch (level) {
    case CellSignalStrength::SIGNAL_STRENGTH_NONE_OR_UNKNOWN:
        return ClientType::SignalStrength::NONE_OR_UNKNOWN;
    case CellSignalStrength::SIGNAL_STRENGTH_POOR:
        return ClientType::SignalStrength::POOR;
    case CellSignalStrength::SIGNAL_STRENGTH_MODERATE:
        return ClientType::SignalStrength::MODERATE;
    case CellSignalStrength::SIGNAL_STRENGTH_GOOD:
        return ClientType::SignalStrength::GOOD;
    case CellSignalStrength::SIGNAL_STRENGTH_GREAT:
        return ClientType::SignalStrength::GREAT;
    default:
        return ClientType::SignalStrength::NONE_OR_UNKNOWN;
    }
}

CellSignalStrength::CellSignalLevel ToProto(const ClientType::SignalStrength level) {
    switch (level) {
    case ClientType::SignalStrength::NONE_OR_UNKNOWN:
        return CellSignalStrength::SIGNAL_STRENGTH_NONE_OR_UNKNOWN;
    case ClientType::SignalStrength::POOR:
        return CellSignalStrength::SIGNAL_STRENGTH_POOR;
    case ClientType::SignalStrength::MODERATE:
        return CellSignalStrength::SIGNAL_STRENGTH_MODERATE;
    case ClientType::SignalStrength::GOOD:
        return CellSignalStrength::SIGNAL_STRENGTH_GOOD;
    case ClientType::SignalStrength::GREAT:
        return CellSignalStrength::SIGNAL_STRENGTH_GREAT;
    default:
        return CellSignalStrength::SIGNAL_STRENGTH_NONE_OR_UNKNOWN;
    }
}

ClientType::CallState ToClient(const Call::CallState state) {
    switch (state) {
    case Call::CALL_STATE_UNSPECIFIED:
        return ClientType::CallState::UNSPECIFIED;
    case Call::CALL_STATE_ACTIVE:
        return ClientType::CallState::ACTIVE;
    case Call::CALL_STATE_HELD:
        return ClientType::CallState::HELD;
    case Call::CALL_STATE_DIALING:
        return ClientType::CallState::DIALING;
    case Call::CALL_STATE_ALERTING:
        return ClientType::CallState::ALERTING;
    case Call::CALL_STATE_INCOMING:
        return ClientType::CallState::INCOMING;
    case Call::CALL_STATE_WAITING:
        return ClientType::CallState::WAITING;
    default:
        return ClientType::CallState::UNSPECIFIED;
    }
}

Call::CallState ToProto(const ClientType::CallState state) {
    switch (state) {
    case ClientType::CallState::UNSPECIFIED:
        return Call::CALL_STATE_UNSPECIFIED;
    case ClientType::CallState::ACTIVE:
        return Call::CALL_STATE_ACTIVE;
    case ClientType::CallState::HELD:
        return Call::CALL_STATE_HELD;
    case ClientType::CallState::DIALING:
        return Call::CALL_STATE_DIALING;
    case ClientType::CallState::ALERTING:
        return Call::CALL_STATE_ALERTING;
    case ClientType::CallState::INCOMING:
        return Call::CALL_STATE_INCOMING;
    case ClientType::CallState::WAITING:
        return Call::CALL_STATE_WAITING;
    default:
        return Call::CALL_STATE_UNSPECIFIED;
    }
}

ClientType::CallDirection ToClient(const Call::CallDirection direction) {
    switch (direction) {
    case Call::CALL_DIRECTION_UNSPECIFIED:
        return ClientType::CallDirection::UNSPECIFIED;
    case Call::CALL_DIRECTION_OUTBOUND:
        return ClientType::CallDirection::OUTBOUND;
    case Call::CALL_DIRECTION_INBOUND:
        return ClientType::CallDirection::INBOUND;
    default:
        return ClientType::CallDirection::UNSPECIFIED;
    }
}

Call::CallDirection ToProto(const ClientType::CallDirection direction) {
    switch (direction) {
    case ClientType::CallDirection::UNSPECIFIED:
        return Call::CALL_DIRECTION_UNSPECIFIED;
    case ClientType::CallDirection::OUTBOUND:
        return Call::CALL_DIRECTION_OUTBOUND;
    case ClientType::CallDirection::INBOUND:
        return Call::CALL_DIRECTION_INBOUND;
    default:
        return Call::CALL_DIRECTION_UNSPECIFIED;
    }
}

ClientType::CellInfo ToClient(const CellInfo& proto) {
    ClientType::CellInfo client;
    if (proto.has_cell_identity()) {
        if (proto.cell_identity().has_operatoralphalong()) {
            client.identity.operatorLong = proto.cell_identity().operatoralphalong().value();
        }
        if (proto.cell_identity().has_operatoralphashort()) {
            client.identity.operatorShort = proto.cell_identity().operatoralphashort().value();
        }
    }
    client.standard = ToClient(proto.cell_standard());
    client.voiceStatus = ToClient(proto.cell_status_voice());
    client.dataStatus = ToClient(proto.cell_status_data());

    if (proto.has_cell_signal_strength()) {
        if (proto.cell_signal_strength().has_level()) {
            client.signalStrength = ToClient(proto.cell_signal_strength().level());
        } else if (proto.cell_signal_strength().has_rssi()) {
            client.rssi = proto.cell_signal_strength().rssi();
        }
    }
    client.meterStatus = ToClient(proto.cell_meter_status());
    client.simStatus = ToClient(proto.sim_status());
    return client;
}

CellInfo ToProto(const ClientType::CellInfo& client) {
    CellInfo proto;
    if (client.identity.operatorLong.has_value()) {
        proto.mutable_cell_identity()->mutable_operatoralphalong()->set_value(
                *client.identity.operatorLong);
    }
    if (client.identity.operatorShort.has_value()) {
        proto.mutable_cell_identity()->mutable_operatoralphashort()->set_value(
                *client.identity.operatorShort);
    }
    proto.set_cell_standard(ToProto(client.standard));
    proto.set_cell_status_voice(ToProto(client.voiceStatus));
    proto.set_cell_status_data(ToProto(client.dataStatus));
    if (client.signalStrength.has_value()) {
        proto.mutable_cell_signal_strength()->set_level(ToProto(*client.signalStrength));
    } else if (client.rssi.has_value()) {
        proto.mutable_cell_signal_strength()->set_rssi(*client.rssi);
    }
    proto.set_cell_meter_status(ToProto(client.meterStatus));
    proto.set_sim_status(ToProto(client.simStatus));
    return proto;
}

ClientType::Call ToClient(const Call& proto) {
    return ClientType::Call{
        .number = proto.number(),
        .direction = ToClient(proto.direction()),
        .state = ToClient(proto.state()),
    };
}

Call ToProto(const ClientType::Call& client) {
    Call proto;
    proto.set_number(client.number);
    proto.set_direction(ToProto(client.direction));
    proto.set_state(ToProto(client.state));
    return proto;
}

template <typename ClientT, typename ProtoT>
::grpc::Status ToGrpcResponse(const absl::StatusOr<ClientT>& result, ProtoT* response) {
    if (!result.ok()) {
        return AbslStatusToGrpcStatus(result.status());
    }
    *response = ToProto(*result);
    return ::grpc::Status::OK;
}

}  // namespace

ModemServiceImpl::ModemServiceImpl(
        std::unique_ptr<::goldfish::modem_simulator::IModemSimulatorClient> client,
        ::goldfish::async::EventLoop* event_loop, const absl::Duration poll_interval)
        : client_(std::move(client)) {
    if (event_loop != nullptr && poll_interval > absl::ZeroDuration()) {
        poll_timer_ = event_loop->ScheduleRepeating([this]() { return PollCallsIfSubscribed(); },
                                                    poll_interval, poll_interval);
    }
}

ModemServiceImpl::~ModemServiceImpl() {
    {
        const absl::MutexLock lock(calls_mutex_);
        shutting_down_ = true;
    }
    poll_timer_.reset();
    // IModemSimulatorClient guarantees that the callback of a pending ListCallsAsync() still runs
    // exactly once after CancelPendingCalls(), so this wait ends when OnPollCallsCompleted() has.
    client_->CancelPendingCalls();
    const auto poll_done = +[](const bool* in_flight) { return !*in_flight; };
    const absl::MutexLock lock(calls_mutex_);
    calls_mutex_.Await(absl::Condition(poll_done, &poll_in_flight_));
}

::grpc::Status ModemServiceImpl::setCellInfo(::grpc::ServerContext* /*context*/,
                                             const CellInfo* request, CellInfo* response) {
    if (request->has_cell_signal_strength() && request->cell_signal_strength().has_rssi()) {
        const int32_t rssi = request->cell_signal_strength().rssi();
        const bool valid_rssi =
                (rssi >= ClientType::kMinAsuRssi && rssi <= ClientType::kMaxAsuRssi) ||
                rssi == ClientType::kUnknownAsuRssi;
        if (!valid_rssi) {
            return ::grpc::Status(
                    ::grpc::StatusCode::INVALID_ARGUMENT,
                    absl::StrCat("Failed to set cellular signal strength in setCellInfo: rssi is ",
                                 rssi,
                                 ", outside the 3GPP TS 27.007 valid range of 0..31 or 99 "
                                 "(unknown). Provide an rssi in 0..31 (or 99), or set 'level' "
                                 "instead."));
        }
    }
    return ToGrpcResponse(client_->SetCellInfo(ToClient(*request)), response);
}

::grpc::Status ModemServiceImpl::getCellInfo(::grpc::ServerContext* /*context*/,
                                             const ::google::protobuf::Empty* /*request*/,
                                             CellInfo* response) {
    return ToGrpcResponse(client_->GetCellInfo(), response);
}

::grpc::Status ModemServiceImpl::createCall(::grpc::ServerContext* /*context*/, const Call* request,
                                            Call* response) {
    {
        const absl::MutexLock lock(calls_mutex_);
        ++calls_epoch_;
    }
    const auto created = client_->CreateCall(ToClient(*request));
    {
        const absl::MutexLock lock(calls_mutex_);
        ++calls_epoch_;
    }
    if (!created.ok()) {
        return AbslStatusToGrpcStatus(created.status());
    }
    *response = ToProto(*created);
    RefreshCachedCallsAndNotify(/*notify=*/true);
    return ::grpc::Status::OK;
}

::grpc::Status ModemServiceImpl::updateCall(::grpc::ServerContext* /*context*/, const Call* request,
                                            Call* response) {
    {
        const absl::MutexLock lock(calls_mutex_);
        ++calls_epoch_;
    }
    const auto updated = client_->UpdateCall(ToClient(*request));
    {
        const absl::MutexLock lock(calls_mutex_);
        ++calls_epoch_;
    }
    if (!updated.ok()) {
        return AbslStatusToGrpcStatus(updated.status());
    }
    *response = ToProto(*updated);
    RefreshCachedCallsAndNotify(/*notify=*/true);
    return ::grpc::Status::OK;
}

::grpc::Status ModemServiceImpl::deleteCall(::grpc::ServerContext* /*context*/, const Call* request,
                                            ::google::protobuf::Empty* /*response*/) {
    {
        const absl::MutexLock lock(calls_mutex_);
        ++calls_epoch_;
    }
    const absl::Status status = client_->DeleteCall(ToClient(*request));
    {
        const absl::MutexLock lock(calls_mutex_);
        ++calls_epoch_;
    }
    if (!status.ok()) {
        return AbslStatusToGrpcStatus(status);
    }
    RefreshCachedCallsAndNotify(/*notify=*/true);
    return ::grpc::Status::OK;
}

::grpc::Status ModemServiceImpl::listCalls(::grpc::ServerContext* /*context*/,
                                           const ::google::protobuf::Empty* /*request*/,
                                           ActiveCalls* response) {
    uint64_t epoch_before = 0;
    {
        const absl::MutexLock lock(calls_mutex_);
        epoch_before = calls_epoch_;
    }
    const auto result = client_->ListCalls();
    if (!result.ok()) {
        return AbslStatusToGrpcStatus(result.status());
    }
    for (const auto& call : *result) {
        *response->add_calls() = ToProto(call);
    }
    bool changed = false;
    {
        const absl::MutexLock lock(calls_mutex_);
        if (calls_epoch_ == epoch_before && !CallsEqual(*result, cached_calls_)) {
            cached_calls_ = *result;
            ++calls_epoch_;
            changed = true;
        }
    }
    if (changed) {
        phone_events_.FireEvent(PhoneCallsChanged{});
    }
    return ::grpc::Status::OK;
}

::grpc::Status ModemServiceImpl::receiveSms(::grpc::ServerContext* /*context*/,
                                            const SmsMessage* request,
                                            ::google::protobuf::Empty* /*response*/) {
    absl::Status result;
    if (request->has_text()) {
        if (request->text().size() > kMaxSmsTextBytes) {
            return ::grpc::Status(
                    ::grpc::StatusCode::INVALID_ARGUMENT,
                    absl::StrCat("Failed to deliver SMS in receiveSms: 'text' length is ",
                                 request->text().size(), " bytes, exceeding the maximum of ",
                                 kMaxSmsTextBytes, " bytes. Shorten 'text' to at most ",
                                 kMaxSmsTextBytes, " UTF-8 bytes."));
        }
        result = client_->ReceiveSmsUtf8(request->number(), request->text());
    } else if (request->has_encodedmessage()) {
        auto binary = HexToBin(request->encodedmessage());
        if (!binary) {
            const size_t encoded_len = request->encodedmessage().size();
            if (encoded_len % 2U != 0U) {
                return ::grpc::Status(
                        ::grpc::StatusCode::INVALID_ARGUMENT,
                        absl::StrCat("Failed to parse 'encodedMessage' in receiveSms: length ",
                                     encoded_len,
                                     " is odd, but hex-encoded SMS PDUs require an even number of "
                                     "hexadecimal digits (2 per byte). Provide a valid hex-encoded "
                                     "SMS PDU in 'encodedMessage', or set 'text' instead."));
            }
            return ::grpc::Status(
                    ::grpc::StatusCode::INVALID_ARGUMENT,
                    absl::StrCat("Failed to parse 'encodedMessage' in receiveSms: value of length ",
                                 encoded_len,
                                 " contains non-hexadecimal characters (expected only 0-9, a-f, or "
                                 "A-F). Provide a valid hex-encoded SMS PDU in 'encodedMessage', "
                                 "or set 'text' instead."));
        }

        result = client_->ReceiveSmsEncoded(*std::move(binary));
    } else {
        return ::grpc::Status(
                ::grpc::StatusCode::INVALID_ARGUMENT,
                "Failed to deliver SMS in receiveSms: neither 'text' nor 'encodedMessage' is set "
                "in SmsMessage. Set 'text' (UTF-8 message body) or 'encodedMessage' (hex-encoded "
                "SMS PDU).");
    }

    return AbslStatusToGrpcStatus(result);
}

::grpc::Status ModemServiceImpl::updateClock(::grpc::ServerContext* /*context*/,
                                             const ::google::protobuf::Empty* /*request*/,
                                             ::google::protobuf::Empty* /*response*/) {
    return AbslStatusToGrpcStatus(client_->UpdateClock());
}

::grpc::ServerWriteReactor<PhoneEvent>* ModemServiceImpl::receivePhoneEvents(
        ::grpc::CallbackServerContext* /*context*/, const ::google::protobuf::Empty* /*request*/) {
    return CreatePhoneEventWriter();
}

void ModemServiceImpl::PopulatePhoneEvent(PhoneEvent* event) const {
    event->Clear();
    event->set_type(PhoneEvent::PHONE_EVENT_TYPE_ACTIVE);
    auto* active = event->mutable_active();
    const absl::MutexLock lock(calls_mutex_);
    for (const auto& call : cached_calls_) {
        *active->add_calls() = ToProto(call);
    }
}

void ModemServiceImpl::RefreshCachedCallsAndNotify(const bool notify) {
    for (int attempt = 0; attempt < kMaxCallCacheRefreshAttempts; ++attempt) {
        uint64_t epoch_before = 0;
        {
            const absl::MutexLock lock(calls_mutex_);
            epoch_before = calls_epoch_;
        }
        auto calls = client_->ListCalls();
        if (!calls.ok()) {
            return;
        }
        {
            const absl::MutexLock lock(calls_mutex_);
            if (calls_epoch_ == epoch_before) {
                cached_calls_ = *std::move(calls);
                ++calls_epoch_;
                break;
            }
        }
    }
    if (notify) {
        phone_events_.FireEvent(PhoneCallsChanged{});
    }
}

bool ModemServiceImpl::PollCallsIfSubscribed() {
    if (phone_events_.CallbackCount() == 0U) {
        return true;
    }
    uint64_t epoch_before = 0;
    {
        const absl::MutexLock lock(calls_mutex_);
        if (shutting_down_ || poll_in_flight_) {
            return true;
        }
        poll_in_flight_ = true;
        epoch_before = calls_epoch_;
    }
    client_->ListCallsAsync(
            [this, epoch_before](absl::StatusOr<std::vector<ClientType::Call>> calls) {
                OnPollCallsCompleted(epoch_before, std::move(calls));
            });
    return true;
}

void ModemServiceImpl::OnPollCallsCompleted(const uint64_t epoch_before,
                                            absl::StatusOr<std::vector<ClientType::Call>> calls) {
    const auto clear_in_flight = absl::MakeCleanup([this]() {
        const absl::MutexLock lock(calls_mutex_);
        poll_in_flight_ = false;
    });
    if (!calls.ok()) {
        return;
    }
    bool changed = false;
    {
        const absl::MutexLock lock(calls_mutex_);
        if (shutting_down_ || calls_epoch_ != epoch_before) {
            // Service is tearing down or a concurrent RPC mutation already refreshed cached_calls_
            // with newer state.
            return;
        }
        if (!CallsEqual(*calls, cached_calls_)) {
            cached_calls_ = *std::move(calls);
            ++calls_epoch_;
            changed = true;
        }
    }
    if (changed) {
        phone_events_.FireEvent(PhoneCallsChanged{});
    }
}

}  // namespace incubating
}  // namespace control
}  // namespace emulation
}  // namespace android
