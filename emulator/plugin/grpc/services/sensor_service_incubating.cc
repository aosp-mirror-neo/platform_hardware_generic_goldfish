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

#include "android/emulation/control/incubating/sensor_service_incubating.h"

#include <algorithm>
#include <optional>
#include <vector>

#include "absl/strings/str_cat.h"
#include "android/emulation/control/absl_status_translate.h"
#include "android/emulation/control/grpc_event_stream_support.h"
#include "android/emulation/control/simple_async_grpc.h"

namespace android {
namespace emulation {
namespace control {
namespace incubating {

using ::goldfish::sensors::PhysicalModelChangeEvent;

namespace {

std::optional<::goldfish::sensors::AndroidSensor> ToAndroidSensor(
        SensorValue::SensorType target) {
    using ::goldfish::sensors::AndroidSensor;
    switch (target) {
    case SensorValue::SENSOR_SENSOR_TYPE_ACCELERATION:
        return AndroidSensor::ACCELERATION;
    case SensorValue::SENSOR_SENSOR_TYPE_GYROSCOPE:
        return AndroidSensor::GYROSCOPE;
    case SensorValue::SENSOR_SENSOR_TYPE_MAGNETIC_FIELD:
        return AndroidSensor::MAGNETIC_FIELD;
    case SensorValue::SENSOR_SENSOR_TYPE_ORIENTATION:
        return AndroidSensor::ORIENTATION;
    case SensorValue::SENSOR_SENSOR_TYPE_TEMPERATURE:
        return AndroidSensor::TEMPERATURE;
    case SensorValue::SENSOR_SENSOR_TYPE_PROXIMITY:
        return AndroidSensor::PROXIMITY;
    case SensorValue::SENSOR_SENSOR_TYPE_LIGHT:
        return AndroidSensor::LIGHT;
    case SensorValue::SENSOR_SENSOR_TYPE_PRESSURE:
        return AndroidSensor::PRESSURE;
    case SensorValue::SENSOR_SENSOR_TYPE_HUMIDITY:
        return AndroidSensor::HUMIDITY;
    case SensorValue::SENSOR_SENSOR_TYPE_MAGNETIC_FIELD_UNCALIBRATED:
        return AndroidSensor::MAGNETIC_FIELD_UNCALIBRATED;
    case SensorValue::SENSOR_SENSOR_TYPE_GYROSCOPE_UNCALIBRATED:
        return AndroidSensor::GYROSCOPE_UNCALIBRATED;
    case SensorValue::SENSOR_SENSOR_TYPE_HEART_RATE:
        return AndroidSensor::HEART_RATE;
    case SensorValue::SENSOR_SENSOR_TYPE_RGBC_LIGHT:
        return AndroidSensor::RGBC_LIGHT;
    case SensorValue::SENSOR_SENSOR_TYPE_ACCELERATION_UNCALIBRATED:
        return AndroidSensor::ACCELERATION_UNCALIBRATED;
    case SensorValue::SENSOR_SENSOR_TYPE_UNSPECIFIED:
    default:
        return std::nullopt;
    }
}

std::optional<::goldfish::sensors::PhysicalParameter> ToPhysicalParameter(
        PhysicalModelValue::PhysicalType target) {
    using ::goldfish::sensors::PhysicalParameter;
    switch (target) {
    case PhysicalModelValue::PHYSICAL_TYPE_POSITION:
        return PhysicalParameter::POSITION;
    case PhysicalModelValue::PHYSICAL_TYPE_ROTATION:
        return PhysicalParameter::ROTATION;
    case PhysicalModelValue::PHYSICAL_TYPE_MAGNETIC_FIELD:
        return PhysicalParameter::MAGNETIC_FIELD;
    case PhysicalModelValue::PHYSICAL_TYPE_TEMPERATURE:
        return PhysicalParameter::TEMPERATURE;
    case PhysicalModelValue::PHYSICAL_TYPE_PROXIMITY:
        return PhysicalParameter::PROXIMITY;
    case PhysicalModelValue::PHYSICAL_TYPE_LIGHT:
        return PhysicalParameter::LIGHT;
    case PhysicalModelValue::PHYSICAL_TYPE_PRESSURE:
        return PhysicalParameter::PRESSURE;
    case PhysicalModelValue::PHYSICAL_TYPE_HUMIDITY:
        return PhysicalParameter::HUMIDITY;
    case PhysicalModelValue::PHYSICAL_TYPE_VELOCITY:
        return PhysicalParameter::VELOCITY;
    case PhysicalModelValue::PHYSICAL_TYPE_AMBIENT_MOTION:
        return PhysicalParameter::AMBIENT_MOTION;
    case PhysicalModelValue::PHYSICAL_TYPE_HINGE_ANGLE0:
        return PhysicalParameter::HINGE_ANGLE0;
    case PhysicalModelValue::PHYSICAL_TYPE_HINGE_ANGLE1:
        return PhysicalParameter::HINGE_ANGLE1;
    case PhysicalModelValue::PHYSICAL_TYPE_HINGE_ANGLE2:
        return PhysicalParameter::HINGE_ANGLE2;
    case PhysicalModelValue::PHYSICAL_TYPE_ROLLABLE0:
        return PhysicalParameter::ROLLABLE0;
    case PhysicalModelValue::PHYSICAL_TYPE_ROLLABLE1:
        return PhysicalParameter::ROLLABLE1;
    case PhysicalModelValue::PHYSICAL_TYPE_ROLLABLE2:
        return PhysicalParameter::ROLLABLE2;
    case PhysicalModelValue::PHYSICAL_TYPE_POSTURE:
        return PhysicalParameter::POSTURE;
    case PhysicalModelValue::PHYSICAL_TYPE_HEART_RATE:
        return PhysicalParameter::HEART_RATE;
    case PhysicalModelValue::PHYSICAL_TYPE_RGBC_LIGHT:
        return PhysicalParameter::RGBC_LIGHT;
    case PhysicalModelValue::PHYSICAL_TYPE_WRIST_TILT:
        return PhysicalParameter::WRIST_TILT;
    case PhysicalModelValue::PHYSICAL_TYPE_UNSPECIFIED:
    default:
        return std::nullopt;
    }
}

grpc::Status InvalidSensorTargetStatus(SensorValue::SensorType target) {
    return grpc::Status(
            grpc::StatusCode::INVALID_ARGUMENT,
            absl::StrCat("Invalid or unsupported SensorType target: ", static_cast<int>(target),
                         ". Expected a supported SensorValue::SensorType (1..11, 15, 16, or 18); "
                         "use PhysicalModel RPCs for hinge angles and wrist tilt."));
}

grpc::Status InvalidPhysicalParameterTargetStatus(PhysicalModelValue::PhysicalType target) {
    return grpc::Status(
            grpc::StatusCode::INVALID_ARGUMENT,
            absl::StrCat("Invalid or unsupported PhysicalType target: ", static_cast<int>(target),
                         ". Expected a supported PhysicalModelValue::PhysicalType in [1, 20]."));
}

void PopulatePhysicalModelValue(::goldfish::sensors::PhysicalModel& physical_model,
                                ::goldfish::sensors::PhysicalParameter parameter,
                                const PhysicalModelValue& request,
                                PhysicalModelValue* reply) {
    const size_t sz = ::goldfish::sensors::PhysicalModel::GetPhysicalParameterSize(parameter);

    auto value_type = ::ParameterValueType::kCurrent;
    switch (request.value_type()) {
    case PhysicalModelValue::PARAMETER_VALUE_TYPE_TARGET:
        value_type = ::ParameterValueType::kTarget;
        break;
    case PhysicalModelValue::PARAMETER_VALUE_TYPE_CURRENT:
        value_type = ::ParameterValueType::kCurrent;
        break;
    case PhysicalModelValue::PARAMETER_VALUE_TYPE_CURRENT_NO_AMBIENT_MOTION:
        value_type = ::ParameterValueType::kCurrentNoAmbientMotion;
        break;
    case PhysicalModelValue::PARAMETER_VALUE_TYPE_DEFAULT:
        value_type = ::ParameterValueType::kDefault;
        break;
    default:
        break;
    }

    std::vector<float> data(sz);
    physical_model.GetPhysicalParameterValue(parameter, data.data(), sz, value_type);

    reply->set_target(request.target());
    reply->set_status(PhysicalModelValue::PHYSICAL_STATE_VALUE_OK);
    auto* reply_data = reply->mutable_value()->mutable_data();
    reply_data->Resize(sz, 0);
    std::copy(data.begin(), data.end(), reply_data->begin());
}

}  // namespace

/**
 * @brief Handles streaming of high-level physical state transition events.
 *
 * This writer listens to changes in the physical model and emits events
 * such as 'changing', 'stabilized', or 'target reached' to the client.
 */
class PhysicalStateEventStreamWriter
        : public BaseEventStreamWriter<PhysicalStateEvent, PhysicalModelChangeEvent> {
  public:
    explicit PhysicalStateEventStreamWriter(ChangeSupport* listener)
            : BaseEventStreamWriter(listener) {
        Subscribe();
    }

    void EventArrived(const PhysicalModelChangeEvent& event) override {
        PhysicalStateEvent reply;
        switch (event.type) {
        case PhysicalModelChangeEvent::Type::kTargetStateChanged:
            reply.set_event(PhysicalStateEvent::STATE_TARGET_STATE_CHANGED);
            break;
        case PhysicalModelChangeEvent::Type::kPhysicalStateChanging:
            reply.set_event(PhysicalStateEvent::STATE_PHYSICAL_STATE_CHANGING);
            break;
        case PhysicalModelChangeEvent::Type::kPhysicalStateStabilized:
            reply.set_event(PhysicalStateEvent::STATE_PHYSICAL_STATE_STABILIZED);
            break;
        default:
            reply.set_event(PhysicalStateEvent::STATE_EVENT_UNDEFINED);
            break;
        }
        Write(reply);
    }
};

/**
 * @brief Handles streaming of specific physical model parameter values.
 *
 * This writer allows a client to monitor a specific parameter (e.g., position)
 * and receive updates whenever that parameter's state changes.
 */
class PhysicalModelEventStreamWriter
        : public BaseEventStreamWriter<PhysicalModelValue, PhysicalModelChangeEvent> {
  public:
    PhysicalModelEventStreamWriter(::goldfish::sensors::PhysicalModel& pm,
                                   ::goldfish::sensors::PhysicalParameter parameter,
                                   const PhysicalModelValue& request)
            : BaseEventStreamWriter(&pm),
              physical_model_(pm),
              parameter_(parameter),
              request_(request) {
        Subscribe();
    }

    void EventArrived(const PhysicalModelChangeEvent& event) override {
        // We only care about target state changes or stabilization for model values.
        // During continuous motion ('changing'), we don't spam updates unless requested.
        if (event.type == PhysicalModelChangeEvent::Type::kPhysicalStateChanging) {
            return;
        }

        PhysicalModelValue reply;
        PopulatePhysicalModelValue(physical_model_, parameter_, request_, &reply);
        Write(reply);
    }

  private:
    ::goldfish::sensors::PhysicalModel& physical_model_;
    ::goldfish::sensors::PhysicalParameter parameter_;
    PhysicalModelValue request_;
};

SensorServiceIncubatingImpl::SensorServiceIncubatingImpl(::goldfish::sensors::PhysicalModel& pm)
        : mPhysicalModel(pm) {}

grpc::Status SensorServiceIncubatingImpl::getSensor(grpc::ServerContext* context,
                                                    const SensorValue* request,
                                                    SensorValue* reply) {
    const auto sensor = ToAndroidSensor(request->target());
    if (!sensor.has_value()) {
        return InvalidSensorTargetStatus(request->target());
    }
    const auto data = mPhysicalModel.GetSensorData(*sensor);

    reply->set_target(request->target());
    reply->set_status(SensorValue::SENSOR_STATE_OK);
    auto* reply_data = reply->mutable_value()->mutable_data();
    reply_data->Resize(data.value.size(), 0);
    std::copy(data.value.begin(), data.value.end(), reply_data->begin());
    return grpc::Status::OK;
}

grpc::Status SensorServiceIncubatingImpl::setSensor(grpc::ServerContext* context,
                                                    const SensorValue* request,
                                                    google::protobuf::Empty* reply) {
    const auto sensor = ToAndroidSensor(request->target());
    if (!sensor.has_value()) {
        return InvalidSensorTargetStatus(request->target());
    }
    const auto& data = request->value().data();
    ::goldfish::sensors::SensorValue val(data.begin(), data.end());
    mPhysicalModel.SetSensorValue(*sensor, val);
    return grpc::Status::OK;
}

::grpc::ServerWriteReactor<SensorValue>* SensorServiceIncubatingImpl::receiveSensorEvents(
        ::grpc::CallbackServerContext* context, const SensorValue* request) {
    return nullptr;
}

grpc::Status SensorServiceIncubatingImpl::setPhysicalModel(grpc::ServerContext* context,
                                                           const PhysicalModelValue* request,
                                                           google::protobuf::Empty* reply) {
    const auto parameter = ToPhysicalParameter(request->target());
    if (!parameter.has_value()) {
        return InvalidPhysicalParameterTargetStatus(request->target());
    }
    const auto& data = request->value().data();

    auto interpolation = ::PhysicalInterpolation::kStep;
    if (request->interpolation() == PhysicalModelValue::INTERPOLATION_SMOOTH) {
        interpolation = ::PhysicalInterpolation::kSmooth;
    }

    return AbslStatusToGrpcStatus(mPhysicalModel.SetPhysicalParameterValue(
            *parameter, data.data(), data.size(), interpolation));
}

grpc::Status SensorServiceIncubatingImpl::getPhysicalModel(grpc::ServerContext* context,
                                                           const PhysicalModelValue* request,
                                                           PhysicalModelValue* reply) {
    const auto parameter = ToPhysicalParameter(request->target());
    if (!parameter.has_value()) {
        return InvalidPhysicalParameterTargetStatus(request->target());
    }
    PopulatePhysicalModelValue(mPhysicalModel, *parameter, *request, reply);
    return grpc::Status::OK;
}

::grpc::ServerWriteReactor<PhysicalModelValue>*
SensorServiceIncubatingImpl::receivePhysicalModelEvents(::grpc::CallbackServerContext* context,
                                                        const PhysicalModelValue* request) {
    const auto parameter = ToPhysicalParameter(request->target());
    if (!parameter.has_value()) {
        return new ::ErrorServerWriter<PhysicalModelValue>(
                InvalidPhysicalParameterTargetStatus(request->target()));
    }
    return new PhysicalModelEventStreamWriter(mPhysicalModel, *parameter, *request);
}

::grpc::ServerWriteReactor<PhysicalStateEvent>*
SensorServiceIncubatingImpl::receivePhysicalStateEvents(::grpc::CallbackServerContext* context,
                                                        const google::protobuf::Empty* request) {
    return new PhysicalStateEventStreamWriter(&mPhysicalModel);
}

}  // namespace incubating
}  // namespace control
}  // namespace emulation
}  // namespace android
