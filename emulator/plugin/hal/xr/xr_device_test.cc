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

#include "goldfish/devices/xr/xr_device.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <atomic>
#include <limits>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "absl/status/status.h"
#include "absl/synchronization/mutex.h"
#include "absl/synchronization/notification.h"
#include "absl/time/time.h"

#include "goldfish/archive/deque_archive.h"
#include "goldfish/async/testing/test_event_loop.h"
#include "goldfish/avd_universe/grpc/grpc_notification_channel.h"
#include "goldfish/devices/qemud/qemud.h"
#include "goldfish/devices/test_connector_registry.h"
#include "lights_conn.pb.h"
#include "xr_emulator_conn.pb.h"

namespace goldfish::devices::xr {
namespace {

using ::android::emulation::control::LedIndicator;
using ::android::emulation::control::Notification;
using ::goldfish::async::testing::TestEventLoop;
using ::goldfish::avd_universe::grpc::GrpcNotificationEventSource;
using ::goldfish::avd_universe::xr::GrpcXrOptions;
using ::goldfish::avd_universe::xr::XrChannel;
using ::lights_conn_proto::LightStatus;
using ::xr_emulator_proto::EmulatorRequest;
using ::xr_emulator_proto::EmulatorResponse;
using ::xr_emulator_proto::MsgType;

class XrDeviceTest : public ::testing::Test {
  protected:
    void SetUp() override {
        client_loop_ = TestEventLoop::Create();
        qemu_loop_ = TestEventLoop::Create();
        channel_ = std::make_unique<XrChannel>();
        channel_->SetGrpcNotificationChannel(&notifications_);
    }

    template <typename Fn>
    void RunOnClientLoop(Fn&& fn) {
        client_loop_->Post(std::forward<Fn>(fn)).IgnoreError();
        client_loop_->RunAll();
    }

    std::unique_ptr<TestEventLoop> client_loop_;
    std::unique_ptr<TestEventLoop> qemu_loop_;
    GrpcNotificationEventSource notifications_;
    std::unique_ptr<XrChannel> channel_;
};

TEST_F(XrDeviceTest, XrServiceHostToGuestAndGuestToHost) {
    TestConnectorRegistry registry;
    IXrDevice::RegisterDevice(channel_.get(), &registry, client_loop_.get(), qemu_loop_.get());

    IXrDevice* device = registry.ConstructHalDevice<IXrDevice>();
    ASSERT_NE(device, nullptr);
    TestHalSocket* socket = registry.HalSocket();
    RunOnClientLoop([&] { device->OnConnect(); });

    // Host sends head rotation request via XrChannel.
    channel_->SendHeadRotation(0.1F, 0.2F, 0.3F);
    client_loop_->RunAll();

    EmulatorRequest expected_req;
    expected_req.set_msg_type(MsgType::MSG_TYPE_SET_HEAD_ROTATION);
    expected_req.mutable_xr_head_rotation_event()->set_x(0.1F);
    expected_req.mutable_xr_head_rotation_event()->set_y(0.2F);
    expected_req.mutable_xr_head_rotation_event()->set_z(0.3F);
    std::string expected_payload;
    ASSERT_TRUE(expected_req.SerializeToString(&expected_payload));
    EXPECT_EQ(socket->storage, qemud::EncodeQemudPacket(expected_payload));

    // Guest sends XrOptions update back over QEMUD framing.
    std::vector<Notification> fired_notifications;
    const auto cb_id = notifications_.AddCallback(
            [&fired_notifications](const Notification& n) { fired_notifications.push_back(n); });

    EmulatorResponse guest_resp;
    auto* opts = guest_resp.mutable_xr_options();
    opts->set_environment(::xr_emulator_proto::XrOptions::LIVING_ROOM_NIGHT);
    opts->set_passthrough_coefficient(0.75F);
    opts->set_dimming_value(0.25F);
    std::string resp_payload;
    ASSERT_TRUE(guest_resp.SerializeToString(&resp_payload));
    RunOnClientLoop([&] { device->OnReceive(qemud::EncodeQemudPacket(resp_payload)); });

    const GrpcXrOptions cached = channel_->GetXrOptions();
    EXPECT_EQ(cached.environment(), GrpcXrOptions::LIVING_ROOM_NIGHT);
    EXPECT_FLOAT_EQ(cached.passthrough_coefficient(), 0.75F);
    EXPECT_FLOAT_EQ(cached.dimming_value(), 0.25F);
    ASSERT_EQ(fired_notifications.size(), 1U);
    ASSERT_TRUE(fired_notifications[0].has_xroptions());
    EXPECT_EQ(fired_notifications[0].xroptions().environment(), GrpcXrOptions::LIVING_ROOM_NIGHT);

    notifications_.RemoveCallback(cb_id);
    RunOnClientLoop([&] { registry.Close(); });
}

TEST_F(XrDeviceTest, XrLightsServiceForwardsLedIndicators) {
    TestConnectorRegistry registry;
    IXrLightsDevice::RegisterDevice(channel_.get(), &registry, client_loop_.get(),
                                    qemu_loop_.get());

    IXrLightsDevice* device = registry.ConstructHalDevice<IXrLightsDevice>();
    ASSERT_NE(device, nullptr);
    RunOnClientLoop([&] { device->OnConnect(); });

    std::vector<Notification> fired_notifications;
    const auto cb_id = notifications_.AddCallback(
            [&fired_notifications](const Notification& n) { fired_notifications.push_back(n); });

    LightStatus light;
    light.set_light_id(XrChannel::kWorldLedId);
    light.set_light_color(0xFF00FF00U);
    std::string payload;
    ASSERT_TRUE(light.SerializeToString(&payload));
    RunOnClientLoop([&] { device->OnReceive(qemud::EncodeQemudPacket(payload)); });

    EXPECT_EQ(channel_->GetLightColor(XrChannel::kWorldLedId), 0xFF00FF00U);
    ASSERT_EQ(fired_notifications.size(), 1U);
    ASSERT_TRUE(fired_notifications[0].has_ledindicator());
    EXPECT_EQ(fired_notifications[0].ledindicator().id(), XrChannel::kWorldLedId);
    EXPECT_EQ(fired_notifications[0].ledindicator().facing(), LedIndicator::OUTSIDE);
    EXPECT_EQ(fired_notifications[0].ledindicator().state(), LedIndicator::ON);
    EXPECT_EQ(fired_notifications[0].ledindicator().color(), 0xFF00FF00U);

    notifications_.RemoveCallback(cb_id);
    RunOnClientLoop([&] { registry.Close(); });
}

TEST_F(XrDeviceTest, SnapshotRoundTripRestoresPartialQemudFrameAndSubscription) {
    TestConnectorRegistry registry;
    IXrDevice::RegisterDevice(channel_.get(), &registry, client_loop_.get(), qemu_loop_.get());
    IXrDevice* device = registry.ConstructHalDevice<IXrDevice>();
    ASSERT_NE(device, nullptr);
    EXPECT_TRUE(device->SupportsSnapshot());
    RunOnClientLoop([&] { device->OnConnect(); });

    EmulatorResponse guest_resp;
    guest_resp.mutable_xr_options()->set_passthrough_coefficient(0.5F);
    std::string resp_payload;
    ASSERT_TRUE(guest_resp.SerializeToString(&resp_payload));
    const std::string framed = qemud::EncodeQemudPacket(resp_payload);
    ASSERT_GT(framed.size(), 4U);

    // Deliver first half before snapshot save.
    const size_t split = framed.size() / 2;
    RunOnClientLoop([&] { device->OnReceive(std::string_view(framed).substr(0, split)); });

    archive::DequeArchive archive;
    ASSERT_TRUE(device->SaveToSnapshot(archive));

    TestConnectorRegistry restored_registry;
    IXrDevice::RegisterDevice(channel_.get(), &restored_registry, client_loop_.get(),
                              qemu_loop_.get());
    IXrDevice* restored = restored_registry.ConstructHalDevice<IXrDevice>();
    ASSERT_NE(restored, nullptr);
    TestHalSocket* restored_socket = restored_registry.HalSocket();

    bool load_ok = false;
    RunOnClientLoop([&] {
        load_ok = restored->LoadFromSnapshot(archive);
        if (load_ok) {
            restored->OnRestore();
        }
    });
    ASSERT_TRUE(load_ok);
    EXPECT_TRUE(archive.Empty());

    // Deliver second half on restored device.
    RunOnClientLoop([&] { restored->OnReceive(std::string_view(framed).substr(split)); });
    EXPECT_FLOAT_EQ(channel_->GetXrOptions().passthrough_coefficient(), 0.5F);

    // Verify OnRestore() re-established host-to-guest subscription on the restored device.
    channel_->SendScreenRecenter();
    client_loop_->RunAll();
    EXPECT_FALSE(restored_socket->storage.empty());

    RunOnClientLoop([&] {
        restored_registry.Close();
        registry.Close();
    });
}

TEST_F(XrDeviceTest, ConcurrentChannelUpdatesAndCloseAreThreadSafe) {
    TestConnectorRegistry registry;
    IXrDevice::RegisterDevice(channel_.get(), &registry, client_loop_.get(), qemu_loop_.get());
    IXrDevice* device = registry.ConstructHalDevice<IXrDevice>();
    ASSERT_NE(device, nullptr);
    RunOnClientLoop([&] { device->OnConnect(); });

    std::atomic<bool> start{false};
    std::vector<std::thread> threads;
    for (int t = 0; t < 4; ++t) {
        threads.emplace_back([this, t, &start]() {
            while (!start.load(std::memory_order_acquire)) {
            }
            for (int i = 0; i < 50; ++i) {
                GrpcXrOptions opts;
                opts.set_passthrough_coefficient(static_cast<float>(i) * 0.01F);
                opts.set_dimming_value(static_cast<float>(t) * 0.1F);
                EXPECT_TRUE(channel_->SetXrOptions(opts).ok());
                (void)channel_->GetXrOptions();
                channel_->OnLightStatus(XrChannel::kUserLedId, static_cast<uint32_t>(i));
                (void)channel_->GetLightColor(XrChannel::kUserLedId);
            }
        });
    }
    start.store(true, std::memory_order_release);
    for (auto& th : threads) {
        th.join();
    }

    RunOnClientLoop([&] { registry.Close(); });
}

TEST_F(XrDeviceTest, SubscriptionLifecycleAndCloseDuringBroadcastDoNotDeadlock) {
    TestConnectorRegistry registry;
    IXrDevice::RegisterDevice(channel_.get(), &registry, client_loop_.get(), qemu_loop_.get());
    IXrDevice* device = registry.ConstructHalDevice<IXrDevice>();
    ASSERT_NE(device, nullptr);
    TestHalSocket* socket = registry.HalSocket();

    // 1. Requests sent before OnConnect() are not forwarded.
    channel_->SendScreenRecenter();
    client_loop_->RunAll();
    EXPECT_TRUE(socket->storage.empty());

    // 2. After OnConnect(), requests are forwarded; closing from another observer's
    //    HostToGuest() callback (posted to client_loop_) must not self-deadlock.
    RunOnClientLoop([&] { device->OnConnect(); });
    channel_->SendScreenRecenter();
    client_loop_->RunAll();
    EXPECT_FALSE(socket->storage.empty());
    socket->storage.clear();

    absl::Notification closed_from_callback;
    const auto cb_id = channel_->HostToGuest().AddCallback([&](const EmulatorRequest&) {
        client_loop_
                ->Post([&] {
                    registry.Close();
                    closed_from_callback.Notify();
                })
                .IgnoreError();
    });
    channel_->SendScreenRecenter();
    client_loop_->RunAll();
    EXPECT_TRUE(closed_from_callback.WaitForNotificationWithTimeout(absl::Seconds(5)));
    channel_->HostToGuest().RemoveCallback(cb_id);

    // 3. Requests sent after OnClose() are not forwarded.
    socket->storage.clear();
    channel_->SendScreenRecenter();
    client_loop_->RunAll();
    EXPECT_TRUE(socket->storage.empty());

    // 4. Reconnect, then queue SendRequest and close in the same loop turn so the queued
    //    SendRequest executes after OnClose() destroys/unsubscribes the device.
    socket->storage.clear();
    IXrDevice::RegisterDevice(channel_.get(), &registry, client_loop_.get(), qemu_loop_.get());
    device = registry.ConstructHalDevice<IXrDevice>();
    ASSERT_NE(device, nullptr);
    socket = registry.HalSocket();
    RunOnClientLoop([&] { device->OnConnect(); });
    RunOnClientLoop([&] {
        channel_->SendScreenRecenter();
        registry.Close();
    });
    EXPECT_TRUE(socket->storage.empty());
}

TEST_F(XrDeviceTest, SetXrOptionsValidatesPassthroughCoefficientAndEmitsNotification) {
    std::vector<Notification> fired_notifications;
    const auto notif_cb_id = notifications_.AddCallback(
            [&fired_notifications](const Notification& n) { fired_notifications.push_back(n); });
    std::vector<EmulatorRequest> sent_requests;
    const auto req_cb_id = channel_->HostToGuest().AddCallback(
            [&sent_requests](const EmulatorRequest& req) { sent_requests.push_back(req); });

    // 1. Valid passthrough_coefficient and dimming_value update cache and emit
    // Notification.xroptions.
    GrpcXrOptions valid_opts;
    valid_opts.set_environment(GrpcXrOptions::LIVING_ROOM_NIGHT);
    valid_opts.set_passthrough_coefficient(0.6F);
    valid_opts.set_dimming_value(0.2F);
    ASSERT_TRUE(channel_->SetXrOptions(valid_opts).ok());
    EXPECT_FLOAT_EQ(channel_->GetXrOptions().passthrough_coefficient(), 0.6F);
    EXPECT_FLOAT_EQ(channel_->GetXrOptions().dimming_value(), 0.2F);
    ASSERT_EQ(fired_notifications.size(), 1U);
    ASSERT_TRUE(fired_notifications[0].has_xroptions());
    EXPECT_EQ(fired_notifications[0].xroptions().environment(), GrpcXrOptions::LIVING_ROOM_NIGHT);
    EXPECT_FLOAT_EQ(fired_notifications[0].xroptions().passthrough_coefficient(), 0.6F);
    EXPECT_FLOAT_EQ(fired_notifications[0].xroptions().dimming_value(), 0.2F);
    ASSERT_EQ(sent_requests.size(), 1U);
    EXPECT_TRUE(sent_requests[0].xr_options().has_passthrough_coefficient());
    EXPECT_FLOAT_EQ(sent_requests[0].xr_options().passthrough_coefficient(), 0.6F);
    EXPECT_TRUE(sent_requests[0].xr_options().has_dimming_value());
    EXPECT_FLOAT_EQ(sent_requests[0].xr_options().dimming_value(), 0.2F);

    // 2. Out-of-range passthrough_coefficient and dimming_value (-1.0, 1.5, NaN, +Inf) are
    //    ignored without error and leave cached values unchanged.
    for (const float invalid_coeff : {-1.0F, 1.5F, std::numeric_limits<float>::quiet_NaN(),
                                      std::numeric_limits<float>::infinity()}) {
        GrpcXrOptions sentinel_opts;
        sentinel_opts.set_environment(GrpcXrOptions::LIVING_ROOM_DAY);
        sentinel_opts.set_passthrough_coefficient(invalid_coeff);
        sentinel_opts.set_dimming_value(invalid_coeff);
        EXPECT_TRUE(channel_->SetXrOptions(sentinel_opts).ok());
        EXPECT_EQ(channel_->GetXrOptions().environment(), GrpcXrOptions::LIVING_ROOM_DAY);
        EXPECT_FLOAT_EQ(channel_->GetXrOptions().passthrough_coefficient(), 0.6F);
        EXPECT_FLOAT_EQ(channel_->GetXrOptions().dimming_value(), 0.2F);
        EXPECT_FALSE(sent_requests.back().xr_options().has_passthrough_coefficient());
        EXPECT_FALSE(sent_requests.back().xr_options().has_dimming_value());
    }

    // 3. Guest EmulatorResponse with out-of-range coefficients also leaves cache intact.
    EmulatorResponse bad_guest_resp;
    bad_guest_resp.mutable_xr_options()->set_passthrough_coefficient(-0.5F);
    bad_guest_resp.mutable_xr_options()->set_dimming_value(-0.5F);
    channel_->OnGuestResponse(bad_guest_resp);
    EXPECT_FLOAT_EQ(channel_->GetXrOptions().passthrough_coefficient(), 0.6F);
    EXPECT_FLOAT_EQ(channel_->GetXrOptions().dimming_value(), 0.2F);

    // 4. Non-OK guest status responses are logged without crashing or mutating cached options.
    EmulatorResponse error_status_resp;
    error_status_resp.set_status(::xr_emulator_proto::ERROR_UNIMPLEMENTED_CMD);
    channel_->OnGuestResponse(error_status_resp);
    EXPECT_EQ(channel_->GetXrOptions().environment(), GrpcXrOptions::LIVING_ROOM_DAY);
    EXPECT_FLOAT_EQ(channel_->GetXrOptions().passthrough_coefficient(), 0.6F);
    EXPECT_FLOAT_EQ(channel_->GetXrOptions().dimming_value(), 0.2F);

    channel_->HostToGuest().RemoveCallback(req_cb_id);
    notifications_.RemoveCallback(notif_cb_id);
}

TEST_F(XrDeviceTest, RejectsInvalidEnvironmentUnknownLightIdAndUninitializedRequest) {
    TestConnectorRegistry registry;
    IXrDevice::RegisterDevice(channel_.get(), &registry, client_loop_.get(), qemu_loop_.get());
    IXrDevice* device = registry.ConstructHalDevice<IXrDevice>();
    ASSERT_NE(device, nullptr);
    TestHalSocket* socket = registry.HalSocket();
    RunOnClientLoop([&] { device->OnConnect(); });

    std::vector<Notification> fired_notifications;
    const auto cb_id = notifications_.AddCallback(
            [&fired_notifications](const Notification& n) { fired_notifications.push_back(n); });

    // 1. Out-of-range GrpcXrOptions::Environment is rejected without sending or caching.
    GrpcXrOptions invalid_opts;
    invalid_opts.set_environment(static_cast<GrpcXrOptions::Environment>(999));
    invalid_opts.set_passthrough_coefficient(0.8F);
    const absl::Status status = channel_->SetXrOptions(invalid_opts);
    EXPECT_EQ(status.code(), absl::StatusCode::kInvalidArgument);
    EXPECT_NE(status.message().find("LIVING_ROOM_DAY"), std::string_view::npos);
    client_loop_->RunAll();
    EXPECT_TRUE(socket->storage.empty());
    EXPECT_FLOAT_EQ(channel_->GetXrOptions().passthrough_coefficient(), 0.0F);

    // 2. Unknown light_id is ignored and does not emit a LedIndicator notification.
    channel_->OnLightStatus(/*light_id=*/99U, /*light_color=*/0xFF112233U);
    EXPECT_TRUE(fired_notifications.empty());

    // 3. Uninitialized EmulatorRequest (MouseEvent missing required x/y) is dropped by XrDevice.
    EmulatorRequest bad_req;
    bad_req.set_msg_type(MsgType::MSG_TYPE_SET_HAND_EVENT);
    (void)bad_req.mutable_xr_hand_event();
    channel_->SendEmulatorRequest(bad_req);
    client_loop_->RunAll();
    EXPECT_TRUE(socket->storage.empty());

    notifications_.RemoveCallback(cb_id);
    RunOnClientLoop([&] { registry.Close(); });
}

TEST_F(XrDeviceTest, LoadFromSnapshotRejectsInvalidSnapshots) {
    TestConnectorRegistry xr_registry;
    IXrDevice::RegisterDevice(channel_.get(), &xr_registry, client_loop_.get(), qemu_loop_.get());
    IXrDevice* xr_device = xr_registry.ConstructHalDevice<IXrDevice>();
    ASSERT_NE(xr_device, nullptr);

    TestConnectorRegistry lights_registry;
    IXrLightsDevice::RegisterDevice(channel_.get(), &lights_registry, client_loop_.get(),
                                    qemu_loop_.get());
    IXrLightsDevice* lights_device = lights_registry.ConstructHalDevice<IXrLightsDevice>();
    ASSERT_NE(lights_device, nullptr);

    RunOnClientLoop([&] {
        // 1. Empty/truncated version header.
        archive::DequeArchive empty_xr_archive;
        EXPECT_FALSE(xr_device->LoadFromSnapshot(empty_xr_archive));
        archive::DequeArchive empty_lights_archive;
        EXPECT_FALSE(lights_device->LoadFromSnapshot(empty_lights_archive));

        // 2. Unsupported snapshot version.
        archive::DequeArchive bad_version_xr;
        bad_version_xr << uint32_t{99};
        EXPECT_FALSE(xr_device->LoadFromSnapshot(bad_version_xr));
        archive::DequeArchive bad_version_lights;
        bad_version_lights << uint32_t{99};
        EXPECT_FALSE(lights_device->LoadFromSnapshot(bad_version_lights));

        // 3. Valid version header followed by missing/corrupt qemud parser state.
        archive::DequeArchive corrupt_qemud_xr;
        corrupt_qemud_xr << uint32_t{1};
        EXPECT_FALSE(xr_device->LoadFromSnapshot(corrupt_qemud_xr));
        archive::DequeArchive corrupt_qemud_lights;
        corrupt_qemud_lights << uint32_t{1};
        EXPECT_FALSE(lights_device->LoadFromSnapshot(corrupt_qemud_lights));

        xr_registry.Close();
        lights_registry.Close();
    });
}

TEST_F(XrDeviceTest, SetXrOptionsDoesNotHoldLocksAcrossCallbacksOrOverwriteNewerUpdates) {
    absl::Mutex notif_mutex;
    std::vector<Notification> fired_notifications;
    absl::Notification guest_ack_done;
    std::atomic<bool> trigger_reentrant_notif_update{true};

    const auto notif_cb_id = notifications_.AddCallback([&](const Notification& n) {
        (void)channel_->GetXrOptions();
        {
            const absl::MutexLock lock(notif_mutex);
            fired_notifications.push_back(n);
        }
        if (n.has_xroptions() && trigger_reentrant_notif_update.exchange(false)) {
            absl::Notification notif_worker_done;
            std::thread notif_worker([&] {
                EmulatorResponse follow_up;
                follow_up.mutable_xr_options()->set_dimming_value(0.75F);
                channel_->OnGuestResponse(follow_up);
                notif_worker_done.Notify();
            });
            EXPECT_TRUE(notif_worker_done.WaitForNotificationWithTimeout(absl::Seconds(2)));
            notif_worker.join();
        }
    });

    // While HostToGuest() observer runs during SetXrOptions(), another thread must be able
    // to complete OnGuestResponse() without deadlocking, and SetXrOptions() must not emit its
    // stale notification afterward.
    const auto req_cb_id = channel_->HostToGuest().AddCallback([&](const EmulatorRequest&) {
        (void)channel_->GetXrOptions();
        std::thread guest_worker([&] {
            EmulatorResponse guest_resp;
            guest_resp.mutable_xr_options()->set_passthrough_coefficient(0.9F);
            channel_->OnGuestResponse(guest_resp);
            guest_ack_done.Notify();
        });
        EXPECT_TRUE(guest_ack_done.WaitForNotificationWithTimeout(absl::Seconds(2)));
        guest_worker.join();
    });

    GrpcXrOptions host_opts;
    host_opts.set_environment(GrpcXrOptions::LIVING_ROOM_NIGHT);
    host_opts.set_passthrough_coefficient(0.4F);
    EXPECT_TRUE(channel_->SetXrOptions(host_opts).ok());

    const GrpcXrOptions final_opts = channel_->GetXrOptions();
    EXPECT_EQ(final_opts.environment(), GrpcXrOptions::LIVING_ROOM_NIGHT);
    EXPECT_FLOAT_EQ(final_opts.passthrough_coefficient(), 0.9F);
    EXPECT_FLOAT_EQ(final_opts.dimming_value(), 0.75F);

    {
        const absl::MutexLock lock(notif_mutex);
        ASSERT_EQ(fired_notifications.size(), 2U);
        EXPECT_FLOAT_EQ(fired_notifications[0].xroptions().passthrough_coefficient(), 0.9F);
        EXPECT_FLOAT_EQ(fired_notifications[1].xroptions().passthrough_coefficient(), 0.9F);
        EXPECT_FLOAT_EQ(fired_notifications[1].xroptions().dimming_value(), 0.75F);
    }

    channel_->HostToGuest().RemoveCallback(req_cb_id);
    notifications_.RemoveCallback(notif_cb_id);
}

TEST_F(XrDeviceTest, ConcurrentSetXrOptionsDeliversRequestsAndNotificationsInMatchingOrder) {
    absl::Mutex observed_mutex;
    ::xr_emulator_proto::XrOptions last_sent_request;
    bool has_sent_request = false;
    GrpcXrOptions last_notification;
    bool has_notification = false;

    const auto req_cb_id = channel_->HostToGuest().AddCallback([&](const EmulatorRequest& req) {
        if (req.has_xr_options()) {
            const absl::MutexLock lock(observed_mutex);
            last_sent_request = req.xr_options();
            has_sent_request = true;
        }
    });
    const auto notif_cb_id = notifications_.AddCallback([&](const Notification& n) {
        if (n.has_xroptions()) {
            const absl::MutexLock lock(observed_mutex);
            last_notification = n.xroptions();
            has_notification = true;
        }
    });

    std::atomic<bool> start{false};
    std::vector<std::thread> threads;
    for (int t = 0; t < 4; ++t) {
        threads.emplace_back([this, t, &start]() {
            while (!start.load(std::memory_order_acquire)) {
            }
            for (int i = 0; i < 40; ++i) {
                GrpcXrOptions opts;
                opts.set_environment((t + i) % 2 == 0 ? GrpcXrOptions::LIVING_ROOM_DAY
                                                      : GrpcXrOptions::LIVING_ROOM_NIGHT);
                opts.set_passthrough_coefficient(0.01F * static_cast<float>(i + t * 40 + 1) * 0.5F);
                opts.set_dimming_value(0.01F * static_cast<float>(i + 1));
                EXPECT_TRUE(channel_->SetXrOptions(opts).ok());
            }
        });
    }
    start.store(true, std::memory_order_release);
    for (auto& th : threads) {
        th.join();
    }

    const GrpcXrOptions final_opts = channel_->GetXrOptions();
    {
        const absl::MutexLock lock(observed_mutex);
        ASSERT_TRUE(has_sent_request);
        ASSERT_TRUE(has_notification);
        EXPECT_EQ(static_cast<int>(last_sent_request.environment()),
                  static_cast<int>(final_opts.environment()));
        EXPECT_FLOAT_EQ(last_sent_request.passthrough_coefficient(),
                        final_opts.passthrough_coefficient());
        EXPECT_FLOAT_EQ(last_sent_request.dimming_value(), final_opts.dimming_value());
        EXPECT_EQ(last_notification.environment(), final_opts.environment());
        EXPECT_FLOAT_EQ(last_notification.passthrough_coefficient(),
                        final_opts.passthrough_coefficient());
        EXPECT_FLOAT_EQ(last_notification.dimming_value(), final_opts.dimming_value());
    }

    channel_->HostToGuest().RemoveCallback(req_cb_id);
    notifications_.RemoveCallback(notif_cb_id);
}

}  // namespace
}  // namespace goldfish::devices::xr
