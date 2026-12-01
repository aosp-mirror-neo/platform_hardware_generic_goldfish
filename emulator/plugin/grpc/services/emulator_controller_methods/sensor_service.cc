// Copyright (C) 2024 The Android Open Source Project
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
#include "sensor_service.h"

#include <glm/vec3.hpp>

#include <algorithm>
#include <cmath>
#include <optional>
#include <vector>

#include "absl/strings/str_cat.h"

#include "android/emulation/control/absl_status_translate.h"

namespace android {
namespace emulation {
namespace control {

using ::android::base::eventing::MakeScopedCallback;
using GoldfishSensor = ::goldfish::sensors::AndroidSensor;
using GoldfishSensorData = ::goldfish::sensors::SensorData;
using GoldfishSensorValue = ::goldfish::sensors::SensorValue;

namespace {

std::optional<GoldfishSensor> ToAndroidSensor(SensorValue::SensorType target) {
    switch (target) {
    case SensorValue::ACCELERATION:
        return GoldfishSensor::ACCELERATION;
    case SensorValue::GYROSCOPE:
        return GoldfishSensor::GYROSCOPE;
    case SensorValue::MAGNETIC_FIELD:
        return GoldfishSensor::MAGNETIC_FIELD;
    case SensorValue::ORIENTATION:
        return GoldfishSensor::ORIENTATION;
    case SensorValue::TEMPERATURE:
        return GoldfishSensor::TEMPERATURE;
    case SensorValue::PROXIMITY:
        return GoldfishSensor::PROXIMITY;
    case SensorValue::LIGHT:
        return GoldfishSensor::LIGHT;
    case SensorValue::PRESSURE:
        return GoldfishSensor::PRESSURE;
    case SensorValue::HUMIDITY:
        return GoldfishSensor::HUMIDITY;
    case SensorValue::MAGNETIC_FIELD_UNCALIBRATED:
        return GoldfishSensor::MAGNETIC_FIELD_UNCALIBRATED;
    case SensorValue::GYROSCOPE_UNCALIBRATED:
        return GoldfishSensor::GYROSCOPE_UNCALIBRATED;
    case SensorValue::HEART_RATE:
        return GoldfishSensor::HEART_RATE;
    case SensorValue::RGBC_LIGHT:
        return GoldfishSensor::RGBC_LIGHT;
    case SensorValue::ACCELERATION_UNCALIBRATED:
        return GoldfishSensor::ACCELERATION_UNCALIBRATED;
    case SensorValue::HEADING:
    default:
        return std::nullopt;
    }
}

std::optional<::goldfish::sensors::PhysicalParameter> ToPhysicalParameter(
        PhysicalModelValue::PhysicalType target) {
    using ::goldfish::sensors::PhysicalParameter;
    switch (target) {
    case PhysicalModelValue::POSITION:
        return PhysicalParameter::POSITION;
    case PhysicalModelValue::ROTATION:
        return PhysicalParameter::ROTATION;
    case PhysicalModelValue::MAGNETIC_FIELD:
        return PhysicalParameter::MAGNETIC_FIELD;
    case PhysicalModelValue::TEMPERATURE:
        return PhysicalParameter::TEMPERATURE;
    case PhysicalModelValue::PROXIMITY:
        return PhysicalParameter::PROXIMITY;
    case PhysicalModelValue::LIGHT:
        return PhysicalParameter::LIGHT;
    case PhysicalModelValue::PRESSURE:
        return PhysicalParameter::PRESSURE;
    case PhysicalModelValue::HUMIDITY:
        return PhysicalParameter::HUMIDITY;
    case PhysicalModelValue::VELOCITY:
        return PhysicalParameter::VELOCITY;
    case PhysicalModelValue::AMBIENT_MOTION:
        return PhysicalParameter::AMBIENT_MOTION;
    case PhysicalModelValue::HINGE_ANGLE0:
        return PhysicalParameter::HINGE_ANGLE0;
    case PhysicalModelValue::HINGE_ANGLE1:
        return PhysicalParameter::HINGE_ANGLE1;
    case PhysicalModelValue::HINGE_ANGLE2:
        return PhysicalParameter::HINGE_ANGLE2;
    case PhysicalModelValue::ROLLABLE0:
        return PhysicalParameter::ROLLABLE0;
    case PhysicalModelValue::ROLLABLE1:
        return PhysicalParameter::ROLLABLE1;
    case PhysicalModelValue::ROLLABLE2:
        return PhysicalParameter::ROLLABLE2;
    case PhysicalModelValue::POSTURE:
        return PhysicalParameter::POSTURE;
    case PhysicalModelValue::HEART_RATE:
        return PhysicalParameter::HEART_RATE;
    case PhysicalModelValue::RGBC_LIGHT:
        return PhysicalParameter::RGBC_LIGHT;
    case PhysicalModelValue::WRIST_TILT:
        return PhysicalParameter::WRIST_TILT;
    default:
        return std::nullopt;
    }
}

grpc::Status InvalidSensorTargetStatus(SensorValue::SensorType target) {
    return Status(
            grpc::StatusCode::INVALID_ARGUMENT,
            absl::StrCat("Invalid or unsupported SensorType target: ", static_cast<int>(target),
                         ". Expected a supported SensorValue::SensorType (0..10, 14, 15, or 17); "
                         "use PhysicalModel RPCs for hinge angles and wrist tilt."));
}

grpc::Status InvalidPhysicalParameterTargetStatus(PhysicalModelValue::PhysicalType target) {
    return Status(
            grpc::StatusCode::INVALID_ARGUMENT,
            absl::StrCat("Invalid or unsupported PhysicalType target: ", static_cast<int>(target),
                         ". Expected a supported PhysicalModelValue::PhysicalType in [0, 19]."));
}

// Maps the gRPC posture to the sensor model's posture explicitly, so the two enums can't drift.
std::optional<::goldfish::sensors::FoldablePostures> ToFoldablePosture(
        Posture::PostureValue posture) {
    switch (posture) {
    case Posture::POSTURE_CLOSED:
        return ::goldfish::sensors::FoldablePostures::kClosed;
    case Posture::POSTURE_HALF_OPENED:
        return ::goldfish::sensors::FoldablePostures::kHalfOpened;
    case Posture::POSTURE_OPENED:
        return ::goldfish::sensors::FoldablePostures::kOpened;
    case Posture::POSTURE_FLIPPED:
        return ::goldfish::sensors::FoldablePostures::kFlipped;
    case Posture::POSTURE_TENT:
        return ::goldfish::sensors::FoldablePostures::kTent;
    default:
        return std::nullopt;
    }
}

}  // namespace

SensorServiceImpl::SensorServiceImpl(
        ::goldfish::sensors::PhysicalModel& pm,
        ::goldfish::avd_universe::grpc::GrpcNotificationEventSource* notification_channel)
        : mPhysicalModel(pm), mNotificationChannel(notification_channel) {
    if (mNotificationChannel != nullptr) {
        mCameraActiveSubscription =
                MakeScopedCallback(mPhysicalModel.GetVirtualSceneCamera().GetActiveListener(),
                                   [this](const bool& active) { fireCameraNotification(active); });
        fireCameraNotification(mPhysicalModel.GetVirtualSceneCamera().IsConnected());
    }
}

void SensorServiceImpl::fireCameraNotification(const bool active) {
    if (mNotificationChannel == nullptr) {
        return;
    }
    Notification event;
    auto* camera_notification = event.mutable_cameranotification();
    camera_notification->set_display(0);
    camera_notification->set_active(active);
    mNotificationChannel->FireEvent(event);
}

grpc::Status SensorServiceImpl::setSensor(const SensorValue& request) {
    const auto sensor = ToAndroidSensor(request.target());
    if (!sensor.has_value()) {
        return InvalidSensorTargetStatus(request.target());
    }
    const auto& request_data = request.value().data();
    mPhysicalModel.SetSensorValue(*sensor,
                                  GoldfishSensorValue(request_data.begin(), request_data.end()));
    return Status::OK;
}

grpc::Status SensorServiceImpl::getSensor(const SensorValue& request, SensorValue* reply) {
    const auto sensor = ToAndroidSensor(request.target());
    if (!sensor.has_value()) {
        return InvalidSensorTargetStatus(request.target());
    }
    const GoldfishSensorData sd = mPhysicalModel.GetSensorData(*sensor);
    const GoldfishSensorValue& val = sd.value;

    reply->set_target(request.target());
    *reply->mutable_value()->mutable_data() = {val.begin(), val.end()};

    return Status::OK;
}

grpc::Status SensorServiceImpl::setPhysicalModel(const PhysicalModelValue& request) {
    const auto parameter = ToPhysicalParameter(request.target());
    if (!parameter.has_value()) {
        return InvalidPhysicalParameterTargetStatus(request.target());
    }
    const auto& data = request.value().data();

    // Default to Step for now.
    const auto interpolation = ::PhysicalInterpolation::kStep;
    return AbslStatusToGrpcStatus(mPhysicalModel.SetPhysicalParameterValue(
            *parameter, data.data(), data.size(), interpolation));
}

grpc::Status SensorServiceImpl::setPosture(const Posture& request) {
    const Posture::PostureValue posture = request.value();
    const std::optional<::goldfish::sensors::FoldablePostures> foldable_posture =
            ToFoldablePosture(posture);
    if (!foldable_posture.has_value()) {
        return Status(grpc::StatusCode::FAILED_PRECONDITION,
                      absl::StrCat("Unsupported PostureValue: ", static_cast<int>(posture),
                                   ". Expected a value in [1, 5] (POSTURE_CLOSED..POSTURE_TENT)."));
    }
    const ::goldfish::sensors::FoldableConfig* config = mPhysicalModel.GetFoldableConfig();
    if (config == nullptr) {
        return Status(grpc::StatusCode::FAILED_PRECONDITION,
                      "Cannot set posture: the active AVD is not configured as a foldable device.");
    }
    if (std::none_of(config->angles_to_postures.begin(), config->angles_to_postures.end(),
                     [&](const ::goldfish::sensors::AnglesToPosture& atp) {
                         return atp.posture == *foldable_posture;
                     })) {
        return Status(grpc::StatusCode::FAILED_PRECONDITION,
                      absl::StrCat("Posture ", Posture::PostureValue_Name(posture), " (",
                                   static_cast<int>(posture),
                                   ") is not supported by this foldable AVD's hinge "
                                   "configuration."));
    }
    const float posture_val = static_cast<float>(*foldable_posture);
    return AbslStatusToGrpcStatus(mPhysicalModel.SetPhysicalParameterValue(
            ::goldfish::sensors::PhysicalParameter::POSTURE, &posture_val, 1,
            ::PhysicalInterpolation::kStep));
}

grpc::Status SensorServiceImpl::getPhysicalModel(const PhysicalModelValue& request,
                                                 PhysicalModelValue* reply) {
    const auto parameter = ToPhysicalParameter(request.target());
    if (!parameter.has_value()) {
        return InvalidPhysicalParameterTargetStatus(request.target());
    }
    const size_t sz = ::goldfish::sensors::PhysicalModel::GetPhysicalParameterSize(*parameter);

    std::vector<float> data(sz);
    mPhysicalModel.GetPhysicalParameterValue(*parameter, data.data(), sz,
                                             ::ParameterValueType::kCurrent);

    reply->set_target(request.target());
    reply->set_status(PhysicalModelValue::OK);
    *reply->mutable_value()->mutable_data() = {data.begin(), data.end()};
    return Status::OK;
}

grpc::Status SensorServiceImpl::rotateVirtualSceneCamera(const RotationRadian& request) {
    if (!std::isfinite(request.x()) || !std::isfinite(request.y()) || !std::isfinite(request.z())) {
        return Status(grpc::StatusCode::INVALID_ARGUMENT,
                      "Rotation coordinates must be finite values.");
    }
    mPhysicalModel.GetVirtualSceneCamera().Rotate({request.x(), request.y(), request.z()});
    return Status::OK;
}

grpc::Status SensorServiceImpl::setVirtualSceneCameraVelocity(const Velocity& request) {
    if (!std::isfinite(request.x()) || !std::isfinite(request.y()) || !std::isfinite(request.z())) {
        return Status(grpc::StatusCode::INVALID_ARGUMENT,
                      "Velocity coordinates must be finite values.");
    }
    mPhysicalModel.GetVirtualSceneCamera().SetVelocity({request.x(), request.y(), request.z()});
    return Status::OK;
}

}  // namespace control
}  // namespace emulation
}  // namespace android
