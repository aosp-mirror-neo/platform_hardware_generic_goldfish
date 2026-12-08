// Copyright 2025 The Android Open Source Project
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

#include "goldfish/display/display.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#include "absl/base/thread_annotations.h"
#include "absl/cleanup/cleanup.h"
#include "absl/status/status.h"
#include "absl/status/status_matchers.h"
#include "absl/status/statusor.h"
#include "absl/synchronization/mutex.h"
#include "absl/synchronization/notification.h"
#include "absl/time/clock.h"
#include "absl/time/time.h"
#include "absl/types/span.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

#include "android/goldfish/fake_hardware_config.h"
#include "android/status/status_matcher_macros.h"
#include "goldfish/adb/adb_shell_runner.h"
#include "goldfish/archive/deque_archive.h"
#include "goldfish/async/libuv_event_loop.h"
#include "goldfish/async/testing/test_event_loop.h"
#include "goldfish/async/threaded_event_loop.h"
#include "goldfish/avd/avd_properties.h"
#include "goldfish/avd/fake_avd_universe.h"
#include "goldfish/devices/multidisplay/multidisplay_device.h"
#include "goldfish/devices/test_connector_registry.h"
#include "goldfish/display/abstract_multi_display.h"
#include "goldfish/display/cpu_read_pipeline.h"
#include "goldfish/display/frame.h"
#include "goldfish/display/test/fake_multi_display.h"
#include "goldfish/display/virtual_display.h"
#include "goldfish/legacy/goldfish_gpu/goldfish_gpu.h"
#include "goldfish/legacy/goldfish_gpu/testing/mock_gfxstream.h"
#include "goldfish/sensors/physical_model.h"
#include "goldfish/system/testing/fake_clocks.h"
#include "image_writer_test_utils.h"

using goldfish::async::EventLoop;
using goldfish::display::Dimensions;
using goldfish::display::EvDevEvent;
using goldfish::display::EvDevEvents;
using goldfish::display::FrameEvent;
using goldfish::display::FrameId;
using goldfish::display::IDisplay;
using goldfish::display::ImageRotation;
using goldfish::display::ReadRequest;
using goldfish::display::ReadTarget;
using goldfish::display::Slot;
using goldfish::display::SlotLease;

namespace {

class DummySlot final : public Slot {
  public:
    explicit DummySlot(Dimensions dims) : dims_(dims) {}
    Dimensions size() const override { return dims_; }

  protected:
    absl::Status DoReadInto(const ReadRequest& /*read*/, const ReadTarget& /*dst*/) const override {
        return absl::OkStatus();
    }

  private:
    Dimensions dims_;
};

constexpr size_t kRgbaBytesPerPixel = 4U;
constexpr std::array<uint8_t, 8> kPngSignature = {
    0x89U, 0x50U, 0x4EU, 0x47U, 0x0DU, 0x0AU, 0x1AU, 0x0AU,
};

struct RecordedRgbaReads {
    absl::Mutex mutex;
    std::vector<const uint8_t*> dst_ptrs ABSL_GUARDED_BY(mutex);

    void Record(const uint8_t* ptr) {
        const absl::MutexLock lock(mutex);
        dst_ptrs.push_back(ptr);
    }

    std::vector<const uint8_t*> Snapshot() {
        const absl::MutexLock lock(mutex);
        return dst_ptrs;
    }
};

class RecordingRgbaSlot final : public Slot {
  public:
    RecordingRgbaSlot(Dimensions dims, std::shared_ptr<RecordedRgbaReads> reads)
            : dims_(dims)
            , pixels_(goldfish::display::test_utils::MakeSyntheticScreenshot(
                      dims.width, dims.height, static_cast<unsigned int>(kRgbaBytesPerPixel)))
            , reads_(std::move(reads)) {}

    Dimensions size() const override { return dims_; }

  protected:
    absl::Status DoReadInto(const ReadRequest& read, const ReadTarget& dst) const override {
        const auto* rgba = std::get_if<goldfish::display::Rgba8888Target>(&dst);
        if (rgba == nullptr) {
            return absl::InvalidArgumentError(
                    "RecordingRgbaSlot requires an Rgba8888Target destination; pass "
                    "PixelFormat::kPng or PixelFormat::kRgba8888.");
        }
        const size_t row_bytes = static_cast<size_t>(read.output.width) * kRgbaBytesPerPixel;
        const size_t stride = (rgba->plane.stride == 0U) ? row_bytes : rgba->plane.stride;
        for (uint32_t y = 0U; y < read.output.height; ++y) {
            std::memcpy(rgba->plane.data.data() + (static_cast<size_t>(y) * stride),
                        pixels_.data() + (static_cast<size_t>(y) * row_bytes), row_bytes);
        }
        reads_->Record(rgba->plane.data.data());
        return absl::OkStatus();
    }

  private:
    Dimensions dims_;
    std::vector<uint8_t> pixels_;
    std::shared_ptr<RecordedRgbaReads> reads_;
};

// Test Display implementation for unit testing.
class TestDisplay : public IDisplay {
  public:
    TestDisplay(EventLoop* loop, uint8_t id, uint32_t width, uint32_t height)
            : IDisplay(loop, id, width, height) {}

    void SendEvDevEvent(uint16_t /*type*/, uint16_t /*code*/, uint32_t /*value*/) override {}
    void SendEvDevReport(EvDevEvents /*events*/) override {}
    void WriteEvDevReportOnLoop(absl::Span<const EvDevEvent> /*events*/) override {}
    bool IsInputActive() const override { return false; }
    uint64_t InputActiveGeneration() const override { return 0; }

    void UpdateDimensions(uint32_t w, uint32_t h) { SetDimensions(w, h); }

    void Incoming() {
        frames()->PublishFrame(SlotLease(std::make_unique<DummySlot>(GetDimensions())),
                               absl::Now());
    }

    void PublishSlot(std::unique_ptr<const Slot> slot) {
        frames()->PublishFrame(SlotLease(std::move(slot)), absl::Now());
    }
};

class LifecycleMockDisplay final : public TestDisplay {
  public:
    LifecycleMockDisplay(EventLoop* loop, uint8_t id, uint32_t width, uint32_t height,
                         bool publish_on_demand = false)
            : TestDisplay(loop, id, width, height), publish_on_demand_(publish_on_demand) {}
    // OnDemand uses the members below.
    ~LifecycleMockDisplay() override { StopProducerCalls(); }

    void OnDemand(bool has_consumers) override {
        if (has_consumers) {
            demand_true_count.fetch_add(1);
            if (publish_on_demand_) {
                Incoming();
            }
            if (!demand_enabled.HasBeenNotified()) {
                demand_enabled.Notify();
            }
        } else {
            demand_false_count.fetch_add(1);
            if (!demand_disabled.HasBeenNotified()) {
                demand_disabled.Notify();
            }
        }
    }

    std::atomic<int> demand_true_count{0};
    std::atomic<int> demand_false_count{0};
    absl::Notification demand_enabled;
    absl::Notification demand_disabled;

  private:
    bool publish_on_demand_;
};

// Its producer hooks use member state that its destructor tears down, so a
// hook running into destruction dereferences null (and ASAN reports it).
class HookStateDisplay : public TestDisplay {
  public:
    using TestDisplay::TestDisplay;

    std::weak_ptr<goldfish::display::IFrameProducer> Producer() const { return weak_producer(); }

    void OnDemand(bool /*warm*/) override { Touch(); }
    void OnFrameRequested() override { Touch(); }

  private:
    void Touch() {
        ++*state_;
        absl::SleepFor(absl::Microseconds(20));  // Widens the race with destruction.
        ++*state_;
    }

    std::unique_ptr<int> state_ = std::make_unique<int>(0);
};

// A HookStateDisplay for use without a shared_ptr: stops hook calls first.
class UnownedHookDisplay final : public HookStateDisplay {
  public:
    using HookStateDisplay::HookStateDisplay;
    ~UnownedHookDisplay() override { StopProducerCalls(); }
};

}  // namespace

class DisplayTest : public ::testing::Test {
  protected:
    void SetUp() override {
        loop_ = ::goldfish::async::ThreadedEventLoop::Create(
                ::goldfish::async::LibuvEventLoop::Create());
    }

    void TearDown() override { loop_.reset(); }

    std::unique_ptr<EventLoop> loop_;
};

TEST_F(DisplayTest, WaitForFrameTimeout) {
    const TestDisplay display(loop_.get(), 0, 100, 100);
    const FrameId initial_seq = display.CurrentFrameId();

    auto result = display.WaitForFrame(absl::Now() + absl::Milliseconds(10), initial_seq);
    EXPECT_FALSE(result.ok());
    EXPECT_EQ(result.status().code(), absl::StatusCode::kDeadlineExceeded);
}

TEST_F(DisplayTest, WaitForFrameSuccess) {
    TestDisplay display(loop_.get(), 0, 100, 100);
    const FrameId initial_seq = display.CurrentFrameId();

    std::thread frame_updater([&display]() {
        absl::SleepFor(absl::Milliseconds(5));
        display.Incoming();
    });

    auto result = display.WaitForFrame(absl::Now() + absl::Seconds(1), initial_seq);
    EXPECT_TRUE(result.ok());
    frame_updater.join();
}

TEST_F(DisplayTest, WaitForFreshFrameSuccess) {
    LifecycleMockDisplay display(loop_.get(), 0, 100, 100, /*publish_on_demand=*/true);

    auto result = display.WaitForFreshFrame(absl::Now() + absl::Seconds(1));
    ASSERT_TRUE(result.ok());
    EXPECT_NE(*result, nullptr);
    EXPECT_EQ((*result)->dimensions(), (Dimensions{100, 100}));
}

TEST_F(DisplayTest, WaitForFreshFrameTimeout) {
    const TestDisplay display(loop_.get(), 0, 100, 100);

    auto result = display.WaitForFreshFrame(absl::Now() + absl::Milliseconds(10));
    EXPECT_FALSE(result.ok());
    EXPECT_EQ(result.status().code(), absl::StatusCode::kDeadlineExceeded);
}

TEST_F(DisplayTest, GetDimensions) {
    const uint32_t width = 800;
    const uint32_t height = 600;
    const TestDisplay display(loop_.get(), 0, width, height);
    const Dimensions dims = display.GetDimensions();
    EXPECT_EQ(dims.width, width);
    EXPECT_EQ(dims.height, height);
}

TEST_F(DisplayTest, SetDimensions) {
    TestDisplay display(loop_.get(), 0, 100, 100);
    display.UpdateDimensions(1920, 1080);
    const Dimensions dims = display.GetDimensions();
    EXPECT_EQ(dims.width, 1920);
    EXPECT_EQ(dims.height, 1080);
}

TEST_F(DisplayTest, ThreadSafeDimensions) {
    TestDisplay display(loop_.get(), 0, 100, 101);
    std::atomic<bool> running{true};

    std::thread writer([&]() {
        uint32_t i = 0;
        while (running) {
            display.UpdateDimensions(i, i + 1);
            i++;
        }
    });

    for (int i = 0; i < 10000; ++i) {
        const Dimensions dims = display.GetDimensions();
        EXPECT_EQ(dims.height, dims.width + 1);
    }

    running = false;
    writer.join();
}

TEST_F(DisplayTest, AddFrameListener_ReceivesFramesAsync) {
    LifecycleMockDisplay display(loop_.get(), 0, 100, 100);

    absl::Notification frame_arrived;
    auto listener = display.AddFrameListener([&](const FrameEvent&) {
        if (!frame_arrived.HasBeenNotified()) {
            frame_arrived.Notify();
        }
    });

    display.Incoming();

    EXPECT_TRUE(frame_arrived.WaitForNotificationWithTimeout(absl::Seconds(1)));
}

TEST_F(DisplayTest, AddFrameListener_DeliversCatchUpWhenAlreadyWarm) {
    LifecycleMockDisplay display(loop_.get(), 0, 100, 100);

    absl::Notification frame1_arrived;
    auto listener1 = display.AddFrameListener([&](const FrameEvent&) {
        if (!frame1_arrived.HasBeenNotified()) {
            frame1_arrived.Notify();
        }
    });

    ASSERT_TRUE(display.demand_enabled.WaitForNotificationWithTimeout(absl::Seconds(1)));
    display.Incoming();
    ASSERT_TRUE(frame1_arrived.WaitForNotificationWithTimeout(absl::Seconds(1)));

    absl::Notification listener2_arrived;
    FrameId listener2_received_id = 0;
    auto listener2 = display.AddFrameListener([&](const FrameEvent& event) {
        listener2_received_id = event.frame_id;
        if (!listener2_arrived.HasBeenNotified()) {
            listener2_arrived.Notify();
        }
    });

    ASSERT_TRUE(listener2_arrived.WaitForNotificationWithTimeout(absl::Seconds(1)));
    EXPECT_EQ(1U, listener2_received_id);
}

TEST_F(DisplayTest, AddFrameListener_AndRemove_TriggersSetDemand) {
    LifecycleMockDisplay display(loop_.get(), 0, 100, 100);

    EXPECT_EQ(0, display.demand_true_count.load());
    EXPECT_EQ(0, display.demand_false_count.load());

    auto listener = display.AddFrameListener([](const FrameEvent&) {});
    ASSERT_TRUE(display.demand_enabled.WaitForNotificationWithTimeout(absl::Seconds(1)));
    EXPECT_EQ(1, display.demand_true_count.load());
    EXPECT_EQ(0, display.demand_false_count.load());

    // Remove notifies demand_disabled midway: wait for all of it before the
    // display is destroyed.
    absl::Notification removed;
    ASSERT_TRUE(loop_->Post([&]() {
                         display.Remove();
                         removed.Notify();
                     }).ok());
    ASSERT_TRUE(removed.WaitForNotificationWithTimeout(absl::Seconds(10)));
    ASSERT_TRUE(display.demand_disabled.WaitForNotificationWithTimeout(absl::Seconds(1)));
    EXPECT_EQ(1, display.demand_false_count.load());
}

// A producer call racing display destruction must never invoke a hook on a
// display whose destruction has already begun.
TEST_F(DisplayTest, ProducerCallsRacingDestructionNeverReachADestroyedDisplay) {
    for (int i = 0; i < 100; ++i) {
        auto display = std::make_shared<HookStateDisplay>(loop_.get(), 0, 100, 100);
        const std::weak_ptr<goldfish::display::IFrameProducer> weak = display->Producer();
        absl::Notification calling;
        std::thread caller([&] {
            while (const std::shared_ptr<goldfish::display::IFrameProducer> producer =
                           weak.lock()) {
                producer->SetDemand(true);
                producer->RequestFrame();
                if (!calling.HasBeenNotified()) calling.Notify();
            }
        });
        calling.WaitForNotification();
        display.reset();
        caller.join();
    }
}

// Without a shared_ptr, StopProducerCalls first in the destructor waits for a
// hook in progress and stops new ones before derived state is destroyed.
TEST_F(DisplayTest, StopProducerCallsProtectsAnUnownedDisplaysState) {
    for (int i = 0; i < 100; ++i) {
        auto display = std::make_unique<UnownedHookDisplay>(loop_.get(), 0, 100, 100);
        const std::shared_ptr<goldfish::display::IFrameProducer> producer =
                display->Producer().lock();
        ASSERT_NE(producer, nullptr);
        std::atomic<bool> stop{false};
        absl::Notification calling;
        std::thread caller([&] {
            while (!stop.load()) {
                producer->SetDemand(true);
                producer->RequestFrame();
                if (!calling.HasBeenNotified()) calling.Notify();
            }
        });
        calling.WaitForNotification();
        display.reset();
        stop = true;
        caller.join();
    }
}

TEST_F(DisplayTest, SetRotationEmitsFrameWithUpdatedRotation) {
    LifecycleMockDisplay display(loop_.get(), 0, 100, 100);
    EXPECT_EQ(display.GetRotation(), ImageRotation::kRotation0);

    absl::Notification initial_arrived;
    absl::Notification rotated_arrived;
    ImageRotation received_rotation = ImageRotation::kRotation0;
    auto listener = display.AddFrameListener([&](const FrameEvent& event) {
        received_rotation = event.rotation;
        if (!initial_arrived.HasBeenNotified()) {
            initial_arrived.Notify();
        } else if (event.rotation == ImageRotation::kRotation90 &&
                   !rotated_arrived.HasBeenNotified()) {
            rotated_arrived.Notify();
        }
    });

    display.Incoming();
    ASSERT_TRUE(initial_arrived.WaitForNotificationWithTimeout(absl::Seconds(1)));
    EXPECT_EQ(received_rotation, ImageRotation::kRotation0);

    display.SetRotation(ImageRotation::kRotation90);
    EXPECT_EQ(display.GetRotation(), ImageRotation::kRotation90);
    EXPECT_TRUE(rotated_arrived.WaitForNotificationWithTimeout(absl::Seconds(1)));
    EXPECT_EQ(received_rotation, ImageRotation::kRotation90);
}

TEST_F(DisplayTest, MultiDisplayPropagatesPhysicalModelRotationToDisplays) {
    android::goldfish::HardwareConfig hw = android::goldfish::FakeHardwareConfig::GetHwConfig();
    goldfish::system::testing::FakeVirtualClock virtual_clock;
    goldfish::sensors::PhysicalModel physical_model(hw, virtual_clock);
    goldfish::display::test::FakeMultiDisplay multi_display(loop_.get());
    auto sub = multi_display.RegisterPhysicalModel(physical_model);

    auto d0_res = multi_display.GetDisplay(0);
    ASSERT_TRUE(d0_res.ok());
    auto d0 = d0_res->lock();
    ASSERT_NE(d0, nullptr);
    EXPECT_EQ(d0->GetRotation(), ImageRotation::kRotation0);

    physical_model.SetTargetRotation(goldfish::sensors::vec3(0.0F, 0.0F, 90.0F),
                                     PhysicalInterpolation::kStep);
    EXPECT_EQ(multi_display.GetRotation(), ImageRotation::kRotation90);
    EXPECT_EQ(d0->GetRotation(), ImageRotation::kRotation90);

    auto d1_res = multi_display.CreateDisplay(1, 200, 300, 160, 0);
    ASSERT_TRUE(d1_res.ok());
    auto d1 = d1_res->lock();
    ASSERT_NE(d1, nullptr);
    EXPECT_EQ(d1->GetRotation(), ImageRotation::kRotation90);

    goldfish::archive::DequeArchive archive;
    archive << physical_model;

    physical_model.SetTargetRotation(goldfish::sensors::vec3(0.0F, 0.0F, 0.0F),
                                     PhysicalInterpolation::kStep);
    EXPECT_EQ(multi_display.GetRotation(), ImageRotation::kRotation0);
    EXPECT_EQ(d0->GetRotation(), ImageRotation::kRotation0);

    ASSERT_TRUE(ReadValue(archive, physical_model).ok());
    EXPECT_EQ(multi_display.GetRotation(), ImageRotation::kRotation90);
    EXPECT_EQ(d0->GetRotation(), ImageRotation::kRotation90);
    EXPECT_EQ(d1->GetRotation(), ImageRotation::kRotation90);
}

TEST_F(DisplayTest, MultiDisplayImplCreateDisplayReportsActionableErrors) {
    using ::absl_testing::StatusIs;
    using ::goldfish::async::testing::TestEventLoop;
    using ::goldfish::display::IMultiDisplay;
    using ::testing::AllOf;
    using ::testing::HasSubstr;

    auto main_loop = TestEventLoop::Create("main");
    auto qemu_loop = TestEventLoop::Create("qemu");
    auto multi_display = IMultiDisplay::Create(main_loop.get(), qemu_loop.get(), nullptr);

    EXPECT_THAT(multi_display->CreateDisplay(0, 800, 600, 320, 0),
                StatusIs(absl::StatusCode::kInvalidArgument,
                         AllOf(HasSubstr("Failed to create virtual display 0"),
                               HasSubstr("display ID must be in [1, 10]"),
                               HasSubstr("Specify a valid virtual display ID."))));

    EXPECT_THAT(multi_display->CreateDisplay(IMultiDisplay::kMaxDisplays, 800, 600, 320, 0),
                StatusIs(absl::StatusCode::kInvalidArgument,
                         AllOf(HasSubstr("Failed to create virtual display 11"),
                               HasSubstr("display ID must be in [1, 10]"),
                               HasSubstr("Specify a valid virtual display ID."))));

    EXPECT_THAT(multi_display->CreateDisplay(1, 0, 600, 320, 0),
                StatusIs(absl::StatusCode::kInvalidArgument,
                         AllOf(HasSubstr("Failed to create virtual display 1"),
                               HasSubstr("dimensions 0x600 are out of range"),
                               HasSubstr("[1, 8192]"))));

    EXPECT_THAT(
            multi_display->CreateDisplay(1, 800, IMultiDisplay::kMaxDisplayDimension + 1, 320, 0),
            StatusIs(absl::StatusCode::kInvalidArgument,
                     AllOf(HasSubstr("Failed to create virtual display 1"),
                           HasSubstr("dimensions 800x8193 are out of range"),
                           HasSubstr("[1, 8192]"))));

    ASSERT_TRUE(multi_display->CreateDisplay(1, 800, 600, 320, 0).ok());
    EXPECT_THAT(multi_display->CreateDisplay(1, 800, 600, 320, 0),
                StatusIs(absl::StatusCode::kAlreadyExists,
                         AllOf(HasSubstr("Failed to create virtual display 1"),
                               HasSubstr("already exists"), HasSubstr("EraseDisplay(1)"))));
    ASSERT_TRUE(multi_display->EraseDisplay(1).ok());
    qemu_loop->RunAll();
    main_loop->RunAll();
}

TEST_F(DisplayTest, MultiDisplayImplNotFoundAndInactiveErrorsIncludeDisplayIdAndNextStep) {
    using ::absl_testing::StatusIs;
    using ::goldfish::async::testing::TestEventLoop;
    using ::goldfish::display::IMultiDisplay;
    using ::testing::AllOf;
    using ::testing::HasSubstr;

    auto main_loop = TestEventLoop::Create("main");
    auto qemu_loop = TestEventLoop::Create("qemu");
    auto multi_display = IMultiDisplay::Create(main_loop.get(), qemu_loop.get(), nullptr);

    EXPECT_THAT(
            multi_display->GetDisplay(7),
            StatusIs(absl::StatusCode::kNotFound, AllOf(HasSubstr("Failed to find display 7"),
                                                        HasSubstr("display 7 does not exist"),
                                                        HasSubstr("Create the display first"))));

    EXPECT_THAT(multi_display->SetActive(7, true),
                StatusIs(absl::StatusCode::kNotFound,
                         AllOf(HasSubstr("Failed to set active state for display 7 to true"),
                               HasSubstr("display 7 does not exist"),
                               HasSubstr("Create the display first"))));

    EXPECT_THAT(multi_display->EraseDisplay(7),
                StatusIs(absl::StatusCode::kNotFound,
                         AllOf(HasSubstr("Failed to remove display 7"),
                               HasSubstr("display 7 does not exist or was already removed"),
                               HasSubstr("Verify the display ID before calling EraseDisplay."))));

    ASSERT_TRUE(multi_display->CreateDisplay(2, 800, 600, 320, 0).ok());
    ASSERT_TRUE(multi_display->SetActive(2, false).ok());
    EXPECT_THAT(multi_display->GetActiveDisplay(2, false),
                StatusIs(absl::StatusCode::kUnavailable,
                         AllOf(HasSubstr("Failed to acquire active display 2"),
                               HasSubstr("display is currently inactive"),
                               HasSubstr("SetActive(2, true)"))));
    ASSERT_TRUE(multi_display->EraseDisplay(2).ok());
    qemu_loop->RunAll();
    main_loop->RunAll();
}

TEST_F(DisplayTest, MultiDisplayImplLoadReportsActionableSnapshotErrors) {
    using ::absl_testing::StatusIs;
    using ::goldfish::async::testing::TestEventLoop;
    using ::goldfish::display::IMultiDisplay;
    using ::testing::AllOf;
    using ::testing::HasSubstr;

    auto main_loop = TestEventLoop::Create("main");
    auto qemu_loop = TestEventLoop::Create("qemu");
    auto multi_display = IMultiDisplay::Create(main_loop.get(), qemu_loop.get(), nullptr);

    {
        goldfish::archive::DequeArchive archive;
        archive << static_cast<uint32_t>(IMultiDisplay::kMaxDisplays);
        EXPECT_THAT(multi_display->Load(archive),
                    StatusIs(absl::StatusCode::kInvalidArgument,
                             AllOf(HasSubstr("Failed to load multi-display snapshot"),
                                   HasSubstr("virtual display count 11 exceeds maximum 10"),
                                   HasSubstr("cold-boot the AVD"))));
    }

    {
        goldfish::archive::DequeArchive archive;
        archive << uint32_t{1} << uint32_t{1} << (IMultiDisplay::kMaxDisplayDimension + 1)
                << uint32_t{600} << uint32_t{320} << uint32_t{0};
        EXPECT_THAT(multi_display->Load(archive),
                    StatusIs(absl::StatusCode::kInvalidArgument,
                             AllOf(HasSubstr("Failed to load multi-display snapshot"),
                                   HasSubstr("virtual display entry 0 has out-of-range id=1 or "
                                             "dimensions=8193x600"),
                                   HasSubstr("cold-boot the AVD"))));
    }

    {
        goldfish::archive::DequeArchive archive;
        archive << uint32_t{0} << static_cast<uint32_t>(IMultiDisplay::kMaxDisplays + 1);
        EXPECT_THAT(multi_display->Load(archive),
                    StatusIs(absl::StatusCode::kInvalidArgument,
                             AllOf(HasSubstr("Failed to load multi-display snapshot"),
                                   HasSubstr("active display state count 12 exceeds maximum 11"),
                                   HasSubstr("cold-boot the AVD"))));
    }

    {
        goldfish::archive::DequeArchive archive;
        archive << uint32_t{0} << uint32_t{1} << static_cast<uint32_t>(IMultiDisplay::kMaxDisplays)
                << true;
        EXPECT_THAT(multi_display->Load(archive),
                    StatusIs(absl::StatusCode::kInvalidArgument,
                             AllOf(HasSubstr("Failed to load multi-display snapshot"),
                                   HasSubstr("active_states entry 0 has out-of-range display ID "
                                             "11 (expected [0, 10])"),
                                   HasSubstr("cold-boot the AVD"))));
    }
}

// Resizable AVDs: a snapshot restores the display mode it was saved in, and the GPU's active
// display config (which the guest HWC re-reads) follows it; a device reset puts both back to mode
// 0. GoldfishGpu caches the configs without Start(), so no renderer is needed.
TEST_F(DisplayTest, MultiDisplayImplLoadAndResetKeepGpuActiveDisplayConfigInSync) {
    using ::goldfish::async::testing::TestEventLoop;
    using ::goldfish::display::IMultiDisplay;
    using ::goldfish::legacy::GetGoldfishGpu;

    auto main_loop = TestEventLoop::Create("main");
    auto qemu_loop = TestEventLoop::Create("qemu");
    auto multi_display = IMultiDisplay::Create(main_loop.get(), qemu_loop.get(), nullptr);

    GetGoldfishGpu().SetDisplayConfigs(0, 1080, 2400, 420, 420);
    GetGoldfishGpu().SetDisplayConfigs(2, 1920, 1200, 240, 240);
    GetGoldfishGpu().SetDisplayActiveConfig(0);
    absl::Cleanup stop_gpu = [] { GetGoldfishGpu().Stop(); };

    // A snapshot saved in mode 2 (tablet): no virtual displays, no active states, unfolded.
    goldfish::archive::DequeArchive saved_in_tablet;
    saved_in_tablet << uint32_t{0} << uint32_t{0} << false << uint32_t{2};
    ASSERT_TRUE(multi_display->Load(saved_in_tablet).ok());
    EXPECT_EQ(multi_display->GetDisplayMode(),
              ::goldfish::sensors::PhysicalModel::DisplayMode::kTablet);
    EXPECT_EQ(GetGoldfishGpu().GetDisplayActiveConfig(), 2);

    multi_display->Reset();
    EXPECT_EQ(multi_display->GetDisplayMode(),
              ::goldfish::sensors::PhysicalModel::DisplayMode::kPhone);
    EXPECT_EQ(GetGoldfishGpu().GetDisplayActiveConfig(), 0);

    // A mode GoldfishGpu knows nothing about leaves the GPU's active config alone.
    goldfish::archive::DequeArchive saved_in_unknown_mode;
    saved_in_unknown_mode << uint32_t{0} << uint32_t{0} << false << uint32_t{3};
    ASSERT_TRUE(multi_display->Load(saved_in_unknown_mode).ok());
    EXPECT_EQ(multi_display->GetDisplayMode(),
              ::goldfish::sensors::PhysicalModel::DisplayMode::kDesktop);
    EXPECT_EQ(GetGoldfishGpu().GetDisplayActiveConfig(), 0);

    qemu_loop->RunAll();
    main_loop->RunAll();
}

TEST_F(DisplayTest, GetPixelsPngReusesScratchPoolBufferAcrossCalls) {
    using ::absl_testing::StatusIs;
    using ::goldfish::display::FrameInfo;
    using ::goldfish::display::PixelFormat;
    using ::testing::ElementsAreArray;
    using ::testing::HasSubstr;

    constexpr uint32_t kWidth = 640U;
    constexpr uint32_t kHeight = 360U;
    constexpr size_t kRgbaBytes = static_cast<size_t>(kWidth) * kHeight * kRgbaBytesPerPixel;
    constexpr int kSteadyStateCalls = 20;

    TestDisplay display(loop_.get(), 0U, kWidth, kHeight);
    auto reads = std::make_shared<RecordedRgbaReads>();
    display.PublishSlot(std::make_unique<RecordingRgbaSlot>(Dimensions{kWidth, kHeight}, reads));

    size_t c_pixels = 0U;
    absl::StatusOr<FrameInfo> probe = display.GetPixels(
            PixelFormat::kPng, static_cast<int>(kWidth), static_cast<int>(kHeight),
            ImageRotation::kRotation0, nullptr, &c_pixels);
    EXPECT_THAT(probe,
                StatusIs(absl::StatusCode::kFailedPrecondition, HasSubstr("Buffer too small")));
    ASSERT_GT(c_pixels, kPngSignature.size());
    EXPECT_EQ(goldfish::display::internal::GetScratchPoolStatsForTesting().on_loan, 0U);

    for (int i = 0; i < kSteadyStateCalls; ++i) {
        size_t out_bytes = c_pixels;
        std::vector<uint8_t> png_out(out_bytes);
        absl::StatusOr<FrameInfo> info = display.GetPixels(
                PixelFormat::kPng, static_cast<int>(kWidth), static_cast<int>(kHeight),
                ImageRotation::kRotation0, png_out.data(), &out_bytes);
        ASSERT_OK(info);
        EXPECT_EQ(info->dimensions, (Dimensions{kWidth, kHeight}));
        EXPECT_EQ(info->format, PixelFormat::kPng);
        ASSERT_EQ(out_bytes, c_pixels);
        EXPECT_THAT(absl::MakeConstSpan(png_out).subspan(0, kPngSignature.size()),
                    ElementsAreArray(kPngSignature));
    }

    const std::vector<const uint8_t*> ptrs = reads->Snapshot();
    ASSERT_EQ(ptrs.size(), static_cast<size_t>(kSteadyStateCalls) + 1U);
    for (int i = 0; i < kSteadyStateCalls; ++i) {
        EXPECT_EQ(ptrs[static_cast<size_t>(i) + 1U], ptrs[1]);
    }

    const auto stats = goldfish::display::internal::GetScratchPoolStatsForTesting();
    EXPECT_EQ(stats.on_loan, 0U);
    EXPECT_EQ(stats.free_count, 1U);
    EXPECT_EQ(stats.free_bytes, kRgbaBytes);
}

TEST_F(DisplayTest, GetPixelsPngInvalidGeometrySkipsScratchAllocation) {
    using ::absl_testing::StatusIs;
    using ::goldfish::display::FrameInfo;
    using ::goldfish::display::PixelFormat;

    constexpr uint32_t kFrameSide = 64U;
    constexpr int kUpscaledSide = 128;
    constexpr size_t kInitialOutBytes = 4096U;

    TestDisplay display(loop_.get(), 0U, kFrameSide, kFrameSide);
    auto reads = std::make_shared<RecordedRgbaReads>();
    display.PublishSlot(
            std::make_unique<RecordingRgbaSlot>(Dimensions{kFrameSide, kFrameSide}, reads));

    size_t c_pixels = kInitialOutBytes;
    std::vector<uint8_t> png_out(c_pixels);
    absl::StatusOr<FrameInfo> res =
            display.GetPixels(PixelFormat::kPng, kUpscaledSide, kUpscaledSide,
                              ImageRotation::kRotation0, png_out.data(), &c_pixels);
    EXPECT_THAT(res, StatusIs(absl::StatusCode::kInvalidArgument));
    EXPECT_TRUE(reads->Snapshot().empty());
    EXPECT_EQ(goldfish::display::internal::GetScratchPoolStatsForTesting().on_loan, 0U);
}

TEST_F(DisplayTest, GetPixelsPngConcurrentReadersReturnAllPooledScratchBuffers) {
    using ::goldfish::display::FrameInfo;
    using ::goldfish::display::PixelFormat;
    using ::testing::ElementsAreArray;

    constexpr uint32_t kWidth = 160U;
    constexpr uint32_t kHeight = 90U;
    constexpr int kThreadCount = 4;
    constexpr int kCallsPerThread = 8;

    TestDisplay display(loop_.get(), 0U, kWidth, kHeight);
    auto reads = std::make_shared<RecordedRgbaReads>();
    display.PublishSlot(std::make_unique<RecordingRgbaSlot>(Dimensions{kWidth, kHeight}, reads));

    size_t png_capacity = 0U;
    (void)display.GetPixels(PixelFormat::kPng, static_cast<int>(kWidth), static_cast<int>(kHeight),
                            ImageRotation::kRotation0, nullptr, &png_capacity);
    ASSERT_GT(png_capacity, kPngSignature.size());

    std::vector<std::thread> workers;
    workers.reserve(kThreadCount);
    for (int t = 0; t < kThreadCount; ++t) {
        workers.emplace_back([&display, png_capacity]() {
            std::vector<uint8_t> png_out(png_capacity);
            for (int i = 0; i < kCallsPerThread; ++i) {
                size_t out_bytes = png_capacity;
                absl::StatusOr<FrameInfo> info = display.GetPixels(
                        PixelFormat::kPng, static_cast<int>(kWidth), static_cast<int>(kHeight),
                        ImageRotation::kRotation0, png_out.data(), &out_bytes);
                ASSERT_OK(info);
                ASSERT_EQ(out_bytes, png_capacity);
                EXPECT_THAT(absl::MakeConstSpan(png_out).subspan(0, kPngSignature.size()),
                            ElementsAreArray(kPngSignature));
            }
        });
    }
    for (auto& worker : workers) {
        worker.join();
    }

    EXPECT_EQ(reads->Snapshot().size(), static_cast<size_t>(kThreadCount * kCallsPerThread) + 1U);
    const auto stats = goldfish::display::internal::GetScratchPoolStatsForTesting();
    EXPECT_EQ(stats.on_loan, 0U);
    EXPECT_LE(stats.free_count, static_cast<size_t>(kThreadCount));
}

// Resizable AVDs: what MultiDisplayImpl::SetDisplayMode tells the guest, through the AVD's ADB
// worker, the way the classic emulator does. Commands are recorded by a fake ADB.
class DisplayModeAdbTest : public ::testing::Test {
  protected:
    void SetUpAvd(int32_t api_level, bool booted = true) {
        auto props = std::make_unique<::goldfish::avd::AvdProperties>();
        props->avd_api = api_level;
        props->serial_number = 5554;
        avd_ = std::make_unique<::goldfish::avd::FakeAvdUniverse>(std::move(props));
        if (booted) {
            avd_->GetGuestStatus().SetBootComplete(absl::Now());
        }
        adb_loop_ = std::shared_ptr<::goldfish::async::EventLoop>(
                ::goldfish::async::ThreadedEventLoop::Create(
                        ::goldfish::async::LibuvEventLoop::Create()));
        avd_->SetAdbShell(std::make_shared<::goldfish::adb::AdbShellRunner>(
                [this](const std::string& command) {
                    const absl::MutexLock lock(&mu_);
                    commands_.push_back(command);
                    return absl::OkStatus();
                },
                adb_loop_));
        main_loop_ = ::goldfish::async::testing::TestEventLoop::Create("main");
        qemu_loop_ = ::goldfish::async::testing::TestEventLoop::Create("qemu");
        multi_display_ = ::goldfish::display::IMultiDisplay::Create(main_loop_.get(),
                                                                     qemu_loop_.get(), nullptr);
    }

    void TearDown() override {
        multi_display_.reset();
        avd_.reset();  // Destroys the runner before its shared loop.
        adb_loop_.reset();
    }

    // Waits until the fake ADB saw `count` commands (the worker runs asynchronously).
    std::vector<std::string> WaitForCommands(size_t count) {
        struct Arg {
            const std::vector<std::string>* commands;
            size_t count;
        } arg{&commands_, count};
        absl::MutexLock lock(&mu_);
        mu_.AwaitWithDeadline(absl::Condition(
                                      +[](Arg* a) { return a->commands->size() >= a->count; }, &arg),
                              absl::Now() + absl::Seconds(5));
        return commands_;
    }

    std::vector<std::string> CommandsAfter(absl::Duration settle) {
        absl::SleepFor(settle);
        const absl::MutexLock lock(&mu_);
        return commands_;
    }

    absl::Mutex mu_;
    std::vector<std::string> commands_ ABSL_GUARDED_BY(mu_);
    std::unique_ptr<::goldfish::avd::FakeAvdUniverse> avd_;
    std::shared_ptr<::goldfish::async::EventLoop> adb_loop_;
    std::unique_ptr<::goldfish::async::testing::TestEventLoop> main_loop_;
    std::unique_ptr<::goldfish::async::testing::TestEventLoop> qemu_loop_;
    std::unique_ptr<::goldfish::display::IMultiDisplay> multi_display_;
};

TEST_F(DisplayModeAdbTest, Api35SelectsSurfaceFlingerConfigDensityAndOrientationOverAdb) {
    using DisplayMode = ::goldfish::sensors::PhysicalModel::DisplayMode;
    SetUpAvd(35);
    // TABLET (mode 2) of a 3-mode table: guest mode id 2 - 2 = 0.
    multi_display_->SetDisplayMode(DisplayMode::kTablet, 1920, 1200, 240, /*guest_mode_id=*/0);
    EXPECT_THAT(WaitForCommands(3),
                ::testing::ElementsAre("su 0 service call SurfaceFlinger 1035 i32 0",
                                       "wm density 240",
                                       "cmd window set-ignore-orientation-request true"));

    // Re-selecting the current mode sends nothing.
    multi_display_->SetDisplayMode(DisplayMode::kTablet, 1920, 1200, 240, 0);
    EXPECT_EQ(CommandsAfter(absl::Milliseconds(100)).size(), 3U);

    // Back to PHONE: orientation requests are honored again.
    multi_display_->SetDisplayMode(DisplayMode::kPhone, 1080, 2400, 420, 2);
    EXPECT_THAT(WaitForCommands(6),
                ::testing::ElementsAre("su 0 service call SurfaceFlinger 1035 i32 0",
                                       "wm density 240",
                                       "cmd window set-ignore-orientation-request true",
                                       "su 0 service call SurfaceFlinger 1035 i32 2",
                                       "wm density 420",
                                       "cmd window set-ignore-orientation-request false"));
}

TEST_F(DisplayModeAdbTest, Api36LeavesTheSurfaceFlingerConfigToSetDisplay) {
    SetUpAvd(36);
    multi_display_->SetDisplayMode(::goldfish::sensors::PhysicalModel::DisplayMode::kFoldable, 2208,
                                   1840, 420, 1);
    EXPECT_THAT(WaitForCommands(2),
                ::testing::ElementsAre("wm density 420",
                                       "cmd window set-ignore-orientation-request true"));
}

TEST_F(DisplayModeAdbTest, NothingIsSentBeforeTheGuestBooted) {
    SetUpAvd(35, /*booted=*/false);
    multi_display_->SetDisplayMode(::goldfish::sensors::PhysicalModel::DisplayMode::kTablet, 1920,
                                   1200, 240, 0);
    EXPECT_TRUE(CommandsAfter(absl::Milliseconds(100)).empty());
    EXPECT_EQ(multi_display_->GetDisplayMode(),
              ::goldfish::sensors::PhysicalModel::DisplayMode::kTablet);
}

namespace {

std::string MakeGuestBindPacket(uint32_t display_id, uint32_t cb_handle) {
    const uint32_t payload_size = 1 + 2 * sizeof(uint32_t);
    std::string packet(sizeof(uint32_t) + payload_size, '\0');
    std::memcpy(packet.data(), &payload_size, sizeof(uint32_t));
    packet[sizeof(uint32_t)] =
            static_cast<char>(goldfish::devices::multidisplay::MultiDisplayDevice::kCmdBind);
    std::memcpy(packet.data() + sizeof(uint32_t) + 1, &display_id, sizeof(uint32_t));
    std::memcpy(packet.data() + sizeof(uint32_t) + 1 + sizeof(uint32_t), &cb_handle,
                sizeof(uint32_t));
    return packet;
}

std::vector<uint8_t> ReadRgbaFromFrame(const goldfish::display::FramePtr& frame) {
    const Dimensions dims = frame->dimensions();
    std::vector<uint8_t> out(static_cast<size_t>(dims.width) * dims.height * 4, 0);
    const ReadRequest req{.rotation = ImageRotation::kRotation0, .output = dims};
    EXPECT_TRUE(frame->ReadInto(req,
                                goldfish::display::Rgba8888Target{
                                    .plane = goldfish::display::Plane{.data = absl::MakeSpan(out)}})
                        .ok());
    return out;
}

}  // namespace

// API <= 36 guests use legacy GoldfishGpu (no virtio-gpu-gfxstream) and only
// send kCmdBind once per ColorBuffer handle, reusing the same handle on later
// frames. VirtualDisplay must capture live ColorBuffer pixels without holding
// the QEMU BQL (never running CaptureSurface on qemu_loop), preserve the last
// valid frame while GoldfishGpu is quiesced, and send DEFAULT_FLAGS_SINCE_S
// (including VIRTUAL_DISPLAY_FLAG_PRESENTATION) on the wire when flags == 0.
TEST(VirtualDisplayApi36Test, CapturesLiveGoldfishGpuFramesOffQemuLoopWithoutRebind) {
    using ::goldfish::async::LibuvEventLoop;
    using ::goldfish::async::ThreadedEventLoop;
    using ::goldfish::devices::TestConnectorRegistry;
    using ::goldfish::devices::multidisplay::MultiDisplayDevice;
    using ::goldfish::display::IMultiDisplay;
    using ::goldfish::display::VirtualDisplay;
    using ::goldfish::legacy::GetGoldfishGpu;
    using ::goldfish::legacy::GoldfishGpuConfig;
    using ::goldfish::legacy::SetRenderLibFactoryForTesting;
    using ::goldfish::legacy::testing::MockRenderer;
    using ::goldfish::legacy::testing::MockRenderLib;

    auto renderer = std::make_shared<MockRenderer>();
    SetRenderLibFactoryForTesting([renderer] { return std::make_unique<MockRenderLib>(renderer); });
    GoldfishGpuConfig gpu_cfg;
    gpu_cfg.width = 4;
    gpu_cfg.height = 4;
    gpu_cfg.guest_api_level = 36;
    ASSERT_TRUE(GetGoldfishGpu().Start(gpu_cfg).ok());
    absl::Cleanup stop_gpu = [] {
        GetGoldfishGpu().Stop();
        SetRenderLibFactoryForTesting(nullptr);
    };

    auto props = std::make_unique<::goldfish::avd::AvdProperties>();
    props->avd_api = 36;
    props->serial_number = 5554;
    ::goldfish::avd::FakeAvdUniverse avd(std::move(props));

    // Declare before qemu_loop so they outlive its worker thread on scope exit.
    absl::Notification unblock_qemu;
    absl::Notification qemu_blocked;
    absl::Notification qemu_unblocked;
    auto main_loop = ThreadedEventLoop::Create(LibuvEventLoop::Create("main_loop"));
    auto qemu_loop = ThreadedEventLoop::Create(LibuvEventLoop::Create("qemu_loop"));
    TestConnectorRegistry registry;
    auto md_device = std::make_shared<MultiDisplayDevice>(main_loop.get(), qemu_loop.get());
    MultiDisplayDevice::RegisterDevice(md_device, &registry, main_loop.get(), qemu_loop.get());
    (void)registry.ConstructHalDevice<MultiDisplayDevice>();
    avd.SetActiveMultiDisplayDevice(md_device);
    absl::Cleanup close_md = [&] {
        absl::Notification closed;
        main_loop
                ->Post([&] {
                    registry.Close();
                    closed.Notify();
                })
                .IgnoreError();
        closed.WaitForNotification();
    };

    // Block qemu_loop completely during capture to prove VirtualDisplay never
    // runs CaptureSurface / ReadColorBuffer on qemu_loop (under the QEMU BQL).
    ASSERT_TRUE(qemu_loop
                        ->Post([&] {
                            qemu_blocked.Notify();
                            unblock_qemu.WaitForNotification();
                            qemu_unblocked.Notify();
                        })
                        .ok());
    qemu_blocked.WaitForNotification();
    absl::Cleanup release_qemu = [&] {
        if (!unblock_qemu.HasBeenNotified()) unblock_qemu.Notify();
        qemu_unblocked.WaitForNotification();
    };

    auto multi_display = IMultiDisplay::Create(main_loop.get(), qemu_loop.get(), nullptr);
    auto created = multi_display->CreateDisplay(/*display_id=*/1, /*width=*/2, /*height=*/2,
                                                /*dpi=*/213, /*flags=*/0);
    ASSERT_TRUE(created.ok());
    auto display = std::static_pointer_cast<VirtualDisplay>(created->lock());
    ASSERT_NE(display, nullptr);

    // Host display preserves caller's flags == 0, while wire packet carries PRESENTATION (1 << 1).
    EXPECT_EQ(display->Flags(), 0U);
    EXPECT_NE(VirtualDisplay::ResolveGuestFlags(1, 0) & (1U << 1), 0U);

    // Guest binds cb_handle = 366 once and renders frame A.
    const std::vector<uint8_t> frame_a = {
        12, 34, 56, 255, 78, 90, 12, 255, 34, 56, 78, 255, 90, 12, 34, 255,
    };
    renderer->SetColorBufferForTest(366, frame_a);
    absl::Notification bound;
    ASSERT_TRUE(main_loop
                        ->Post([&] {
                            md_device->OnReceive(MakeGuestBindPacket(1, 366));
                            bound.Notify();
                        })
                        .ok());
    bound.WaitForNotification();

    // First screenshot warms up on main_loop (while qemu_loop is blocked!) and reads frame_a.
    auto fresh_a = display->WaitForFreshFrame(absl::Now() + absl::Seconds(2));
    ASSERT_TRUE(fresh_a.ok()) << fresh_a.status();
    EXPECT_EQ(ReadRgbaFromFrame(*fresh_a), frame_a);

    // Guest renders frame B into the SAME ColorBuffer 366 without sending kCmdBind.
    const std::vector<uint8_t> frame_b = {
        201, 102, 53, 255, 44, 155, 66, 255, 77, 88, 199, 255, 10, 220, 30, 255,
    };
    renderer->SetColorBufferForTest(366, frame_b);
    const FrameId seq_before_b = display->CurrentFrameId();
    display->SimulateGuestFrameUpdate();
    auto fresh_b = display->WaitForFrame(absl::Now() + absl::Seconds(2), seq_before_b);
    ASSERT_TRUE(fresh_b.ok()) << fresh_b.status();
    EXPECT_EQ(ReadRgbaFromFrame(*fresh_b), frame_b);

    // While GoldfishGpu is quiesced for snapshot save, a pump retains frame_b
    // rather than overwriting it with zeros from MultiDisplayDevice.
    ASSERT_TRUE(GetGoldfishGpu().Quiesce("snap").ok());
    const FrameId seq_quiesced = display->CurrentFrameId();
    display->SimulateGuestFrameUpdate();
    auto quiesced_frame = display->WaitForFrame(absl::Now() + absl::Seconds(2), seq_quiesced);
    ASSERT_TRUE(quiesced_frame.ok()) << quiesced_frame.status();
    EXPECT_EQ(ReadRgbaFromFrame(*quiesced_frame), frame_b);
    GetGoldfishGpu().OnSnapshotOperationFinished();

    unblock_qemu.Notify();
    ASSERT_TRUE(multi_display->EraseDisplay(1).ok());
}

// Snapshot save -> mutate virtual displays -> snapshot load must replace
// pre-load displays cleanly without sending spurious DEL/ADD packets to the
// restored guest and while preserving bound ColorBuffer handles.
TEST(VirtualDisplayApi36Test, SnapshotLoadReplacesPreLoadDisplaysAndPreservesColorBufferCapture) {
    using ::goldfish::async::LibuvEventLoop;
    using ::goldfish::async::ThreadedEventLoop;
    using ::goldfish::devices::TestConnectorRegistry;
    using ::goldfish::devices::multidisplay::MultiDisplayDevice;
    using ::goldfish::display::IMultiDisplay;
    using ::goldfish::legacy::GetGoldfishGpu;
    using ::goldfish::legacy::GoldfishGpuConfig;
    using ::goldfish::legacy::SetRenderLibFactoryForTesting;
    using ::goldfish::legacy::testing::MockRenderer;
    using ::goldfish::legacy::testing::MockRenderLib;

    auto renderer = std::make_shared<MockRenderer>();
    SetRenderLibFactoryForTesting([renderer] { return std::make_unique<MockRenderLib>(renderer); });
    GoldfishGpuConfig gpu_cfg;
    gpu_cfg.width = 4;
    gpu_cfg.height = 4;
    gpu_cfg.guest_api_level = 36;
    ASSERT_TRUE(GetGoldfishGpu().Start(gpu_cfg).ok());
    absl::Cleanup stop_gpu = [] {
        GetGoldfishGpu().Stop();
        SetRenderLibFactoryForTesting(nullptr);
    };

    auto props = std::make_unique<::goldfish::avd::AvdProperties>();
    props->avd_api = 36;
    props->serial_number = 5554;
    ::goldfish::avd::FakeAvdUniverse avd(std::move(props));

    auto main_loop = ThreadedEventLoop::Create(LibuvEventLoop::Create("main_loop"));
    auto qemu_loop = ThreadedEventLoop::Create(LibuvEventLoop::Create("qemu_loop"));
    TestConnectorRegistry registry;
    auto md_device = std::make_shared<MultiDisplayDevice>(main_loop.get(), qemu_loop.get());
    MultiDisplayDevice::RegisterDevice(md_device, &registry, main_loop.get(), qemu_loop.get());
    (void)registry.ConstructHalDevice<MultiDisplayDevice>();
    md_device->OnConnect();
    avd.SetActiveMultiDisplayDevice(md_device);
    absl::Cleanup close_md = [&] {
        absl::Notification closed;
        main_loop
                ->Post([&] {
                    registry.Close();
                    closed.Notify();
                })
                .IgnoreError();
        closed.WaitForNotification();
    };

    auto multi_display = IMultiDisplay::Create(main_loop.get(), qemu_loop.get(), nullptr);
    ASSERT_TRUE(multi_display->CreateDisplay(1, 2, 2, 213, 0).ok());
    ASSERT_TRUE(multi_display->CreateDisplay(2, 4, 2, 320, 2).ok());

    absl::Notification bound;
    ASSERT_TRUE(main_loop
                        ->Post([&] {
                            md_device->OnReceive(MakeGuestBindPacket(1, 366));
                            md_device->OnReceive(MakeGuestBindPacket(2, 380));
                            bound.Notify();
                        })
                        .ok());
    bound.WaitForNotification();

    // Save both MultiDisplayImpl and MultiDisplayDevice state.
    goldfish::archive::DequeArchive md_archive;
    ASSERT_TRUE(multi_display->Save(md_archive).ok());
    goldfish::archive::DequeArchive dev_archive;
    ASSERT_TRUE(md_device->SaveToSnapshot(dev_archive));

    // Mutate displays after save: replace display 1 with 8x8, remove display 2, add display 3.
    ASSERT_TRUE(multi_display->EraseDisplay(1).ok());
    ASSERT_TRUE(multi_display->EraseDisplay(2).ok());
    ASSERT_TRUE(multi_display->CreateDisplay(1, 8, 8, 160, 0).ok());
    ASSERT_TRUE(multi_display->CreateDisplay(3, 6, 6, 160, 0).ok());

    absl::Notification flushed;
    ASSERT_TRUE(main_loop->Post([&] { flushed.Notify(); }).ok());
    flushed.WaitForNotification();
    registry.HalSocket()->storage.clear();

    // Restore snapshot: MultiDisplayImpl::Load + MultiDisplayDevice::LoadFromSnapshot.
    ASSERT_TRUE(md_device->LoadFromSnapshot(dev_archive));
    md_device->OnRestore();
    ASSERT_TRUE(multi_display->Load(md_archive).ok());

    absl::Notification post_load_flushed;
    ASSERT_TRUE(main_loop->Post([&] { post_load_flushed.Notify(); }).ok());
    post_load_flushed.WaitForNotification();

    // No spurious kCmdDel / kCmdAdd packets sent to the restored guest.
    EXPECT_TRUE(registry.HalSocket()->storage.empty());

    // Topology matches the saved snapshot (display 1 = 2x2, display 2 = 4x2, display 3 gone).
    EXPECT_FALSE(multi_display->GetDisplay(3).ok());
    auto d1_res = multi_display->GetDisplay(1);
    ASSERT_TRUE(d1_res.ok());
    auto d1 = d1_res->lock();
    ASSERT_NE(d1, nullptr);
    EXPECT_EQ(d1->GetDimensions(), (Dimensions{2, 2}));
    auto d2_res = multi_display->GetDisplay(2);
    ASSERT_TRUE(d2_res.ok());
    ASSERT_NE(d2_res->lock(), nullptr);
    EXPECT_EQ(d2_res->lock()->GetDimensions(), (Dimensions{4, 2}));

    // Restored display 1 still knows cb_handle 366 and captures post-restore frames live!
    const std::vector<uint8_t> post_restore_pixels = {
        0x5A, 0x6B, 0x7C, 0xFF, 0x11, 0x22, 0x33, 0xFF,
        0x44, 0x55, 0x66, 0xFF, 0x77, 0x88, 0x99, 0xFF,
    };
    renderer->SetColorBufferForTest(366, post_restore_pixels);
    auto restored_frame = d1->WaitForFreshFrame(absl::Now() + absl::Seconds(2));
    ASSERT_TRUE(restored_frame.ok()) << restored_frame.status();
    EXPECT_EQ(ReadRgbaFromFrame(*restored_frame), post_restore_pixels);
}

TEST(VirtualDisplayApi36Test, MultiDisplaySyncsPhysicalModelDisplayMode) {
    using ::goldfish::archive::DequeArchive;
    using ::goldfish::async::LibuvEventLoop;
    using ::goldfish::async::ThreadedEventLoop;
    using ::goldfish::display::IMultiDisplay;
    using ::goldfish::sensors::FoldablePostures;

    auto props = std::make_unique<::goldfish::avd::AvdProperties>();
    props->hw_config.hw_resizable_configs =
            "phone-0-1080-2400-420,foldable-1-2208-1840-420,tablet-2-1920-1200-240";
    props->hw_config.hw_sensor_hinge = true;
    props->hw_config.hw_sensor_hinge_count = 1;
    props->hw_config.hw_sensor_hinge_type = 1;
    props->hw_config.hw_sensor_hinge_resizable_config = 1;
    props->hw_config.hw_sensor_hinge_ranges = "0-180";
    props->hw_config.hw_sensor_hinge_defaults = "180";
    props->hw_config.hw_sensor_hinge_areas = "1104-0-0-1840";
    props->hw_config.hw_sensor_posture_list = "1, 2, 3";
    props->hw_config.hw_sensor_hinge_angles_posture_definitions = "0-30, 30-150, 150-180";
    ::goldfish::avd::FakeAvdUniverse avd(std::move(props));
    auto& pm = avd.GetSensorsPhysicalModel();

    auto main_loop = ThreadedEventLoop::Create(LibuvEventLoop::Create("main_loop"));
    auto qemu_loop = ThreadedEventLoop::Create(LibuvEventLoop::Create("qemu_loop"));
    auto multi_display =
            IMultiDisplay::Create(main_loop.get(), qemu_loop.get(), pm.GetFoldableConfig());

    // Boots in PHONE mode (0): folding is inactive.
    EXPECT_FALSE(pm.IsFoldableActive());

    // Switching to FOLDABLE mode (1) activates folding.
    multi_display->SetDisplayMode(::goldfish::sensors::PhysicalModel::DisplayMode::kFoldable, 2208,
                                  1840, 420, 1);
    EXPECT_TRUE(pm.IsFoldableActive());
    pm.SetTargetPosture(static_cast<float>(FoldablePostures::kClosed),
                        PhysicalInterpolation::kStep);
    multi_display->SetFolded(true);
    EXPECT_TRUE(multi_display->IsFolded());

    // Save snapshot while in FOLDABLE mode, then Reset() back to PHONE mode (0).
    DequeArchive md_archive;
    ASSERT_TRUE(multi_display->Save(md_archive).ok());

    multi_display->Reset();
    EXPECT_FALSE(pm.IsFoldableActive());
    EXPECT_FALSE(multi_display->IsFolded());
    EXPECT_EQ(pm.GetFoldablePosture(), FoldablePostures::kOpened);

    // Loading the FOLDABLE-mode snapshot re-activates folding.
    ASSERT_TRUE(multi_display->Load(md_archive).ok());
    EXPECT_TRUE(pm.IsFoldableActive());
    EXPECT_TRUE(multi_display->IsFolded());

    // Switching out of FOLDABLE mode while in a non-closed posture (kHalfOpened) resets
    // posture and hinge angle to kOpened and clears folded state.
    pm.SetTargetHingeAngle0(90.0F, PhysicalInterpolation::kStep);
    EXPECT_EQ(pm.GetFoldablePosture(), FoldablePostures::kHalfOpened);
    multi_display->SetDisplayMode(::goldfish::sensors::PhysicalModel::DisplayMode::kTablet, 1920,
                                  1200, 240, 2);
    EXPECT_FALSE(pm.IsFoldableActive());
    EXPECT_FALSE(multi_display->IsFolded());
    EXPECT_EQ(pm.GetFoldablePosture(), FoldablePostures::kOpened);

    // Loading a snapshot saved with is_folded_=true in a non-foldable display mode clears
    // is_folded_ instead of trapping the AVD folded.
    multi_display->SetFolded(true);
    ASSERT_TRUE(multi_display->IsFolded());
    DequeArchive bad_phone_archive;
    ASSERT_TRUE(multi_display->Save(bad_phone_archive).ok());
    ASSERT_TRUE(multi_display->Load(bad_phone_archive).ok());
    EXPECT_FALSE(pm.IsFoldableActive());
    EXPECT_FALSE(multi_display->IsFolded());
}
