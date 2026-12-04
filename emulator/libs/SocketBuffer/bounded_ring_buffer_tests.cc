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

#include <cstddef>
#include <string>

#include "gtest/gtest.h"

#include "goldfish/bounded_ring_buffer.h"

namespace goldfish {
namespace {

TEST(BoundedRingBufferTest, AppendsAndDrainsWithinMaxBytesWithoutDropping) {
    BoundedRingBuffer ring(16);
    EXPECT_EQ(ring.MaxBytes(), 16U);
    EXPECT_FALSE(ring.Append(""));
    EXPECT_FALSE(ring.Append("hello "));
    EXPECT_FALSE(ring.Append("world"));
    EXPECT_EQ(ring.Size(), 11U);

    EXPECT_EQ(ring.Drain(), "hello world");
    EXPECT_EQ(ring.Size(), 0U);
    EXPECT_TRUE(ring.Drain().empty());
}

TEST(BoundedRingBufferTest, DropsOldestBytesWhenOverflowingMaxBytes) {
    BoundedRingBuffer ring(10);
    EXPECT_FALSE(ring.Append("012345"));
    EXPECT_TRUE(ring.Append("6789abcd"));  // 14 bytes -> retains last 10
    EXPECT_EQ(ring.Size(), 10U);
    EXPECT_EQ(ring.Drain(), "456789abcd");
}

TEST(BoundedRingBufferTest, SingleChunkLargerThanMaxBytesRetainsTailOnly) {
    BoundedRingBuffer ring(8);
    EXPECT_FALSE(ring.Append("exact-8!"));
    EXPECT_EQ(ring.Drain(), "exact-8!");

    EXPECT_TRUE(ring.Append("discarded-prefix-12345678"));
    EXPECT_EQ(ring.Size(), 8U);
    EXPECT_EQ(ring.Drain(), "12345678");
}

TEST(BoundedRingBufferTest, WrapsAcrossSocketBufferMinCapacityWithoutUnboundedGrowth) {
    constexpr size_t kCap = SocketBuffer::kMinCapacity;
    BoundedRingBuffer ring(kCap);
    const std::string chunk(1024, 'z');
    bool dropped = false;
    for (int i = 0; i < 100; ++i) {
        dropped = ring.Append(chunk) || dropped;
    }
    EXPECT_TRUE(dropped);
    EXPECT_TRUE(ring.Append("END"));
    EXPECT_EQ(ring.Size(), kCap);

    const std::string drained = ring.Drain();
    ASSERT_EQ(drained.size(), kCap);
    EXPECT_EQ(drained.substr(drained.size() - 3), "END");
}

TEST(BoundedRingBufferTest, ZeroMaxBytesAndClearBehavior) {
    BoundedRingBuffer zero_ring(0);
    EXPECT_FALSE(zero_ring.Append(""));
    EXPECT_TRUE(zero_ring.Append("abc"));
    EXPECT_EQ(zero_ring.Size(), 0U);
    EXPECT_TRUE(zero_ring.Drain().empty());

    BoundedRingBuffer ring(16);
    EXPECT_FALSE(ring.Append("data"));
    ring.Clear();
    EXPECT_EQ(ring.Size(), 0U);
    EXPECT_TRUE(ring.Drain().empty());
}

}  // namespace
}  // namespace goldfish
