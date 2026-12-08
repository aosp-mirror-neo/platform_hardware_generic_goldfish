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

#include <grpcpp/grpcpp.h>
#include <gtest/gtest.h>

#include <memory>
#include <vector>

#include "absl/time/clock.h"
#include "absl/time/time.h"

#include "android/goldfish/fake_hardware_config.h"
#include "goldfish/system/testing/fake_clocks.h"
#include "sensor_service.grpc.pb.h"

namespace android {
namespace emulation {
namespace control {
namespace incubating {

using ::goldfish::sensors::PhysicalModel;
using ::google::protobuf::Empty;
using ::grpc::ServerContext;
using ::grpc::Status;

class SensorServiceIncubatingTest : public ::testing::Test {
  protected:
    void SetUp() override {
        mHw = android::goldfish::FakeHardwareConfig::GetHwConfig();
        mPhysicalModel = std::make_unique<PhysicalModel>(mHw, virtual_clock_);
        mService = std::make_unique<SensorServiceIncubatingImpl>(*mPhysicalModel);

        grpc::ServerBuilder builder;
        builder.RegisterService(mService.get());
        builder.AddListeningPort("localhost:0", grpc::InsecureServerCredentials(), &mPort);
        mServer = builder.BuildAndStart();

        mChannel = grpc::CreateChannel("localhost:" + std::to_string(mPort),
                                       grpc::InsecureChannelCredentials());
        mStub = SensorService::NewStub(mChannel);
    }

    void TearDown() override {
        const absl::Time deadline = absl::Now() + absl::Milliseconds(100);
        mServer->Shutdown(absl::ToChronoTime(deadline));
        mServer->Wait();
    }

    std::unique_ptr<grpc::ClientContext> getContextWithTimeout(
            absl::Duration timeout = absl::Seconds(5)) {
        auto context = std::make_unique<grpc::ClientContext>();
        const absl::Time deadline = absl::Now() + timeout;
        context->set_deadline(absl::ToChronoTime(deadline));
        return context;
    }

    bool waitForSubscription(absl::Duration timeout = absl::Seconds(5)) const {
        const absl::Time deadline = absl::Now() + timeout;
        while (mPhysicalModel->CallbackCount() == 0) {
            if (absl::Now() >= deadline) {
                return false;
            }
            absl::SleepFor(absl::Milliseconds(10));
        }
        return true;
    }

    android::goldfish::HardwareConfig mHw;
    ::goldfish::system::testing::FakeVirtualClock virtual_clock_;
    std::unique_ptr<PhysicalModel> mPhysicalModel;
    std::unique_ptr<SensorServiceIncubatingImpl> mService;
    std::unique_ptr<grpc::Server> mServer;
    std::shared_ptr<grpc::Channel> mChannel;
    std::unique_ptr<SensorService::Stub> mStub;
    int mPort;
};

TEST_F(SensorServiceIncubatingTest, ReceivePhysicalStateEvents) {
    auto context = getContextWithTimeout();
    Empty request;
    auto reader = mStub->receivePhysicalStateEvents(context.get(), request);

    ASSERT_TRUE(waitForSubscription()) << "Timed out waiting for server stream subscription";

    // Triggering target state change
    float val = 1.0f;
    ASSERT_TRUE(mPhysicalModel
                        ->SetPhysicalParameterValue(
                                ::goldfish::sensors::PhysicalParameter::POSITION, &val, 1,
                                ::PhysicalInterpolation::kStep)
                        .ok());

    PhysicalStateEvent event;
    // We expect at least two events: CHANGING and TARGET_STATE_CHANGED
    ASSERT_TRUE(reader->Read(&event)) << "Failed to read first event";
    EXPECT_EQ(event.event(), PhysicalStateEvent::STATE_PHYSICAL_STATE_CHANGING);

    ASSERT_TRUE(reader->Read(&event)) << "Failed to read second event";
    EXPECT_EQ(event.event(), PhysicalStateEvent::STATE_TARGET_STATE_CHANGED);

    // Clean up
    context->TryCancel();
    (void)reader->Finish();
}

TEST_F(SensorServiceIncubatingTest, SetGetPhysicalModel) {
    // Ensure time is set
    mPhysicalModel->SetCurrentTime(1000);

    PhysicalModelValue request;
    request.set_target(PhysicalModelValue::PHYSICAL_TYPE_POSITION);
    request.mutable_value()->add_data(10.0f);
    request.mutable_value()->add_data(20.0f);
    request.mutable_value()->add_data(30.0f);
    request.set_interpolation(PhysicalModelValue::INTERPOLATION_STEP);

    Empty reply;
    auto context = getContextWithTimeout();
    Status status = mStub->setPhysicalModel(context.get(), request, &reply);
    ASSERT_TRUE(status.ok()) << status.error_message();

    mPhysicalModel->SetCurrentTime(2000);

    PhysicalModelValue getRequest;
    getRequest.set_target(PhysicalModelValue::PHYSICAL_TYPE_POSITION);
    getRequest.set_value_type(PhysicalModelValue::PARAMETER_VALUE_TYPE_TARGET);

    PhysicalModelValue getReply;
    auto getContext = getContextWithTimeout();
    status = mStub->getPhysicalModel(getContext.get(), getRequest, &getReply);
    ASSERT_TRUE(status.ok()) << status.error_message();

    EXPECT_EQ(getReply.target(), PhysicalModelValue::PHYSICAL_TYPE_POSITION);
    ASSERT_EQ(getReply.value().data_size(), 3);
    EXPECT_NEAR(getReply.value().data(0), 10.0f, 0.1f);
    EXPECT_NEAR(getReply.value().data(1), 20.0f, 0.1f);
    EXPECT_NEAR(getReply.value().data(2), 30.0f, 0.1f);
}

TEST_F(SensorServiceIncubatingTest, ReceivePhysicalModelEvents) {
    auto context = getContextWithTimeout();
    PhysicalModelValue request;
    request.set_target(PhysicalModelValue::PHYSICAL_TYPE_POSITION);
    request.set_value_type(PhysicalModelValue::PARAMETER_VALUE_TYPE_TARGET);

    auto reader = mStub->receivePhysicalModelEvents(context.get(), request);

    ASSERT_TRUE(waitForSubscription()) << "Timed out waiting for server stream subscription";

    // Triggering target state change
    float val[3] = {1.0f, 2.0f, 3.0f};
    ASSERT_TRUE(mPhysicalModel
                        ->SetPhysicalParameterValue(
                                ::goldfish::sensors::PhysicalParameter::POSITION, val, 3,
                                ::PhysicalInterpolation::kStep)
                        .ok());

    PhysicalModelValue event;
    // We expect one event for TARGET_STATE_CHANGED
    ASSERT_TRUE(reader->Read(&event)) << "Failed to read event";
    EXPECT_EQ(event.target(), PhysicalModelValue::PHYSICAL_TYPE_POSITION);
    ASSERT_EQ(event.value().data_size(), 3);
    EXPECT_NEAR(event.value().data(0), 1.0f, 0.1f);
    EXPECT_NEAR(event.value().data(1), 2.0f, 0.1f);
    EXPECT_NEAR(event.value().data(2), 3.0f, 0.1f);

    // Clean up
    context->TryCancel();
    (void)reader->Finish();
}

TEST_F(SensorServiceIncubatingTest, SetGetSensorValidTargets) {
    SensorValue set_request;
    set_request.set_target(SensorValue::SENSOR_SENSOR_TYPE_ACCELERATION);
    set_request.mutable_value()->add_data(1.5F);
    set_request.mutable_value()->add_data(2.5F);
    set_request.mutable_value()->add_data(3.5F);

    Empty set_reply;
    auto set_context = getContextWithTimeout();
    Status status = mStub->setSensor(set_context.get(), set_request, &set_reply);
    ASSERT_TRUE(status.ok()) << status.error_message();

    SensorValue get_request;
    get_request.set_target(SensorValue::SENSOR_SENSOR_TYPE_ACCELERATION);
    SensorValue get_reply;
    auto get_context = getContextWithTimeout();
    status = mStub->getSensor(get_context.get(), get_request, &get_reply);
    ASSERT_TRUE(status.ok()) << status.error_message();

    EXPECT_EQ(get_reply.target(), SensorValue::SENSOR_SENSOR_TYPE_ACCELERATION);
    EXPECT_EQ(get_reply.status(), SensorValue::SENSOR_STATE_OK);
    ASSERT_EQ(get_reply.value().data_size(), 3);
    EXPECT_NEAR(get_reply.value().data(0), 1.5F, 0.1F);
    EXPECT_NEAR(get_reply.value().data(1), 2.5F, 0.1F);
    EXPECT_NEAR(get_reply.value().data(2), 3.5F, 0.1F);

    SensorValue uncalibrated_set;
    uncalibrated_set.set_target(SensorValue::SENSOR_SENSOR_TYPE_ACCELERATION_UNCALIBRATED);
    uncalibrated_set.mutable_value()->add_data(4.0F);
    uncalibrated_set.mutable_value()->add_data(5.0F);
    uncalibrated_set.mutable_value()->add_data(6.0F);

    auto uncalibrated_set_context = getContextWithTimeout();
    status = mStub->setSensor(uncalibrated_set_context.get(), uncalibrated_set, &set_reply);
    ASSERT_TRUE(status.ok()) << status.error_message();

    SensorValue uncalibrated_get;
    uncalibrated_get.set_target(SensorValue::SENSOR_SENSOR_TYPE_ACCELERATION_UNCALIBRATED);
    SensorValue uncalibrated_reply;
    auto uncalibrated_get_context = getContextWithTimeout();
    status = mStub->getSensor(uncalibrated_get_context.get(), uncalibrated_get,
                              &uncalibrated_reply);
    ASSERT_TRUE(status.ok()) << status.error_message();
    EXPECT_EQ(uncalibrated_reply.target(),
              SensorValue::SENSOR_SENSOR_TYPE_ACCELERATION_UNCALIBRATED);
    ASSERT_EQ(uncalibrated_reply.value().data_size(), 3);
    EXPECT_NEAR(uncalibrated_reply.value().data(0), 4.0F, 0.1F);
    EXPECT_NEAR(uncalibrated_reply.value().data(1), 5.0F, 0.1F);
    EXPECT_NEAR(uncalibrated_reply.value().data(2), 6.0F, 0.1F);
}

TEST_F(SensorServiceIncubatingTest, RejectsInvalidSensorTargets) {
    const std::vector<int> invalid_targets = {
            -1,
            SensorValue::SENSOR_SENSOR_TYPE_UNSPECIFIED,
            12,
            13,
            14,
            17,
            19,
            99,
    };

    for (const int raw_target : invalid_targets) {
        const auto target = static_cast<SensorValue::SensorType>(raw_target);

        SensorValue get_request;
        get_request.set_target(target);
        SensorValue get_reply;
        auto get_context = getContextWithTimeout();
        const Status get_status = mStub->getSensor(get_context.get(), get_request, &get_reply);
        EXPECT_EQ(get_status.error_code(), grpc::StatusCode::INVALID_ARGUMENT)
                << "Expected INVALID_ARGUMENT for getSensor target=" << raw_target;

        SensorValue set_request;
        set_request.set_target(target);
        set_request.mutable_value()->add_data(1.0F);
        Empty set_reply;
        auto set_context = getContextWithTimeout();
        const Status set_status = mStub->setSensor(set_context.get(), set_request, &set_reply);
        EXPECT_EQ(set_status.error_code(), grpc::StatusCode::INVALID_ARGUMENT)
                << "Expected INVALID_ARGUMENT for setSensor target=" << raw_target;
    }
}

TEST_F(SensorServiceIncubatingTest, RejectsInvalidPhysicalModelTargets) {
    const std::vector<int> invalid_targets = {
            -1,
            PhysicalModelValue::PHYSICAL_TYPE_UNSPECIFIED,
            21,
            99,
    };

    for (const int raw_target : invalid_targets) {
        const auto target = static_cast<PhysicalModelValue::PhysicalType>(raw_target);

        PhysicalModelValue get_request;
        get_request.set_target(target);
        PhysicalModelValue get_reply;
        auto get_context = getContextWithTimeout();
        const Status get_status =
                mStub->getPhysicalModel(get_context.get(), get_request, &get_reply);
        EXPECT_EQ(get_status.error_code(), grpc::StatusCode::INVALID_ARGUMENT)
                << "Expected INVALID_ARGUMENT for getPhysicalModel target=" << raw_target;

        PhysicalModelValue set_request;
        set_request.set_target(target);
        set_request.mutable_value()->add_data(1.0F);
        Empty set_reply;
        auto set_context = getContextWithTimeout();
        const Status set_status =
                mStub->setPhysicalModel(set_context.get(), set_request, &set_reply);
        EXPECT_EQ(set_status.error_code(), grpc::StatusCode::INVALID_ARGUMENT)
                << "Expected INVALID_ARGUMENT for setPhysicalModel target=" << raw_target;

        PhysicalModelValue stream_request;
        stream_request.set_target(target);
        auto stream_context = getContextWithTimeout();
        auto reader = mStub->receivePhysicalModelEvents(stream_context.get(), stream_request);
        PhysicalModelValue event;
        EXPECT_FALSE(reader->Read(&event));
        const Status stream_status = reader->Finish();
        EXPECT_EQ(stream_status.error_code(), grpc::StatusCode::INVALID_ARGUMENT)
                << "Expected INVALID_ARGUMENT for receivePhysicalModelEvents target=" << raw_target;
        EXPECT_EQ(mPhysicalModel->CallbackCount(), 0U);
    }
}

TEST_F(SensorServiceIncubatingTest, SetPhysicalModelRejectsFoldableTargetsOnNonFoldable) {
    for (const auto target : {PhysicalModelValue::PHYSICAL_TYPE_POSTURE,
                              PhysicalModelValue::PHYSICAL_TYPE_HINGE_ANGLE0}) {
        PhysicalModelValue request;
        request.set_target(target);
        request.mutable_value()->add_data(1.0F);
        Empty reply;
        auto context = getContextWithTimeout();
        const Status status = mStub->setPhysicalModel(context.get(), request, &reply);
        EXPECT_EQ(status.error_code(), grpc::StatusCode::FAILED_PRECONDITION);
    }
}

TEST_F(SensorServiceIncubatingTest, SetPhysicalModelGatesResizableDeviceByDisplayMode) {
    mHw.hw_resizable_configs =
            "phone-0-1080-2400-420,foldable-1-2208-1840-420,tablet-2-1920-1200-240";
    mHw.hw_sensor_hinge = true;
    mHw.hw_sensor_hinge_count = 1;
    mHw.hw_sensor_hinge_type = 1;
    mHw.hw_sensor_hinge_resizable_config = 1;
    mHw.hw_sensor_hinge_ranges = "0-180";
    mHw.hw_sensor_hinge_defaults = "180";
    mHw.hw_sensor_hinge_areas = "1104-0-0-1840";
    mHw.hw_sensor_posture_list = "1, 2, 3";
    mHw.hw_sensor_hinge_angles_posture_definitions = "0-30, 30-150, 150-180";
    auto resizable_model = std::make_unique<PhysicalModel>(mHw, virtual_clock_);
    SensorServiceIncubatingImpl service(*resizable_model);

    PhysicalModelValue request;
    request.set_target(PhysicalModelValue::PHYSICAL_TYPE_HINGE_ANGLE0);
    request.mutable_value()->add_data(45.0F);
    Empty reply;

    grpc::ServerContext inactive_ctx;
    const Status inactive_status = service.setPhysicalModel(&inactive_ctx, &request, &reply);
    EXPECT_EQ(inactive_status.error_code(), grpc::StatusCode::FAILED_PRECONDITION);
    EXPECT_NE(inactive_status.error_message().find("inactive in the current display mode"),
              std::string::npos);

    resizable_model->SetDisplayMode(PhysicalModel::DisplayMode::kFoldable);
    grpc::ServerContext active_ctx;
    EXPECT_TRUE(service.setPhysicalModel(&active_ctx, &request, &reply).ok());
}

}  // namespace incubating
}  // namespace control
}  // namespace emulation
}  // namespace android
