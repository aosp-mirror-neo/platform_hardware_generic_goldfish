/* Copyright 2026 The Android Open Source Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 * http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include "goldfish/metrics/metrics_reporter.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "absl/base/thread_annotations.h"
#include "absl/log/globals.h"
#include "absl/strings/str_cat.h"
#include "absl/synchronization/mutex.h"
#include "absl/synchronization/notification.h"
#include "absl/time/clock.h"
#include "absl/time/time.h"

#include "goldfish/metrics/metrics_writer.h"
#include "goldfish/metrics/testing/fake_metrics_writer.h"

namespace goldfish::metrics {

using ::goldfish::metrics::testing::FakeMetricsWriter;

TEST(MetricsReporterTest, ReportPing) {
    MetricsReporter reporter;
    auto writer = std::make_unique<FakeMetricsWriter>();
    auto* writer_ptr = writer.get();
    reporter.SetWriter(std::move(writer));

    reporter.Report([](android_studio::AndroidStudioEvent& /*event*/) {
        // No modification needed, SetBaseFields will set kind and session_id.
    });

    ASSERT_TRUE(writer_ptr->WaitForEvents(1, absl::Seconds(5)));

    absl::MutexLock lock(writer_ptr->mutex);
    ASSERT_EQ(writer_ptr->events.size(), 1);
    EXPECT_EQ(writer_ptr->events[0].kind(), android_studio::AndroidStudioEvent::EMULATOR_PING);
    EXPECT_EQ(writer_ptr->events[0].studio_session_id(), reporter.session_id());
}

TEST(MetricsReporterTest, ReportMultiple) {
    MetricsReporter reporter;
    auto writer = std::make_unique<FakeMetricsWriter>();
    auto* writer_ptr = writer.get();
    reporter.SetWriter(std::move(writer));

    for (int i = 0; i < 5; ++i) {
        reporter.Report([i](android_studio::AndroidStudioEvent& event) {
            event.set_kind(static_cast<android_studio::AndroidStudioEvent::EventKind>(i + 1));
        });
    }

    ASSERT_TRUE(writer_ptr->WaitForEvents(5, absl::Seconds(5)));

    absl::MutexLock lock(writer_ptr->mutex);
    ASSERT_EQ(writer_ptr->events.size(), 5);
    for (int i = 0; i < 5; ++i) {
        EXPECT_EQ(writer_ptr->events[i].kind(), i + 1);
    }
}

TEST(MetricsReporterTest, ReportWithCustomCallback) {
    MetricsReporter reporter;
    auto writer = std::make_unique<FakeMetricsWriter>();
    auto* writer_ptr = writer.get();
    reporter.SetWriter(std::move(writer));

    reporter.Report([](android_studio::AndroidStudioEvent& event) {
        event.set_kind(android_studio::AndroidStudioEvent::EMULATOR_PING);
        auto* details = event.mutable_emulator_details();
        details->set_core_version("custom-version");
    });

    ASSERT_TRUE(writer_ptr->WaitForEvents(1, absl::Seconds(5)));

    absl::MutexLock lock(writer_ptr->mutex);
    ASSERT_EQ(writer_ptr->events.size(), 1);
    EXPECT_EQ(writer_ptr->events[0].emulator_details().core_version(), "custom-version");
}

TEST(MetricsReporterTest, NoWriterNoCrash) {
    MetricsReporter reporter;
    // No writer set.
    reporter.Report([](android_studio::AndroidStudioEvent& /*event*/) {});
    // Should not crash.
}

TEST(MetricsReporterTest, ReportWithoutWriterRunsCallbackOnlyWhenDebugVlogEnabled) {
    const int old_vlog = absl::SetVLogLevel("metrics_reporter", 0);
    MetricsReporter reporter;
    int callback_calls = 0;
    reporter.Report([&](android_studio::AndroidStudioEvent& /*event*/) { ++callback_calls; });
    EXPECT_EQ(callback_calls, 0);

    absl::SetVLogLevel("metrics_reporter", kMetricsWriterDebugVlogLevel);
    reporter.Report([&](android_studio::AndroidStudioEvent& event) {
        ++callback_calls;
        event.set_kind(android_studio::AndroidStudioEvent::EMULATOR_PING);
    });
    EXPECT_EQ(callback_calls, 1);

    absl::SetVLogLevel("metrics_reporter", old_vlog);
}

TEST(MetricsReporterTest, SetWriterNullBeforeStartIsNoOp) {
    MetricsReporter reporter;
    reporter.SetWriter(nullptr);
    reporter.Report([](android_studio::AndroidStudioEvent& /*event*/) {});
    reporter.Flush();

    auto writer = std::make_unique<FakeMetricsWriter>();
    auto* writer_ptr = writer.get();
    reporter.SetWriter(std::move(writer));

    reporter.Report([](android_studio::AndroidStudioEvent& event) {
        event.set_kind(android_studio::AndroidStudioEvent::EMULATOR_PING);
    });
    ASSERT_TRUE(writer_ptr->WaitForEvents(1, absl::Seconds(5)));

    absl::MutexLock lock(writer_ptr->mutex);
    EXPECT_EQ(writer_ptr->events.size(), 1U);
}

namespace {

class LifecycleTrackingWriter final : public MetricsWriter {
  public:
    LifecycleTrackingWriter(absl::Notification* first_write_entered,
                            absl::Notification* allow_writes,
                            std::vector<int>* delivered_boot_times, std::atomic<bool>* destroyed)
            : first_write_entered_(first_write_entered)
            , allow_writes_(allow_writes)
            , delivered_boot_times_(delivered_boot_times)
            , destroyed_(destroyed) {}

    ~LifecycleTrackingWriter() override { destroyed_->store(true, std::memory_order_release); }

    void Write(MetricsEvent event) override {
        if (!first_write_entered_->HasBeenNotified()) {
            first_write_entered_->Notify();
        }
        allow_writes_->WaitForNotificationWithTimeout(absl::Seconds(5));
        delivered_boot_times_->push_back(
                static_cast<int>(event.as_event.emulator_details().wall_time()));
    }

  private:
    absl::Notification* first_write_entered_;
    absl::Notification* allow_writes_;
    std::vector<int>* delivered_boot_times_;
    std::atomic<bool>* destroyed_;
};

}  // namespace

TEST(MetricsReporterTest, ShutdownDrainsPendingEventsAndDestroysWriterSynchronously) {
    absl::Notification first_write_entered;
    absl::Notification allow_writes;
    std::vector<int> delivered_values;
    std::atomic<bool> writer_destroyed{false};
    MetricsReporter reporter;

    reporter.SetWriter(std::make_unique<LifecycleTrackingWriter>(
            &first_write_entered, &allow_writes, &delivered_values, &writer_destroyed));

    reporter.Report([](android_studio::AndroidStudioEvent& event) {
        event.mutable_emulator_details()->set_wall_time(101);
    });
    ASSERT_TRUE(first_write_entered.WaitForNotificationWithTimeout(absl::Seconds(5)));

    // Queue two more events while the worker thread is mid-Write() on event 1.
    // This also verifies Report() does not deadlock on a slow writer->Write().
    absl::Notification queued_during_write;
    std::thread producer([&]() {
        reporter.Report([](android_studio::AndroidStudioEvent& event) {
            event.mutable_emulator_details()->set_wall_time(202);
        });
        reporter.Report([](android_studio::AndroidStudioEvent& event) {
            event.mutable_emulator_details()->set_wall_time(303);
        });
        queued_during_write.Notify();
    });
    EXPECT_TRUE(queued_during_write.WaitForNotificationWithTimeout(absl::Seconds(2)));
    producer.join();

    absl::Notification shutdown_finished;
    std::thread shutdown_thread([&]() {
        reporter.Shutdown();
        shutdown_finished.Notify();
    });

    // Shutdown must wait for in-flight and queued events to finish writing.
    EXPECT_FALSE(shutdown_finished.WaitForNotificationWithTimeout(absl::Milliseconds(50)));
    allow_writes.Notify();
    const bool shutdown_returned =
            shutdown_finished.WaitForNotificationWithTimeout(absl::Seconds(5));
    shutdown_thread.join();
    ASSERT_TRUE(shutdown_returned);

    // Immediately after Shutdown() returns (while `reporter` is still alive),
    // all queued events must have been written and the writer must be destroyed.
    EXPECT_TRUE(writer_destroyed.load(std::memory_order_acquire));
    ASSERT_EQ(delivered_values.size(), 3U);
    EXPECT_EQ(delivered_values[0], 101);
    EXPECT_EQ(delivered_values[1], 202);
    EXPECT_EQ(delivered_values[2], 303);

    // Post-Shutdown Report() drops events, SetWriter() destroys the new writer
    // immediately, and repeated Shutdown() calls are safe no-ops.
    std::atomic<bool> late_writer_destroyed{false};
    reporter.SetWriter(std::make_unique<LifecycleTrackingWriter>(
            &first_write_entered, &allow_writes, &delivered_values, &late_writer_destroyed));
    EXPECT_TRUE(late_writer_destroyed.load(std::memory_order_acquire));

    reporter.Report([](android_studio::AndroidStudioEvent& event) {
        event.mutable_emulator_details()->set_wall_time(404);
    });
    reporter.Shutdown();
    EXPECT_EQ(delivered_values.size(), 3U);
}

TEST(MetricsReporterTest, ShutdownWithoutWriterIsNoOpAndRejectsLateWriter) {
    absl::Notification unused_enter;
    absl::Notification unused_allow;
    std::vector<int> unused_values;
    std::atomic<bool> late_writer_destroyed{false};
    MetricsReporter reporter;
    reporter.Shutdown();

    reporter.SetWriter(std::make_unique<LifecycleTrackingWriter>(
            &unused_enter, &unused_allow, &unused_values, &late_writer_destroyed));
    EXPECT_TRUE(late_writer_destroyed.load(std::memory_order_acquire));

    reporter.Report([](android_studio::AndroidStudioEvent& /*event*/) {});
    reporter.Flush();
    reporter.Shutdown();
}

#if defined(GTEST_HAS_DEATH_TEST) && !defined(NDEBUG)
namespace {

class SelfShuttingDownWriter final : public MetricsWriter {
  public:
    explicit SelfShuttingDownWriter(MetricsReporter* reporter) : reporter_(reporter) {}

    void Write(MetricsEvent /*event*/) override { reporter_->Shutdown(); }

  private:
    MetricsReporter* reporter_;
};

class SelfFlushingWriter final : public MetricsWriter {
  public:
    explicit SelfFlushingWriter(MetricsReporter* reporter) : reporter_(reporter) {}

    void Write(MetricsEvent /*event*/) override { reporter_->Flush(); }

  private:
    MetricsReporter* reporter_;
};

class SelfSettingWriter final : public MetricsWriter {
  public:
    explicit SelfSettingWriter(MetricsReporter* reporter) : reporter_(reporter) {}

    void Write(MetricsEvent /*event*/) override {
        reporter_->SetWriter(std::make_unique<FakeMetricsWriter>());
    }

  private:
    MetricsReporter* reporter_;
};

}  // namespace

TEST(MetricsReporterDeathTest, ShutdownFromWorkerThreadDiesInDebugBuilds) {
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_DEATH(
            {
                MetricsReporter reporter;
                reporter.SetWriter(std::make_unique<SelfShuttingDownWriter>(&reporter));
                reporter.Report([](android_studio::AndroidStudioEvent& /*event*/) {});
                reporter.Shutdown();
            },
            "must not be called from its worker thread");
}

TEST(MetricsReporterDeathTest, FlushFromWorkerThreadDiesInDebugBuilds) {
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_DEATH(
            {
                MetricsReporter reporter;
                reporter.SetWriter(std::make_unique<SelfFlushingWriter>(&reporter));
                reporter.Report([](android_studio::AndroidStudioEvent& /*event*/) {});
                reporter.Flush();
            },
            "must not be called from its worker thread");
}

TEST(MetricsReporterDeathTest, SetWriterFromWorkerThreadDiesInDebugBuilds) {
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_DEATH(
            {
                MetricsReporter reporter;
                reporter.SetWriter(std::make_unique<SelfSettingWriter>(&reporter));
                reporter.Report([](android_studio::AndroidStudioEvent& /*event*/) {});
                reporter.Flush();
            },
            "must not be called from its worker thread");
}

TEST(MetricsReporterDeathTest, SetWriterAfterStartDiesInDebugBuilds) {
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_DEATH(
            {
                MetricsReporter reporter;
                reporter.SetWriter(std::make_unique<FakeMetricsWriter>());
                reporter.SetWriter(std::make_unique<FakeMetricsWriter>());
            },
            "worker thread has started");
}

TEST(MetricsReporterDeathTest, SetWriterNullAfterStartDiesInDebugBuilds) {
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_DEATH(
            {
                MetricsReporter reporter;
                reporter.SetWriter(std::make_unique<FakeMetricsWriter>());
                reporter.SetWriter(nullptr);
            },
            "worker thread has started");
}
#endif

namespace {

class BlockingMetricsWriter final : public MetricsWriter {
  public:
    void Write(MetricsEvent /*event*/) override {
        if (!write_entered.HasBeenNotified()) {
            write_entered.Notify();
        }
        allow_write.WaitForNotification();
        events_completed.fetch_add(1, std::memory_order_acq_rel);
    }

    absl::Notification write_entered;
    absl::Notification allow_write;
    std::atomic<int> events_completed{0};
};

}  // namespace

TEST(MetricsReporterTest, FlushWaitsForInFlightWriteToComplete) {
    MetricsReporter reporter;
    auto writer = std::make_unique<BlockingMetricsWriter>();
    auto* writer_ptr = writer.get();
    reporter.SetWriter(std::move(writer));

    reporter.Report([](android_studio::AndroidStudioEvent& event) {
        event.set_kind(android_studio::AndroidStudioEvent::EMULATOR_PING);
    });

    ASSERT_TRUE(writer_ptr->write_entered.WaitForNotificationWithTimeout(absl::Seconds(5)));

    absl::Notification flush_finished;
    std::thread flush_thread([&]() {
        reporter.Flush();
        flush_finished.Notify();
    });

    EXPECT_FALSE(flush_finished.WaitForNotificationWithTimeout(absl::Milliseconds(25)));
    EXPECT_EQ(writer_ptr->events_completed.load(std::memory_order_acquire), 0);

    writer_ptr->allow_write.Notify();
    const bool flush_returned = flush_finished.WaitForNotificationWithTimeout(absl::Seconds(5));
    flush_thread.join();
    ASSERT_TRUE(flush_returned);
    EXPECT_EQ(writer_ptr->events_completed.load(std::memory_order_acquire), 1);
}

TEST(MetricsReporterTest, ConcurrentReportAndFlush) {
    MetricsReporter reporter;
    auto writer = std::make_unique<FakeMetricsWriter>();
    auto* writer_ptr = writer.get();
    reporter.SetWriter(std::move(writer));

    std::atomic<bool> start{false};
    constexpr int kNumThreads = 4;
    constexpr int kEventsPerThread = 25;
    std::vector<std::thread> threads;
    threads.reserve(kNumThreads);

    for (int t = 0; t < kNumThreads; ++t) {
        threads.emplace_back([&, t]() {
            while (!start.load(std::memory_order_acquire)) {
            }
            for (int i = 0; i < kEventsPerThread; ++i) {
                reporter.Report([](android_studio::AndroidStudioEvent& event) {
                    event.set_kind(android_studio::AndroidStudioEvent::EMULATOR_PING);
                });
                if ((i + t) % 5 == 0) {
                    reporter.Flush();
                }
            }
            reporter.Flush();
        });
    }

    start.store(true, std::memory_order_release);
    for (auto& thread : threads) {
        thread.join();
    }

    absl::MutexLock lock(writer_ptr->mutex);
    EXPECT_EQ(writer_ptr->events.size(), kNumThreads * kEventsPerThread);
}

namespace {

// Counts Flush() calls. With `block_flush`, Flush() waits for `release_flush`, like a slow upload.
class FlushTrackingWriter : public FakeMetricsWriter {
  public:
    FlushTrackingWriter() : FlushTrackingWriter(/*block_flush=*/false) {}
    explicit FlushTrackingWriter(bool block_flush) : block_flush_(block_flush) {}

    void Flush() override {
        {
            const absl::MutexLock lock(mutex);
            ++flush_count;
        }
        if (block_flush_) {
            // Bounded, so that a failed test can't hang in ~MetricsReporter().
            release_flush.WaitForNotificationWithTimeout(absl::Seconds(10));
        }
    }

    bool WaitForFlushes(int count, absl::Duration timeout) {
        auto has_enough_flushes = [this, count]() ABSL_EXCLUSIVE_LOCKS_REQUIRED(mutex) {
            return flush_count >= count;
        };
        const absl::MutexLock lock(mutex);
        return mutex.AwaitWithTimeout(absl::Condition(&has_enough_flushes), timeout);
    }

    int flush_count ABSL_GUARDED_BY(mutex) = 0;
    absl::Notification release_flush;

  private:
    const bool block_flush_;
};

// What a ShutdownTrackingWriter saw. Outlives the writer, which the reporter deletes.
struct ShutdownRecord {
    absl::Notification flush_started;
    absl::Notification shutdown_begun;
    std::atomic<int> begin_shutdown_calls{0};
    absl::Duration upload_budget;  // Set before shutdown_begun is notified.
    std::atomic<int> flush_timeouts{0};
};

// Its Flush() hangs until BeginShutdown() is called, like an upload that only the exit budget
// cancels.
class ShutdownTrackingWriter final : public MetricsWriter {
  public:
    explicit ShutdownTrackingWriter(ShutdownRecord& record) : record_(record) {}

    void Write(MetricsEvent /*event*/) override {}

    void Flush() override {
        if (!record_.flush_started.HasBeenNotified()) {
            record_.flush_started.Notify();
        }
        if (!record_.shutdown_begun.WaitForNotificationWithTimeout(absl::Seconds(5))) {
            ++record_.flush_timeouts;
        }
    }

    void BeginShutdown(absl::Duration upload_budget) override {
        if (record_.begin_shutdown_calls++ == 0) {
            record_.upload_budget = upload_budget;
            record_.shutdown_begun.Notify();
        }
    }

  private:
    ShutdownRecord& record_;
};

// The calls a CallOrderWriter got, in order. Outlives the writer, which the reporter deletes.
class CallLog {
  public:
    void Add(std::string call) {
        const absl::MutexLock lock(mutex_);
        calls_.push_back(std::move(call));
    }

    bool WaitFor(const std::string& call, absl::Duration timeout) {
        auto has_call = [this, &call]() ABSL_EXCLUSIVE_LOCKS_REQUIRED(mutex_) {
            return std::find(calls_.begin(), calls_.end(), call) != calls_.end();
        };
        const absl::MutexLock lock(mutex_);
        return mutex_.AwaitWithTimeout(absl::Condition(&has_call), timeout);
    }

    std::vector<std::string> Calls() {
        const absl::MutexLock lock(mutex_);
        return calls_;
    }

    absl::Notification first_write_entered;
    absl::Notification release_first_write;

  private:
    absl::Mutex mutex_;
    std::vector<std::string> calls_ ABSL_GUARDED_BY(mutex_);
};

// Records its calls. The first Write() waits for `release_first_write`, so that the next events
// stay queued in the reporter.
class CallOrderWriter final : public MetricsWriter {
  public:
    explicit CallOrderWriter(CallLog& log) : log_(log) {}
    ~CallOrderWriter() override { log_.Add("destroyed"); }

    void Write(MetricsEvent event) override {
        log_.Add(absl::StrCat("Write ", event.as_event.emulator_details().wall_time()));
        if (!log_.first_write_entered.HasBeenNotified()) {
            log_.first_write_entered.Notify();
            log_.release_first_write.WaitForNotificationWithTimeout(absl::Seconds(5));
        }
    }

    void Flush() override { log_.Add("Flush"); }

    void BeginShutdown(absl::Duration /*upload_budget*/) override { log_.Add("BeginShutdown"); }

  private:
    CallLog& log_;
};

MetricsReporter::Callback WithWallTime(int wall_time) {
    return [wall_time](android_studio::AndroidStudioEvent& event) {
        event.mutable_emulator_details()->set_wall_time(wall_time);
    };
}

}  // namespace

// Same interval and exit budget as the emu-main-dev emulator and go/aemu-tdd-metrics.
TEST(MetricsReporterTest, FlushesEvery20MinutesWith2SecondExitBudget) {
    EXPECT_EQ(MetricsReporter::kFlushInterval, absl::Minutes(20));
    EXPECT_EQ(MetricsReporter::kExitUploadBudget, absl::Seconds(2));
}

// The worker thread flushes the writer every flush interval, with or without new events.
TEST(MetricsReporterTest, FlushesPeriodically) {
    MetricsReporter reporter(Uuid::Generate(), absl::Milliseconds(10));
    auto writer = std::make_unique<FlushTrackingWriter>();
    auto* writer_ptr = writer.get();
    reporter.SetWriter(std::move(writer));

    EXPECT_TRUE(writer_ptr->WaitForFlushes(3, absl::Seconds(5)));
}

// An upload can take 15 s: Report() must not wait for it.
TEST(MetricsReporterTest, SlowFlushDoesNotBlockReport) {
    MetricsReporter reporter(Uuid::Generate(), absl::Milliseconds(10));
    auto writer = std::make_unique<FlushTrackingWriter>(/*block_flush=*/true);
    auto* writer_ptr = writer.get();
    reporter.SetWriter(std::move(writer));

    // The worker thread is now inside Flush(), as during a slow upload.
    EXPECT_TRUE(writer_ptr->WaitForFlushes(1, absl::Seconds(5)));

    absl::Notification reported;
    std::thread reporting_thread([&reporter, &reported]() {
        reporter.Report([](android_studio::AndroidStudioEvent& /*event*/) {});
        reported.Notify();
    });
    const bool report_returned = reported.WaitForNotificationWithTimeout(absl::Seconds(5));

    writer_ptr->release_flush.Notify();
    reporting_thread.join();
    EXPECT_TRUE(report_returned) << "Report() waited for Flush()";

    // The event reaches the writer once the flush is over.
    EXPECT_TRUE(writer_ptr->WaitForEvents(1, absl::Seconds(5)));
}

// Shutdown() starts the writer's exit budget before it waits for the worker thread, so that the
// writer can cancel an upload in progress when the budget runs out.
TEST(MetricsReporterTest, ShutdownStartsUploadBudgetBeforeJoin) {
    ShutdownRecord record;
    MetricsReporter reporter(Uuid::Generate(), absl::Milliseconds(10));
    reporter.SetWriter(std::make_unique<ShutdownTrackingWriter>(record));
    ASSERT_TRUE(record.flush_started.WaitForNotificationWithTimeout(absl::Seconds(5)));

    reporter.Shutdown();
    EXPECT_EQ(record.begin_shutdown_calls.load(), 1);
    EXPECT_EQ(record.upload_budget, MetricsReporter::kExitUploadBudget);
    EXPECT_EQ(record.flush_timeouts.load(), 0) << "Shutdown() waited for the running Flush()";
}

// If Shutdown() arrives while Write() is running on a flush tick, the worker skips the pending
// Flush() and finishes draining remaining queued events before the writer destructor uploads them.
TEST(MetricsReporterTest, ShutdownDuringWriteOnFlushTickDoesNotCallFlush) {
    class FlushTickCallOrderWriter final : public MetricsWriter {
      public:
        FlushTickCallOrderWriter(CallLog& log, absl::Notification& first_flush_entered,
                                 absl::Notification& release_first_flush,
                                 absl::Notification& second_write_entered,
                                 absl::Notification& release_second_write)
                : log_(log)
                , first_flush_entered_(first_flush_entered)
                , release_first_flush_(release_first_flush)
                , second_write_entered_(second_write_entered)
                , release_second_write_(release_second_write) {}

        ~FlushTickCallOrderWriter() override { log_.Add("destroyed"); }

        void Write(MetricsEvent event) override {
            const int wall_time = static_cast<int>(event.as_event.emulator_details().wall_time());
            log_.Add(absl::StrCat("Write ", wall_time));
            if (wall_time == 1) {
                log_.first_write_entered.Notify();
                log_.release_first_write.WaitForNotificationWithTimeout(absl::Seconds(5));
            } else if (wall_time == 2) {
                second_write_entered_.Notify();
                release_second_write_.WaitForNotificationWithTimeout(absl::Seconds(5));
            }
        }

        void Flush() override {
            log_.Add("Flush");
            if (!first_flush_entered_.HasBeenNotified()) {
                first_flush_entered_.Notify();
                release_first_flush_.WaitForNotificationWithTimeout(absl::Seconds(5));
            }
        }

        void BeginShutdown(absl::Duration /*upload_budget*/) override { log_.Add("BeginShutdown"); }

      private:
        CallLog& log_;
        absl::Notification& first_flush_entered_;
        absl::Notification& release_first_flush_;
        absl::Notification& second_write_entered_;
        absl::Notification& release_second_write_;
    };

    CallLog log;
    absl::Notification first_flush_entered;
    absl::Notification release_first_flush;
    absl::Notification second_write_entered;
    absl::Notification release_second_write;

    MetricsReporter reporter(Uuid::Generate(), absl::Milliseconds(250));
    reporter.SetWriter(std::make_unique<FlushTickCallOrderWriter>(
            log, first_flush_entered, release_first_flush, second_write_entered,
            release_second_write));

    // Synchronize right after an initial periodic Flush() so next_flush is freshly reset.
    ASSERT_TRUE(first_flush_entered.WaitForNotificationWithTimeout(absl::Seconds(5)));
    reporter.Report(WithWallTime(1));
    release_first_flush.Notify();
    ASSERT_TRUE(log.first_write_entered.WaitForNotificationWithTimeout(absl::Seconds(5)));

    // Wait past next_flush while Write 1 is blocked, then queue events 2 and 3 so Write 2 starts
    // with flush == true while event 3 remains queued.
    absl::SleepFor(absl::Milliseconds(350));
    reporter.Report(WithWallTime(2));
    reporter.Report(WithWallTime(3));
    log.release_first_write.Notify();

    ASSERT_TRUE(second_write_entered.WaitForNotificationWithTimeout(absl::Seconds(5)));
    std::thread shutdown_thread([&reporter]() { reporter.Shutdown(); });
    const bool shutdown_begun = log.WaitFor("BeginShutdown", absl::Seconds(5));
    release_second_write.Notify();
    shutdown_thread.join();
    ASSERT_TRUE(shutdown_begun);

    EXPECT_THAT(log.Calls(), ::testing::ElementsAre("Flush", "Write 1", "Write 2", "BeginShutdown",
                                                    "Write 3", "destroyed"));
}

// At exit, the budget starts first, then the events still queued are written, and the writer is
// destroyed: its destructor sends them. The reporter doesn't flush during shutdown.
TEST(MetricsReporterTest, ShutdownWritesQueuedEventsAfterStartingBudget) {
    CallLog log;
    MetricsReporter reporter;
    reporter.SetWriter(std::make_unique<CallOrderWriter>(log));
    reporter.Report(WithWallTime(1));
    ASSERT_TRUE(log.first_write_entered.WaitForNotificationWithTimeout(absl::Seconds(5)));
    // Queued while the worker thread is busy with the first event.
    reporter.Report(WithWallTime(2));
    reporter.Report(WithWallTime(3));

    std::thread shutdown_thread([&reporter]() { reporter.Shutdown(); });
    // The worker thread is still busy: Shutdown() hasn't waited for it.
    EXPECT_TRUE(log.WaitFor("BeginShutdown", absl::Seconds(5)));
    log.release_first_write.Notify();
    shutdown_thread.join();

    EXPECT_THAT(log.Calls(), ::testing::ElementsAre("Write 1", "BeginShutdown", "Write 2",
                                                    "Write 3", "destroyed"));
}

// Periodic writer flushes must not advance MetricsReporter's written sequence counter, so
// MetricsReporter::Flush() still waits for all previously reported events to be written.
TEST(MetricsReporterTest, PeriodicFlushDoesNotSatisfyReporterFlushPrematurely) {
    MetricsReporter reporter(Uuid::Generate(), absl::Milliseconds(10));
    auto writer = std::make_unique<FlushTrackingWriter>(/*block_flush=*/true);
    auto* writer_ptr = writer.get();
    reporter.SetWriter(std::move(writer));

    // Wait for the worker thread to enter a periodic Flush() with zero events written.
    ASSERT_TRUE(writer_ptr->WaitForFlushes(1, absl::Seconds(5)));

    // Enqueue an event while the worker is blocked in periodic Flush(), then call reporter.Flush().
    reporter.Report(WithWallTime(77));
    absl::Notification flush_returned;
    std::thread flush_thread([&]() {
        reporter.Flush();
        flush_returned.Notify();
    });

    EXPECT_FALSE(flush_returned.WaitForNotificationWithTimeout(absl::Milliseconds(30)));
    {
        const absl::MutexLock lock(writer_ptr->mutex);
        EXPECT_TRUE(writer_ptr->events.empty());
    }

    writer_ptr->release_flush.Notify();
    const bool returned = flush_returned.WaitForNotificationWithTimeout(absl::Seconds(5));
    flush_thread.join();
    ASSERT_TRUE(returned);

    const absl::MutexLock lock(writer_ptr->mutex);
    ASSERT_EQ(writer_ptr->events.size(), 1U);
    EXPECT_EQ(writer_ptr->events[0].emulator_details().wall_time(), 77);
}

}  // namespace goldfish::metrics
