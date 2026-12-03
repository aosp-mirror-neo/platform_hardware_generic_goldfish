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

#include "avd_extended_universe.h"

#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "absl/status/status.h"
#include "absl/status/status_matchers.h"
#include "absl/strings/numbers.h"
#include "absl/synchronization/mutex.h"
#include "absl/synchronization/notification.h"
#include "absl/time/clock.h"
#include "absl/time/time.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

#include "android/base/testing/needs_winsock.h"
#include "android/base/testing/test_system.h"
#include "android/crashreport/crash_annotations.h"
#include "android/crashreport/crash_reporter.h"
#include "android/sockets/scoped_socket.h"
#include "fake_qemu_callbacks.h"
#include "goldfish/adb/adb_shell_runner.h"
#include "goldfish/adb/testing/adbkey_test_support.h"
#include "goldfish/archive/deque_reader.h"
#include "goldfish/archive/deque_writer.h"
#include "goldfish/async/libuv_event_loop.h"
#include "goldfish/async/threaded_event_loop.h"
#include "goldfish/avd/avd_properties.h"
#include "goldfish/avd/global_event_loop.h"
#include "goldfish/display/test/fake_multi_display.h"
#include "goldfish/vsock/clear.h"

// clang-format off
// IWYU pragma: begin_keep
#include "qemu/osdep.h"
extern "C" {
#include "qemu/main-loop.h"
}
#undef listen
#undef shutdown
#undef close
// IWYU pragma: end_keep
// clang-format on

extern "C" {
void ResetTestShutdownNotifierState(void);
bool FireTestShutdownNotifier(void);
int GetTestShutdownNotifierRemoveCount(void);
}

namespace goldfish::vsock {
void clear() {}
}  // namespace goldfish::vsock

namespace goldfish::avd {
namespace {

using ::absl_testing::IsOk;
using ::absl_testing::StatusIs;
using ::android::crashreport::CrashReporter;
using ::android::crashreport::kAnnotationExitStarted;
using ::android::crashreport::kAnnotationSessionPhase;
using ::android::crashreport::kAnnotationSnapshots;

class FailingSaveMultiDisplay final : public display::test::FakeMultiDisplay {
  public:
    using FakeMultiDisplay::FakeMultiDisplay;

    absl::Status Save(archive::IWriter& /*writer*/) const override {
        return absl::InternalError("simulated multidisplay save failure");
    }
};

std::unique_ptr<AvdProperties> MakeTestAvdProps(bool snapshots_enabled, int32_t snapshot_version,
                                                int32_t avd_api) {
    auto props = std::make_unique<AvdProperties>();
    props->serial_number = 5554;
    props->adb_port = 5555;
    props->avd_id = "Pixel_9_API_35";
    props->avd_abi = "arm64-v8a";
    props->avd_api = avd_api;
    props->avd_api_str = "35";
    props->build_sdk = "35";
    props->build_id = "AP3A.241005.015";
    props->build_flavor = "sdk_gphone64_arm64-userdebug";
    props->snapshots_enabled = snapshots_enabled;
    props->snapshot_version = snapshot_version;
    props->snapshot_name = "default_boot";
    props->snapshot_update_time = false;
    return props;
}

class AvdExtendedUniverseTest : public ::testing::Test {
  protected:
    void SetUp() override {
        ResetTestShutdownNotifierState();
        auto& reporter = CrashReporter::Get();
        reporter.SetAnnotation(kAnnotationSnapshots, "");
        reporter.SetAnnotation(kAnnotationSessionPhase, "");
        reporter.SetAnnotation(kAnnotationExitStarted, "");
    }
};

TEST_F(AvdExtendedUniverseTest, CreateForTestingSetsInitialSnapshotsCrashAnnotation) {
    {
        auto universe = AvdExtendedUniverse::CreateForTesting(
                MakeTestAvdProps(/*snapshots_enabled=*/true, /*snapshot_version=*/3,
                                 /*avd_api=*/35),
                std::make_unique<display::test::FakeMultiDisplay>(globalEventLoop()),
                /*qemu_loop=*/nullptr);
        EXPECT_EQ(CrashReporter::Get().GetAttachedData(kAnnotationSnapshots),
                  "enabled=1 snapshot_version=3");
    }
    {
        auto universe = AvdExtendedUniverse::CreateForTesting(
                MakeTestAvdProps(/*snapshots_enabled=*/false, /*snapshot_version=*/4,
                                 /*avd_api=*/35),
                std::make_unique<display::test::FakeMultiDisplay>(globalEventLoop()),
                /*qemu_loop=*/nullptr);
        EXPECT_EQ(CrashReporter::Get().GetAttachedData(kAnnotationSnapshots),
                  "enabled=0 snapshot_version=4");
    }
}

TEST_F(AvdExtendedUniverseTest, OnUniverseBuildCompleteSetsRunningGeneralSessionPhase) {
    auto qemu_loop =
            async::ThreadedEventLoop::Create(async::LibuvEventLoop::Create("TestQemuLoop"));
    auto universe = AvdExtendedUniverse::CreateForTesting(
            MakeTestAvdProps(/*snapshots_enabled=*/true, /*snapshot_version=*/3, /*avd_api=*/35),
            std::make_unique<display::test::FakeMultiDisplay>(globalEventLoop()),
            std::move(qemu_loop));

    universe->OnUniverseBuildComplete();

    EXPECT_EQ(CrashReporter::Get().GetAttachedData(kAnnotationSessionPhase), "RUNNING_GENERAL");
}

TEST_F(AvdExtendedUniverseTest, OnSaveUpdatesSnapshotsCrashAnnotationForSuccessAndFailure) {
    {
        auto universe = AvdExtendedUniverse::CreateForTesting(
                MakeTestAvdProps(/*snapshots_enabled=*/true, /*snapshot_version=*/3,
                                 /*avd_api=*/35),
                std::make_unique<display::test::FakeMultiDisplay>(globalEventLoop()),
                /*qemu_loop=*/nullptr);

        std::deque<uint8_t> buf;
        archive::DequeWriter writer(&buf);
        universe->OnPreSave();
        ASSERT_THAT(universe->OnSave(writer), IsOk());
        EXPECT_EQ(CrashReporter::Get().GetAttachedData(kAnnotationSnapshots),
                  "enabled=1 snapshot_version=3 last_op=save ok=1");
    }

    {
        auto universe = AvdExtendedUniverse::CreateForTesting(
                MakeTestAvdProps(/*snapshots_enabled=*/true, /*snapshot_version=*/3,
                                 /*avd_api=*/35),
                std::make_unique<FailingSaveMultiDisplay>(globalEventLoop()),
                /*qemu_loop=*/nullptr);

        std::deque<uint8_t> buf;
        archive::DequeWriter writer(&buf);
        universe->OnPreSave();
        EXPECT_FALSE(universe->OnSave(writer).ok());
        EXPECT_EQ(CrashReporter::Get().GetAttachedData(kAnnotationSnapshots),
                  "enabled=1 snapshot_version=3 last_op=save ok=0");
    }
}

TEST_F(AvdExtendedUniverseTest, OnLoadAndOnPostLoadUpdateSnapshotsCrashAnnotation) {
    std::deque<uint8_t> saved_buf;
    {
        auto saving_universe = AvdExtendedUniverse::CreateForTesting(
                MakeTestAvdProps(/*snapshots_enabled=*/true, /*snapshot_version=*/3,
                                 /*avd_api=*/35),
                std::make_unique<display::test::FakeMultiDisplay>(globalEventLoop()),
                /*qemu_loop=*/nullptr);
        archive::DequeWriter saved_writer(&saved_buf);
        saving_universe->OnPreSave();
        ASSERT_THAT(saving_universe->OnSave(saved_writer), IsOk());
    }

    // Config mismatch (saved API 35 vs expected API 36).
    {
        auto mismatched_universe = AvdExtendedUniverse::CreateForTesting(
                MakeTestAvdProps(/*snapshots_enabled=*/true, /*snapshot_version=*/3,
                                 /*avd_api=*/36),
                std::make_unique<display::test::FakeMultiDisplay>(globalEventLoop()),
                /*qemu_loop=*/nullptr);
        auto mismatch_buf = saved_buf;
        archive::DequeReader reader(&mismatch_buf);
        mismatched_universe->OnPreLoad();
        EXPECT_THAT(mismatched_universe->OnLoad(reader),
                    StatusIs(absl::StatusCode::kFailedPrecondition));
        EXPECT_EQ(CrashReporter::Get().GetAttachedData(kAnnotationSnapshots),
                  "enabled=1 snapshot_version=3 last_op=load ok=0 mismatch=1");
    }

    // Truncated stream (non-mismatch load failure).
    {
        auto universe = AvdExtendedUniverse::CreateForTesting(
                MakeTestAvdProps(/*snapshots_enabled=*/true, /*snapshot_version=*/3,
                                 /*avd_api=*/35),
                std::make_unique<display::test::FakeMultiDisplay>(globalEventLoop()),
                /*qemu_loop=*/nullptr);
        std::deque<uint8_t> empty_buf;
        archive::DequeReader empty_reader(&empty_buf);
        universe->OnPreLoad();
        EXPECT_THAT(universe->OnLoad(empty_reader), StatusIs(absl::StatusCode::kDataLoss));
        EXPECT_EQ(CrashReporter::Get().GetAttachedData(kAnnotationSnapshots),
                  "enabled=1 snapshot_version=3 last_op=load ok=0 mismatch=0");
    }

    // Successful load + post-load.
    {
        auto universe = AvdExtendedUniverse::CreateForTesting(
                MakeTestAvdProps(/*snapshots_enabled=*/true, /*snapshot_version=*/3,
                                 /*avd_api=*/35),
                std::make_unique<display::test::FakeMultiDisplay>(globalEventLoop()),
                /*qemu_loop=*/nullptr);
        auto valid_buf = saved_buf;
        archive::DequeReader reader(&valid_buf);
        universe->OnPreLoad();
        ASSERT_THAT(universe->OnLoad(reader), IsOk());
        ASSERT_THAT(universe->OnPostLoad(), IsOk());
        EXPECT_EQ(CrashReporter::Get().GetAttachedData(kAnnotationSnapshots),
                  "enabled=1 snapshot_version=3 last_op=load ok=1");
    }
}

TEST_F(AvdExtendedUniverseTest,
       ShutdownNotifierSetsExitCrashAnnotationsAndUnregistersOnDestruction) {
    auto universe = AvdExtendedUniverse::CreateForTesting(
            MakeTestAvdProps(/*snapshots_enabled=*/true, /*snapshot_version=*/3, /*avd_api=*/35),
            std::make_unique<display::test::FakeMultiDisplay>(globalEventLoop()),
            /*qemu_loop=*/nullptr);
    CrashReporter::Get().SetAnnotation(kAnnotationSessionPhase, "RUNNING_GENERAL");
    CrashReporter::Get().SetAnnotation(kAnnotationExitStarted, "false");
    EXPECT_EQ(GetTestShutdownNotifierRemoveCount(), 0);

    EXPECT_TRUE(FireTestShutdownNotifier());
    EXPECT_EQ(CrashReporter::Get().GetAttachedData(kAnnotationSessionPhase), "EXIT_GENERAL");
    EXPECT_EQ(CrashReporter::Get().GetAttachedData(kAnnotationExitStarted), "true");

    universe.reset();
    EXPECT_EQ(GetTestShutdownNotifierRemoveCount(), 1);
    EXPECT_FALSE(FireTestShutdownNotifier());
}

TEST_F(AvdExtendedUniverseTest, OnPreGrpcShutdownSetsExitCrashAnnotationsBeforeDestruction) {
    auto qemu_loop =
            async::ThreadedEventLoop::Create(async::LibuvEventLoop::Create("TestQemuLoop"));
    auto universe = AvdExtendedUniverse::CreateForTesting(
            MakeTestAvdProps(/*snapshots_enabled=*/true, /*snapshot_version=*/3, /*avd_api=*/35),
            std::make_unique<display::test::FakeMultiDisplay>(globalEventLoop()),
            std::move(qemu_loop));
    CrashReporter::Get().SetAnnotation(kAnnotationSessionPhase, "RUNNING_GENERAL");
    CrashReporter::Get().SetAnnotation(kAnnotationExitStarted, "false");

    fake_qemu_reset();
    fake_qemu_set_bql_tracking(true);
    bql_lock();
    universe->OnPreGrpcShutdown();
    bql_unlock();
    fake_qemu_set_bql_tracking(false);

    EXPECT_EQ(CrashReporter::Get().GetAttachedData(kAnnotationSessionPhase), "EXIT_GENERAL");
    EXPECT_EQ(CrashReporter::Get().GetAttachedData(kAnnotationExitStarted), "true");
}

TEST_F(AvdExtendedUniverseTest, DestructorSetsExitSessionPhaseAndExitStartedAnnotations) {
    auto universe = AvdExtendedUniverse::CreateForTesting(
            MakeTestAvdProps(/*snapshots_enabled=*/true, /*snapshot_version=*/3, /*avd_api=*/35),
            std::make_unique<display::test::FakeMultiDisplay>(globalEventLoop()),
            /*qemu_loop=*/nullptr);
    CrashReporter::Get().SetAnnotation(kAnnotationSessionPhase, "RUNNING_GENERAL");
    ASSERT_EQ(CrashReporter::Get().GetAttachedData(kAnnotationExitStarted), "");

    universe.reset();

    EXPECT_EQ(CrashReporter::Get().GetAttachedData(kAnnotationSessionPhase), "EXIT_GENERAL");
    EXPECT_EQ(CrashReporter::Get().GetAttachedData(kAnnotationExitStarted), "true");
}

TEST_F(AvdExtendedUniverseTest, BootCompletePublishesFoldableDisplayFeatures) {
    auto props = MakeTestAvdProps(/*snapshots_enabled=*/true, /*snapshot_version=*/3,
                                  /*avd_api=*/37);
    props->hw_config.hw_sensor_hinge = true;
    props->hw_config.hw_sensor_hinge_count = 1;
    props->hw_config.hw_sensor_hinge_type = 1;
    props->hw_config.hw_sensor_hinge_sub_type = 0;
    props->hw_config.hw_sensor_hinge_ranges = "0-180";
    props->hw_config.hw_sensor_hinge_defaults = "180";
    props->hw_config.hw_sensor_hinge_areas = "1224-0-0-1848";

    absl::Mutex mu;
    std::vector<std::string> commands;
    absl::Notification ran;
    std::shared_ptr<async::EventLoop> adb_loop =
            async::ThreadedEventLoop::Create(async::LibuvEventLoop::Create("TestAdbLoop"));
    ASSERT_NE(adb_loop, nullptr);
    auto adb_shell = std::make_unique<adb::AdbShellRunner>(
            [&](const std::string& command) {
                const absl::MutexLock lock(&mu);
                commands.push_back(command);
                if (!ran.HasBeenNotified()) {
                    ran.Notify();
                }
                return absl::OkStatus();
            },
            adb_loop);

    auto universe = AvdExtendedUniverse::CreateForTesting(
            std::move(props), std::make_unique<display::test::FakeMultiDisplay>(globalEventLoop()),
            /*qemu_loop=*/nullptr, std::move(adb_shell));

    universe->GetGuestStatus().SetBootComplete(absl::Now());
    ASSERT_TRUE(ran.WaitForNotificationWithTimeout(absl::Seconds(5)));

    // Destroy universe (and its AdbShellRunner) before adb_loop.
    universe.reset();
    adb_loop.reset();

    const absl::MutexLock lock(&mu);
    EXPECT_THAT(commands,
                ::testing::ElementsAre(
                        "settings put global display_features 'fold-[1224,0,1224,1848]'"));
}

TEST_F(AvdExtendedUniverseTest, BootCompleteCoalescesDisplayFeaturesAcrossSnapshotLoad) {
    auto props = MakeTestAvdProps(/*snapshots_enabled=*/true, /*snapshot_version=*/3,
                                  /*avd_api=*/37);
    props->hw_config.hw_sensor_hinge = true;
    props->hw_config.hw_sensor_hinge_count = 1;
    props->hw_config.hw_sensor_hinge_type = 1;
    props->hw_config.hw_sensor_hinge_sub_type = 1;
    props->hw_config.hw_sensor_hinge_ranges = "0-180";
    props->hw_config.hw_sensor_hinge_defaults = "180";
    props->hw_config.hw_sensor_hinge_areas = "1038-0-0-2152";

    absl::Mutex mu;
    std::vector<std::string> commands;
    absl::Notification blocker_started;
    absl::Notification release_blocker;
    std::shared_ptr<async::EventLoop> adb_loop =
            async::ThreadedEventLoop::Create(async::LibuvEventLoop::Create("TestAdbLoop"));
    ASSERT_NE(adb_loop, nullptr);
    auto adb_shell = std::make_unique<adb::AdbShellRunner>(
            [&](const std::string& command) {
                {
                    const absl::MutexLock lock(&mu);
                    commands.push_back(command);
                }
                if (command == "blocker") {
                    blocker_started.Notify();
                    release_blocker.WaitForNotificationWithTimeout(absl::Seconds(5));
                }
                return absl::OkStatus();
            },
            adb_loop);

    auto universe = AvdExtendedUniverse::CreateForTesting(
            std::move(props), std::make_unique<display::test::FakeMultiDisplay>(globalEventLoop()),
            /*qemu_loop=*/nullptr, std::move(adb_shell));

    // Hold the AdbShellRunner worker busy so both boot-complete jobs enqueue
    // behind it and coalesce under the "display_features" key.
    universe->GetAdbShell()->Run({"blocker"}, adb::AdbShellRunner::kQuickRetry, "",
                                 [](const absl::Status&) {});
    ASSERT_TRUE(blocker_started.WaitForNotificationWithTimeout(absl::Seconds(5)));

    universe->GetGuestStatus().SetBootComplete(absl::Now());
    ASSERT_THAT(universe->OnPostLoad(), IsOk());

    release_blocker.Notify();
    // Three flushes drain blocker -> Next -> Job 1 -> Next -> any un-coalesced Job 2.
    for (int i = 0; i < 3; ++i) {
        absl::Notification flushed;
        ASSERT_THAT(adb_loop->Post([&flushed] { flushed.Notify(); }), IsOk());
        ASSERT_TRUE(flushed.WaitForNotificationWithTimeout(absl::Seconds(5)));
    }

    universe.reset();
    adb_loop.reset();

    const absl::MutexLock lock(&mu);
    EXPECT_THAT(commands,
                ::testing::ElementsAre(
                        "blocker",
                        "settings put global display_features 'hinge-[1038,0,1038,2152]'"));
}

TEST_F(AvdExtendedUniverseTest,
       BootCompleteSkipsDisplayFeaturesForNonFoldableResizableAndInvalidConfigs) {
    struct Case {
        const char* name;
        std::function<void(AvdProperties&)> configure;
    };
    const Case cases[] = {
        {"non_foldable", [](AvdProperties&) {}},
        {"resizable",
         [](AvdProperties& p) {
             p.hw_config.hw_sensor_hinge = true;
             p.hw_config.hw_sensor_hinge_count = 1;
             p.hw_config.hw_sensor_hinge_type = 1;
             p.hw_config.hw_sensor_hinge_ranges = "0-180";
             p.hw_config.hw_sensor_hinge_defaults = "180";
             p.hw_config.hw_sensor_hinge_areas = "1224-0-0-1848";
             p.hw_config.hw_resizable_configs = "phone-0-1080-2400-420,foldable-1-2208-1840-420";
         }},
        {"invalid_hinge",
         [](AvdProperties& p) {
             p.hw_config.hw_sensor_hinge = true;
             p.hw_config.hw_sensor_hinge_count = 1;
             p.hw_config.hw_sensor_hinge_type = 1;
             p.hw_config.hw_sensor_hinge_ranges = "0-180";
             p.hw_config.hw_sensor_hinge_defaults = "180";
             p.hw_config.hw_sensor_hinge_areas = "malformed";
         }},
    };

    for (const Case& c : cases) {
        SCOPED_TRACE(c.name);
        auto props = MakeTestAvdProps(/*snapshots_enabled=*/true, /*snapshot_version=*/3,
                                      /*avd_api=*/37);
        c.configure(*props);

        absl::Mutex mu;
        std::vector<std::string> commands;
        std::shared_ptr<async::EventLoop> adb_loop =
                async::ThreadedEventLoop::Create(async::LibuvEventLoop::Create("TestAdbLoop"));
        ASSERT_NE(adb_loop, nullptr);
        auto adb_shell = std::make_unique<adb::AdbShellRunner>(
                [&](const std::string& command) {
                    const absl::MutexLock lock(&mu);
                    commands.push_back(command);
                    return absl::OkStatus();
                },
                adb_loop);

        auto universe = AvdExtendedUniverse::CreateForTesting(
                std::move(props),
                std::make_unique<display::test::FakeMultiDisplay>(globalEventLoop()),
                /*qemu_loop=*/nullptr, std::move(adb_shell));

        universe->GetGuestStatus().SetBootComplete(absl::Now());
        // Flush the loop to ensure no async ADB command was enqueued.
        absl::Notification flushed;
        ASSERT_THAT(adb_loop->Post([&flushed] { flushed.Notify(); }), IsOk());
        ASSERT_TRUE(flushed.WaitForNotificationWithTimeout(absl::Seconds(5)));

        universe.reset();
        adb_loop.reset();

        const absl::MutexLock lock(&mu);
        EXPECT_THAT(commands, ::testing::IsEmpty());
    }
}

TEST_F(AvdExtendedUniverseTest, BootCompleteAndPostLoadEnableDeviceSkinOverlay) {
    auto props = MakeTestAvdProps(/*snapshots_enabled=*/true, /*snapshot_version=*/3,
                                  /*avd_api=*/37);
    props->device_skin_overlay = "pixel_9_pro_fold";

    absl::Mutex mu;
    std::vector<std::string> commands;
    absl::Notification first_ran;
    absl::Notification second_ran;
    std::shared_ptr<async::EventLoop> adb_loop =
            async::ThreadedEventLoop::Create(async::LibuvEventLoop::Create("TestAdbLoop"));
    ASSERT_NE(adb_loop, nullptr);
    auto adb_shell = std::make_unique<adb::AdbShellRunner>(
            [&](const std::string& command) {
                const absl::MutexLock lock(&mu);
                commands.push_back(command);
                if (commands.size() == 1) {
                    first_ran.Notify();
                } else if (commands.size() == 2) {
                    second_ran.Notify();
                }
                return absl::OkStatus();
            },
            adb_loop);

    auto universe = AvdExtendedUniverse::CreateForTesting(
            std::move(props), std::make_unique<display::test::FakeMultiDisplay>(globalEventLoop()),
            /*qemu_loop=*/nullptr, std::move(adb_shell));

    universe->GetGuestStatus().SetBootComplete(absl::Now());
    ASSERT_TRUE(first_ran.WaitForNotificationWithTimeout(absl::Seconds(5)));

    ASSERT_THAT(universe->OnPostLoad(), IsOk());
    ASSERT_TRUE(second_ran.WaitForNotificationWithTimeout(absl::Seconds(5)));

    universe.reset();
    adb_loop.reset();

    const absl::MutexLock lock(&mu);
    ASSERT_EQ(commands.size(), 2u);
    for (const std::string& cmd : commands) {
        EXPECT_THAT(cmd, ::testing::HasSubstr("cmd overlay list"));
        EXPECT_THAT(cmd, ::testing::HasSubstr("com.*.pixel_9_pro_fold)"));
        EXPECT_THAT(cmd,
                    ::testing::HasSubstr("cmd overlay enable-exclusive --user current --category"));
        EXPECT_THAT(cmd, ::testing::HasSubstr("cmd overlay enable-exclusive --user 0 --category"));
    }
}

TEST_F(AvdExtendedUniverseTest, BootCompleteSkipsInvalidDeviceSkinOverlay) {
    auto props = MakeTestAvdProps(/*snapshots_enabled=*/true, /*snapshot_version=*/3,
                                  /*avd_api=*/37);
    props->device_skin_overlay = "pixel_9;rm -rf /";

    absl::Mutex mu;
    std::vector<std::string> commands;
    std::shared_ptr<async::EventLoop> adb_loop =
            async::ThreadedEventLoop::Create(async::LibuvEventLoop::Create("TestAdbLoop"));
    ASSERT_NE(adb_loop, nullptr);
    auto adb_shell = std::make_unique<adb::AdbShellRunner>(
            [&](const std::string& command) {
                const absl::MutexLock lock(&mu);
                commands.push_back(command);
                return absl::OkStatus();
            },
            adb_loop);

    auto universe = AvdExtendedUniverse::CreateForTesting(
            std::move(props), std::make_unique<display::test::FakeMultiDisplay>(globalEventLoop()),
            /*qemu_loop=*/nullptr, std::move(adb_shell));

    universe->GetGuestStatus().SetBootComplete(absl::Now());
    absl::Notification flushed;
    ASSERT_THAT(adb_loop->Post([&flushed] { flushed.Notify(); }), IsOk());
    ASSERT_TRUE(flushed.WaitForNotificationWithTimeout(absl::Seconds(5)));

    universe.reset();
    adb_loop.reset();

    const absl::MutexLock lock(&mu);
    EXPECT_THAT(commands, ::testing::IsEmpty());
}

TEST_F(AvdExtendedUniverseTest, BootCompleteAndPostLoadCoalesceDeviceSkinOverlay) {
    auto props = MakeTestAvdProps(/*snapshots_enabled=*/true, /*snapshot_version=*/3,
                                  /*avd_api=*/37);
    props->device_skin_overlay = "pixel_9_pro_fold";

    absl::Mutex mu;
    std::vector<std::string> commands;
    absl::Notification blocker_started;
    absl::Notification release_blocker;
    std::shared_ptr<async::EventLoop> adb_loop =
            async::ThreadedEventLoop::Create(async::LibuvEventLoop::Create("TestAdbLoop"));
    ASSERT_NE(adb_loop, nullptr);
    auto adb_shell = std::make_unique<adb::AdbShellRunner>(
            [&](const std::string& command) {
                {
                    const absl::MutexLock lock(&mu);
                    commands.push_back(command);
                }
                if (command == "blocker") {
                    blocker_started.Notify();
                    release_blocker.WaitForNotificationWithTimeout(absl::Seconds(5));
                }
                return absl::OkStatus();
            },
            adb_loop);

    auto universe = AvdExtendedUniverse::CreateForTesting(
            std::move(props), std::make_unique<display::test::FakeMultiDisplay>(globalEventLoop()),
            /*qemu_loop=*/nullptr, std::move(adb_shell));

    // Hold the AdbShellRunner worker busy so both boot-complete jobs enqueue
    // behind it and coalesce under the "device_skin_overlay" key.
    universe->GetAdbShell()->Run({"blocker"}, adb::AdbShellRunner::kQuickRetry, "",
                                 [](const absl::Status&) {});
    ASSERT_TRUE(blocker_started.WaitForNotificationWithTimeout(absl::Seconds(5)));

    universe->GetGuestStatus().SetBootComplete(absl::Now());
    ASSERT_THAT(universe->OnPostLoad(), IsOk());

    release_blocker.Notify();
    for (int i = 0; i < 3; ++i) {
        absl::Notification flushed;
        ASSERT_THAT(adb_loop->Post([&flushed] { flushed.Notify(); }), IsOk());
        ASSERT_TRUE(flushed.WaitForNotificationWithTimeout(absl::Seconds(5)));
    }

    universe.reset();
    adb_loop.reset();

    const absl::MutexLock lock(&mu);
    ASSERT_EQ(commands.size(), 2u);
    EXPECT_EQ(commands[0], "blocker");
    EXPECT_THAT(commands[1], ::testing::HasSubstr("com.*.pixel_9_pro_fold)"));
}

TEST_F(AvdExtendedUniverseTest, ResolveAdbSerialNumberUsesAdbPortMinusOneWhenAvailable) {
    AvdProperties props;
    props.serial_number = 5554;
    props.adb_port = 5555;
    EXPECT_EQ(AvdExtendedUniverse::ResolveAdbSerialNumber(props), 5554);

    // Non-adjacent `-ports <console>,<adb>` ports: ADB registers `emulator-<adb_port - 1>`.
    props.serial_number = 10003;
    props.adb_port = 10000;
    EXPECT_EQ(AvdExtendedUniverse::ResolveAdbSerialNumber(props), 9999);

    // Fallback when `adb_port` is unset or invalid.
    props.serial_number = 5554;
    props.adb_port = 0;
    EXPECT_EQ(AvdExtendedUniverse::ResolveAdbSerialNumber(props), 5554);
    props.adb_port = 1;
    EXPECT_EQ(AvdExtendedUniverse::ResolveAdbSerialNumber(props), 5554);
}

TEST_F(AvdExtendedUniverseTest, DefaultAdbShellRunnerUsesAdbPortMinusOneForNonAdjacentPorts) {
    android::base::TestSystem sys("");

    android::base::ScopedSocket listener(android::base::socketTcp4LoopbackServer(/*port=*/0));
    bool use_ipv6 = false;
    if (!listener.valid()) {
        listener.reset(android::base::socketTcp6LoopbackServer(/*port=*/0));
        use_ipv6 = true;
    }
    ASSERT_TRUE(listener.valid());
    const int port = android::base::socketGetPort(listener.get());
    ASSERT_GT(port, 0);

    std::string received_transport;
    std::string received_shell;
    absl::Notification handled;
    std::thread server_thread([&]() {
        android::base::ScopedSocket client(android::base::socketAcceptAny(listener.get()));
        if (!client.valid()) {
            return;
        }
        auto read_msg = [&](std::string* out) -> bool {
            char hdr[4];
            if (!android::base::socketRecvAll(client.get(), hdr, sizeof(hdr))) {
                return false;
            }
            uint32_t len = 0;
            if (!absl::SimpleHexAtoi(std::string_view(hdr, sizeof(hdr)), &len)) {
                return false;
            }
            out->assign(len, '\0');
            return android::base::socketRecvAll(client.get(), out->data(), len);
        };
        if (read_msg(&received_transport)) {
            constexpr std::string_view kOkay = "OKAY";
            android::base::socketSendAll(client.get(), kOkay.data(), kOkay.size());
            if (read_msg(&received_shell)) {
                android::base::socketSendAll(client.get(), kOkay.data(), kOkay.size());
            }
        }
        handled.Notify();
    });

    const adb::testing::ScopedDefaultAdbClientPort scoped_adb_port(port);
    auto props = MakeTestAvdProps(/*snapshots_enabled=*/true, /*snapshot_version=*/3,
                                  /*avd_api=*/33);
    props->serial_number = 10003;
    props->adb_port = 10000;
    props->snapshot_update_time = true;

    auto universe = AvdExtendedUniverse::CreateForTesting(
            std::move(props), std::make_unique<display::test::FakeMultiDisplay>(globalEventLoop()),
            /*qemu_loop=*/nullptr);
    ASSERT_THAT(universe->OnPostLoad(), IsOk());

    const bool got_request = handled.WaitForNotificationWithTimeout(absl::Seconds(5));
    if (!got_request) {
        // Wake the blocking accept() so server_thread joins cleanly on failure.
        android::base::ScopedSocket wake(use_ipv6 ? android::base::socketTcp6LoopbackClient(port)
                                                  : android::base::socketTcp4LoopbackClient(port));
    }
    universe.reset();
    server_thread.join();

    ASSERT_TRUE(got_request);
    EXPECT_EQ(received_transport, "host:transport:emulator-9999");
    EXPECT_THAT(received_shell, ::testing::StartsWith("shell:cmd alarm set-time "));
}

}  // namespace
}  // namespace goldfish::avd
