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

#include <cstddef>
#include <string>
#include <string_view>

#include "goldfish/socket_buffer.h"

namespace goldfish {

// Thin bounded ring buffer over `SocketBuffer` that drops the oldest buffered
// bytes when `Append` would exceed `max_bytes` instead of growing unboundedly.
// Not thread-safe; synchronize externally when shared across threads.
class BoundedRingBuffer {
  public:
    explicit BoundedRingBuffer(size_t max_bytes);

    BoundedRingBuffer(const BoundedRingBuffer&) = delete;
    BoundedRingBuffer& operator=(const BoundedRingBuffer&) = delete;
    BoundedRingBuffer(BoundedRingBuffer&&) = delete;
    BoundedRingBuffer& operator=(BoundedRingBuffer&&) = delete;

    size_t Size() const { return buffer_.Size(); }
    size_t MaxBytes() const { return max_bytes_; }

    // Appends `data`, discarding the oldest buffered bytes if needed so
    // `Size() <= MaxBytes()`. Returns true if any bytes were dropped.
    bool Append(std::string_view data);

    // Drains and returns all buffered bytes in FIFO order.
    std::string Drain();

    void Clear();

  private:
    void DiscardOldest(size_t byte_count);

    const size_t max_bytes_;
    SocketBuffer buffer_;
};

}  // namespace goldfish
