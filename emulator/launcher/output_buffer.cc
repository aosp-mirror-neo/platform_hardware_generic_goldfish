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

#include "output_buffer.h"

#include <cstddef>
#include <string>
#include <string_view>
#include <utility>

#include "absl/synchronization/mutex.h"

#include "goldfish/storage/storage_capacity.h"

namespace android::goldfish {
namespace {

void TrimPartialLeadingUtf8OrLine(std::string& text) {
    if (text.empty()) {
        return;
    }
    constexpr size_t kMaxLineAlignScan = 512;
    const size_t nl = std::string_view(text).substr(0, kMaxLineAlignScan).find('\n');
    if (nl != std::string_view::npos && nl + 1 < text.size()) {
        text.erase(0, nl + 1);
        return;
    }
    size_t idx = 0;
    while (idx < text.size() && (static_cast<unsigned char>(text[idx]) & 0xC0U) == 0x80U) {
        ++idx;
    }
    text.erase(0, idx);
}

}  // namespace

OutputBuffer::OutputBuffer(android::base::StorageCapacity max_capacity)
        : ring_(static_cast<size_t>(max_capacity.Bytes())) {}

void OutputBuffer::Append(std::string_view chunk) {
    if (chunk.empty()) {
        return;
    }
    const absl::MutexLock lock(mu_);
    if (ring_.Append(chunk)) {
        truncated_ = true;
    }
}

OutputBuffer::Contents OutputBuffer::Take() {
    std::string text;
    bool was_truncated = false;
    {
        const absl::MutexLock lock(mu_);
        text = ring_.Drain();
        was_truncated = std::exchange(truncated_, false);
    }
    if (was_truncated) {
        TrimPartialLeadingUtf8OrLine(text);
    }
    return Contents{.text = std::move(text), .truncated = was_truncated};
}

void OutputBuffer::Clear() {
    const absl::MutexLock lock(mu_);
    ring_.Clear();
    truncated_ = false;
}

}  // namespace android::goldfish
