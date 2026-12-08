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
#include "gps_service.h"

#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <thread>

#include "emulator_controller.grpc.pb.h"
#include "goldfish/avd_universe/gps/location.h"

namespace android::emulation::control {
namespace {

using ::goldfish::avd_universe::gps::Location;
using ::goldfish::avd_universe::gps::ObservableLocation;

constexpr double kAmsterdamLatitude = 52.3676;
constexpr double kAmsterdamLongitude = 4.9041;

GpsState MakeAmsterdamFix(int32_t satellites) {
    GpsState state;
    state.set_latitude(kAmsterdamLatitude);
    state.set_longitude(kAmsterdamLongitude);
    state.set_satellites(satellites);
    return state;
}

TEST(GpsServiceTest, GetGpsReportsSignalState) {
    ObservableLocation location;
    GpsServiceImpl service(location);

    GpsState reply;
    ASSERT_TRUE(service.getGps(&reply).ok());
    ASSERT_TRUE(reply.has_signal_enabled());
    EXPECT_TRUE(reply.signal_enabled());

    Location without_signal = location.GetValue();
    without_signal.signal_enabled = false;
    location.SetValue(without_signal);

    ASSERT_TRUE(service.getGps(&reply).ok());
    EXPECT_FALSE(reply.signal_enabled());
}

TEST(GpsServiceTest, SetGpsTurnsSignalOffAndOn) {
    ObservableLocation location;
    GpsServiceImpl service(location);

    GpsState request = MakeAmsterdamFix(4);
    request.set_signal_enabled(false);
    ASSERT_TRUE(service.setGps(request).ok());
    EXPECT_FALSE(location.GetValue().signal_enabled);
    EXPECT_EQ(location.GetValue().satellites, 4);

    request.set_signal_enabled(true);
    ASSERT_TRUE(service.setGps(request).ok());
    EXPECT_TRUE(location.GetValue().signal_enabled);
}

TEST(GpsServiceTest, SetGpsWithoutSignalFieldKeepsCurrentSignal) {
    ObservableLocation location;
    GpsServiceImpl service(location);

    GpsState signal_off = MakeAmsterdamFix(4);
    signal_off.set_signal_enabled(false);
    ASSERT_TRUE(service.setGps(signal_off).ok());

    // A plain location update, such as `geo fix`, leaves the field unset.
    ASSERT_TRUE(service.setGps(MakeAmsterdamFix(8)).ok());

    const Location updated = location.GetValue();
    EXPECT_FALSE(updated.signal_enabled);
    EXPECT_EQ(updated.satellites, 8);
    EXPECT_DOUBLE_EQ(updated.latitude, kAmsterdamLatitude);
    EXPECT_DOUBLE_EQ(updated.longitude, kAmsterdamLongitude);
}

TEST(GpsServiceTest, PlainFixesNeverRevertConcurrentSignalToggles) {
    ObservableLocation location;
    GpsServiceImpl service(location);
    std::atomic<bool> done{false};
    std::thread fixes([&] {
        while (!done.load()) {
            EXPECT_TRUE(service.setGps(MakeAmsterdamFix(8)).ok());
        }
    });
    constexpr int kToggles = 2000;
    GpsState toggle = MakeAmsterdamFix(4);
    for (int i = 0; i < kToggles; ++i) {
        toggle.set_signal_enabled(i % 2 == 1);
        EXPECT_TRUE(service.setGps(toggle).ok());
        if (location.GetValue().signal_enabled != toggle.signal_enabled()) {
            ADD_FAILURE() << "A plain fix reverted toggle " << i;
            break;
        }
    }
    done = true;
    fixes.join();
}

}  // namespace
}  // namespace android::emulation::control
