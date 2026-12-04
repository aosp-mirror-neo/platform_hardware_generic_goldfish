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

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "absl/base/log_severity.h"
#include "absl/base/thread_annotations.h"
#include "absl/log/scoped_mock_log.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/synchronization/mutex.h"
#include "absl/synchronization/notification.h"
#include "absl/time/clock.h"
#include "absl/time/time.h"

#include "netsim/cell_mock.grpc.pb.h"
#include "netsim/common.pb.h"
#include "netsim/frontend_mock.grpc.pb.h"

namespace goldfish::netsim {
namespace {

using ::testing::_;
using ::testing::HasSubstr;
using ::testing::NiceMock;
using ::testing::Not;

using Call = ::goldfish::modem_simulator::IModemSimulatorClient::Call;
using CallDirection = ::goldfish::modem_simulator::IModemSimulatorClient::CallDirection;
using CallState = ::goldfish::modem_simulator::IModemSimulatorClient::CallState;
using CellInfo = ::goldfish::modem_simulator::IModemSimulatorClient::CellInfo;
using CellStandard = ::goldfish::modem_simulator::IModemSimulatorClient::CellStandard;
using CellStatus = ::goldfish::modem_simulator::IModemSimulatorClient::CellStatus;
using MeterStatus = ::goldfish::modem_simulator::IModemSimulatorClient::MeterStatus;
using SignalStrength = ::goldfish::modem_simulator::IModemSimulatorClient::SignalStrength;
using SimStatus = ::goldfish::modem_simulator::IModemSimulatorClient::SimStatus;

class FakeNetsimTransport final : public NetsimModemClient::Transport {
  public:
    using CellStubFactory = std::function<
            absl::StatusOr<std::unique_ptr<::netsim::cell::CellService::StubInterface>>()>;
    using FrontendStubFactory = std::function<
            absl::StatusOr<std::unique_ptr<::netsim::frontend::FrontendService::StubInterface>>()>;

    FakeNetsimTransport(CellStubFactory cell_factory, FrontendStubFactory frontend_factory)
            : cell_factory_(std::move(cell_factory))
            , frontend_factory_(std::move(frontend_factory)) {}

    absl::StatusOr<std::unique_ptr<::netsim::cell::CellService::StubInterface>> CellStub()
            override {
        return cell_factory_();
    }

    absl::StatusOr<std::unique_ptr<::netsim::frontend::FrontendService::StubInterface>>
    FrontendStub() override {
        return frontend_factory_();
    }

    absl::StatusOr<std::unique_ptr<::grpc::ClientContext>> NewContext(
            absl::Duration /*timeout*/) override {
        return std::make_unique<::grpc::ClientContext>();
    }

  private:
    CellStubFactory cell_factory_;
    FrontendStubFactory frontend_factory_;
};

// Shared stateful fake behind MockCellServiceStub / MockFrontendServiceStub per call.
struct FakeNetsimState {
    std::mutex mu;
    bool frontend_enabled = true;
    bool fail_next_execute = false;
    bool fail_next_execute_internal = false;
    bool fail_next_get = false;
    bool fail_next_list_device = false;
    bool skip_next_call_state_transition = false;
    bool drop_next_incoming_call = false;
    bool clear_calls_on_next_execute = false;
    bool disconnect_chip_on_next_execute = false;
    bool disconnect_chip_on_next_get = false;
    std::function<void()> on_execute;
    std::function<void()> on_list_device;
    size_t list_device_calls = 0;
    std::string avd_name = "Pixel_9_API_37";
    std::optional<uint32_t> registered_chip_id = 7;

    ::netsim::cell::Cell cell = [] {
        ::netsim::cell::Cell c;
        c.set_id(7);
        c.set_state("idle");
        c.set_rssi(20);
        c.set_ber(99);
        c.set_voice_registration(::netsim::cell::RegistrationStatus::REGISTERED_HOME);
        c.set_data_registration(::netsim::cell::RegistrationStatus::REGISTERED_HOME);
        return c;
    }();

    std::vector<::netsim::cell::ExecuteCellRequest> executed_requests;
};

bool IsValidCellActionPhoneNumber(const std::string_view number) {
    if (number.empty()) {
        return false;
    }
    return std::all_of(number.begin(), number.end(), [](const char ch) {
        return (ch >= '0' && ch <= '9') || ch == '+' || ch == '-' || ch == ' ' || ch == '(' ||
               ch == ')' || ch == '*' || ch == '#';
    });
}

bool IsValidSmsSender(const std::string_view sender) {
    if (sender.empty()) {
        return false;
    }
    return std::all_of(sender.begin(), sender.end(), [](const char ch) {
        return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
               (ch >= '0' && ch <= '9') || ch == '+' || ch == '-' || ch == ' ' || ch == '(' ||
               ch == ')';
    });
}

int FakeCallBucketPriority(const ::netsim::cell::Call::State state) {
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
    default:
        return 0;
    }
}

void ApplyFakeCellAction(FakeNetsimState& state, const ::netsim::cell::ExecuteCellRequest& req) {
    if (req.has_set_signal_strength()) {
        state.cell.set_rssi(req.set_signal_strength().rssi());
        return;
    }
    if (req.has_set_voice_registration()) {
        state.cell.set_voice_registration(req.set_voice_registration().status());
        return;
    }
    if (req.has_set_data_registration()) {
        state.cell.set_data_registration(req.set_data_registration().status());
        return;
    }
    if (req.has_incoming_call()) {
        if (state.drop_next_incoming_call) {
            state.drop_next_incoming_call = false;
            return;
        }
        const auto reg = state.cell.voice_registration();
        if (reg == ::netsim::cell::RegistrationStatus::REGISTERED_HOME ||
            reg == ::netsim::cell::RegistrationStatus::ROAMING) {
            const bool has_active = std::any_of(
                    state.cell.active_calls().begin(), state.cell.active_calls().end(),
                    [](const auto& c) { return c.state() == ::netsim::cell::Call::ACTIVE; });
            auto* added = state.cell.add_active_calls();
            added->set_number(req.incoming_call().number());
            added->set_direction(::netsim::cell::Call::MOBILE_TERMINATED);
            added->set_state(has_active ? ::netsim::cell::Call::WAITING
                                        : ::netsim::cell::Call::INCOMING);
        }
        return;
    }
    if (req.has_remote_hold()) {
        if (state.clear_calls_on_next_execute) {
            state.clear_calls_on_next_execute = false;
            state.cell.clear_active_calls();
            return;
        }
        if (state.skip_next_call_state_transition) {
            state.skip_next_call_state_transition = false;
            return;
        }
        const auto expected = req.remote_hold().on_hold() ? ::netsim::cell::Call::ACTIVE
                                                          : ::netsim::cell::Call::HOLDING;
        const auto next = req.remote_hold().on_hold() ? ::netsim::cell::Call::HOLDING
                                                      : ::netsim::cell::Call::ACTIVE;
        for (auto& active_call : *state.cell.mutable_active_calls()) {
            if (active_call.state() == expected) {
                active_call.set_state(next);
                break;
            }
        }
        return;
    }
    if (req.has_remote_answer()) {
        if (state.clear_calls_on_next_execute) {
            state.clear_calls_on_next_execute = false;
            state.cell.clear_active_calls();
            return;
        }
        if (state.skip_next_call_state_transition) {
            state.skip_next_call_state_transition = false;
            return;
        }
        for (auto& active_call : *state.cell.mutable_active_calls()) {
            if (active_call.state() == ::netsim::cell::Call::DIALING ||
                active_call.state() == ::netsim::cell::Call::ALERTING) {
                active_call.set_state(::netsim::cell::Call::ACTIVE);
                break;
            }
        }
        return;
    }
    if (req.has_end_call()) {
        if (state.skip_next_call_state_transition) {
            state.skip_next_call_state_transition = false;
            return;
        }
        int max_priority = 0;
        for (const auto& c : state.cell.active_calls()) {
            max_priority = std::max(max_priority, FakeCallBucketPriority(c.state()));
        }
        if (max_priority == 0) {
            return;
        }
        auto* calls = state.cell.mutable_active_calls();
        for (auto it = calls->begin(); it != calls->end();) {
            if (FakeCallBucketPriority(it->state()) == max_priority) {
                it = calls->erase(it);
            } else {
                ++it;
            }
        }
    }
}

std::unique_ptr<NetsimModemClient> MakeClientWithFakeState(
        const std::shared_ptr<FakeNetsimState>& state, std::string avd_name = "Pixel_9_API_37") {
    auto cell_factory = [state]()
            -> absl::StatusOr<std::unique_ptr<::netsim::cell::CellService::StubInterface>> {
        auto stub = std::make_unique<NiceMock<::netsim::cell::MockCellServiceStub>>();
        ON_CALL(*stub, Get(_, _, _))
                .WillByDefault([state](::grpc::ClientContext*,
                                       const ::netsim::cell::GetCellRequest& req,
                                       ::netsim::cell::Cell* resp) {
                    const std::lock_guard<std::mutex> lock(state->mu);
                    if (state->disconnect_chip_on_next_get) {
                        state->disconnect_chip_on_next_get = false;
                        state->registered_chip_id = std::nullopt;
                        return ::grpc::Status(::grpc::StatusCode::NOT_FOUND, "Cell not found");
                    }
                    if (state->fail_next_get) {
                        state->fail_next_get = false;
                        return ::grpc::Status(::grpc::StatusCode::UNAVAILABLE,
                                              "Transient netsimd Get failure");
                    }
                    if (!state->registered_chip_id.has_value() ||
                        req.id() != *state->registered_chip_id) {
                        return ::grpc::Status(::grpc::StatusCode::NOT_FOUND, "Cell not found");
                    }
                    *resp = state->cell;
                    resp->set_id(*state->registered_chip_id);
                    return ::grpc::Status::OK;
                });
        ON_CALL(*stub, List(_, _, _))
                .WillByDefault([state](::grpc::ClientContext*,
                                       const ::netsim::cell::ListCellsRequest&,
                                       ::netsim::cell::ListCellsResponse* resp) {
                    const std::lock_guard<std::mutex> lock(state->mu);
                    if (state->registered_chip_id.has_value()) {
                        auto* added = resp->add_cells();
                        *added = state->cell;
                        added->set_id(*state->registered_chip_id);
                    }
                    return ::grpc::Status::OK;
                });
        ON_CALL(*stub, Execute(_, _, _))
                .WillByDefault([state](::grpc::ClientContext*,
                                       const ::netsim::cell::ExecuteCellRequest& req,
                                       ::google::protobuf::Empty*) {
                    std::function<void()> hook;
                    {
                        const std::lock_guard<std::mutex> lock(state->mu);
                        if (state->on_execute) {
                            hook = std::move(state->on_execute);
                            state->on_execute = nullptr;
                        }
                    }
                    if (hook) {
                        hook();
                    }
                    const std::lock_guard<std::mutex> lock(state->mu);
                    if (state->disconnect_chip_on_next_execute) {
                        state->disconnect_chip_on_next_execute = false;
                        state->registered_chip_id = std::nullopt;
                        return ::grpc::Status(::grpc::StatusCode::INTERNAL,
                                              "Failed to execute action: Chip not found");
                    }
                    if (!state->registered_chip_id.has_value() ||
                        req.id() != *state->registered_chip_id) {
                        return ::grpc::Status(::grpc::StatusCode::INTERNAL,
                                              "Failed to execute action: Chip not found");
                    }
                    if (state->fail_next_execute) {
                        state->fail_next_execute = false;
                        return ::grpc::Status(::grpc::StatusCode::UNAVAILABLE,
                                              "Transient netsimd failure");
                    }
                    if (state->fail_next_execute_internal) {
                        state->fail_next_execute_internal = false;
                        return ::grpc::Status(::grpc::StatusCode::INTERNAL,
                                              "Internal netsimd actor failure");
                    }
                    if (req.has_incoming_call() &&
                        !IsValidCellActionPhoneNumber(req.incoming_call().number())) {
                        return ::grpc::Status(::grpc::StatusCode::INTERNAL,
                                              "Failed to execute action: Invalid phone number");
                    }
                    if (req.has_receive_sms() && !IsValidSmsSender(req.receive_sms().sender())) {
                        return ::grpc::Status(::grpc::StatusCode::INTERNAL,
                                              "Failed to execute action: Invalid sender address");
                    }
                    state->executed_requests.push_back(req);
                    ApplyFakeCellAction(*state, req);
                    return ::grpc::Status::OK;
                });
        return stub;
    };

    auto frontend_factory = [state]()
            -> absl::StatusOr<std::unique_ptr<::netsim::frontend::FrontendService::StubInterface>> {
        auto stub = std::make_unique<NiceMock<::netsim::frontend::MockFrontendServiceStub>>();
        ON_CALL(*stub, ListDevice(_, _, _))
                .WillByDefault([state](::grpc::ClientContext*, const ::google::protobuf::Empty&,
                                       ::netsim::frontend::ListDeviceResponse* resp) {
                    std::function<void()> hook;
                    {
                        const std::lock_guard<std::mutex> lock(state->mu);
                        ++state->list_device_calls;
                        if (state->fail_next_list_device) {
                            state->fail_next_list_device = false;
                            return ::grpc::Status(::grpc::StatusCode::UNAVAILABLE,
                                                  "Transient netsimd ListDevice failure");
                        }
                        if (!state->frontend_enabled) {
                            return ::grpc::Status(::grpc::StatusCode::UNIMPLEMENTED,
                                                  "Frontend disabled");
                        }
                        if (state->registered_chip_id.has_value()) {
                            auto* dev = resp->add_devices();
                            dev->set_id(1);
                            dev->set_name(state->avd_name);
                            auto* bt_chip = dev->add_chips();
                            bt_chip->set_id(2);
                            bt_chip->set_kind(::netsim::common::ChipKind::BLUETOOTH);
                            auto* cell_chip = dev->add_chips();
                            cell_chip->set_id(*state->registered_chip_id);
                            cell_chip->set_kind(::netsim::common::ChipKind::CELLULAR);
                        }
                        if (state->on_list_device) {
                            hook = std::move(state->on_list_device);
                            state->on_list_device = nullptr;
                        }
                    }
                    if (hook) {
                        hook();
                    }
                    return ::grpc::Status::OK;
                });
        return stub;
    };

    return std::make_unique<NetsimModemClient>(
            std::move(avd_name), std::make_unique<FakeNetsimTransport>(
                                         std::move(cell_factory), std::move(frontend_factory)));
}

TEST(NetsimModemClientTest, GetAndSetCellInfoRoundTripsAllSignalLevelsAndStatuses) {
    auto state = std::make_shared<FakeNetsimState>();
    auto client = MakeClientWithFakeState(state);

    auto initial = client->GetCellInfo();
    ASSERT_TRUE(initial.ok()) << initial.status();
    EXPECT_EQ(initial->voiceStatus, CellStatus::HOME);
    EXPECT_EQ(initial->dataStatus, CellStatus::HOME);
    EXPECT_EQ(initial->signalStrength, SignalStrength::GREAT);
    EXPECT_EQ(initial->standard, CellStandard::LTE);
    EXPECT_EQ(initial->meterStatus, MeterStatus::METERED);
    EXPECT_EQ(initial->simStatus, SimStatus::PRESENT);

    for (const SignalStrength level :
         {SignalStrength::NONE_OR_UNKNOWN, SignalStrength::POOR, SignalStrength::MODERATE,
          SignalStrength::GOOD, SignalStrength::GREAT}) {
        CellInfo req;
        req.standard = CellStandard::NR_5G;
        req.voiceStatus = CellStatus::ROAMING;
        req.dataStatus = CellStatus::SEARCHING;
        req.signalStrength = level;
        req.meterStatus = MeterStatus::TEMPORARILY_NOT_METERED;
        req.simStatus = SimStatus::PRESENT;
        req.identity.operatorLong = "测试_🚀_é";

        auto res = client->SetCellInfo(req);
        ASSERT_TRUE(res.ok()) << res.status();
        EXPECT_EQ(res->signalStrength, level);
        EXPECT_EQ(res->standard, CellStandard::NR_5G);
        EXPECT_EQ(res->voiceStatus, CellStatus::ROAMING);
        EXPECT_EQ(res->dataStatus, CellStatus::SEARCHING);
        EXPECT_EQ(res->meterStatus, MeterStatus::TEMPORARILY_NOT_METERED);
        EXPECT_EQ(res->identity.operatorLong, "测试_🚀_é");
    }

    // Verify we never triggered the SetOperator trap in netsimd.
    for (const auto& exec_req : state->executed_requests) {
        EXPECT_FALSE(exec_req.has_set_operator());
    }
}

TEST(NetsimModemClientTest, EarlyBootCachesCellInfoAndSyncsWhenChipRegisters) {
    auto state = std::make_shared<FakeNetsimState>();
    state->registered_chip_id = std::nullopt;  // Guest radio HAL has not opened vport yet.
    auto client = MakeClientWithFakeState(state);

    auto early_calls = client->ListCalls();
    ASSERT_TRUE(early_calls.ok()) << early_calls.status();
    EXPECT_TRUE(early_calls->empty());

    CellInfo early_update;
    early_update.voiceStatus = CellStatus::ROAMING;
    early_update.rssi = 15;
    auto updated = client->SetCellInfo(early_update);
    ASSERT_TRUE(updated.ok()) << updated.status();
    EXPECT_EQ(updated->voiceStatus, CellStatus::ROAMING);
    EXPECT_EQ(updated->signalStrength, SignalStrength::GOOD);
    EXPECT_EQ(updated->rssi, 15);

    // Now guest radio HAL attaches and registers chip ID 12, but initial sync fails transiently.
    state->registered_chip_id = 12;
    state->fail_next_execute = true;
    EXPECT_EQ(client->GetCellInfo().status().code(), absl::StatusCode::kUnavailable);

    // Next call must retry pending_cell_info_sync_ instead of stranding it behind cached_chip_id_.
    auto after_attach = client->GetCellInfo();
    ASSERT_TRUE(after_attach.ok()) << after_attach.status();
    EXPECT_EQ(after_attach->voiceStatus, CellStatus::ROAMING);
    EXPECT_EQ(after_attach->signalStrength, SignalStrength::GOOD);
    EXPECT_EQ(state->cell.rssi(), 15U);
    EXPECT_FALSE(state->executed_requests.empty());

    // Transient SetCellInfo failure while chip is already cached must also schedule resync.
    state->fail_next_execute = true;
    CellInfo cached_update;
    cached_update.standard = CellStandard::NR_5G;
    cached_update.voiceStatus = CellStatus::HOME;
    cached_update.simStatus = SimStatus::NOT_PRESENT;
    EXPECT_EQ(client->SetCellInfo(cached_update).status().code(), absl::StatusCode::kUnavailable);

    auto resynced = client->GetCellInfo();
    ASSERT_TRUE(resynced.ok()) << resynced.status();
    EXPECT_EQ(resynced->standard, CellStandard::NR_5G);
    EXPECT_EQ(resynced->voiceStatus, CellStatus::HOME);
    EXPECT_EQ(resynced->simStatus, SimStatus::NOT_PRESENT);
}

TEST(NetsimModemClientTest, ReResolvesChipIdOnSnapshotRestoreOrGuestReconnect) {
    auto state = std::make_shared<FakeNetsimState>();
    state->registered_chip_id = 7;
    auto client = MakeClientWithFakeState(state);

    CellInfo initial_update;
    initial_update.voiceStatus = CellStatus::ROAMING;
    ASSERT_TRUE(client->SetCellInfo(initial_update).ok());

    // Simulate snapshot restore / guest radio reconnect assigning chip ID 42 with reset defaults.
    state->registered_chip_id = 42;
    state->cell.set_voice_registration(::netsim::cell::RegistrationStatus::REGISTERED_HOME);
    CellInfo update;
    update.signalStrength = SignalStrength::MODERATE;
    auto res = client->SetCellInfo(update);
    ASSERT_TRUE(res.ok()) << res.status();
    EXPECT_EQ(res->voiceStatus, CellStatus::ROAMING);
    EXPECT_EQ(res->signalStrength, SignalStrength::MODERATE);
    EXPECT_EQ(state->cell.voice_registration(), ::netsim::cell::RegistrationStatus::ROAMING);
    EXPECT_EQ(state->cell.rssi(), 10U);
    ASSERT_FALSE(state->executed_requests.empty());
    EXPECT_EQ(state->executed_requests.back().id(), 42U);

    // Another reconnect assigning chip ID 99 also re-resolves and delivers SMS.
    state->registered_chip_id = 99;
    auto sms_res = client->ReceiveSmsUtf8("+1 (650) 555-1212", "测试_🚀_é");
    ASSERT_TRUE(sms_res.ok()) << sms_res;
    EXPECT_EQ(state->executed_requests.back().id(), 99U);
    EXPECT_TRUE(state->executed_requests.back().has_receive_sms());
    EXPECT_EQ(state->executed_requests.back().receive_sms().sender(), "+1 (650) 555-1212");
    EXPECT_EQ(state->executed_requests.back().receive_sms().text(), "测试_🚀_é");
}

TEST(NetsimModemClientTest, FallsBackToCellServiceListWhenFrontendDisabled) {
    auto state = std::make_shared<FakeNetsimState>();
    state->frontend_enabled = false;
    state->registered_chip_id = 9;
    auto client = MakeClientWithFakeState(state);

    auto info = client->GetCellInfo();
    ASSERT_TRUE(info.ok()) << info.status();
    EXPECT_EQ(info->voiceStatus, CellStatus::HOME);
}

TEST(NetsimModemClientTest, CallLifecycle) {
    auto state = std::make_shared<FakeNetsimState>();
    auto client = MakeClientWithFakeState(state);

    auto created = client->CreateCall(Call{.number = "+16505551234"});
    ASSERT_TRUE(created.ok()) << created.status();
    EXPECT_EQ(created->number, "+16505551234");
    EXPECT_EQ(created->direction, CallDirection::INBOUND);
    EXPECT_EQ(created->state, CallState::INCOMING);

    // Holding or answering while still INCOMING returns FailedPrecondition with guidance.
    auto hold_ringing =
            client->UpdateCall(Call{.number = "+16505551234", .state = CallState::HELD});
    ASSERT_FALSE(hold_ringing.ok());
    EXPECT_EQ(hold_ringing.status().code(), absl::StatusCode::kFailedPrecondition);
    EXPECT_THAT(std::string(hold_ringing.status().message()),
                HasSubstr("call is not in ACTIVE state yet"));

    auto answer_ringing =
            client->UpdateCall(Call{.number = "+16505551234", .state = CallState::ACTIVE});
    ASSERT_FALSE(answer_ringing.ok());
    EXPECT_EQ(answer_ringing.status().code(), absl::StatusCode::kFailedPrecondition);
    EXPECT_THAT(std::string(answer_ringing.status().message()),
                HasSubstr("incoming calls must be answered on the Android device"));

    // Guest answers call -> ACTIVE.
    state->cell.mutable_active_calls(0)->set_state(::netsim::cell::Call::ACTIVE);

    auto held = client->UpdateCall(Call{.number = "+16505551234", .state = CallState::HELD});
    ASSERT_TRUE(held.ok()) << held.status();
    EXPECT_EQ(held->state, CallState::HELD);

    auto resumed = client->UpdateCall(Call{.number = "+16505551234", .state = CallState::ACTIVE});
    ASSERT_TRUE(resumed.ok()) << resumed.status();
    EXPECT_EQ(resumed->state, CallState::ACTIVE);

    auto deleted = client->DeleteCall(Call{.number = "+16505551234"});
    ASSERT_TRUE(deleted.ok()) << deleted;
    auto listed = client->ListCalls();
    ASSERT_TRUE(listed.ok()) << listed.status();
    EXPECT_TRUE(listed->empty());

    // Outbound dialing call answered remotely via UpdateCall(ACTIVE).
    auto* outbound = state->cell.add_active_calls();
    outbound->set_number("+16505559999");
    outbound->set_direction(::netsim::cell::Call::MOBILE_ORIGINATED);
    outbound->set_state(::netsim::cell::Call::DIALING);

    auto answered = client->UpdateCall(Call{.number = "+16505559999", .state = CallState::ACTIVE});
    ASSERT_TRUE(answered.ok()) << answered.status();
    EXPECT_EQ(answered->direction, CallDirection::OUTBOUND);
    EXPECT_EQ(answered->state, CallState::ACTIVE);

    // Outbound alerting call answered remotely via UpdateCall(ACTIVE).
    state->cell.mutable_active_calls(0)->set_state(::netsim::cell::Call::ALERTING);
    auto answered_alerting =
            client->UpdateCall(Call{.number = "+16505559999", .state = CallState::ACTIVE});
    ASSERT_TRUE(answered_alerting.ok()) << answered_alerting.status();
    EXPECT_EQ(answered_alerting->direction, CallDirection::OUTBOUND);
    EXPECT_EQ(answered_alerting->state, CallState::ACTIVE);
}

TEST(NetsimModemClientTest, CallValidationAndMissingCallDoNotInvalidateChipCache) {
    auto state = std::make_shared<FakeNetsimState>();
    auto client = MakeClientWithFakeState(state);

    // Populate cached_chip_id_ via ListCalls.
    auto initial_list = client->ListCalls();
    ASSERT_TRUE(initial_list.ok()) << initial_list.status();
    EXPECT_TRUE(initial_list->empty());
    EXPECT_EQ(state->list_device_calls, 1U);
    state->executed_requests.clear();

    // Missing call lookup returns NotFound without evicting cached_chip_id_ or syncing CellInfo.
    const absl::Status missing_update =
            client->UpdateCall(Call{.number = "+16505550000", .state = CallState::ACTIVE}).status();
    EXPECT_EQ(missing_update.code(), absl::StatusCode::kNotFound);
    EXPECT_THAT(std::string(missing_update.message()),
                HasSubstr("no active call found for this caller"));
    const absl::Status missing_delete = client->DeleteCall(Call{.number = "+16505550000"});
    EXPECT_EQ(missing_delete.code(), absl::StatusCode::kNotFound);
    EXPECT_THAT(std::string(missing_delete.message()),
                HasSubstr("no active call found for this caller"));
    EXPECT_EQ(state->list_device_calls, 1U);
    EXPECT_TRUE(state->executed_requests.empty());

    // Input validation and netsimd phone-number rejection errors.
    const absl::Status empty_create = client->CreateCall(Call{.number = ""}).status();
    EXPECT_EQ(empty_create.code(), absl::StatusCode::kInvalidArgument);
    EXPECT_THAT(std::string(empty_create.message()), HasSubstr("phone number is empty"));

    const absl::Status invalid_chars = client->CreateCall(Call{.number = "123abc"}).status();
    EXPECT_EQ(invalid_chars.code(), absl::StatusCode::kInvalidArgument);
    EXPECT_THAT(std::string(invalid_chars.message()), HasSubstr("rejected the phone number"));

    auto formatted_number = client->CreateCall(Call{.number = "+1 (650) 555-1234"});
    ASSERT_TRUE(formatted_number.ok()) << formatted_number.status();
    EXPECT_EQ(formatted_number->number, "+1 (650) 555-1234");
    ASSERT_TRUE(client->DeleteCall(Call{.number = "+16505551234"}).ok());

    const absl::Status outbound_create =
            client->CreateCall(Call{.number = "+16505551234", .direction = CallDirection::OUTBOUND})
                    .status();
    EXPECT_EQ(outbound_create.code(), absl::StatusCode::kInvalidArgument);
    EXPECT_THAT(std::string(outbound_create.message()),
                HasSubstr("netsimd only supports host-injected incoming calls"));

    const absl::Status empty_update =
            client->UpdateCall(Call{.number = "", .state = CallState::ACTIVE}).status();
    EXPECT_EQ(empty_update.code(), absl::StatusCode::kInvalidArgument);
    EXPECT_THAT(std::string(empty_update.message()), HasSubstr("phone number is empty"));

    const absl::Status unspec_update =
            client->UpdateCall(Call{.number = "+16505551234", .state = CallState::UNSPECIFIED})
                    .status();
    EXPECT_EQ(unspec_update.code(), absl::StatusCode::kInvalidArgument);
    EXPECT_THAT(std::string(unspec_update.message()),
                HasSubstr("call state is CallState::UNSPECIFIED"));

    const absl::Status waiting_update =
            client->UpdateCall(Call{.number = "+16505551234", .state = CallState::WAITING}).status();
    EXPECT_EQ(waiting_update.code(), absl::StatusCode::kInvalidArgument);
    EXPECT_THAT(std::string(waiting_update.message()),
                HasSubstr("is not supported by netsimd. Specify ACTIVE or HELD"));

    const absl::Status empty_delete = client->DeleteCall(Call{.number = ""});
    EXPECT_EQ(empty_delete.code(), absl::StatusCode::kInvalidArgument);
    EXPECT_THAT(std::string(empty_delete.message()), HasSubstr("phone number is empty"));

    // Post-OK non-format drop (e.g. radio_power != Full or call capacity limit) returns
    // FailedPrecondition rather than blaming phone number formatting.
    state->drop_next_incoming_call = true;
    const absl::Status dropped_create = client->CreateCall(Call{.number = "+16505551234"}).status();
    EXPECT_EQ(dropped_create.code(), absl::StatusCode::kFailedPrecondition);
    EXPECT_THAT(std::string(dropped_create.message()), HasSubstr("netsimd did not admit the call"));

    // Post-OK voice_registration drop during ExecuteAction returns FailedPrecondition via
    // VerifyCanTerminateVoiceCall(after, call.number).
    state->on_execute = [&]() {
        state->cell.set_voice_registration(::netsim::cell::RegistrationStatus::NOT_REGISTERED);
    };
    const absl::Status unreg_after_create =
            client->CreateCall(Call{.number = "+16505551234"}).status();
    EXPECT_EQ(unreg_after_create.code(), absl::StatusCode::kFailedPrecondition);
    EXPECT_THAT(std::string(unreg_after_create.message()), HasSubstr("HOME or ROAMING"));
    state->cell.set_voice_registration(::netsim::cell::RegistrationStatus::REGISTERED_HOME);

    // Duplicate call returns AlreadyExists; second call while first is ACTIVE becomes WAITING.
    ASSERT_TRUE(client->CreateCall(Call{.number = "+16505550001"}).ok());
    const absl::Status dup_create = client->CreateCall(Call{.number = "+16505550001"}).status();
    EXPECT_EQ(dup_create.code(), absl::StatusCode::kAlreadyExists);
    EXPECT_THAT(std::string(dup_create.message()),
                HasSubstr("an active call with this caller is already in progress"));
    state->cell.mutable_active_calls(0)->set_state(::netsim::cell::Call::ACTIVE);
    auto waiting = client->CreateCall(Call{.number = "+16505550002"});
    ASSERT_TRUE(waiting.ok()) << waiting.status();
    EXPECT_EQ(waiting->state, CallState::WAITING);

    // UpdateCall(ACTIVE) on WAITING call returns FailedPrecondition with guidance.
    const absl::Status answer_waiting =
            client->UpdateCall(Call{.number = "+16505550002", .state = CallState::ACTIVE}).status();
    EXPECT_EQ(answer_waiting.code(), absl::StatusCode::kFailedPrecondition);
    EXPECT_THAT(std::string(answer_waiting.message()),
                HasSubstr("incoming calls must be answered on the Android device"));
    EXPECT_EQ(state->list_device_calls, 1U);
}

TEST(NetsimModemClientTest, CallRpcBehaviorWhenNoCellularChipOrPendingCellInfoSync) {
    auto state = std::make_shared<FakeNetsimState>();
    state->registered_chip_id = std::nullopt;
    auto client = MakeClientWithFakeState(state);

    CellInfo pending_info;
    pending_info.voiceStatus = CellStatus::ROAMING;
    ASSERT_TRUE(client->SetCellInfo(pending_info).ok());

    const absl::Status no_chip_create = client->CreateCall(Call{.number = "+16505550003"}).status();
    EXPECT_EQ(no_chip_create.code(), absl::StatusCode::kFailedPrecondition);
    EXPECT_THAT(std::string(no_chip_create.message()),
                HasSubstr("no cellular chip is registered in netsimd"));

    const absl::Status no_chip_update =
            client->UpdateCall(Call{.number = "+16505550001", .state = CallState::HELD}).status();
    EXPECT_EQ(no_chip_update.code(), absl::StatusCode::kFailedPrecondition);
    EXPECT_THAT(std::string(no_chip_update.message()),
                HasSubstr("no cellular chip is registered in netsimd"));

    const absl::Status no_chip_delete = client->DeleteCall(Call{.number = "+16505550001"});
    EXPECT_EQ(no_chip_delete.code(), absl::StatusCode::kFailedPrecondition);
    EXPECT_THAT(std::string(no_chip_delete.message()),
                HasSubstr("no cellular chip is registered in netsimd"));

    auto no_chip_calls = client->ListCalls();
    ASSERT_TRUE(no_chip_calls.ok()) << no_chip_calls.status();
    EXPECT_TRUE(no_chip_calls->empty());

    // If FetchCell fails after discovery in ListCalls (both transient Unavailable and NotFound),
    // cached_chip_id_ is NOT populated and the next call re-runs discovery.
    state->registered_chip_id = 7;
    state->list_device_calls = 0;
    state->fail_next_get = true;
    EXPECT_EQ(client->ListCalls().status().code(), absl::StatusCode::kUnavailable);
    EXPECT_EQ(state->list_device_calls, 1U);

    state->disconnect_chip_on_next_get = true;
    auto vanished_calls = client->ListCalls();
    ASSERT_TRUE(vanished_calls.ok()) << vanished_calls.status();
    EXPECT_TRUE(vanished_calls->empty());
    EXPECT_EQ(state->list_device_calls, 2U);

    // Once a cellular chip registers and FetchCell succeeds, read-only ListCalls caches chip ID
    // without triggering ApplyCellInfoActions.
    state->registered_chip_id = 7;
    auto empty_calls = client->ListCalls();
    ASSERT_TRUE(empty_calls.ok()) << empty_calls.status();
    EXPECT_TRUE(empty_calls->empty());
    EXPECT_EQ(state->list_device_calls, 3U);
    EXPECT_TRUE(state->executed_requests.empty());

    state->fail_next_get = true;
    EXPECT_EQ(client->ListCalls().status().code(), absl::StatusCode::kUnavailable);
    EXPECT_EQ(state->list_device_calls, 3U);
    EXPECT_TRUE(state->executed_requests.empty());

    // Subsequent mutating CreateCall still applies the pending ROAMING CellInfo sync.
    auto roaming_call = client->CreateCall(Call{.number = "+16505550004"});
    ASSERT_TRUE(roaming_call.ok()) << roaming_call.status();
    EXPECT_EQ(state->cell.voice_registration(), ::netsim::cell::RegistrationStatus::ROAMING);
}

TEST(NetsimModemClientTest, UpdateCallAndDeleteCallEdgeCases) {
    auto state = std::make_shared<FakeNetsimState>();
    auto client = MakeClientWithFakeState(state);

    // Two ACTIVE calls block RemoteHold(true); idempotent ACTIVE->ACTIVE does not execute RPC.
    ASSERT_TRUE(client->CreateCall(Call{.number = "+16505550001"}).ok());
    ASSERT_TRUE(client->CreateCall(Call{.number = "+16505550002"}).ok());
    state->cell.mutable_active_calls(0)->set_state(::netsim::cell::Call::ACTIVE);
    state->cell.mutable_active_calls(1)->set_state(::netsim::cell::Call::ACTIVE);
    state->executed_requests.clear();

    auto noop_active =
            client->UpdateCall(Call{.number = "+16505550001", .state = CallState::ACTIVE});
    ASSERT_TRUE(noop_active.ok()) << noop_active.status();
    EXPECT_TRUE(state->executed_requests.empty());

    const absl::Status hold_conflict =
            client->UpdateCall(Call{.number = "+16505550001", .state = CallState::HELD}).status();
    EXPECT_EQ(hold_conflict.code(), absl::StatusCode::kFailedPrecondition);
    EXPECT_THAT(std::string(hold_conflict.message()), HasSubstr("is also ACTIVE"));

    // Two HOLDING calls block RemoteHold(false); idempotent HELD->HELD does not execute RPC.
    state->cell.mutable_active_calls(0)->set_state(::netsim::cell::Call::HOLDING);
    state->cell.mutable_active_calls(1)->set_state(::netsim::cell::Call::HOLDING);
    auto noop_held = client->UpdateCall(Call{.number = "+16505550001", .state = CallState::HELD});
    ASSERT_TRUE(noop_held.ok()) << noop_held.status();
    EXPECT_TRUE(state->executed_requests.empty());

    const absl::Status resume_conflict =
            client->UpdateCall(Call{.number = "+16505550001", .state = CallState::ACTIVE}).status();
    EXPECT_EQ(resume_conflict.code(), absl::StatusCode::kFailedPrecondition);
    EXPECT_THAT(std::string(resume_conflict.message()), HasSubstr("is also HELD"));

    // Two outbound DIALING/ALERTING calls block RemoteAnswer.
    state->cell.mutable_active_calls(0)->set_direction(::netsim::cell::Call::MOBILE_ORIGINATED);
    state->cell.mutable_active_calls(0)->set_state(::netsim::cell::Call::DIALING);
    state->cell.mutable_active_calls(1)->set_direction(::netsim::cell::Call::MOBILE_ORIGINATED);
    state->cell.mutable_active_calls(1)->set_state(::netsim::cell::Call::ALERTING);
    const absl::Status answer_conflict =
            client->UpdateCall(Call{.number = "+16505550001", .state = CallState::ACTIVE}).status();
    EXPECT_EQ(answer_conflict.code(), absl::StatusCode::kFailedPrecondition);
    EXPECT_THAT(std::string(answer_conflict.message()), HasSubstr("is also dialing/alerting"));

    // Post-action AbortedError when netsimd fails to transition the call state.
    state->cell.mutable_active_calls(0)->set_state(::netsim::cell::Call::HOLDING);
    state->skip_next_call_state_transition = true;
    const absl::Status did_not_transition =
            client->UpdateCall(Call{.number = "+16505550002", .state = CallState::ACTIVE}).status();
    EXPECT_EQ(did_not_transition.code(), absl::StatusCode::kAborted);
    EXPECT_THAT(std::string(did_not_transition.message()),
                HasSubstr("netsimd did not transition the call to the requested state"));

    // Post-action AbortedError when the call vanishes before the post-action FetchCell.
    state->clear_calls_on_next_execute = true;
    const absl::Status vanished_after_action =
            client->UpdateCall(Call{.number = "+16505550002", .state = CallState::ACTIVE}).status();
    EXPECT_EQ(vanished_after_action.code(), absl::StatusCode::kAborted);
    EXPECT_THAT(std::string(vanished_after_action.message()),
                HasSubstr("call was ended before the state transition completed"));

    // Post-action AbortedError in DeleteCall when a concurrent higher-priority call arrives
    // during EndCall and absorbs the hangup, leaving the targeted call active.
    auto* held_target = state->cell.add_active_calls();
    held_target->set_number("+16505550009");
    held_target->set_state(::netsim::cell::Call::HOLDING);
    state->on_execute = [&]() {
        auto* concurrent_dialing = state->cell.add_active_calls();
        concurrent_dialing->set_number("+16505559999");
        concurrent_dialing->set_state(::netsim::cell::Call::DIALING);
    };
    const absl::Status absorbed_delete = client->DeleteCall(Call{.number = "+16505550009"});
    EXPECT_EQ(absorbed_delete.code(), absl::StatusCode::kAborted);
    EXPECT_THAT(std::string(absorbed_delete.message()), HasSubstr("remained active after EndCall"));
    state->cell.clear_active_calls();

    // Re-populate a call in Call::UNKNOWN: both UpdateCall and DeleteCall return FailedPrecondition.
    auto* unknown_call = state->cell.add_active_calls();
    unknown_call->set_number("+16505550001");
    unknown_call->set_state(::netsim::cell::Call::UNKNOWN);
    const absl::Status update_unknown =
            client->UpdateCall(Call{.number = "+16505550001", .state = CallState::ACTIVE}).status();
    EXPECT_EQ(update_unknown.code(), absl::StatusCode::kFailedPrecondition);
    EXPECT_THAT(std::string(update_unknown.message()),
                HasSubstr("call state in netsimd is UNKNOWN"));

    const absl::Status delete_unknown = client->DeleteCall(Call{.number = "+16505550001"});
    EXPECT_EQ(delete_unknown.code(), absl::StatusCode::kFailedPrecondition);
    EXPECT_THAT(std::string(delete_unknown.message()),
                HasSubstr("call state in netsimd is UNKNOWN"));
}

TEST(NetsimModemClientTest, CreateCallWhenUnregisteredReturnsFailedPrecondition) {
    auto state = std::make_shared<FakeNetsimState>();
    state->cell.set_voice_registration(::netsim::cell::RegistrationStatus::NOT_REGISTERED);
    auto client = MakeClientWithFakeState(state);

    auto created = client->CreateCall(Call{.number = "+16505551234"});
    ASSERT_FALSE(created.ok());
    EXPECT_EQ(created.status().code(), absl::StatusCode::kFailedPrecondition);
    EXPECT_THAT(std::string(created.status().message()), HasSubstr("HOME or ROAMING"));
}

TEST(NetsimModemClientTest, DeleteCallRejectsConflictingHigherPriorityCall) {
    auto state = std::make_shared<FakeNetsimState>();
    auto client = MakeClientWithFakeState(state);

    ASSERT_TRUE(client->CreateCall(Call{.number = "+16505550001"}).ok());
    state->cell.mutable_active_calls(0)->set_state(::netsim::cell::Call::HOLDING);

    ASSERT_TRUE(client->CreateCall(Call{.number = "+16505550002"}).ok());
    state->cell.mutable_active_calls(1)->set_state(::netsim::cell::Call::ACTIVE);

    // Deleting the held call while another call is ACTIVE would drop +16505550002 in netsimd.
    const absl::Status conflict = client->DeleteCall(Call{.number = "+16505550001"});
    EXPECT_EQ(conflict.code(), absl::StatusCode::kFailedPrecondition);
    EXPECT_THAT(std::string(conflict.message()), HasSubstr("End call '+16505550002' first"));
    EXPECT_THAT(std::string(conflict.message()), Not(HasSubstr("updateCall")));

    // DIALING and ALERTING also have higher hangup priority than HOLDING/INCOMING.
    state->cell.mutable_active_calls(1)->set_state(::netsim::cell::Call::DIALING);
    const absl::Status dialing_conflict = client->DeleteCall(Call{.number = "+16505550001"});
    EXPECT_EQ(dialing_conflict.code(), absl::StatusCode::kFailedPrecondition);
    EXPECT_THAT(std::string(dialing_conflict.message()),
                HasSubstr("End call '+16505550002' first"));

    state->cell.mutable_active_calls(1)->set_state(::netsim::cell::Call::ALERTING);
    const absl::Status alerting_conflict = client->DeleteCall(Call{.number = "+16505550001"});
    EXPECT_EQ(alerting_conflict.code(), absl::StatusCode::kFailedPrecondition);
    EXPECT_THAT(std::string(alerting_conflict.message()),
                HasSubstr("End call '+16505550002' first"));

    state->cell.mutable_active_calls(1)->set_state(::netsim::cell::Call::ACTIVE);
    auto still_two = client->ListCalls();
    ASSERT_TRUE(still_two.ok()) << still_two.status();
    ASSERT_EQ(still_two->size(), 2U);
    EXPECT_EQ((*still_two)[0].number, "+16505550001");
    EXPECT_EQ((*still_two)[0].state, CallState::HELD);
    EXPECT_EQ((*still_two)[1].number, "+16505550002");
    EXPECT_EQ((*still_two)[1].state, CallState::ACTIVE);

    // Deleting the highest-priority ACTIVE call succeeds and preserves the held call.
    ASSERT_TRUE(client->DeleteCall(Call{.number = "+16505550002"}).ok());
    auto after_active_hangup = client->ListCalls();
    ASSERT_TRUE(after_active_hangup.ok()) << after_active_hangup.status();
    ASSERT_EQ(after_active_hangup->size(), 1U);
    EXPECT_EQ(after_active_hangup->front().number, "+16505550001");
    EXPECT_EQ(after_active_hangup->front().state, CallState::HELD);

    ASSERT_TRUE(client->DeleteCall(Call{.number = "+16505550001"}).ok());
    auto empty = client->ListCalls();
    ASSERT_TRUE(empty.ok()) << empty.status();
    EXPECT_TRUE(empty->empty());

    // Two unanswered INCOMING calls share the same priority bucket; host cannot end just one.
    ASSERT_TRUE(client->CreateCall(Call{.number = "+16505550003"}).ok());
    ASSERT_TRUE(client->CreateCall(Call{.number = "+16505550004"}).ok());
    const absl::Status same_bucket = client->DeleteCall(Call{.number = "+16505550003"});
    EXPECT_EQ(same_bucket.code(), absl::StatusCode::kFailedPrecondition);
    EXPECT_THAT(std::string(same_bucket.message()),
                HasSubstr("cannot end these two calls individually"));
    state->cell.clear_active_calls();

    // Duplicate-number calls [HOLDING, ACTIVE] sharing "+16505550001":
    // UpdateCall rejects ambiguous duplicate numbers with FailedPrecondition, while DeleteCall
    // selects the highest-priority match (ACTIVE) first and then deletes HOLDING on the next call.
    auto* dup_held = state->cell.add_active_calls();
    dup_held->set_number("+16505550001");
    dup_held->set_direction(::netsim::cell::Call::MOBILE_ORIGINATED);
    dup_held->set_state(::netsim::cell::Call::HOLDING);
    auto* dup_active = state->cell.add_active_calls();
    dup_active->set_number("+16505550001");
    dup_active->set_direction(::netsim::cell::Call::MOBILE_TERMINATED);
    dup_active->set_state(::netsim::cell::Call::ACTIVE);

    const absl::Status dup_update =
            client->UpdateCall(Call{.number = "+16505550001", .state = CallState::ACTIVE}).status();
    EXPECT_EQ(dup_update.code(), absl::StatusCode::kFailedPrecondition);
    EXPECT_THAT(std::string(dup_update.message()), HasSubstr("share this phone number"));

    ASSERT_TRUE(client->DeleteCall(Call{.number = "+16505550001"}).ok());
    auto after_first_dup_delete = client->ListCalls();
    ASSERT_TRUE(after_first_dup_delete.ok()) << after_first_dup_delete.status();
    ASSERT_EQ(after_first_dup_delete->size(), 1U);
    EXPECT_EQ(after_first_dup_delete->front().state, CallState::HELD);

    ASSERT_TRUE(client->DeleteCall(Call{.number = "+16505550001"}).ok());
    auto after_second_dup_delete = client->ListCalls();
    ASSERT_TRUE(after_second_dup_delete.ok()) << after_second_dup_delete.status();
    EXPECT_TRUE(after_second_dup_delete->empty());

    // Duplicate-number calls in the same priority bucket [ACTIVE, DIALING] still fail because
    // EndCall would drop both calls at once.
    auto* same_bucket_dup1 = state->cell.add_active_calls();
    same_bucket_dup1->set_number("+16505550001");
    same_bucket_dup1->set_state(::netsim::cell::Call::ACTIVE);
    auto* same_bucket_dup2 = state->cell.add_active_calls();
    same_bucket_dup2->set_number("+16505550001");
    same_bucket_dup2->set_state(::netsim::cell::Call::DIALING);
    const absl::Status same_bucket_dup = client->DeleteCall(Call{.number = "+16505550001"});
    EXPECT_EQ(same_bucket_dup.code(), absl::StatusCode::kFailedPrecondition);
    EXPECT_THAT(std::string(same_bucket_dup.message()),
                HasSubstr("cannot end these two calls individually"));
}

TEST(NetsimModemClientTest, ListCallsMapsAllCallStatesAndDirections) {
    auto state = std::make_shared<FakeNetsimState>();
    auto client = MakeClientWithFakeState(state);

    struct TestCase {
        std::string number;
        ::netsim::cell::Call::Direction netsim_dir;
        ::netsim::cell::Call::State netsim_state;
        CallDirection expected_dir;
        CallState expected_state;
    };
    const std::vector<TestCase> cases = {
        {"+16505550101", ::netsim::cell::Call::MOBILE_ORIGINATED, ::netsim::cell::Call::ACTIVE,
         CallDirection::OUTBOUND, CallState::ACTIVE},
        {"+16505550102", ::netsim::cell::Call::MOBILE_TERMINATED, ::netsim::cell::Call::HOLDING,
         CallDirection::INBOUND, CallState::HELD},
        {"+16505550103", ::netsim::cell::Call::MOBILE_ORIGINATED, ::netsim::cell::Call::DIALING,
         CallDirection::OUTBOUND, CallState::DIALING},
        {"+16505550104", ::netsim::cell::Call::MOBILE_ORIGINATED, ::netsim::cell::Call::ALERTING,
         CallDirection::OUTBOUND, CallState::ALERTING},
        {"+16505550105", ::netsim::cell::Call::MOBILE_TERMINATED, ::netsim::cell::Call::INCOMING,
         CallDirection::INBOUND, CallState::INCOMING},
        {"+16505550106", ::netsim::cell::Call::MOBILE_TERMINATED, ::netsim::cell::Call::WAITING,
         CallDirection::INBOUND, CallState::WAITING},
        {"+16505550107", ::netsim::cell::Call::DIR_UNKNOWN, ::netsim::cell::Call::UNKNOWN,
         CallDirection::UNSPECIFIED, CallState::UNSPECIFIED},
    };

    for (const auto& tc : cases) {
        auto* c = state->cell.add_active_calls();
        c->set_number(tc.number);
        c->set_direction(tc.netsim_dir);
        c->set_state(tc.netsim_state);
    }

    auto listed = client->ListCalls();
    ASSERT_TRUE(listed.ok()) << listed.status();
    ASSERT_EQ(listed->size(), cases.size());
    for (size_t i = 0; i < cases.size(); ++i) {
        EXPECT_EQ((*listed)[i].number, cases[i].number);
        EXPECT_EQ((*listed)[i].direction, cases[i].expected_dir);
        EXPECT_EQ((*listed)[i].state, cases[i].expected_state);
    }
}

TEST(NetsimModemClientTest, CallRpcTransportFailuresAndStaleChipEviction) {
    auto state = std::make_shared<FakeNetsimState>();
    state->registered_chip_id = 7;
    auto client = MakeClientWithFakeState(state);

    // 1. DiscoverCellularChipId transport UnavailableError propagates on all call RPCs.
    state->fail_next_list_device = true;
    EXPECT_EQ(client->ListCalls().status().code(), absl::StatusCode::kUnavailable);
    state->fail_next_list_device = true;
    EXPECT_EQ(client->CreateCall(Call{.number = "+16505550001"}).status().code(),
              absl::StatusCode::kUnavailable);
    state->fail_next_list_device = true;
    EXPECT_EQ(client->UpdateCall(Call{.number = "+16505550001", .state = CallState::ACTIVE})
                      .status()
                      .code(),
              absl::StatusCode::kUnavailable);
    state->fail_next_list_device = true;
    EXPECT_EQ(client->DeleteCall(Call{.number = "+16505550001"}).code(),
              absl::StatusCode::kUnavailable);

    // 2. Cold-call mid-RPC chip disconnect during ExecuteAction converts INTERNAL to
    // GuestRadioNotReadyError (FailedPrecondition) and evicts cached_chip_id_.
    state->disconnect_chip_on_next_execute = true;
    const absl::Status cold_create_disconnect =
            client->CreateCall(Call{.number = "+16505550001"}).status();
    EXPECT_EQ(cold_create_disconnect.code(), absl::StatusCode::kFailedPrecondition);
    EXPECT_THAT(std::string(cold_create_disconnect.message()),
                HasSubstr("no cellular chip is registered in netsimd"));

    // Restore chip 11 and seed an outbound DIALING call for cold UpdateCall/DeleteCall disconnect
    // using fresh clients (so pending_cell_info_sync_ is false and WithCellularChip's !from_cache
    // INTERNAL -> FetchCell probe is exercised inside UpdateCall and DeleteCall).
    state->registered_chip_id = 11;
    auto* seeded = state->cell.add_active_calls();
    seeded->set_number("+16505550001");
    seeded->set_direction(::netsim::cell::Call::MOBILE_ORIGINATED);
    seeded->set_state(::netsim::cell::Call::DIALING);

    auto cold_update_client = MakeClientWithFakeState(state);
    state->disconnect_chip_on_next_execute = true;
    const absl::Status cold_update_disconnect =
            cold_update_client->UpdateCall(Call{.number = "+16505550001", .state = CallState::ACTIVE})
                    .status();
    EXPECT_EQ(cold_update_disconnect.code(), absl::StatusCode::kFailedPrecondition);
    EXPECT_THAT(std::string(cold_update_disconnect.message()),
                HasSubstr("no cellular chip is registered in netsimd"));

    state->registered_chip_id = 15;
    auto cold_delete_client = MakeClientWithFakeState(state);
    state->disconnect_chip_on_next_execute = true;
    const absl::Status cold_delete_disconnect =
            cold_delete_client->DeleteCall(Call{.number = "+16505550001"});
    EXPECT_EQ(cold_delete_disconnect.code(), absl::StatusCode::kFailedPrecondition);
    EXPECT_THAT(std::string(cold_delete_disconnect.message()),
                HasSubstr("no cellular chip is registered in netsimd"));

    // 3. Stale cached_chip_id_ eviction and re-resolution across ListCalls, CreateCall,
    // UpdateCall, and DeleteCall when chip ID changes in netsimd, including non-default
    // SetCellInfo (ROAMING) re-sync and ResolveCellularChipId ApplyCellInfoActions NotFound retry.
    state->cell.clear_active_calls();
    state->registered_chip_id = 20;
    CellInfo roaming_info;
    roaming_info.voiceStatus = CellStatus::ROAMING;
    ASSERT_TRUE(client->SetCellInfo(roaming_info).ok());  // caches chip 20 with ROAMING

    // Chip swaps 20 -> 21 and resets to REGISTERED_HOME; ListCalls replaces cache with 21 and marks
    // pending_cell_info_sync_ = true, then CreateCall re-syncs ROAMING onto chip 21.
    state->registered_chip_id = 21;
    state->cell.set_voice_registration(::netsim::cell::RegistrationStatus::REGISTERED_HOME);
    auto re_resolved_list = client->ListCalls();
    ASSERT_TRUE(re_resolved_list.ok()) << re_resolved_list.status();  // evicts 20 -> caches 21

    auto re_synced_after_list = client->CreateCall(Call{.number = "+16505550000"});
    ASSERT_TRUE(re_synced_after_list.ok()) << re_synced_after_list.status();
    EXPECT_EQ(state->cell.voice_registration(), ::netsim::cell::RegistrationStatus::ROAMING);
    state->cell.clear_active_calls();

    // Explicit ResolveCellularChipId ApplyCellInfoActions NotFound retry (from_cache && IsNotFound):
    // ListCalls caches chip 21a (25) with pending_cell_info_sync_ = true after chip 21 vanishes,
    // and then chip 25 vanishes in favor of chip 22 before ResolveCellularChipId runs
    // ApplyCellInfoActions.
    state->registered_chip_id = 25;
    ASSERT_TRUE(client->ListCalls().ok());  // evicts 21 -> caches 25 with pending_cell_info_sync_
    state->registered_chip_id = 22;
    state->cell.set_voice_registration(::netsim::cell::RegistrationStatus::REGISTERED_HOME);
    auto re_resolved_create = client->CreateCall(Call{.number = "+16505550001"});
    ASSERT_TRUE(re_resolved_create.ok()) << re_resolved_create.status();  // retries 25 -> 22
    EXPECT_EQ(state->cell.voice_registration(), ::netsim::cell::RegistrationStatus::ROAMING);
    state->cell.mutable_active_calls(0)->set_state(::netsim::cell::Call::ACTIVE);

    state->registered_chip_id = 23;
    auto re_resolved_update =
            client->UpdateCall(Call{.number = "+16505550001", .state = CallState::HELD});
    ASSERT_TRUE(re_resolved_update.ok()) << re_resolved_update.status();  // evicts 22 -> caches 23

    state->registered_chip_id = 24;
    const absl::Status re_resolved_delete = client->DeleteCall(Call{.number = "+16505550001"});
    ASSERT_TRUE(re_resolved_delete.ok()) << re_resolved_delete;  // evicts 23 -> caches 24

    // 4. Transport UnavailableError on FetchCell and ExecuteAction (including CreateCall's
    // post-INTERNAL FetchCell probe) and genuine active-chip INTERNAL propagation.
    state->fail_next_get = true;
    EXPECT_EQ(client->CreateCall(Call{.number = "+16505550002"}).status().code(),
              absl::StatusCode::kUnavailable);
    state->fail_next_execute = true;
    EXPECT_EQ(client->CreateCall(Call{.number = "+16505550002"}).status().code(),
              absl::StatusCode::kUnavailable);

    // When ExecuteAction returns INTERNAL (e.g. "123abc") after pre-action FetchCell succeeds and
    // the follow-up FetchCell probe fails with Unavailable, CreateCall propagates Unavailable
    // rather than InvalidArgument.
    state->on_execute = [&]() { state->fail_next_get = true; };
    EXPECT_EQ(client->CreateCall(Call{.number = "123abc"}).status().code(),
              absl::StatusCode::kUnavailable);

    // Genuine active-chip INTERNAL errors on CreateCall, UpdateCall, and DeleteCall propagate as
    // kInternal without being misclassified as InvalidArgument or evicting cached_chip_id_.
    const size_t list_calls_before_internal = state->list_device_calls;
    state->fail_next_execute_internal = true;
    EXPECT_EQ(client->CreateCall(Call{.number = "+16505550002"}).status().code(),
              absl::StatusCode::kInternal);

    ASSERT_TRUE(client->CreateCall(Call{.number = "+16505550002"}).ok());
    EXPECT_EQ(state->list_device_calls, list_calls_before_internal);
    state->cell.mutable_active_calls(0)->set_state(::netsim::cell::Call::ACTIVE);

    state->fail_next_execute_internal = true;
    EXPECT_EQ(client->UpdateCall(Call{.number = "+16505550002", .state = CallState::HELD})
                      .status()
                      .code(),
              absl::StatusCode::kInternal);
    ASSERT_TRUE(client->UpdateCall(Call{.number = "+16505550002", .state = CallState::HELD}).ok());
    EXPECT_EQ(state->list_device_calls, list_calls_before_internal);
    state->cell.mutable_active_calls(0)->set_state(::netsim::cell::Call::ACTIVE);

    state->fail_next_get = true;
    EXPECT_EQ(client->UpdateCall(Call{.number = "+16505550002", .state = CallState::HELD})
                      .status()
                      .code(),
              absl::StatusCode::kUnavailable);
    state->fail_next_execute = true;
    EXPECT_EQ(client->UpdateCall(Call{.number = "+16505550002", .state = CallState::HELD})
                      .status()
                      .code(),
              absl::StatusCode::kUnavailable);

    state->fail_next_get = true;
    EXPECT_EQ(client->DeleteCall(Call{.number = "+16505550002"}).code(),
              absl::StatusCode::kUnavailable);
    state->fail_next_execute = true;
    EXPECT_EQ(client->DeleteCall(Call{.number = "+16505550002"}).code(),
              absl::StatusCode::kUnavailable);

    state->fail_next_execute_internal = true;
    EXPECT_EQ(client->DeleteCall(Call{.number = "+16505550002"}).code(),
              absl::StatusCode::kInternal);
    ASSERT_TRUE(client->DeleteCall(Call{.number = "+16505550002"}).ok());
    EXPECT_EQ(state->list_device_calls, list_calls_before_internal);
}

TEST(NetsimModemClientTest, ConcurrentListCallsDuringFailedCellInfoSyncDoesNotCacheChipId) {
    auto state = std::make_shared<FakeNetsimState>();
    state->registered_chip_id = std::nullopt;
    auto client = MakeClientWithFakeState(state);

    CellInfo pending_info;
    pending_info.voiceStatus = CellStatus::ROAMING;
    ASSERT_TRUE(client->SetCellInfo(pending_info).ok());

    state->registered_chip_id = 7;
    state->fail_next_execute = true;
    absl::StatusOr<std::vector<Call>> concurrent_list_result;
    state->on_execute = [&]() {
        // Invoked on a separate thread while ResolveCellularChipId is inside ApplyCellInfoActions
        // with mu_ unlocked and cell_info_sync_in_progress_ == true.
        std::thread reader([&]() { concurrent_list_result = client->ListCalls(); });
        reader.join();
    };

    // GetCellInfo triggers ResolveCellularChipId -> ApplyCellInfoActions, which fails with
    // Unavailable after the concurrent ListCalls completes.
    EXPECT_EQ(client->GetCellInfo().status().code(), absl::StatusCode::kUnavailable);
    ASSERT_TRUE(concurrent_list_result.ok()) << concurrent_list_result.status();
    EXPECT_TRUE(concurrent_list_result->empty());

    // Because cell_info_sync_in_progress_ was true during the concurrent ListCalls, cached_chip_id_
    // must remain unpopulated so the next call re-discovers and retries the pending sync.
    const size_t list_device_before = state->list_device_calls;
    auto recovered = client->GetCellInfo();
    ASSERT_TRUE(recovered.ok()) << recovered.status();
    EXPECT_GT(state->list_device_calls, list_device_before);
    EXPECT_EQ(recovered->voiceStatus, CellStatus::ROAMING);

    // Sub-case A: With offline SetCellInfo(ROAMING) (pending_cell_info_sync_ == true), if a thread
    // discovers chip 7 and before it re-acquires mutex_ a concurrent ListCalls() caches replacement
    // chip 42 while leaving pending_cell_info_sync_ == true, ResolveCellularChipId adopts chip 42,
    // syncs ROAMING onto chip 42, and keeps chip 42 cached.
    state->cell.clear_active_calls();
    state->cell.set_voice_registration(::netsim::cell::RegistrationStatus::REGISTERED_HOME);
    state->registered_chip_id = std::nullopt;
    auto pending_sync_client = MakeClientWithFakeState(state);
    ASSERT_TRUE(pending_sync_client->SetCellInfo(pending_info).ok());

    state->registered_chip_id = 7;
    absl::Status updater_status;
    state->on_list_device = [&]() {
        {
            const std::lock_guard<std::mutex> lock(state->mu);
            state->registered_chip_id = 42;
        }
        std::thread updater([&]() { updater_status = pending_sync_client->ListCalls().status(); });
        updater.join();
    };
    auto adopted_pending_call = pending_sync_client->CreateCall(Call{.number = "+16505550098"});
    ASSERT_TRUE(updater_status.ok()) << updater_status;
    ASSERT_TRUE(adopted_pending_call.ok()) << adopted_pending_call.status();
    EXPECT_EQ(state->cell.voice_registration(), ::netsim::cell::RegistrationStatus::ROAMING);
    ASSERT_FALSE(state->executed_requests.empty());
    EXPECT_EQ(state->executed_requests.back().id(), 42U);
    const size_t list_calls_after_pending_swap = state->list_device_calls;
    ASSERT_TRUE(pending_sync_client->DeleteCall(Call{.number = "+16505550098"}).ok());
    EXPECT_EQ(state->list_device_calls, list_calls_after_pending_swap);

    // Sub-case B: With offline SetCellInfo(ROAMING) (pending_cell_info_sync_ == true), if a thread
    // discovers chip 7 while a concurrent GetCellInfo() replaces 7 -> 42 and enters
    // ApplyCellInfoActions(42) (cell_info_sync_in_progress_ == true), the first thread blocks in
    // mutex_.Await(...), wakes after ROAMING is synced onto chip 42, adopts cached_chip_id_ = 42,
    // and keeps chip 42 cached.
    state->cell.clear_active_calls();
    state->cell.set_voice_registration(::netsim::cell::RegistrationStatus::REGISTERED_HOME);
    state->registered_chip_id = std::nullopt;
    auto await_client = MakeClientWithFakeState(state);
    ASSERT_TRUE(await_client->SetCellInfo(pending_info).ok());

    state->registered_chip_id = 7;
    std::promise<void> sync_started;
    auto sync_started_future = sync_started.get_future();
    absl::Status syncer_status;
    std::thread syncer;
    state->on_list_device = [&]() {
        {
            const std::lock_guard<std::mutex> lock(state->mu);
            state->registered_chip_id = 42;
            state->on_execute = [&]() {
                sync_started.set_value();
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            };
        }
        syncer = std::thread([&]() { syncer_status = await_client->GetCellInfo().status(); });
        sync_started_future.wait();
    };
    auto adopted_await_call = await_client->CreateCall(Call{.number = "+16505550099"});
    ASSERT_TRUE(syncer.joinable());
    syncer.join();
    ASSERT_TRUE(syncer_status.ok()) << syncer_status;
    ASSERT_TRUE(adopted_await_call.ok()) << adopted_await_call.status();
    EXPECT_EQ(state->cell.voice_registration(), ::netsim::cell::RegistrationStatus::ROAMING);
    ASSERT_FALSE(state->executed_requests.empty());
    EXPECT_EQ(state->executed_requests.back().id(), 42U);
    const size_t list_calls_after_await = state->list_device_calls;
    ASSERT_TRUE(await_client->DeleteCall(Call{.number = "+16505550099"}).ok());
    EXPECT_EQ(state->list_device_calls, list_calls_after_await);
}

TEST(NetsimModemClientTest, ConcurrentCallMutationsAreSerialized) {
    auto state = std::make_shared<FakeNetsimState>();
    auto client = MakeClientWithFakeState(state);

    // Seed Call A (ACTIVE at index 0) and Call B (HOLDING at index 1).
    ASSERT_TRUE(client->CreateCall(Call{.number = "+16505550001"}).ok());
    ASSERT_TRUE(client->CreateCall(Call{.number = "+16505550002"}).ok());
    {
        const std::lock_guard<std::mutex> lock(state->mu);
        state->cell.mutable_active_calls(0)->set_state(::netsim::cell::Call::ACTIVE);
        state->cell.mutable_active_calls(1)->set_state(::netsim::cell::Call::HOLDING);
    }

    // While UpdateCall(A, HELD) is inside ExecuteAction (before RemoteHold(true) transitions A to
    // HOLDING), launch concurrent UpdateCall(B, ACTIVE). Because call_mutex_ serializes call
    // mutations, UpdateCall(B, ACTIVE) waits until UpdateCall(A, HELD) finishes, observes both A
    // and B in HOLDING, and rejects the ambiguous unhold with FailedPrecondition rather than
    // unholding A.
    absl::StatusOr<Call> second_result;
    std::thread second_thread;
    {
        const std::lock_guard<std::mutex> lock(state->mu);
        state->on_execute = [&]() {
            std::promise<void> thread_started;
            auto started_future = thread_started.get_future();
            second_thread = std::thread([&]() {
                thread_started.set_value();
                second_result =
                        client->UpdateCall(Call{.number = "+16505550002", .state = CallState::ACTIVE});
            });
            started_future.wait();
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        };
    }

    auto first_result =
            client->UpdateCall(Call{.number = "+16505550001", .state = CallState::HELD});
    ASSERT_TRUE(second_thread.joinable());
    second_thread.join();

    ASSERT_TRUE(first_result.ok()) << first_result.status();
    EXPECT_EQ(first_result->state, CallState::HELD);
    ASSERT_FALSE(second_result.ok());
    EXPECT_EQ(second_result.status().code(), absl::StatusCode::kFailedPrecondition);
    EXPECT_THAT(std::string(second_result.status().message()), HasSubstr("is also HELD"));

    auto listed = client->ListCalls();
    ASSERT_TRUE(listed.ok()) << listed.status();
    ASSERT_EQ(listed->size(), 2U);
    EXPECT_EQ((*listed)[0].state, CallState::HELD);
    EXPECT_EQ((*listed)[1].state, CallState::HELD);
}

TEST(NetsimModemClientTest, ReceiveSmsSupportsAlphanumericAndValidatesEncodedPdu) {
    auto state = std::make_shared<FakeNetsimState>();
    auto client = MakeClientWithFakeState(state);

    ASSERT_TRUE(client->ReceiveSmsUtf8("GoogleAlert", "Code: 1234 🚀").ok());
    ASSERT_EQ(state->executed_requests.size(), 1U);
    EXPECT_TRUE(state->executed_requests[0].has_receive_sms());
    EXPECT_EQ(state->executed_requests[0].receive_sms().sender(), "GoogleAlert");
    EXPECT_EQ(state->executed_requests[0].receive_sms().text(), "Code: 1234 🚀");
    EXPECT_EQ(state->list_device_calls, 1U);

    auto empty_sender = client->ReceiveSmsUtf8("", "Code: 1234");
    EXPECT_EQ(empty_sender.code(), absl::StatusCode::kInvalidArgument);

    // Senders with characters rejected by netsimd's CellAction::is_valid_sms_sender map INTERNAL
    // on an active chip to InvalidArgumentError without evicting cached_chip_id_.
    const absl::Status bad_sender = client->ReceiveSmsUtf8("Google_1!", "Code: 1234");
    EXPECT_EQ(bad_sender.code(), absl::StatusCode::kInvalidArgument);
    EXPECT_THAT(std::string(bad_sender.message()), HasSubstr("rejected the sender address"));
    EXPECT_EQ(state->list_device_calls, 1U);

    // If the follow-up FetchCell probe fails with Unavailable after pre-action FetchCell succeeds,
    // Unavailable propagates rather than InvalidArgument.
    state->on_execute = [&]() {
        const std::lock_guard<std::mutex> lock(state->mu);
        state->fail_next_get = true;
    };
    EXPECT_EQ(client->ReceiveSmsUtf8("Google_1!", "Code: 1234").code(),
              absl::StatusCode::kUnavailable);

    // Genuine active-chip INTERNAL on ReceiveSmsUtf8 and ReceiveSmsEncoded propagates as kInternal
    // without evicting cached_chip_id_.
    state->fail_next_execute_internal = true;
    EXPECT_EQ(client->ReceiveSmsUtf8("GoogleAlert", "Code: 1234").code(),
              absl::StatusCode::kInternal);

    ASSERT_TRUE(client->ReceiveSmsEncoded({0x00, 0x24, 0x0a}).ok());
    EXPECT_EQ(state->list_device_calls, 1U);
    ASSERT_EQ(state->executed_requests.size(), 2U);
    EXPECT_TRUE(state->executed_requests[1].has_receive_pdu());
    EXPECT_EQ(state->executed_requests[1].receive_pdu().pdu(), "00240A");

    state->fail_next_execute_internal = true;
    EXPECT_EQ(client->ReceiveSmsEncoded({0x00, 0x24, 0x0a}).code(), absl::StatusCode::kInternal);
    ASSERT_TRUE(client->ReceiveSmsUtf8("GoogleAlert", "Code: 5678").ok());
    EXPECT_EQ(state->list_device_calls, 1U);

    // Invalid encoded PDUs (empty, zero TPDU bytes, or SCA length exceeding buffer) are rejected.
    EXPECT_EQ(client->ReceiveSmsEncoded({}).code(), absl::StatusCode::kInvalidArgument);
    EXPECT_EQ(client->ReceiveSmsEncoded({0x00}).code(), absl::StatusCode::kInvalidArgument);
    auto bad_pdu = client->ReceiveSmsEncoded({0x07, 0x91});
    ASSERT_FALSE(bad_pdu.ok());
    EXPECT_EQ(bad_pdu.code(), absl::StatusCode::kInvalidArgument);

    // Downstream Execute failure propagates.
    state->fail_next_execute = true;
    EXPECT_EQ(client->ReceiveSmsUtf8("GoogleAlert", "Code").code(), absl::StatusCode::kUnavailable);
    state->fail_next_execute = true;
    EXPECT_EQ(client->ReceiveSmsEncoded({0x00, 0x24, 0x0a}).code(), absl::StatusCode::kUnavailable);
}

TEST(NetsimModemClientTest, ReceiveSmsWhenUnregisteredReturnsFailedPrecondition) {
    auto state = std::make_shared<FakeNetsimState>();
    auto client = MakeClientWithFakeState(state);

    state->cell.set_voice_registration(::netsim::cell::RegistrationStatus::NOT_REGISTERED);
    const absl::Status unreg_utf8 = client->ReceiveSmsUtf8("+16505551234", "Hello");
    EXPECT_EQ(unreg_utf8.code(), absl::StatusCode::kFailedPrecondition);
    EXPECT_THAT(std::string(unreg_utf8.message()), HasSubstr("airplane mode"));
    EXPECT_THAT(std::string(unreg_utf8.message()), HasSubstr("HOME or ROAMING"));

    const absl::Status unreg_pdu = client->ReceiveSmsEncoded({0x00, 0x24, 0x00});
    EXPECT_EQ(unreg_pdu.code(), absl::StatusCode::kFailedPrecondition);
    EXPECT_TRUE(state->executed_requests.empty());

    state->cell.set_voice_registration(::netsim::cell::RegistrationStatus::REGISTERED_HOME);
    state->registered_chip_id = std::nullopt;
    const absl::Status no_chip_utf8 = client->ReceiveSmsUtf8("+16505551234", "Hello");
    EXPECT_EQ(no_chip_utf8.code(), absl::StatusCode::kFailedPrecondition);
    EXPECT_THAT(std::string(no_chip_utf8.message()), HasSubstr("guest radio HAL"));

    const absl::Status no_chip_pdu = client->ReceiveSmsEncoded({0x00, 0x24, 0x00});
    EXPECT_EQ(no_chip_pdu.code(), absl::StatusCode::kFailedPrecondition);
    EXPECT_THAT(std::string(no_chip_pdu.message()), HasSubstr("guest radio HAL"));

    // Mid-RPC chip disconnect during ExecuteAction (INTERNAL -> FetchCell NOT_FOUND ->
    // GuestRadioNotReadyError). Use freshly primed clients (pending_cell_info_sync_ == false) so
    // disconnect_chip_on_next_execute triggers during ReceiveSmsUtf8 / ReceiveSmsEncoded rather
    // than during SyncCellInfo.
    state->registered_chip_id = 7;
    auto utf8_disc_client = MakeClientWithFakeState(state);
    ASSERT_TRUE(utf8_disc_client->ListCalls().ok());
    state->disconnect_chip_on_next_execute = true;
    const absl::Status disconnected_utf8 = utf8_disc_client->ReceiveSmsUtf8("+16505551234", "Hello");
    EXPECT_EQ(disconnected_utf8.code(), absl::StatusCode::kFailedPrecondition);
    EXPECT_THAT(std::string(disconnected_utf8.message()), HasSubstr("guest radio HAL"));

    state->registered_chip_id = 7;
    auto pdu_disc_client = MakeClientWithFakeState(state);
    ASSERT_TRUE(pdu_disc_client->ListCalls().ok());
    state->disconnect_chip_on_next_execute = true;
    const absl::Status disconnected_pdu = pdu_disc_client->ReceiveSmsEncoded({0x00, 0x24, 0x00});
    EXPECT_EQ(disconnected_pdu.code(), absl::StatusCode::kFailedPrecondition);
    EXPECT_THAT(std::string(disconnected_pdu.message()), HasSubstr("guest radio HAL"));
}

TEST(NetsimModemClientTest, ListCallsForgetsACachedChipThatIsGone) {
    auto state = std::make_shared<FakeNetsimState>();
    auto client = MakeClientWithFakeState(state);
    ASSERT_TRUE(client->ListCalls().ok());
    // The guest radio reconnects and netsimd registers it under a new chip id.
    state->registered_chip_id = 42;
    ASSERT_TRUE(client->ListCalls().ok());
    ASSERT_EQ(state->list_device_calls, 2U);

    const auto calls = client->ListCalls();

    ASSERT_TRUE(calls.ok()) << calls.status();
    // The stale id was evicted and the new one cached, so no further device lookup happens.
    EXPECT_EQ(state->list_device_calls, 2U);
}

// Result of one ListCallsAsync() call. It is shared with the callback, which can still run after
// a test body returned early from a failed ASSERT.
struct PendingListCalls {
    absl::Notification done;
    absl::StatusOr<std::vector<Call>> result =
            absl::FailedPreconditionError("ListCallsAsync has not completed.");
};

std::shared_ptr<PendingListCalls> StartListCallsAsync(NetsimModemClient& client) {
    auto pending = std::make_shared<PendingListCalls>();
    client.ListCallsAsync([pending](absl::StatusOr<std::vector<Call>> result) {
        pending->result = std::move(result);
        pending->done.Notify();
    });
    return pending;
}

// Runs ListCallsAsync() to completion. A callback that never runs fails the test after a bounded
// wait instead of hanging the test binary.
absl::StatusOr<std::vector<Call>> RunListCallsAsync(NetsimModemClient& client) {
    const auto pending = StartListCallsAsync(client);
    if (!pending->done.WaitForNotificationWithTimeout(absl::Seconds(10))) {
        return absl::DeadlineExceededError(
                "ListCallsAsync did not invoke its callback within 10 seconds.");
    }
    return pending->result;
}

// Serves FakeNetsimState from a real in-process gRPC server, so that the stub->async() reactors
// of NetsimModemClient run on gRPC callback threads.
class InProcessCellService final : public ::netsim::cell::CellService::Service {
  public:
    explicit InProcessCellService(std::shared_ptr<FakeNetsimState> state)
            : state_(std::move(state)) {}

    ::grpc::Status Get(::grpc::ServerContext* context, const ::netsim::cell::GetCellRequest* req,
                       ::netsim::cell::Cell* resp) override {
        get_calls.fetch_add(1);
        if (hold_get_until_cancelled.load(std::memory_order_acquire)) {
            get_started.Notify();
            while (!context->IsCancelled()) {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            return ::grpc::Status(::grpc::StatusCode::CANCELLED, "Cancelled by client");
        }
        const std::lock_guard<std::mutex> lock(state_->mu);
        if (state_->disconnect_chip_on_next_get) {
            state_->disconnect_chip_on_next_get = false;
            state_->registered_chip_id = std::nullopt;
            return ::grpc::Status(::grpc::StatusCode::NOT_FOUND, "Cell not found");
        }
        if (state_->fail_next_get) {
            state_->fail_next_get = false;
            return ::grpc::Status(::grpc::StatusCode::UNAVAILABLE, "Transient netsimd Get failure");
        }
        if (!state_->registered_chip_id.has_value() || req->id() != *state_->registered_chip_id) {
            return ::grpc::Status(::grpc::StatusCode::NOT_FOUND, "Cell not found");
        }
        *resp = state_->cell;
        resp->set_id(*state_->registered_chip_id);
        return ::grpc::Status::OK;
    }

    ::grpc::Status List(::grpc::ServerContext* /*context*/,
                        const ::netsim::cell::ListCellsRequest* /*req*/,
                        ::netsim::cell::ListCellsResponse* resp) override {
        list_calls.fetch_add(1);
        if (fail_next_list.exchange(false)) {
            return ::grpc::Status(::grpc::StatusCode::UNAVAILABLE,
                                  "Transient netsimd List failure");
        }
        const std::lock_guard<std::mutex> lock(state_->mu);
        if (state_->registered_chip_id.has_value()) {
            auto* added = resp->add_cells();
            *added = state_->cell;
            added->set_id(*state_->registered_chip_id);
        }
        const uint32_t extra_id = extra_cell_id.load(std::memory_order_acquire);
        if (extra_id != 0) {
            auto* extra = resp->add_cells();
            extra->set_id(extra_id);
        }
        return ::grpc::Status::OK;
    }

    std::atomic<bool> hold_get_until_cancelled{false};
    std::atomic<bool> fail_next_list{false};
    std::atomic<uint32_t> extra_cell_id{0};
    std::atomic<size_t> get_calls{0};
    std::atomic<size_t> list_calls{0};
    absl::Notification get_started;

  private:
    std::shared_ptr<FakeNetsimState> state_;
};

class InProcessFrontendService final : public ::netsim::frontend::FrontendService::Service {
  public:
    explicit InProcessFrontendService(std::shared_ptr<FakeNetsimState> state)
            : state_(std::move(state)) {}

    ::grpc::Status ListDevice(::grpc::ServerContext* /*context*/,
                              const ::google::protobuf::Empty* /*req*/,
                              ::netsim::frontend::ListDeviceResponse* resp) override {
        const std::lock_guard<std::mutex> lock(state_->mu);
        ++state_->list_device_calls;
        if (state_->fail_next_list_device) {
            state_->fail_next_list_device = false;
            return ::grpc::Status(::grpc::StatusCode::UNAVAILABLE,
                                  "Transient netsimd ListDevice failure");
        }
        if (!state_->frontend_enabled) {
            return ::grpc::Status(::grpc::StatusCode::UNIMPLEMENTED, "Frontend disabled");
        }
        if (state_->registered_chip_id.has_value()) {
            auto* dev = resp->add_devices();
            dev->set_id(1);
            dev->set_name(state_->avd_name);
            auto* chip = dev->add_chips();
            chip->set_id(*state_->registered_chip_id);
            chip->set_kind(::netsim::common::ChipKind::CELLULAR);
        }
        return ::grpc::Status::OK;
    }

  private:
    std::shared_ptr<FakeNetsimState> state_;
};

// Transport over the in-process channel. A test can make each factory fail, and can run a hook
// right before a CellService stub is handed out.
class InProcessGrpcTransport final : public NetsimModemClient::Transport {
  public:
    explicit InProcessGrpcTransport(std::shared_ptr<::grpc::Channel> channel)
            : channel_(std::move(channel)) {}

    absl::StatusOr<std::unique_ptr<::netsim::cell::CellService::StubInterface>> CellStub() override
            ABSL_LOCKS_EXCLUDED(mu_) {
        if (fail_cell_stub.load()) {
            return absl::UnavailableError("Injected CellStub failure");
        }
        std::function<void()> hook;
        {
            const absl::MutexLock lock(mu_);
            hook = before_cell_stub_;
        }
        if (hook) {
            hook();
        }
        return ::netsim::cell::CellService::NewStub(channel_);
    }

    absl::StatusOr<std::unique_ptr<::netsim::frontend::FrontendService::StubInterface>>
    FrontendStub() override {
        if (fail_frontend_stub.load()) {
            return absl::UnavailableError("Injected FrontendStub failure");
        }
        return ::netsim::frontend::FrontendService::NewStub(channel_);
    }

    absl::StatusOr<std::unique_ptr<::grpc::ClientContext>> NewContext(
            absl::Duration timeout) override {
        if (fail_new_context.load()) {
            return absl::UnavailableError("Injected NewContext failure");
        }
        if (return_null_context.load()) {
            return std::unique_ptr<::grpc::ClientContext>(nullptr);
        }
        auto ctx = std::make_unique<::grpc::ClientContext>();
        ctx->set_deadline(std::chrono::system_clock::now() + absl::ToChronoMilliseconds(timeout));
        return ctx;
    }

    void SetBeforeCellStub(std::function<void()> hook) ABSL_LOCKS_EXCLUDED(mu_) {
        const absl::MutexLock lock(mu_);
        before_cell_stub_ = std::move(hook);
    }

    std::atomic<bool> fail_cell_stub{false};
    std::atomic<bool> fail_frontend_stub{false};
    std::atomic<bool> fail_new_context{false};
    std::atomic<bool> return_null_context{false};

  private:
    std::shared_ptr<::grpc::Channel> channel_;
    absl::Mutex mu_;
    std::function<void()> before_cell_stub_ ABSL_GUARDED_BY(mu_);
};

// A NetsimModemClient for AVD "Pixel_9_API_37" in front of the in-process fake netsimd, which
// starts with cellular chip 7 registered and no calls.
class NetsimModemClientAsyncTest : public ::testing::Test {
  protected:
    void SetUp() override {
        ::grpc::ServerBuilder builder;
        builder.RegisterService(&cell_service_);
        builder.RegisterService(&frontend_service_);
        server_ = builder.BuildAndStart();
        ASSERT_NE(server_, nullptr);
        CreateClient("Pixel_9_API_37");
    }

    void TearDown() override {
        client_.reset();
        if (server_ != nullptr) {
            server_->Shutdown();
        }
    }

    // Replaces client_ and its transport with a client for `avd_name`.
    void CreateClient(std::string avd_name) {
        client_.reset();
        auto transport = std::make_unique<InProcessGrpcTransport>(
                server_->InProcessChannel(::grpc::ChannelArguments()));
        transport_ = transport.get();
        client_ = std::make_unique<NetsimModemClient>(std::move(avd_name), std::move(transport));
    }

    // Changes the fake netsimd state under its lock.
    template <typename Update>
    void UpdateState(Update update) {
        const std::lock_guard<std::mutex> lock(state_->mu);
        update(*state_);
    }

    void AddIncomingCall(const std::string& number) {
        UpdateState([&number](FakeNetsimState& state) {
            auto* call = state.cell.add_active_calls();
            call->set_number(number);
            call->set_direction(::netsim::cell::Call::MOBILE_TERMINATED);
            call->set_state(::netsim::cell::Call::INCOMING);
        });
    }

    size_t ListDeviceCalls() {
        const std::lock_guard<std::mutex> lock(state_->mu);
        return state_->list_device_calls;
    }

    std::shared_ptr<FakeNetsimState> state_ = std::make_shared<FakeNetsimState>();
    InProcessCellService cell_service_{state_};
    InProcessFrontendService frontend_service_{state_};
    std::unique_ptr<::grpc::Server> server_;
    InProcessGrpcTransport* transport_ = nullptr;  // Owned by client_.
    std::unique_ptr<NetsimModemClient> client_;
};

TEST_F(NetsimModemClientAsyncTest, ListCallsAsyncReturnsNoCallsBeforeAChipRegisters) {
    UpdateState([](FakeNetsimState& state) { state.registered_chip_id = std::nullopt; });

    const auto calls = RunListCallsAsync(*client_);

    ASSERT_TRUE(calls.ok()) << calls.status();
    EXPECT_TRUE(calls->empty());
    EXPECT_EQ(cell_service_.get_calls.load(), 0U);
}

TEST_F(NetsimModemClientAsyncTest, ListCallsAsyncDiscoversTheChipAndReturnsItsCalls) {
    AddIncomingCall("测试_🚀_é");

    const auto calls = RunListCallsAsync(*client_);

    ASSERT_TRUE(calls.ok()) << calls.status();
    ASSERT_EQ(calls->size(), 1U);
    EXPECT_EQ((*calls)[0].number, "测试_🚀_é");
    EXPECT_EQ((*calls)[0].direction, CallDirection::INBOUND);
    EXPECT_EQ((*calls)[0].state, CallState::INCOMING);
    EXPECT_EQ(ListDeviceCalls(), 1U);
}

TEST_F(NetsimModemClientAsyncTest, ListCallsAsyncReusesTheCachedChipId) {
    ASSERT_TRUE(RunListCallsAsync(*client_).ok());

    const auto calls = RunListCallsAsync(*client_);

    ASSERT_TRUE(calls.ok()) << calls.status();
    EXPECT_EQ(ListDeviceCalls(), 1U);
}

TEST_F(NetsimModemClientAsyncTest, ListCallsAsyncRediscoversWhenTheCachedChipIsGone) {
    AddIncomingCall("+16505550199");
    ASSERT_TRUE(RunListCallsAsync(*client_).ok());
    // The guest radio reconnects and netsimd registers it under a new chip id.
    UpdateState([](FakeNetsimState& state) { state.registered_chip_id = 42; });

    const auto calls = RunListCallsAsync(*client_);

    ASSERT_TRUE(calls.ok()) << calls.status();
    EXPECT_EQ(calls->size(), 1U);
    EXPECT_EQ(ListDeviceCalls(), 2U);
}

TEST_F(NetsimModemClientAsyncTest, ListCallsAsyncForgetsACachedChipThatIsGone) {
    ASSERT_TRUE(RunListCallsAsync(*client_).ok());
    // The guest radio reconnects and netsimd registers it under a new chip id.
    UpdateState([](FakeNetsimState& state) { state.registered_chip_id = 42; });
    ASSERT_TRUE(RunListCallsAsync(*client_).ok());
    ASSERT_EQ(ListDeviceCalls(), 2U);
    const size_t gets_before = cell_service_.get_calls.load();

    const auto calls = RunListCallsAsync(*client_);

    ASSERT_TRUE(calls.ok()) << calls.status();
    // The stale id was evicted and the new one cached: one Get, no further device lookup.
    EXPECT_EQ(ListDeviceCalls(), 2U);
    EXPECT_EQ(cell_service_.get_calls.load(), gets_before + 1U);
}

TEST_F(NetsimModemClientAsyncTest, ListCallsAsyncKeepsTheCachedChipIdAfterATransientGetError) {
    ASSERT_TRUE(RunListCallsAsync(*client_).ok());
    UpdateState([](FakeNetsimState& state) { state.fail_next_get = true; });

    const auto failed = RunListCallsAsync(*client_);

    EXPECT_EQ(failed.status().code(), absl::StatusCode::kUnavailable) << failed.status();
    // The next call still goes straight to the cached chip, without another device lookup.
    ASSERT_TRUE(RunListCallsAsync(*client_).ok());
    EXPECT_EQ(ListDeviceCalls(), 1U);
}

TEST_F(NetsimModemClientAsyncTest, ListCallsAsyncFallsBackToCellListWhenFrontendIsUnimplemented) {
    AddIncomingCall("+16505550199");
    UpdateState([](FakeNetsimState& state) { state.frontend_enabled = false; });

    const auto calls = RunListCallsAsync(*client_);

    ASSERT_TRUE(calls.ok()) << calls.status();
    EXPECT_EQ(calls->size(), 1U);
    EXPECT_EQ(cell_service_.list_calls.load(), 1U);
}

TEST_F(NetsimModemClientAsyncTest, ListCallsAsyncSkipsTheDeviceLookupWhenAvdNameIsEmpty) {
    AddIncomingCall("+16505550199");
    CreateClient("");

    const auto calls = RunListCallsAsync(*client_);

    ASSERT_TRUE(calls.ok()) << calls.status();
    EXPECT_EQ(calls->size(), 1U);
    EXPECT_EQ(ListDeviceCalls(), 0U);
    EXPECT_EQ(cell_service_.list_calls.load(), 1U);
}

TEST_F(NetsimModemClientAsyncTest, ListCallsAsyncReturnsNoCallsWhenCellListHasNoCell) {
    UpdateState([](FakeNetsimState& state) {
        state.frontend_enabled = false;
        state.registered_chip_id = std::nullopt;
    });

    const auto calls = RunListCallsAsync(*client_);

    ASSERT_TRUE(calls.ok()) << calls.status();
    EXPECT_TRUE(calls->empty());
    EXPECT_EQ(cell_service_.list_calls.load(), 1U);
    EXPECT_EQ(cell_service_.get_calls.load(), 0U);
}

TEST_F(NetsimModemClientAsyncTest, ListCallsAsyncReturnsNoCallsWhenCellListIsAmbiguousForNamedAvd) {
    UpdateState([](FakeNetsimState& state) { state.frontend_enabled = false; });
    cell_service_.extra_cell_id.store(99, std::memory_order_release);

    const auto calls = RunListCallsAsync(*client_);

    ASSERT_TRUE(calls.ok()) << calls.status();
    EXPECT_TRUE(calls->empty());
    EXPECT_EQ(cell_service_.list_calls.load(), 1U);
    EXPECT_EQ(cell_service_.get_calls.load(), 0U);
}

TEST_F(NetsimModemClientAsyncTest, ListCallsAsyncReportsAListDeviceErrorWithoutFallingBack) {
    UpdateState([](FakeNetsimState& state) { state.fail_next_list_device = true; });

    const auto calls = RunListCallsAsync(*client_);

    EXPECT_EQ(calls.status().code(), absl::StatusCode::kUnavailable) << calls.status();
    EXPECT_EQ(cell_service_.list_calls.load(), 0U);
}

TEST_F(NetsimModemClientAsyncTest, ListCallsAsyncReportsACellListError) {
    UpdateState([](FakeNetsimState& state) { state.frontend_enabled = false; });
    cell_service_.fail_next_list.store(true);

    const auto calls = RunListCallsAsync(*client_);

    EXPECT_EQ(calls.status().code(), absl::StatusCode::kUnavailable) << calls.status();
    EXPECT_EQ(cell_service_.get_calls.load(), 0U);
}

TEST_F(NetsimModemClientAsyncTest, ListCallsAsyncReturnsNoCallsWhenTheDiscoveredChipVanishes) {
    AddIncomingCall("+16505550199");
    UpdateState([](FakeNetsimState& state) { state.disconnect_chip_on_next_get = true; });

    const auto calls = RunListCallsAsync(*client_);

    ASSERT_TRUE(calls.ok()) << calls.status();
    EXPECT_TRUE(calls->empty());
    // The vanished chip was not cached: once it is back, the next call looks the device up again.
    UpdateState([](FakeNetsimState& state) { state.registered_chip_id = 7; });
    ASSERT_TRUE(RunListCallsAsync(*client_).ok());
    EXPECT_EQ(ListDeviceCalls(), 2U);
}

TEST_F(NetsimModemClientAsyncTest, ListCallsAsyncDoesNotCacheTheChipIdWhenItsFirstGetFails) {
    UpdateState([](FakeNetsimState& state) { state.fail_next_get = true; });

    const auto failed = RunListCallsAsync(*client_);

    EXPECT_EQ(failed.status().code(), absl::StatusCode::kUnavailable) << failed.status();
    ASSERT_TRUE(RunListCallsAsync(*client_).ok());
    EXPECT_EQ(ListDeviceCalls(), 2U);
}

TEST_F(NetsimModemClientAsyncTest, ListCallsAsyncReportsAFrontendStubFailure) {
    transport_->fail_frontend_stub.store(true);

    const auto calls = RunListCallsAsync(*client_);

    EXPECT_EQ(calls.status().code(), absl::StatusCode::kUnavailable) << calls.status();
    EXPECT_EQ(ListDeviceCalls(), 0U);
}

TEST_F(NetsimModemClientAsyncTest, ListCallsAsyncReportsACellStubFailure) {
    // The device lookup succeeds; the failure hits the Get that follows it.
    transport_->fail_cell_stub.store(true);

    const auto calls = RunListCallsAsync(*client_);

    EXPECT_EQ(calls.status().code(), absl::StatusCode::kUnavailable) << calls.status();
    EXPECT_EQ(ListDeviceCalls(), 1U);
    EXPECT_EQ(cell_service_.get_calls.load(), 0U);
}

TEST_F(NetsimModemClientAsyncTest, ListCallsAsyncReportsAContextCreationFailure) {
    transport_->fail_new_context.store(true);

    const auto calls = RunListCallsAsync(*client_);

    EXPECT_EQ(calls.status().code(), absl::StatusCode::kUnavailable) << calls.status();
    EXPECT_EQ(ListDeviceCalls(), 0U);
}

TEST_F(NetsimModemClientAsyncTest, ListCallsAsyncReportsANullContextFromTransport) {
    transport_->return_null_context.store(true);

    const auto calls = RunListCallsAsync(*client_);

    EXPECT_EQ(calls.status().code(), absl::StatusCode::kInternal) << calls.status();
    EXPECT_EQ(ListDeviceCalls(), 0U);
}

TEST_F(NetsimModemClientAsyncTest, CancelPendingCallsAbortsTheRpcInFlight) {
    cell_service_.hold_get_until_cancelled.store(true, std::memory_order_release);
    const auto pending = StartListCallsAsync(*client_);
    ASSERT_TRUE(cell_service_.get_started.WaitForNotificationWithTimeout(absl::Seconds(5)));

    client_->CancelPendingCalls();

    // Without the cancellation the RPC would end in DEADLINE_EXCEEDED after its 2 s deadline.
    ASSERT_TRUE(pending->done.WaitForNotificationWithTimeout(absl::Seconds(5)));
    EXPECT_EQ(pending->result.status().code(), absl::StatusCode::kCancelled)
            << pending->result.status();
}

TEST_F(NetsimModemClientAsyncTest, CancelPendingCallsStopsTheNextHopOfADiscoveryInFlight) {
    // Discovery is ListDevice followed by Get. Cancel after ListDevice completed and right before
    // Get would be issued: that hop starts by asking the transport for a CellService stub.
    transport_->SetBeforeCellStub([this]() { client_->CancelPendingCalls(); });

    const auto calls = RunListCallsAsync(*client_);

    EXPECT_EQ(calls.status().code(), absl::StatusCode::kCancelled) << calls.status();
    EXPECT_EQ(ListDeviceCalls(), 1U);
    EXPECT_EQ(cell_service_.get_calls.load(), 0U);
}

TEST_F(NetsimModemClientAsyncTest, ListCallsAsyncCompletesWithCancelledAfterCancelPendingCalls) {
    client_->CancelPendingCalls();

    const auto calls = RunListCallsAsync(*client_);

    EXPECT_EQ(calls.status().code(), absl::StatusCode::kCancelled) << calls.status();
    EXPECT_EQ(ListDeviceCalls(), 0U);
}

TEST_F(NetsimModemClientAsyncTest, CancelPendingCallsLeavesSynchronousCallsWorking) {
    AddIncomingCall("+16505550199");
    client_->CancelPendingCalls();

    const auto calls = client_->ListCalls();

    ASSERT_TRUE(calls.ok()) << calls.status();
    EXPECT_EQ(calls->size(), 1U);
}

TEST_F(NetsimModemClientAsyncTest, CancelledCallbackCanCallBackIntoTheClient) {
    client_->CancelPendingCalls();
    // From here on ListCallsAsync() completes on the calling thread. Its callback issues another
    // call, which takes NetsimModemClient::mutex_, so it deadlocks if the first callback was
    // invoked with that mutex held. A helper thread turns such a deadlock into a test failure.
    struct Reentry {
        absl::Notification returned;
        PendingListCalls nested;
    };
    const auto reentry = std::make_shared<Reentry>();
    NetsimModemClient* const client = client_.get();
    std::thread caller([client, reentry]() {
        client->ListCallsAsync([client, reentry](absl::StatusOr<std::vector<Call>> /*outer*/) {
            client->ListCallsAsync([reentry](absl::StatusOr<std::vector<Call>> inner) {
                reentry->nested.result = std::move(inner);
                reentry->nested.done.Notify();
            });
        });
        reentry->returned.Notify();
    });

    if (!reentry->returned.WaitForNotificationWithTimeout(absl::Seconds(10))) {
        // The helper thread is stuck while it holds the mutex of the client, so the client can
        // neither be used nor destroyed any more. Leak both instead of hanging the test binary.
        caller.detach();
        (void)client_.release();
        FAIL() << "ListCallsAsync() deadlocked: it invoked its callback while holding "
                  "NetsimModemClient::mutex_.";
    }
    caller.join();
    ASSERT_TRUE(reentry->nested.done.HasBeenNotified());
    EXPECT_EQ(reentry->nested.result.status().code(), absl::StatusCode::kCancelled)
            << reentry->nested.result.status();
}

TEST_F(NetsimModemClientAsyncTest, DestructorCancelsAndWaitsForTheCallInFlight) {
    cell_service_.hold_get_until_cancelled.store(true, std::memory_order_release);
    const auto pending = StartListCallsAsync(*client_);
    ASSERT_TRUE(cell_service_.get_started.WaitForNotificationWithTimeout(absl::Seconds(5)));

    client_.reset();

    // The callback uses the client, so it must have run before the destructor returned.
    ASSERT_TRUE(pending->done.HasBeenNotified());
    EXPECT_EQ(pending->result.status().code(), absl::StatusCode::kCancelled)
            << pending->result.status();
}

TEST_F(NetsimModemClientAsyncTest, DestructorOutwaitsACallbackThatIsStillRunning) {
    // Shared with the callback and the destroyer thread, which can outlive a failed ASSERT.
    struct Progress {
        absl::Notification callback_running;
        absl::Notification release_callback;
        std::atomic<bool> callback_finished{false};
        std::atomic<bool> client_destroyed{false};
    };
    const auto progress = std::make_shared<Progress>();
    client_->ListCallsAsync([progress](absl::StatusOr<std::vector<Call>> /*result*/) {
        progress->callback_running.Notify();
        // Bounded, so that a failure below cannot leave the destructor waiting forever.
        (void)progress->release_callback.WaitForNotificationWithTimeout(absl::Seconds(30));
        progress->callback_finished.store(true);
    });
    ASSERT_TRUE(progress->callback_running.WaitForNotificationWithTimeout(absl::Seconds(5)));

    // The destructor warns each time it has waited for another 5 s. It used to give up after
    // the first 5 s and return while the callback could still use the client, so the first
    // warning marks the point where the old destructor had returned.
    absl::Notification warned;
    absl::ScopedMockLog log(absl::MockLogDefault::kIgnoreUnexpected);
    EXPECT_CALL(log, Log(absl::LogSeverity::kWarning, _,
                         HasSubstr("Still waiting for cancelled netsimd RPCs")))
            .WillRepeatedly([&warned](absl::LogSeverity /*severity*/, const std::string& /*file*/,
                                      const std::string& /*message*/) {
                if (!warned.HasBeenNotified()) {
                    warned.Notify();
                }
            });
    log.StartCapturingLogs();
    std::thread destroyer([this, progress]() {
        client_.reset();
        progress->client_destroyed.store(true);
    });

    EXPECT_TRUE(warned.WaitForNotificationWithTimeout(absl::Seconds(20)));
    // Give a buggy single-wait destructor time to return after logging the first warning.
    absl::SleepFor(absl::Milliseconds(100));
    EXPECT_FALSE(progress->client_destroyed.load());
    progress->release_callback.Notify();
    destroyer.join();
    log.StopCapturingLogs();

    EXPECT_TRUE(progress->callback_finished.load());
}

TEST_F(NetsimModemClientAsyncTest, ConcurrentListCallsAsyncAndCancelPendingCalls) {
    constexpr size_t kCallerThreads = 4;
    constexpr size_t kCallsPerThread = 15;
    constexpr size_t kTotalCalls = kCallerThreads * kCallsPerThread;

    struct StressState {
        std::atomic<bool> start{false};
        std::array<std::atomic<int>, kTotalCalls> invocations{};
    };
    const auto stress = std::make_shared<StressState>();

    std::vector<std::thread> callers;
    callers.reserve(kCallerThreads);
    for (size_t t = 0; t < kCallerThreads; ++t) {
        callers.emplace_back([this, stress, t]() {
            while (!stress->start.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            for (size_t i = 0; i < kCallsPerThread; ++i) {
                const size_t idx = t * kCallsPerThread + i;
                client_->ListCallsAsync([stress, idx](absl::StatusOr<std::vector<Call>> result) {
                    stress->invocations[idx].fetch_add(1, std::memory_order_relaxed);
                    EXPECT_TRUE(result.ok() || absl::IsCancelled(result.status()))
                            << result.status();
                });
            }
        });
    }

    std::thread canceller([this, stress]() {
        while (!stress->start.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
        absl::SleepFor(absl::Milliseconds(2));
        client_->CancelPendingCalls();
    });

    stress->start.store(true, std::memory_order_release);
    for (auto& caller : callers) {
        caller.join();
    }
    canceller.join();
    // ~NetsimModemClient() must wait for every in-flight callback to return.
    client_.reset();

    for (size_t i = 0; i < kTotalCalls; ++i) {
        EXPECT_EQ(stress->invocations[i].load(std::memory_order_relaxed), 1) << "call index " << i;
    }
}
}  // namespace
}  // namespace goldfish::netsim
