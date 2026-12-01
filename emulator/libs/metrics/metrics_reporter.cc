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

#include <optional>
#include <utility>

#include "absl/log/check.h"
#include "absl/log/log.h"
#include "absl/log/vlog_is_on.h"
#include "absl/time/clock.h"

#include "android/base/system.h"
#include "goldfish/tools/aemu_version.h"
#include "qemu-version.h"

namespace goldfish::metrics {
namespace {

thread_local const MetricsReporter* g_active_worker_reporter = nullptr;

}  // namespace

MetricsReporter::MetricsReporter(Uuid session_id) : MetricsReporter(session_id, kFlushInterval) {}

MetricsReporter::MetricsReporter(Uuid session_id, absl::Duration flush_interval)
        : session_id_(session_id.ToString())
        , flush_interval_(flush_interval > absl::ZeroDuration() ? flush_interval : kFlushInterval) {
    DCHECK_GT(flush_interval, absl::ZeroDuration())
            << "MetricsReporter flush_interval must be positive";
    debug_printer_.SetSingleLineMode(true);
    LOG(INFO) << "Metrics session started: " << session_id_;
}

MetricsReporter::~MetricsReporter() {
    Shutdown();
    LOG(INFO) << "Metrics session stopped.";
}

void MetricsReporter::Shutdown() {
    DCHECK_NE(g_active_worker_reporter, this)
            << "MetricsReporter::Shutdown() must not be called from its worker thread";
    absl::MutexLock shutdown_lock(shutdown_mutex_);
    DCHECK_NE(std::this_thread::get_id(), worker_thread_.get_id())
            << "MetricsReporter::Shutdown() must not be called from its worker thread";

    // Start the exit budget before waiting for anything: an upload that the worker thread is
    // running is then cancelled when the budget runs out, instead of holding up the exit until
    // its own timeout. The writer's destructor sends the remaining events once, if time is left.
    MetricsWriter* active_writer = nullptr;
    {
        absl::MutexLock lock(mutex_);
        shutdown_ = true;
        active_writer = writer_.get();
    }
    if (active_writer != nullptr) {
        active_writer->BeginShutdown(kExitUploadBudget);
    }

    if (worker_thread_.joinable()) {
        worker_thread_.join();
    }

    std::unique_ptr<MetricsWriter> writer_to_destroy;
    {
        absl::MutexLock lock(mutex_);
        writer_to_destroy = std::move(writer_);
    }
    writer_to_destroy.reset();
}

void MetricsReporter::SetWriter(std::unique_ptr<MetricsWriter> writer) {
    DCHECK_NE(g_active_worker_reporter, this)
            << "MetricsReporter::SetWriter() must not be called from its worker thread";
    {
        absl::MutexLock shutdown_lock(shutdown_mutex_);
        MetricsWriter* started_writer = nullptr;
        {
            absl::MutexLock lock(mutex_);
            if (!shutdown_) {
                if (writer_ != nullptr) {
                    DCHECK(writer_ == nullptr) << "MetricsReporter::SetWriter() must not be called "
                                                  "after the worker thread has started";
                    LOG(ERROR) << "Ignoring MetricsReporter::SetWriter(): worker thread already "
                                  "started";
                } else if (writer != nullptr) {
                    writer_ = std::move(writer);
                    started_writer = writer_.get();
                }
            }
        }
        if (started_writer != nullptr) {
            worker_thread_ = std::thread(&MetricsReporter::Run, this, started_writer);
            return;
        }
    }
    writer.reset();
}

void MetricsReporter::SetBaseFields(android_studio::AndroidStudioEvent& event) {
    // Default to PING but most reporters should replace this.
    event.set_kind(android_studio::AndroidStudioEvent::EMULATOR_PING);

    // This can be overridden if needed e.g. reports for previous processes that crashed.
    event.set_studio_session_id(session_id_);

    auto& product = *event.mutable_product_details();
    auto& details = *event.mutable_emulator_details();
    product.set_product(android_studio::ProductDetails::EMULATOR);
    product.set_version(std::string(goldfish::version::GetEmulatorVersion()));
    product.set_build(std::string(goldfish::version::GetEmulatorFullVersion()));
    details.set_core_version(QEMU_FULL_VERSION);

    const auto times = android::base::System::Get()->GetProcessTimes();
    details.set_system_time(times.system_ms);
    details.set_user_time(times.user_ms);
    details.set_wall_time(times.wall_clock_ms);
}

void MetricsReporter::LogEventForDebug(const MetricsEvent& event) const {
    if (!VLOG_IS_ON(kMetricsWriterDebugVlogLevel)) {
        return;
    }
    std::string buf;
    LOG_IF(ERROR, !debug_printer_.PrintToString(event.as_event, &buf))
            << "Failed to format metrics event";
    VLOG(kMetricsWriterDebugVlogLevel) << "event time " << event.time_ms << "ms\n{ " << buf << "}";
}

void MetricsReporter::Report(const Callback& callback) {
    absl::MutexLock lock(mutex_);
    if (shutdown_) {
        LOG(WARNING) << "Metric being skipped because reporter isn't running";
        return;
    }
    if (writer_ == nullptr && !VLOG_IS_ON(kMetricsWriterDebugVlogLevel)) {
        return;
    }

    MetricsEvent event;
    event.time_ms = android::base::System::Get()->GetUnixTimeUs() / 1000;
    SetBaseFields(event.as_event);
    callback(event.as_event);
    if (writer_ == nullptr) {
        LogEventForDebug(event);
        return;
    }
    event_queue_.push(std::move(event));
    ++enqueued_seq_;
}

void MetricsReporter::Flush() {
    DCHECK_NE(g_active_worker_reporter, this)
            << "MetricsReporter::Flush() must not be called from its worker thread";
    absl::MutexLock lock(mutex_);
    const uint64_t target_seq = enqueued_seq_;
    auto flushed = [this, target_seq]() ABSL_EXCLUSIVE_LOCKS_REQUIRED(mutex_) {
        return written_seq_ >= target_seq;
    };
    mutex_.Await(absl::Condition(&flushed));
}

void MetricsReporter::Run(MetricsWriter* writer) {
    DCHECK(writer != nullptr);
    VLOG(1) << "Metrics reporter Run enter";
    g_active_worker_reporter = this;
    absl::Time next_flush = absl::Now() + flush_interval_;
    while (true) {
        std::optional<MetricsEvent> event;
        bool flush = false;
        {
            auto has_event = [this]() ABSL_EXCLUSIVE_LOCKS_REQUIRED(mutex_) {
                return !event_queue_.empty() || shutdown_;
            };
            absl::MutexLock lock(mutex_);
            const bool woke_for_condition =
                    mutex_.AwaitWithDeadline(absl::Condition(&has_event), next_flush);

            if (event_queue_.empty() && shutdown_) {
                break;
            }

            if (!event_queue_.empty()) {
                event = std::move(event_queue_.front());
                event_queue_.pop();
            }
            // Not once Shutdown() has started: the writer's destructor sends the remaining events.
            flush = !shutdown_ && (!woke_for_condition || absl::Now() >= next_flush);
        }

        // Write() and Flush() run without mutex_: a Flush() can upload for up to 15 s, and
        // Report() must not wait for it.
        if (event) {
            LogEventForDebug(*event);
            writer->Write(std::move(*event));
            {
                absl::MutexLock lock(mutex_);
                ++written_seq_;
                flush = flush && !shutdown_;
            }
        }

        if (flush) {
            VLOG(1) << "Flushing metrics (every " << flush_interval_ << ")";
            writer->Flush();
            next_flush = absl::Now() + flush_interval_;
        }
    }
    g_active_worker_reporter = nullptr;
    VLOG(1) << "Metrics reporter Run exit";
}

}  // namespace goldfish::metrics
