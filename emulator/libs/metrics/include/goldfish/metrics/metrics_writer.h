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

#include "absl/time/time.h"

#include "studio_stats_wrapper.h"

namespace goldfish::metrics {

struct MetricsEvent {
    uint64_t time_ms;
    android_studio::AndroidStudioEvent as_event;
};

class MetricsWriter {
  public:
    virtual ~MetricsWriter() = default;
    virtual void Write(MetricsEvent event) = 0;

    /// Uploads or flushes buffered events written so far.
    ///
    /// Called by MetricsReporter on its worker thread every
    /// MetricsReporter::kFlushInterval without holding the reporter's queue lock.
    virtual void Flush() {}

    /// Signals that shutdown has begun and starts the final upload budget.
    ///
    /// From this point on, any in-flight, already-scheduled, or final Flush()
    /// must finish within @p upload_budget in total, and failed uploads should
    /// be dropped rather than retried. May be called concurrently from another
    /// thread while Write() or Flush() is running (or right before a scheduled
    /// Flush() enters).
    ///
    /// @param upload_budget Maximum total time allowed for remaining uploads.
    virtual void BeginShutdown([[maybe_unused]] absl::Duration upload_budget) {}
};

}  // namespace goldfish::metrics
