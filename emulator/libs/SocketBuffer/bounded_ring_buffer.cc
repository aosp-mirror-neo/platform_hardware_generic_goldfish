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

#include "goldfish/bounded_ring_buffer.h"

#include <algorithm>
#include <cstddef>
#include <string>
#include <string_view>

namespace goldfish {

BoundedRingBuffer::BoundedRingBuffer(const size_t max_bytes) : max_bytes_(max_bytes) {}

bool BoundedRingBuffer::Append(const std::string_view data) {
    if (data.size() >= max_bytes_) {
        const bool dropped = (data.size() > max_bytes_) || (buffer_.Size() > 0);
        buffer_.Clear(/*also_free_memory=*/false);
        const std::string_view tail = data.substr(data.size() - max_bytes_);
        (void)buffer_.Append(tail.data(), tail.size());
        return dropped;
    }
    if (data.empty()) {
        return false;
    }
    bool dropped = false;
    if (buffer_.Size() + data.size() > max_bytes_) {
        DiscardOldest((buffer_.Size() + data.size()) - max_bytes_);
        dropped = true;
    }
    (void)buffer_.Append(data.data(), data.size());
    return dropped;
}

std::string BoundedRingBuffer::Drain() {
    std::string result;
    result.reserve(buffer_.Size());
    while (buffer_.Size() > 0) {
        const auto [ptr, contiguous] = buffer_.Peek();
        result.append(static_cast<const char*>(ptr), contiguous);
        (void)buffer_.Consume(contiguous);
    }
    return result;
}

void BoundedRingBuffer::Clear() {
    buffer_.Clear(/*also_free_memory=*/false);
}

void BoundedRingBuffer::DiscardOldest(const size_t byte_count) {
    size_t remaining = std::min(byte_count, buffer_.Size());
    while (remaining > 0) {
        const size_t step = std::min(remaining, buffer_.Peek().second);
        (void)buffer_.Consume(step);
        remaining -= step;
    }
}

}  // namespace goldfish
