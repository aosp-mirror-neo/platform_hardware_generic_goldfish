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

#include <cstddef>
#include <queue>
#include <string>

#include "absl/base/thread_annotations.h"
#include "absl/synchronization/mutex.h"
#include "absl/time/time.h"

#include "goldfish/metrics/metrics_writer.h"
#include "google_logs_publishing.pb.h"

namespace goldfish::metrics {

/// Uploads metrics directly to Clearcut over HTTPS.
///
/// Events are buffered in memory (up to 128 KiB) until Flush(), which
/// MetricsReporter calls on its worker thread rather than on an event loop
/// because an upload can take up to 15 s. The destructor sends remaining
/// events once within the shutdown upload budget.
class PlaystoreMetricsWriter : public MetricsWriter {
  public:
    /// Constructs a PlaystoreMetricsWriter targeting @p playstore_url.
    ///
    /// @param playstore_url Clearcut endpoint URL.
    /// @param user_id Anonymized client logging ID.
    PlaystoreMetricsWriter(const std::string& playstore_url, const std::string& user_id);
    ~PlaystoreMetricsWriter() override;

    void Write(MetricsEvent event) override ABSL_LOCKS_EXCLUDED(mutex_);

    /// Uploads queued events unless the Clearcut server requested backoff.
    ///
    /// While running, events from a failed upload are re-queued (within the
    /// storage cap) for the next Flush(). Once BeginShutdown() has been called,
    /// uploads are bounded by the remaining shutdown budget and dropped on
    /// failure without retry.
    void Flush() override ABSL_LOCKS_EXCLUDED(mutex_);

    /// Starts the total shutdown upload budget. Only the first call takes effect.
    ///
    /// Thread-safe: may be called concurrently while Write() or Flush() runs.
    ///
    /// @param upload_budget Maximum total time allowed for remaining uploads.
    void BeginShutdown(absl::Duration upload_budget) override ABSL_LOCKS_EXCLUDED(mutex_);

  private:
    // Queues the event, dropping the oldest ones to stay within kMaxStorage. An event bigger than
    // kMaxStorage is dropped.
    void PushEvent(wireless_android_play_playlog::LogEvent event)
            ABSL_EXCLUSIVE_LOCKS_REQUIRED(mutex_);
    // Whether the shutdown deadline has passed. A running upload checks it, to cancel itself.
    bool PastShutdownDeadline() ABSL_LOCKS_EXCLUDED(mutex_);

    const std::string playstore_url_;
    const std::string user_id_;

    absl::Mutex mutex_;
    std::queue<wireless_android_play_playlog::LogEvent> events_ ABSL_GUARDED_BY(mutex_);
    size_t current_bytes_ ABSL_GUARDED_BY(mutex_) = 0;
    absl::Time send_after_ ABSL_GUARDED_BY(mutex_) = absl::InfinitePast();
    absl::Time shutdown_deadline_ ABSL_GUARDED_BY(mutex_) = absl::InfiniteFuture();
    bool shutdown_upload_failed_ ABSL_GUARDED_BY(mutex_) = false;
    // The first failed upload was logged as a warning. Later ones are only logged with VLOG(1).
    bool upload_failure_warned_ ABSL_GUARDED_BY(mutex_) = false;

    static constexpr size_t kMaxStorage = 1024 * 128;
    // Used when the writer is destroyed before BeginShutdown() was called.
    static constexpr absl::Duration kShutdownUploadBudget = absl::Seconds(2);
};

}  // namespace goldfish::metrics
