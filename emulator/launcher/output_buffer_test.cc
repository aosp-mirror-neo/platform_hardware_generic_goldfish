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

#include <atomic>
#include <string>
#include <thread>
#include <vector>

#include "gmock/gmock.h"
#include "gtest/gtest.h"

#include "goldfish/storage/storage_capacity.h"

namespace android::goldfish {
namespace {

using ::android::base::operator""_B;
using ::testing::HasSubstr;

TEST(OutputBufferTest, AppendsWithinCapacityWithoutTruncation) {
    OutputBuffer buf(64_B);
    buf.Append("first line\n");
    buf.Append("second line\n");

    const OutputBuffer::Contents snap = buf.Take();
    EXPECT_FALSE(snap.truncated);
    EXPECT_EQ(snap.text, "first line\nsecond line\n");

    // Subsequent Take() after drain is empty and not truncated.
    const OutputBuffer::Contents empty_snap = buf.Take();
    EXPECT_FALSE(empty_snap.truncated);
    EXPECT_TRUE(empty_snap.text.empty());
}

TEST(OutputBufferTest, WrapsRingBufferAndAlignsToNextNewlineOnTruncation) {
    OutputBuffer buf(32_B);
    buf.Append("0123456789abcdef\n");  // 17 bytes
    buf.Append("fedcba9876543210\n");  // 17 bytes (total 34 > 32, wraps around)
    buf.Append("keep-this\n");         // 10 bytes

    const OutputBuffer::Contents snap = buf.Take();
    EXPECT_TRUE(snap.truncated);
    EXPECT_EQ(snap.text, "fedcba9876543210\nkeep-this\n");
}

TEST(OutputBufferTest, WrapsAcrossDefault64KiBCapacityWithoutGrowingPastLimit) {
    OutputBuffer buf(OutputBuffer::kDefaultCapacity);
    const std::string line(256, 'a');
    for (int i = 0; i < 400; ++i) {  // ~100 KiB > 64 KiB
        buf.Append(line + "\n");
    }
    buf.Append("tail-marker\n");

    const OutputBuffer::Contents snap = buf.Take();
    EXPECT_TRUE(snap.truncated);
    EXPECT_LE(snap.text.size(), OutputBuffer::kDefaultCapacity.Bytes());
    EXPECT_THAT(snap.text, HasSubstr("tail-marker\n"));
}

TEST(OutputBufferTest, TrimsBrokenLeadingUtf8ContinuationBytesWhenNoNewlineInWindow) {
    // "🚀" is 4 UTF-8 bytes (F0 9F 9A 80). Retain 6 bytes of "测试_🚀_é" (14 bytes total):
    // last 6 bytes are [9F, 9A, 80, '_', C3, A9], whose leading 3 continuation bytes
    // must be stripped to "_é".
    OutputBuffer buf(6_B);
    buf.Append("测试_🚀_é");

    const OutputBuffer::Contents snap = buf.Take();
    EXPECT_TRUE(snap.truncated);
    EXPECT_EQ(snap.text, "_é");
}

TEST(OutputBufferTest, HandlesSingleChunkLargerThanCapacityAndClearResetsState) {
    OutputBuffer buf(10_B);
    buf.Append("prefix_0123456789");

    const OutputBuffer::Contents snap = buf.Take();
    EXPECT_TRUE(snap.truncated);
    EXPECT_EQ(snap.text, "0123456789");

    buf.Append("discarded_overflow_data");
    buf.Clear();
    const OutputBuffer::Contents after_clear = buf.Take();
    EXPECT_FALSE(after_clear.truncated);
    EXPECT_TRUE(after_clear.text.empty());
}

TEST(OutputBufferTest, ZeroCapacityMarksNonEmptyAppendTruncated) {
    OutputBuffer buf(0_B);
    buf.Append("");
    EXPECT_FALSE(buf.Take().truncated);

    buf.Append("dropped");
    const OutputBuffer::Contents snap = buf.Take();
    EXPECT_TRUE(snap.truncated);
    EXPECT_TRUE(snap.text.empty());
}

TEST(OutputBufferTest, ConcurrentAppendsAreThreadSafe) {
    OutputBuffer buf(256_B);
    std::atomic<bool> start{false};
    std::vector<std::thread> writers;
    writers.reserve(4);
    for (int t = 0; t < 4; ++t) {
        writers.emplace_back([&, t]() {
            while (!start.load(std::memory_order_acquire)) {
            }
            const std::string line = "writer-" + std::to_string(t) + "-payload\n";
            for (int i = 0; i < 100; ++i) {
                buf.Append(line);
            }
        });
    }
    start.store(true, std::memory_order_release);
    for (auto& w : writers) {
        w.join();
    }

    const OutputBuffer::Contents snap = buf.Take();
    EXPECT_TRUE(snap.truncated);
    EXPECT_THAT(snap.text, HasSubstr("-payload\n"));
}

}  // namespace
}  // namespace android::goldfish
