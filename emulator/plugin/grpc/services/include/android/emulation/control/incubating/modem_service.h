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
#pragma once

#include <grpcpp/grpcpp.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

#include "absl/base/thread_annotations.h"
#include "absl/status/statusor.h"
#include "absl/synchronization/mutex.h"
#include "absl/time/time.h"

#include "android/emulation/control/grpc_event_stream_support.h"
#include "goldfish/async/event_loop.h"
#include "goldfish/eventing/event_sources.h"
#include "goldfish/modem_simulator/i_modem_simulator_client.h"
#include "modem_service.grpc.pb.h"

namespace android {
namespace emulation {
namespace control {
namespace incubating {

using ModemServiceBase = Modem::WithCallbackMethod_receivePhoneEvents<Modem::Service>;

class ModemServiceImpl final : public ModemServiceBase {
  public:
    struct PhoneCallsChanged {};
    using PhoneEventSource = ::android::base::eventing::CallbackEventSource<PhoneCallsChanged>;

    static constexpr absl::Duration kDefaultPollInterval = absl::Milliseconds(250);

    explicit ModemServiceImpl(
            std::unique_ptr<::goldfish::modem_simulator::IModemSimulatorClient> client,
            ::goldfish::async::EventLoop* event_loop,
            absl::Duration poll_interval = kDefaultPollInterval);
    ~ModemServiceImpl() override ABSL_LOCKS_EXCLUDED(calls_mutex_);

    ::grpc::Status setCellInfo(::grpc::ServerContext* context, const CellInfo* request,
                               CellInfo* response) override;
    ::grpc::Status getCellInfo(::grpc::ServerContext* context,
                               const ::google::protobuf::Empty* request,
                               CellInfo* response) override;
    ::grpc::Status createCall(::grpc::ServerContext* context, const Call* request,
                              Call* response) override ABSL_LOCKS_EXCLUDED(calls_mutex_);
    ::grpc::Status updateCall(::grpc::ServerContext* context, const Call* request,
                              Call* response) override ABSL_LOCKS_EXCLUDED(calls_mutex_);
    ::grpc::Status deleteCall(::grpc::ServerContext* context, const Call* request,
                              ::google::protobuf::Empty* response) override
            ABSL_LOCKS_EXCLUDED(calls_mutex_);
    ::grpc::Status listCalls(::grpc::ServerContext* context,
                             const ::google::protobuf::Empty* request,
                             ActiveCalls* response) override ABSL_LOCKS_EXCLUDED(calls_mutex_);
    ::grpc::Status receiveSms(::grpc::ServerContext* context, const SmsMessage* request,
                              ::google::protobuf::Empty* response) override;
    ::grpc::Status updateClock(::grpc::ServerContext* context,
                               const ::google::protobuf::Empty* request,
                               ::google::protobuf::Empty* response) override;
    ::grpc::ServerWriteReactor<PhoneEvent>* receivePhoneEvents(
            ::grpc::CallbackServerContext* context,
            const ::google::protobuf::Empty* request) override ABSL_LOCKS_EXCLUDED(calls_mutex_);

    template <typename Reactor = ::grpc::ServerWriteReactor<PhoneEvent>>
    using PhoneEventWriter =
            ::android::emulation::control::UniqueStateStreamWriter<PhoneEvent, PhoneCallsChanged,
                                                                   PhoneEventSource, 0, 0, Reactor>;

    template <typename Reactor = ::grpc::ServerWriteReactor<PhoneEvent>>
    auto* CreatePhoneEventWriter() ABSL_LOCKS_EXCLUDED(calls_mutex_) {
        RefreshCachedCallsAndNotify(/*notify=*/false);
        return new PhoneEventWriter<Reactor>(
                &phone_events_, [this](PhoneEvent* event) { PopulatePhoneEvent(event); });
    }

    size_t ActivePhoneEventSubscribersForTesting() const { return phone_events_.CallbackCount(); }

  private:
    void PopulatePhoneEvent(PhoneEvent* event) const ABSL_LOCKS_EXCLUDED(calls_mutex_);
    void RefreshCachedCallsAndNotify(bool notify) ABSL_LOCKS_EXCLUDED(calls_mutex_);
    bool PollCallsIfSubscribed() ABSL_LOCKS_EXCLUDED(calls_mutex_);
    void OnPollCallsCompleted(
            uint64_t epoch_before,
            absl::StatusOr<std::vector<::goldfish::modem_simulator::IModemSimulatorClient::Call>>
                    calls) ABSL_LOCKS_EXCLUDED(calls_mutex_);

    const std::unique_ptr<::goldfish::modem_simulator::IModemSimulatorClient> client_;
    mutable absl::Mutex calls_mutex_;
    std::vector<::goldfish::modem_simulator::IModemSimulatorClient::Call> cached_calls_
            ABSL_GUARDED_BY(calls_mutex_);
    uint64_t calls_epoch_ ABSL_GUARDED_BY(calls_mutex_) = 0;
    bool poll_in_flight_ ABSL_GUARDED_BY(calls_mutex_) = false;
    bool shutting_down_ ABSL_GUARDED_BY(calls_mutex_) = false;
    PhoneEventSource phone_events_;
    // Destroyed first so no timer callback runs while phone_events_ or client_ is torn down.
    ::goldfish::async::EventLoop::ScopedTimer poll_timer_;
};

}  // namespace incubating
}  // namespace control
}  // namespace emulation
}  // namespace android
