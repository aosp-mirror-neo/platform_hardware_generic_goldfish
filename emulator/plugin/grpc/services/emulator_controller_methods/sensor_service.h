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

#pragma once

#include <grpcpp/grpcpp.h>

#include "emulator_controller.grpc.pb.h"
#include "goldfish/avd_universe/grpc/grpc_notification_channel.h"
#include "goldfish/eventing/with_callbacks.h"
#include "goldfish/sensors/physical_model.h"

namespace android {
namespace emulation {
namespace control {

using grpc::Status;

/**
 * @brief Implements the sensor-related gRPC APIs.
 *
 * This class provides an implementation for setting and retrieving
 * sensor values via gRPC. It interacts with the underlying sensor
 * device through the `ConnectorRegistry`.
 */
class SensorServiceImpl {
  public:
    explicit SensorServiceImpl(::goldfish::sensors::PhysicalModel& pm,
                               ::goldfish::avd_universe::grpc::GrpcNotificationEventSource*
                                       notification_channel = nullptr);

    grpc::Status setSensor(const SensorValue& request);

    grpc::Status getSensor(const SensorValue& request, SensorValue* reply);

    grpc::Status setPhysicalModel(const PhysicalModelValue& request);

    grpc::Status getPhysicalModel(const PhysicalModelValue& request, PhysicalModelValue* reply);

    // Sets the posture of a foldable device. Returns FAILED_PRECONDITION if the posture is out of
    // range, the AVD isn't foldable, or its hinge configuration doesn't define the posture.
    grpc::Status setPosture(const Posture& request);

    grpc::Status rotateVirtualSceneCamera(const RotationRadian& request);

    grpc::Status setVirtualSceneCameraVelocity(const Velocity& request);

  private:
    void fireCameraNotification(bool active);

    ::goldfish::sensors::PhysicalModel& mPhysicalModel;
    ::goldfish::avd_universe::grpc::GrpcNotificationEventSource* mNotificationChannel{nullptr};
    ::goldfish::sensors::VirtualSceneCamera::ObservableActive::ScopedCallbackHandle
            mCameraActiveSubscription;
};

}  // namespace control
}  // namespace emulation
}  // namespace android
