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

#pragma once

#include <string>
#include <string_view>

#include "absl/base/thread_annotations.h"
#include "absl/synchronization/mutex.h"

#include "goldfish/bounded_ring_buffer.h"
#include "goldfish/storage/storage_capacity.h"

namespace android::goldfish {

// Thread-safe bounded ring buffer for capturing subprocess output.
class OutputBuffer {
  public:
    struct Contents {
        std::string text;
        bool truncated = false;
    };

    static constexpr android::base::StorageCapacity kDefaultCapacity{
        64, android::base::StorageCapacity::Unit::kKiB};

    explicit OutputBuffer(android::base::StorageCapacity max_capacity);

    OutputBuffer(const OutputBuffer&) = delete;
    OutputBuffer& operator=(const OutputBuffer&) = delete;
    OutputBuffer(OutputBuffer&&) = delete;
    OutputBuffer& operator=(OutputBuffer&&) = delete;

    void Append(std::string_view chunk) ABSL_LOCKS_EXCLUDED(mu_);
    Contents Take() ABSL_LOCKS_EXCLUDED(mu_);
    void Clear() ABSL_LOCKS_EXCLUDED(mu_);

  private:
    absl::Mutex mu_;
    ::goldfish::BoundedRingBuffer ring_ ABSL_GUARDED_BY(mu_);
    bool truncated_ ABSL_GUARDED_BY(mu_) = false;
};

}  // namespace android::goldfish
