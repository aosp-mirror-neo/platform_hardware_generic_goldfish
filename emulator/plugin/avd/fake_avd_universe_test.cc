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

#include "goldfish/avd/fake_avd_universe.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "absl/status/status.h"
#include "absl/status/status_matchers.h"

#include "emulator/plugin/grpc/input/input_dispatcher_interface.h"
#include "goldfish/avd/avd_properties.h"
#include "goldfish/avd/avd_universe.h"
#include "goldfish/avd/multidisplay_config.h"
#include "goldfish/devices/boot/boot_properties_device.h"
#include "goldfish/storage/storage_capacity.h"
#include "input_service.pb.h"

namespace goldfish::avd {
namespace {

using ::absl_testing::IsOk;
using ::absl_testing::StatusIs;
using ::android::base::operator""_B;
using ::android::base::operator""_MiB;
using ::android::emulation::v2::PointerAction;
using ::android::emulation::v2::PointerEvent;
using ::goldfish::grpc::v2::IInputDispatcher;
using ::goldfish::grpc::v2::InputSessionId;

class FakeAvdUniverseTest : public ::testing::Test {
  protected:
    // Runs `dispatch` with a callback that records the status, then the loop.
    template <typename Dispatch>
    std::optional<absl::Status> Complete(Dispatch dispatch) {
        std::optional<absl::Status> result;
        dispatch([&result](IInputDispatcher::DispatchResult done) {
            result = std::move(done.status);
        });
        universe_.input_loop().RunAll();
        return result;
    }

    FakeAvdUniverse universe_;
    IInputDispatcher& dispatcher_ = *universe_.GetInputDispatcher();
};

TEST_F(FakeAvdUniverseTest, TextReachesNoKeyboardAndCompletesOk) {
    const InputSessionId session = dispatcher_.OpenSession({});

    EXPECT_THAT(Complete([&](IInputDispatcher::DispatchCallback done) {
                    dispatcher_.DispatchText(session, "hello 测试_🚀_é", std::move(done));
                }),
                testing::Optional(IsOk()));
}

TEST_F(FakeAvdUniverseTest, TouchHasNoDisplayAndCompletesUnavailable) {
    const InputSessionId session = dispatcher_.OpenSession({});
    PointerEvent touch;
    touch.set_action(PointerAction::POINTER_ACTION_DOWN);
    touch.add_pointers()->set_pointer_id(0);

    EXPECT_THAT(Complete([&](IInputDispatcher::DispatchCallback done) {
                    dispatcher_.DispatchPointer(session, touch, std::move(done));
                }),
                testing::Optional(StatusIs(absl::StatusCode::kUnavailable)));
}

TEST_F(FakeAvdUniverseTest, ShutdownIsIdempotentAndRejectsLaterEvents) {
    const InputSessionId session = dispatcher_.OpenSession({});
    dispatcher_.Shutdown();
    dispatcher_.Shutdown();

    EXPECT_THAT(Complete([&](IInputDispatcher::DispatchCallback done) {
                    dispatcher_.DispatchText(session, "late", std::move(done));
                }),
                testing::Optional(StatusIs(absl::StatusCode::kUnavailable)));
}

TEST_F(FakeAvdUniverseTest, OnPreGrpcShutdownCompletesPendingInputUnavailable) {
    const InputSessionId session = dispatcher_.OpenSession({});
    std::optional<absl::Status> result;
    // Stays pending: the input loop runs only when the test runs it.
    dispatcher_.DispatchText(
            session, "pending 测试_🚀_é",
            [&result](IInputDispatcher::DispatchResult done) { result = std::move(done.status); });
    ASSERT_FALSE(result.has_value());

    universe_.OnPreGrpcShutdown();

    EXPECT_THAT(result, testing::Optional(StatusIs(absl::StatusCode::kUnavailable)));
}

TEST(FakeAvdUniverseLifetimeTest, DispatcherHeldPastTheUniverseIsShutDown) {
    std::shared_ptr<IInputDispatcher> dispatcher;
    InputSessionId session = 0;
    {
        FakeAvdUniverse universe;
        dispatcher = universe.GetInputDispatcher();
        session = dispatcher->OpenSession({});
    }

    std::optional<absl::Status> result;
    dispatcher->DispatchText(session, "late", [&result](IInputDispatcher::DispatchResult done) {
        result = std::move(done.status);
    });
    dispatcher->CloseSession(session);

    EXPECT_THAT(result, testing::Optional(StatusIs(absl::StatusCode::kUnavailable)));
}

TEST(MultiDisplayConfigTest, GuestStartCommandRunsOnStandardApi30To36Avds) {
    AvdProperties props;
    props.avd_type = ::android::goldfish::DeviceType::kPhone;
    props.avd_api = 36;
    EXPECT_THAT(GuestMultiDisplayStartCommand(props),
                testing::Optional(std::string(
                        "am broadcast --user 0 -a com.android.emulator.multidisplay.START "
                        "-n com.android.emulator.multidisplay/.MultiDisplayServiceReceiver")));

    props.avd_api = 30;
    EXPECT_TRUE(GuestMultiDisplayStartCommand(props).has_value());

    props.avd_api = 29;
    EXPECT_EQ(GuestMultiDisplayStartCommand(props), std::nullopt);

    props.avd_api = 37;
    EXPECT_EQ(GuestMultiDisplayStartCommand(props), std::nullopt);
}

TEST(MultiDisplayConfigTest, GuestStartCommandRespectsDeviceTypeAndAutoApiLevel) {
    AvdProperties props;
    props.avd_api = 36;

    props.avd_type = ::android::goldfish::DeviceType::kTv;
    EXPECT_EQ(GuestMultiDisplayStartCommand(props), std::nullopt);

    props.avd_type = ::android::goldfish::DeviceType::kWear;
    EXPECT_EQ(GuestMultiDisplayStartCommand(props), std::nullopt);

    props.avd_type = ::android::goldfish::DeviceType::kAndroidAuto;
    props.avd_api = 33;
    EXPECT_THAT(GuestMultiDisplayStartCommand(props),
                testing::Optional(std::string(
                        "am broadcast -a com.android.emulator.multidisplay.START "
                        "-n com.android.emulator.multidisplay/.MultiDisplayServiceReceiver")));

    props.avd_api = 34;
    EXPECT_THAT(GuestMultiDisplayStartCommand(props),
                testing::Optional(std::string(
                        "am broadcast --user 0 -a com.android.emulator.multidisplay.START "
                        "-n com.android.emulator.multidisplay/.MultiDisplayServiceReceiver")));
}

TEST(MultiDisplayConfigTest, ConfiguredSecondaryDisplaysCollectsValidHwDisplayEntries) {
    AvdProperties props;
    props.avd_type = ::android::goldfish::DeviceType::kPhone;
    props.hw_config.hw_lcd_density = 420;
    props.hw_config.hw_display1_width = 720;
    props.hw_config.hw_display1_height = 1280;
    props.hw_config.hw_display1_density = 320;
    props.hw_config.hw_display1_flag = 0;
    props.hw_config.hw_display3_width = 800;
    props.hw_config.hw_display3_height = 600;
    props.hw_config.hw_display3_density = 0;  // Falls back to hw_lcd_density.
    props.hw_config.hw_display3_flag = 16;

    EXPECT_THAT(ConfiguredSecondaryDisplays(props),
                testing::ElementsAre(
                        ConfiguredSecondaryDisplay{
                            .id = 1, .width = 720, .height = 1280, .dpi = 320, .flags = 0},
                        ConfiguredSecondaryDisplay{
                            .id = 3, .width = 800, .height = 600, .dpi = 420, .flags = 16}));

    // Hinge foldables, TV, and Wear ignore hw_display1..3 secondary virtual displays.
    props.hw_config.hw_sensor_hinge = true;
    EXPECT_TRUE(ConfiguredSecondaryDisplays(props).empty());

    props.hw_config.hw_sensor_hinge = false;
    props.avd_type = ::android::goldfish::DeviceType::kTv;
    EXPECT_TRUE(ConfiguredSecondaryDisplays(props).empty());

    props.avd_type = ::android::goldfish::DeviceType::kPhone;
    props.avd_api = 29;
    EXPECT_TRUE(ConfiguredSecondaryDisplays(props).empty());
}

TEST(BuildBootPropertiesMapTest, LegacyApi26IncludesHeapSizeAndGles31) {
    AvdProperties props;
    props.serial_number = 5554;
    props.avd_api = 26;
    props.timezone = "America/Los_Angeles";
    props.hw_config.hw_lcd_density = 420;
    props.hw_config.vm_heapSize = 256_MiB;

    const auto map = BuildBootPropertiesMap(props, "back");
    EXPECT_THAT(map, testing::UnorderedElementsAre(
                             testing::Pair("qemu.sf.fake_camera", "back"),
                             testing::Pair("qemu.sf.lcd_density", "420"),
                             testing::Pair("net.wifi_mac_prefix", "5554"),
                             testing::Pair("ro.opengles.version", "196609"),
                             testing::Pair("dalvik.vm.heapsize", "256m"),
                             testing::Pair("qemu.timezone", "America/Los_Angeles")));
    EXPECT_THAT(devices::boot::IBootPropertiesDevice::MakeProperties(map), IsOk());
}

TEST(BuildBootPropertiesMapTest, LegacyLogcatBootPropertiesRequireOutputAndMatchApiBoundary) {
    // Unrequested legacy boots (empty logcat_output) omit qemu.cmdline and qemu.logcat.
    for (int api : {24, 26, 30}) {
        AvdProperties props;
        props.serial_number = 5554;
        props.avd_api = api;
        const auto map = BuildBootPropertiesMap(props, "none");
        EXPECT_THAT(map, testing::Not(testing::Contains(testing::Key("qemu.cmdline"))));
        EXPECT_THAT(map, testing::Not(testing::Contains(testing::Key("qemu.logcat"))));
    }

    // Legacy APIs with logcat_output emit qemu.cmdline and qemu.logcat=start.
    for (int api : {24, 26, 30}) {
        AvdProperties props;
        props.serial_number = 5554;
        props.avd_api = api;
        props.logcat_output =
                std::filesystem::path(std::u8string_view(u8"/tmp/测试_🚀_é/logcat.txt"));
        const auto map = BuildBootPropertiesMap(props, "none");
        EXPECT_THAT(
                map,
                testing::Contains(testing::Pair(
                        "qemu.cmdline",
                        "androidboot.logcat=*:V androidboot.consolepipe=qemu_pipe,pipe:logcat")));
        EXPECT_THAT(map, testing::Contains(testing::Pair("qemu.logcat", "start")));
        EXPECT_THAT(devices::boot::IBootPropertiesDevice::MakeProperties(map), IsOk());
    }

    // API 31+ (and unknown API 0) never emit legacy qemud logcat properties even with
    // logcat_output.
    for (int api : {0, 31, 37}) {
        AvdProperties props;
        props.serial_number = 5554;
        props.avd_api = api;
        props.logcat_output = "/tmp/logcat.txt";
        const auto map = BuildBootPropertiesMap(props, "none");
        EXPECT_THAT(map, testing::Not(testing::Contains(testing::Key("qemu.cmdline"))));
        EXPECT_THAT(map, testing::Not(testing::Contains(testing::Key("qemu.logcat"))));
    }
}

TEST(BuildBootPropertiesMapTest, Api37UsesGles32AndOmitsUnsetHeapAndTimezone) {
    AvdProperties props;
    props.serial_number = 5556;
    props.avd_api = 37;
    props.hw_config.hw_lcd_density = 320;
    props.hw_config.vm_heapSize = 0_B;

    const auto map = BuildBootPropertiesMap(props, "none");
    EXPECT_THAT(map, testing::UnorderedElementsAre(testing::Pair("qemu.sf.fake_camera", "none"),
                                                   testing::Pair("qemu.sf.lcd_density", "320"),
                                                   testing::Pair("net.wifi_mac_prefix", "5556"),
                                                   testing::Pair("ro.opengles.version", "196610")));
}

TEST(BuildBootPropertiesMapTest, MinigbmBelowApi37UsesGles32) {
    AvdProperties props;
    props.serial_number = 5554;
    props.avd_api = 34;

    props.minigbm = false;
    EXPECT_THAT(BuildBootPropertiesMap(props, "none"),
                testing::Contains(testing::Pair("ro.opengles.version", "196609")));

    props.minigbm = true;
    EXPECT_THAT(BuildBootPropertiesMap(props, "none"),
                testing::Contains(testing::Pair("ro.opengles.version", "196610")));
}

}  // namespace
}  // namespace goldfish::avd
