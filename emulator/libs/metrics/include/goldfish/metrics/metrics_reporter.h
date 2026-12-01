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

#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <queue>
#include <string>
#include <thread>

#include "absl/base/thread_annotations.h"
#include "absl/synchronization/mutex.h"
#include "absl/time/time.h"
#include "google/protobuf/text_format.h"

#include "goldfish/metrics/metrics_writer.h"
#include "goldfish/metrics/uuid.h"
#include "studio_stats_wrapper.h"

namespace goldfish::metrics {

// VLOG level for debugging metrics writer events without changing the backend writer.
constexpr int kMetricsWriterDebugVlogLevel = 5;

class MetricsReporter final {
  public:
    /// How often the worker thread calls MetricsWriter::Flush() for writers that
    /// batch and upload events periodically. Matches emu-main-dev's
    /// AsyncMetricsReporter::kFlushIntervalMs.
    static constexpr absl::Duration kFlushInterval = absl::Minutes(20);

    /// Total time budget given to the writer's remaining uploads once Shutdown()
    /// starts. Matches emu-main-dev's AsyncMetricsReporter::kExitUploadBudget.
    static constexpr absl::Duration kExitUploadBudget = absl::Seconds(2);

    MetricsReporter() : MetricsReporter(Uuid::Generate()) {}
    explicit MetricsReporter(Uuid session_id);

    /// Constructs a reporter with a custom periodic flush interval (for tests).
    ///
    /// @param session_id Session UUID attached to reported events.
    /// @param flush_interval Positive interval between MetricsWriter::Flush() calls.
    MetricsReporter(Uuid session_id, absl::Duration flush_interval);

    ~MetricsReporter();
    MetricsReporter(const MetricsReporter&) = delete;
    MetricsReporter(MetricsReporter&&) = delete;
    MetricsReporter& operator=(const MetricsReporter&) = delete;
    MetricsReporter& operator=(MetricsReporter&&) = delete;

    /// Installs the active MetricsWriter and starts the worker thread.
    ///
    /// May be called at most once with a non-null writer. Calling SetWriter()
    /// again after the worker thread has started is disallowed (DCHECK failure
    /// in debug builds; ignored with an error log and immediate destruction of
    /// @p writer in release builds). Passing nullptr before the worker thread
    /// starts is a no-op. After Shutdown(), destroys @p writer immediately.
    /// Must not be called from the worker thread.
    ///
    /// @param writer Writer to install, or nullptr before start.
    void SetWriter(std::unique_ptr<MetricsWriter> writer)
            ABSL_LOCKS_EXCLUDED(shutdown_mutex_, mutex_);

    /// Stops the reporter and finalizes its active MetricsWriter synchronously.
    ///
    /// Calls MetricsWriter::BeginShutdown(kExitUploadBudget) before joining the
    /// worker thread so an in-flight (or already-scheduled) Flush() cancels once
    /// the budget expires, drains queued events to MetricsWriter::Write(), stops
    /// the worker thread, and destroys the active MetricsWriter synchronously.
    /// After Shutdown(), Report() drops events and SetWriter() destroys the new
    /// writer immediately. Safe to call multiple times, but must not be called
    /// from the worker thread (it would join itself).
    void Shutdown() ABSL_LOCKS_EXCLUDED(shutdown_mutex_, mutex_);

    using Callback = std::function<void(android_studio::AndroidStudioEvent&)>;
    /// Enqueues a metrics event populated by @p callback onto the worker thread.
    ///
    /// Before SetWriter() installs a writer, events are dropped without starting
    /// a worker thread; @p callback is only invoked when a writer is active or
    /// VLOG(kMetricsWriterDebugVlogLevel) is enabled. After Shutdown(), events
    /// are dropped with a warning.
    void Report(const Callback& callback) ABSL_LOCKS_EXCLUDED(mutex_);

    /// Blocks until all events enqueued by Report() prior to this call have
    /// finished being passed to MetricsWriter::Write().
    ///
    /// Does not invoke MetricsWriter::Flush(). Must not be called from the
    /// worker thread (e.g. inside MetricsWriter::Write() or
    /// MetricsWriter::Flush()), as doing so would deadlock.
    void Flush() ABSL_LOCKS_EXCLUDED(mutex_);

    const std::string& session_id() const { return session_id_; }

  private:
    void SetBaseFields(android_studio::AndroidStudioEvent& event);
    void LogEventForDebug(const MetricsEvent& event) const;

    void Run(MetricsWriter* writer) ABSL_LOCKS_EXCLUDED(mutex_);

    const std::string session_id_;
    const absl::Duration flush_interval_;
    google::protobuf::TextFormat::Printer debug_printer_;

    absl::Mutex shutdown_mutex_;
    absl::Mutex mutex_ ABSL_ACQUIRED_AFTER(shutdown_mutex_);
    // Mutated only while holding both shutdown_mutex_ and mutex_, so the writer
    // stays alive until Shutdown() joins worker_thread_.
    std::unique_ptr<MetricsWriter> writer_ ABSL_GUARDED_BY(mutex_);
    bool shutdown_ ABSL_GUARDED_BY(mutex_) = false;
    std::queue<MetricsEvent> event_queue_ ABSL_GUARDED_BY(mutex_);
    uint64_t enqueued_seq_ ABSL_GUARDED_BY(mutex_) = 0;
    uint64_t written_seq_ ABSL_GUARDED_BY(mutex_) = 0;
    std::thread worker_thread_ ABSL_GUARDED_BY(shutdown_mutex_);
};

}  // namespace goldfish::metrics
