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

#include "goldfish/avd_universe/xr/xr_channel.h"

#include <cmath>
#include <string>
#include <utility>

#include "absl/log/log.h"
#include "absl/status/status.h"
#include "absl/strings/str_cat.h"

namespace goldfish::avd_universe::xr {
namespace {

using ::android::emulation::control::LedIndicator;
using ::android::emulation::control::Notification;
using ::xr_emulator_proto::EmulatorRequest;
using ::xr_emulator_proto::EmulatorResponse;
using ::xr_emulator_proto::MsgType;

bool IsValidNormalizedCoefficient(float value) {
    return std::isfinite(value) && value >= 0.0F && value <= 1.0F;
}

GuestXrOptions ToGuestXrOptions(const GrpcXrOptions& grpc_options) {
    GuestXrOptions guest;
    if (GuestXrOptions::Environment_IsValid(grpc_options.environment())) {
        guest.set_environment(static_cast<GuestXrOptions::Environment>(grpc_options.environment()));
    }
    if (IsValidNormalizedCoefficient(grpc_options.passthrough_coefficient())) {
        guest.set_passthrough_coefficient(grpc_options.passthrough_coefficient());
    }
    if (IsValidNormalizedCoefficient(grpc_options.dimming_value())) {
        guest.set_dimming_value(grpc_options.dimming_value());
    }
    return guest;
}

GrpcXrOptions ToGrpcXrOptions(const GuestXrOptions& guest) {
    GrpcXrOptions grpc_options;
    if (guest.has_environment()) {
        grpc_options.set_environment(static_cast<GrpcXrOptions::Environment>(guest.environment()));
    }
    if (guest.has_passthrough_coefficient()) {
        grpc_options.set_passthrough_coefficient(guest.passthrough_coefficient());
    }
    if (guest.has_dimming_value()) {
        grpc_options.set_dimming_value(guest.dimming_value());
    }
    return grpc_options;
}

}  // namespace

void XrChannel::SetGrpcNotificationChannel(avd_universe::grpc::GrpcNotificationEventSource* src) {
    absl::MutexLock lock(mutex_);
    grpc_notification_source_ = src;
}

GrpcXrOptions XrChannel::GetXrOptions() const {
    absl::MutexLock lock(mutex_);
    return ToGrpcXrOptions(options_cache_);
}

void XrChannel::UpdateOptionsCacheLocked(const GuestXrOptions& new_options) {
    if (new_options.has_passthrough_coefficient() &&
        IsValidNormalizedCoefficient(new_options.passthrough_coefficient())) {
        options_cache_.set_passthrough_coefficient(new_options.passthrough_coefficient());
    }
    if (new_options.has_environment()) {
        options_cache_.set_environment(new_options.environment());
    }
    if (new_options.has_dimming_value() &&
        IsValidNormalizedCoefficient(new_options.dimming_value())) {
        options_cache_.set_dimming_value(new_options.dimming_value());
    }
    ++options_seq_;
}

void XrChannel::DrainHostToGuest() {
    {
        absl::MutexLock lock(mutex_);
        if (draining_requests_ || pending_requests_.empty()) {
            return;
        }
        draining_requests_ = true;
    }
    for (;;) {
        EmulatorRequest next_request;
        {
            absl::MutexLock lock(mutex_);
            if (pending_requests_.empty()) {
                draining_requests_ = false;
                return;
            }
            next_request = std::move(pending_requests_.front());
            pending_requests_.pop_front();
        }
        host_to_guest_.SetValue(next_request);
    }
}

void XrChannel::NotifyXrOptions() {
    {
        absl::MutexLock lock(mutex_);
        if (notifying_options_ || notified_options_seq_ == options_seq_) {
            return;
        }
        notifying_options_ = true;
    }
    for (;;) {
        avd_universe::grpc::GrpcNotificationEventSource* src = nullptr;
        GrpcXrOptions snapshot;
        {
            absl::MutexLock lock(mutex_);
            if (notified_options_seq_ == options_seq_) {
                notifying_options_ = false;
                return;
            }
            notified_options_seq_ = options_seq_;
            snapshot = ToGrpcXrOptions(options_cache_);
            src = grpc_notification_source_;
        }
        if (src != nullptr) {
            Notification event;
            *event.mutable_xroptions() = snapshot;
            src->FireEvent(event);
        }
    }
}

absl::Status XrChannel::SetXrOptions(const GrpcXrOptions& options) {
    if (!GuestXrOptions::Environment_IsValid(options.environment())) {
        const std::string msg =
                absl::StrCat("Invalid XrOptions.environment=", options.environment(), " (expected ",
                             GuestXrOptions::Environment_Name(GuestXrOptions::Environment_MIN), "=",
                             GuestXrOptions::Environment_MIN, "..",
                             GuestXrOptions::Environment_Name(GuestXrOptions::Environment_MAX), "=",
                             GuestXrOptions::Environment_MAX, ")");
        VLOG(1) << "Ignoring XrOptions: " << msg;
        return absl::InvalidArgumentError(msg);
    }
    const GuestXrOptions guest_options = ToGuestXrOptions(options);

    EmulatorRequest request;
    request.set_msg_type(MsgType::MSG_TYPE_SET_OPTIONS);
    *request.mutable_xr_options() = guest_options;

    {
        absl::MutexLock lock(mutex_);
        UpdateOptionsCacheLocked(guest_options);
        pending_requests_.push_back(std::move(request));
    }
    DrainHostToGuest();
    NotifyXrOptions();
    return absl::OkStatus();
}

void XrChannel::OnGuestResponse(const EmulatorResponse& response) {
    if (response.response_case() == EmulatorResponse::kXrOptions) {
        {
            absl::MutexLock lock(mutex_);
            UpdateOptionsCacheLocked(response.xr_options());
        }
        NotifyXrOptions();
    } else if (response.response_case() == EmulatorResponse::kStatus &&
               response.status() != ::xr_emulator_proto::RESULT_OK) {
        LOG_EVERY_N_SEC(WARNING, 5) << "Guest XR HAL returned error status: "
                                    << ::xr_emulator_proto::Status_Name(response.status()) << " ("
                                    << static_cast<int>(response.status()) << ")";
    }
    guest_to_host_.SetValue(response);
}

void XrChannel::OnLightStatus(uint32_t light_id, uint32_t light_color) {
    if (light_id != kUserLedId && light_id != kWorldLedId) {
        LOG_EVERY_N_SEC(WARNING, 5)
                << "Ignoring XR LED indicator update with unsupported light_id=" << light_id
                << " (expected 1 for inside/user LED or 2 for outside/world LED)";
        return;
    }
    avd_universe::grpc::GrpcNotificationEventSource* src = nullptr;
    {
        absl::MutexLock lock(mutex_);
        if (light_id == kUserLedId) {
            user_led_color_ = light_color;
        } else {
            world_led_color_ = light_color;
        }
        src = grpc_notification_source_;
    }
    if (src != nullptr) {
        Notification event;
        LedIndicator* led = event.mutable_ledindicator();
        led->set_id(light_id);
        led->set_facing(light_id == kUserLedId ? LedIndicator::INSIDE : LedIndicator::OUTSIDE);
        led->set_state(light_color == 0 ? LedIndicator::OFF : LedIndicator::ON);
        led->set_color(light_color);
        src->FireEvent(event);
    }
}

uint32_t XrChannel::GetLightColor(uint32_t light_id) const {
    absl::MutexLock lock(mutex_);
    if (light_id == kUserLedId) {
        return user_led_color_;
    }
    if (light_id == kWorldLedId) {
        return world_led_color_;
    }
    return 0;
}

void XrChannel::SendEmulatorRequest(const EmulatorRequest& request) {
    {
        absl::MutexLock lock(mutex_);
        pending_requests_.push_back(request);
    }
    DrainHostToGuest();
}

void XrChannel::SendScreenRecenter() {
    EmulatorRequest request;
    request.set_msg_type(MsgType::MSG_TYPE_RECENTER_SCREEN);
    SendEmulatorRequest(request);
}

void XrChannel::SendHeadRotation(float x, float y, float z) {
    EmulatorRequest request;
    request.set_msg_type(MsgType::MSG_TYPE_SET_HEAD_ROTATION);
    auto* rotation = request.mutable_xr_head_rotation_event();
    rotation->set_x(x);
    rotation->set_y(y);
    rotation->set_z(z);
    SendEmulatorRequest(request);
}

void XrChannel::SendHeadMovement(float delta_x, float delta_y, float delta_z) {
    EmulatorRequest request;
    request.set_msg_type(MsgType::MSG_TYPE_SET_HEAD_MOVEMENT);
    auto* translation = request.mutable_xr_head_movement_event();
    translation->set_delta_x(delta_x);
    translation->set_delta_y(delta_y);
    translation->set_delta_z(delta_z);
    SendEmulatorRequest(request);
}

void XrChannel::SendHeadAngularVelocity(float omega_x, float omega_y, float omega_z) {
    EmulatorRequest request;
    request.set_msg_type(MsgType::MSG_TYPE_SET_HEAD_ANGULAR_VELOCITY);
    auto* angular_velocity = request.mutable_xr_head_angular_velocity_event();
    angular_velocity->set_omega_x(omega_x);
    angular_velocity->set_omega_y(omega_y);
    angular_velocity->set_omega_z(omega_z);
    SendEmulatorRequest(request);
}

void XrChannel::SendHeadVelocity(float x, float y, float z) {
    EmulatorRequest request;
    request.set_msg_type(MsgType::MSG_TYPE_SET_HEAD_VELOCITY);
    auto* velocity = request.mutable_xr_head_velocity_event();
    velocity->set_x(x);
    velocity->set_y(y);
    velocity->set_z(z);
    SendEmulatorRequest(request);
}

void XrChannel::SendHandEvent(int32_t x, int32_t y, int32_t buttons, int32_t display) {
    EmulatorRequest request;
    request.set_msg_type(MsgType::MSG_TYPE_SET_HAND_EVENT);
    auto* hand = request.mutable_xr_hand_event();
    hand->set_x(x);
    hand->set_y(y);
    hand->set_buttons(buttons);
    hand->set_display(display);
    SendEmulatorRequest(request);
}

void XrChannel::SendEyeEvent(int32_t x, int32_t y, int32_t buttons, int32_t display) {
    EmulatorRequest request;
    request.set_msg_type(MsgType::MSG_TYPE_SET_EYE_EVENT);
    auto* eye = request.mutable_xr_eye_event();
    eye->set_x(x);
    eye->set_y(y);
    eye->set_buttons(buttons);
    eye->set_display(display);
    SendEmulatorRequest(request);
}

}  // namespace goldfish::avd_universe::xr
