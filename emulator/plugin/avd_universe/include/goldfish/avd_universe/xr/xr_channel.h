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

#include <cstdint>
#include <deque>

#include "absl/base/thread_annotations.h"
#include "absl/status/status.h"
#include "absl/synchronization/mutex.h"

#include "emulator_controller.pb.h"
#include "goldfish/avd_universe/grpc/grpc_notification_channel.h"
#include "goldfish/eventing/observable_value.h"
#include "xr_emulator_conn.pb.h"

namespace goldfish::avd_universe::xr {

// GrpcXrOptions comes from the host gRPC control interface (emulator_controller.proto).
using GrpcXrOptions = ::android::emulation::control::XrOptions;
// GuestXrOptions comes from the guest-facing qemud communication protocol (xr_emulator_conn.proto).
using GuestXrOptions = ::xr_emulator_proto::XrOptions;

using ObservableXrRequest = eventing::ObservableValue<xr_emulator_proto::EmulatorRequest,
                                                      eventing::ObservableValueTriggerAlways>;
using ObservableXrResponse = eventing::ObservableValue<xr_emulator_proto::EmulatorResponse,
                                                       eventing::ObservableValueTriggerAlways>;

class XrChannel {
  public:
    static constexpr uint32_t kUserLedId = 1;
    static constexpr uint32_t kWorldLedId = 2;

    ObservableXrRequest& HostToGuest() { return host_to_guest_; }
    ObservableXrResponse& GuestToHost() { return guest_to_host_; }

    void SetGrpcNotificationChannel(avd_universe::grpc::GrpcNotificationEventSource* src)
            ABSL_LOCKS_EXCLUDED(mutex_);

    GrpcXrOptions GetXrOptions() const ABSL_LOCKS_EXCLUDED(mutex_);
    absl::Status SetXrOptions(const GrpcXrOptions& options) ABSL_LOCKS_EXCLUDED(mutex_);

    void OnGuestResponse(const xr_emulator_proto::EmulatorResponse& response)
            ABSL_LOCKS_EXCLUDED(mutex_);
    void OnLightStatus(uint32_t light_id, uint32_t light_color) ABSL_LOCKS_EXCLUDED(mutex_);

    uint32_t GetLightColor(uint32_t light_id) const ABSL_LOCKS_EXCLUDED(mutex_);

    void SendEmulatorRequest(const xr_emulator_proto::EmulatorRequest& request)
            ABSL_LOCKS_EXCLUDED(mutex_);
    void SendScreenRecenter();
    void SendHeadRotation(float x, float y, float z);
    void SendHeadMovement(float delta_x, float delta_y, float delta_z);
    void SendHeadAngularVelocity(float omega_x, float omega_y, float omega_z);
    void SendHeadVelocity(float x, float y, float z);
    void SendHandEvent(int32_t x, int32_t y, int32_t buttons, int32_t display);
    void SendEyeEvent(int32_t x, int32_t y, int32_t buttons, int32_t display);

  private:
    void UpdateOptionsCacheLocked(const GuestXrOptions& new_options)
            ABSL_EXCLUSIVE_LOCKS_REQUIRED(mutex_);
    void DrainHostToGuest() ABSL_LOCKS_EXCLUDED(mutex_);
    void NotifyXrOptions() ABSL_LOCKS_EXCLUDED(mutex_);

    ObservableXrRequest host_to_guest_;
    ObservableXrResponse guest_to_host_;

    mutable absl::Mutex mutex_;
    GuestXrOptions options_cache_ ABSL_GUARDED_BY(mutex_);
    uint64_t options_seq_ ABSL_GUARDED_BY(mutex_) = 0;
    uint64_t notified_options_seq_ ABSL_GUARDED_BY(mutex_) = 0;
    bool notifying_options_ ABSL_GUARDED_BY(mutex_) = false;
    std::deque<xr_emulator_proto::EmulatorRequest> pending_requests_ ABSL_GUARDED_BY(mutex_);
    bool draining_requests_ ABSL_GUARDED_BY(mutex_) = false;
    uint32_t user_led_color_ ABSL_GUARDED_BY(mutex_) = 0;
    uint32_t world_led_color_ ABSL_GUARDED_BY(mutex_) = 0;
    avd_universe::grpc::GrpcNotificationEventSource* grpc_notification_source_
            ABSL_GUARDED_BY(mutex_) = nullptr;
};

}  // namespace goldfish::avd_universe::xr
