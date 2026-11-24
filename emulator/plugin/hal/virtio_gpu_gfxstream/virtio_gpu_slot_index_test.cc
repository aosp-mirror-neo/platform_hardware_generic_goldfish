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

#include "virtio_gpu_slot_index.h"

#include <cstdint>
#include <cstring>
#include <memory>
#include <random>
#include <unordered_map>
#include <utility>
#include <vector>

#include "gtest/gtest.h"

namespace {

constexpr uint64_t kDefaultBarSize = 4ULL << 30U;  // 4 GiB hostmem BAR
constexpr uint64_t kPageSize = 4096ULL;
constexpr uint32_t kLastBucket = VIRTIO_GPU_SLOT_INDEX_HASH_SIZE - 1U;

// Returns `count` resource IDs whose probe sequence starts at `bucket`, or
// fewer if it runs out of candidates.
//
// Inserts candidates one at a time into an otherwise empty index and looks at
// where each one lands in hash_table, so the tests do not depend on the hash
// function in virtio_gpu_slot_index.c.
std::vector<uint32_t> FindKeysHashingToBucket(uint32_t bucket, size_t count) {
    auto scratch = std::make_unique<VirtioGpuSlotIndex>();
    VirtioGpuSlotIndexInit(scratch.get());

    std::vector<uint32_t> keys;
    for (uint32_t candidate = 1U; candidate < 500000U && keys.size() < count; candidate++) {
        if (!VirtioGpuSlotIndexInsertAt(scratch.get(), 0U, candidate, 0ULL, kPageSize)) {
            ADD_FAILURE() << "cannot insert candidate " << candidate << " into an empty index";
            break;
        }
        if (scratch->hash_table[bucket].resource_id == candidate) {
            keys.push_back(candidate);
        }
        if (VirtioGpuSlotIndexRemove(scratch.get(), candidate) != 0) {
            ADD_FAILURE() << "cannot remove candidate " << candidate << " again";
            break;
        }
    }
    return keys;
}

// Returns the hash_table bucket that holds `resource_id`. If there is none,
// records a test failure and returns 0.
uint32_t BucketOf(const VirtioGpuSlotIndex& index, uint32_t resource_id) {
    for (uint32_t bucket = 0U; bucket < VIRTIO_GPU_SLOT_INDEX_HASH_SIZE; bucket++) {
        if (index.hash_table[bucket].resource_id == resource_id) {
            return bucket;
        }
    }
    ADD_FAILURE() << "resource " << resource_id << " is not in hash_table";
    return 0U;
}

// Returns the first empty hash_table bucket, that is the first one whose
// resource_id is 0.
uint32_t FirstEmptyBucket(const VirtioGpuSlotIndex& index) {
    return BucketOf(index, 0U);
}

// Adds a hash_table entry that maps `resource_id` to `slot`, in the bucket
// where lookups for `resource_id` find it, and leaves the other tables alone.
void AddHashEntryOnly(VirtioGpuSlotIndex* index, uint32_t resource_id, uint16_t slot) {
    // A scratch copy that really maps `resource_id` tells which bucket that is.
    auto scratch = std::make_unique<VirtioGpuSlotIndex>();
    std::memcpy(scratch.get(), index, sizeof(*index));
    const int32_t free_slot = VirtioGpuSlotIndexAllocFreeSlot(scratch.get(), resource_id);
    ASSERT_GE(free_slot, 0);
    ASSERT_TRUE(VirtioGpuSlotIndexInsertAt(scratch.get(), static_cast<uint32_t>(free_slot),
                                           resource_id, 0ULL, kPageSize));
    index->hash_table[BucketOf(*scratch, resource_id)] = {resource_id, slot, 0U};
}

// Returns an index with three mappings: resource 101 in slot 3, 102 in slot
// 70 and 103 in slot 4095, at active_slots positions 0, 1 and 2.
std::unique_ptr<VirtioGpuSlotIndex> MakeIndexWithThreeMappings() {
    auto index = std::make_unique<VirtioGpuSlotIndex>();
    VirtioGpuSlotIndexInit(index.get());
    EXPECT_TRUE(VirtioGpuSlotIndexInsertAt(index.get(), 3U, 101U, 0ULL, kPageSize));
    EXPECT_TRUE(
            VirtioGpuSlotIndexInsertAt(index.get(), 70U, 102U, 4ULL * kPageSize, 2ULL * kPageSize));
    EXPECT_TRUE(VirtioGpuSlotIndexInsertAt(index.get(), 4095U, 103U, 16ULL * kPageSize, kPageSize));
    return index;
}

// One way to break a valid index; see VerifyRejectsEachKindOfCorruption.
struct Corruption {
    const char* name;
    void (*apply)(VirtioGpuSlotIndex* index);
};

TEST(VirtioGpuSlotIndexTest, ZeroInitializedStateIsValidAndEmpty) {
    auto index = std::make_unique<VirtioGpuSlotIndex>();
    std::memset(index.get(), 0, sizeof(*index));

    EXPECT_TRUE(VirtioGpuSlotIndexVerify(index.get()));
    EXPECT_EQ(index->num_mapped, 0U);
    EXPECT_EQ(VirtioGpuSlotIndexFind(index.get(), 0U), VIRTIO_GPU_SLOT_INDEX_NONE);
    EXPECT_EQ(VirtioGpuSlotIndexFind(index.get(), 1U), VIRTIO_GPU_SLOT_INDEX_NONE);
    EXPECT_EQ(VirtioGpuSlotIndexFind(index.get(), 0xFFFFFFFFU), VIRTIO_GPU_SLOT_INDEX_NONE);
    EXPECT_FALSE(VirtioGpuSlotIndexIsSlotUsed(index.get(), 0U));
    EXPECT_FALSE(VirtioGpuSlotIndexIsSlotUsed(index.get(), VIRTIO_GPU_SLOT_INDEX_CAPACITY));
    EXPECT_TRUE(VirtioGpuSlotIndexBarRangeValid(index.get(), kDefaultBarSize, 0U, kPageSize));
}

TEST(VirtioGpuSlotIndexTest, RejectsInvalidInsertAndBarRangeArguments) {
    auto index = std::make_unique<VirtioGpuSlotIndex>();
    VirtioGpuSlotIndexInit(index.get());

    EXPECT_EQ(VirtioGpuSlotIndexAllocFreeSlot(index.get(), 0U), VIRTIO_GPU_SLOT_INDEX_NONE);
    EXPECT_FALSE(VirtioGpuSlotIndexInsertAt(index.get(), 0U, 0U, 0U, kPageSize));
    EXPECT_FALSE(VirtioGpuSlotIndexInsertAt(index.get(), 0U, 1U, 0U, 0U));
    EXPECT_FALSE(VirtioGpuSlotIndexInsertAt(index.get(), VIRTIO_GPU_SLOT_INDEX_CAPACITY, 1U, 0U,
                                            kPageSize));
    EXPECT_FALSE(VirtioGpuSlotIndexInsertAt(index.get(), 0U, 1U, UINT64_MAX - 15ULL, 16ULL));

    EXPECT_FALSE(VirtioGpuSlotIndexBarRangeValid(index.get(), 0U, 0U, kPageSize));
    EXPECT_FALSE(VirtioGpuSlotIndexBarRangeValid(index.get(), kDefaultBarSize, 0U, 0U));
    EXPECT_FALSE(VirtioGpuSlotIndexBarRangeValid(index.get(), kDefaultBarSize, kDefaultBarSize + 1U,
                                                 1U));
    EXPECT_FALSE(VirtioGpuSlotIndexBarRangeValid(index.get(), kDefaultBarSize,
                                                 kDefaultBarSize - 10U, 11U));
    EXPECT_FALSE(
            VirtioGpuSlotIndexBarRangeValid(index.get(), kDefaultBarSize, UINT64_MAX - 3ULL, 8ULL));

    EXPECT_EQ(index->num_mapped, 0U);
    EXPECT_TRUE(VirtioGpuSlotIndexVerify(index.get()));
}

TEST(VirtioGpuSlotIndexTest, RejectsDuplicateResourceIdAndOccupiedSlotAndOverlaps) {
    auto index = std::make_unique<VirtioGpuSlotIndex>();
    VirtioGpuSlotIndexInit(index.get());

    ASSERT_TRUE(VirtioGpuSlotIndexInsertAt(index.get(), 10U, 100U, 4096ULL, 8192ULL));
    EXPECT_EQ(VirtioGpuSlotIndexFind(index.get(), 100U), 10);
    EXPECT_TRUE(VirtioGpuSlotIndexIsSlotUsed(index.get(), 10U));

    // Duplicate resource_id in another free slot must fail cleanly.
    EXPECT_FALSE(VirtioGpuSlotIndexInsertAt(index.get(), 11U, 100U, 16384ULL, 4096ULL));
    EXPECT_FALSE(VirtioGpuSlotIndexIsSlotUsed(index.get(), 11U));

    // Distinct resource_id in already-occupied slot 10 must fail cleanly.
    EXPECT_FALSE(VirtioGpuSlotIndexInsertAt(index.get(), 10U, 101U, 16384ULL, 4096ULL));
    EXPECT_EQ(VirtioGpuSlotIndexFind(index.get(), 101U), VIRTIO_GPU_SLOT_INDEX_NONE);

    // BAR boundary abutment vs overlap checks around [4096, 12288).
    EXPECT_TRUE(VirtioGpuSlotIndexBarRangeValid(index.get(), kDefaultBarSize, 0ULL, 4096ULL));
    EXPECT_TRUE(VirtioGpuSlotIndexBarRangeValid(index.get(), kDefaultBarSize, 12288ULL, 4096ULL));
    EXPECT_FALSE(VirtioGpuSlotIndexBarRangeValid(index.get(), kDefaultBarSize, 0ULL, 4097ULL));
    EXPECT_FALSE(VirtioGpuSlotIndexBarRangeValid(index.get(), kDefaultBarSize, 12287ULL, 4096ULL));
    EXPECT_FALSE(VirtioGpuSlotIndexBarRangeValid(index.get(), kDefaultBarSize, 6000ULL, 100ULL));
    EXPECT_FALSE(VirtioGpuSlotIndexBarRangeValid(index.get(), kDefaultBarSize, 2048ULL, 16384ULL));

    EXPECT_TRUE(VirtioGpuSlotIndexVerify(index.get()));
}

TEST(VirtioGpuSlotIndexTest, HandlesWrapAroundHashCollisionsAndBackwardShiftDeletion) {
    auto index = std::make_unique<VirtioGpuSlotIndex>();
    VirtioGpuSlotIndexInit(index.get());

    // Four resource IDs for each of the four buckets around the end of the
    // table, taken in turn (wrap_keys[4 * round + column]). Their 16 entries
    // form one probe chain that crosses the kLastBucket -> 0 wrap, in which
    // some entries sit in their own bucket and others far past it.
    std::vector<uint32_t> wrap_keys(16U);
    size_t column = 0U;
    for (const uint32_t bucket : {kLastBucket - 1U, kLastBucket, 0U, 1U}) {
        const std::vector<uint32_t> keys = FindKeysHashingToBucket(bucket, 4U);
        ASSERT_EQ(keys.size(), 4U) << "bucket " << bucket;
        for (size_t round = 0U; round < keys.size(); round++) {
            wrap_keys[4U * round + column] = keys[round];
        }
        column++;
    }

    for (size_t i = 0U; i < wrap_keys.size(); i++) {
        const auto slot = static_cast<uint32_t>(i);
        ASSERT_TRUE(VirtioGpuSlotIndexInsertAt(index.get(), slot, wrap_keys[i],
                                               static_cast<uint64_t>(i) * kPageSize, kPageSize));
    }
    ASSERT_TRUE(VirtioGpuSlotIndexVerify(index.get()));
    // The chain really straddles the wrap: the last and the first bucket are
    // both taken.
    ASSERT_NE(index->hash_table[kLastBucket].resource_id, 0U);
    ASSERT_NE(index->hash_table[0].resource_id, 0U);

    // Delete alternating entries (head, middle, wrap-straddling, tail) and check
    // every remaining key stays reachable at its exact slot.
    const size_t delete_order[] = {0U, 5U, 1U, 9U,  2U,  15U, 7U,  3U,
                                   4U, 8U, 6U, 14U, 10U, 12U, 11U, 13U};
    std::vector<bool> removed(wrap_keys.size(), false);
    for (size_t idx : delete_order) {
        EXPECT_EQ(VirtioGpuSlotIndexRemove(index.get(), wrap_keys[idx]), static_cast<int32_t>(idx));
        removed[idx] = true;
        EXPECT_EQ(VirtioGpuSlotIndexRemove(index.get(), wrap_keys[idx]),
                  VIRTIO_GPU_SLOT_INDEX_NONE);
        ASSERT_TRUE(VirtioGpuSlotIndexVerify(index.get()));
        for (size_t j = 0U; j < wrap_keys.size(); j++) {
            const int32_t expected =
                    removed[j] ? VIRTIO_GPU_SLOT_INDEX_NONE : static_cast<int32_t>(j);
            EXPECT_EQ(VirtioGpuSlotIndexFind(index.get(), wrap_keys[j]), expected);
        }
    }

    auto zero_index = std::make_unique<VirtioGpuSlotIndex>();
    std::memset(zero_index.get(), 0, sizeof(*zero_index));
    EXPECT_EQ(std::memcmp(index.get(), zero_index.get(), sizeof(*index)), 0);
}

TEST(VirtioGpuSlotIndexTest, FullCapacityAndSingleRemainingLowBitWrapSlot) {
    auto index = std::make_unique<VirtioGpuSlotIndex>();
    VirtioGpuSlotIndexInit(index.get());

    // Occupy all 4,096 slots except slot 2, then request a free slot starting
    // from resource_id = 5 (word 0, start_bit = 5 > 2) to verify full-bitmap
    // wrap back into the lower bits of start_word.
    uint32_t next_res = 1000U;
    for (uint32_t slot = 0U; slot < VIRTIO_GPU_SLOT_INDEX_CAPACITY; slot++) {
        if (slot == 2U) {
            continue;
        }
        ASSERT_TRUE(VirtioGpuSlotIndexInsertAt(index.get(), slot, next_res++,
                                               static_cast<uint64_t>(slot) * kPageSize, kPageSize));
    }
    EXPECT_EQ(index->num_mapped, VIRTIO_GPU_SLOT_INDEX_CAPACITY - 1U);
    EXPECT_EQ(VirtioGpuSlotIndexAllocFreeSlot(index.get(), 5U), 2);
    ASSERT_TRUE(VirtioGpuSlotIndexInsertAt(index.get(), 2U, 5U, 2ULL * kPageSize, kPageSize));
    EXPECT_EQ(index->num_mapped, VIRTIO_GPU_SLOT_INDEX_CAPACITY);
    EXPECT_EQ(VirtioGpuSlotIndexAllocFreeSlot(index.get(), 99999U), VIRTIO_GPU_SLOT_INDEX_NONE);
    EXPECT_TRUE(VirtioGpuSlotIndexVerify(index.get()));
}

TEST(VirtioGpuSlotIndexTest, FullIndexRejectsInsertUntilASlotIsFreed) {
    auto index = std::make_unique<VirtioGpuSlotIndex>();
    VirtioGpuSlotIndexInit(index.get());

    // Slot s maps resource s + 1 at page s.
    for (uint32_t slot = 0U; slot < VIRTIO_GPU_SLOT_INDEX_CAPACITY; slot++) {
        ASSERT_TRUE(VirtioGpuSlotIndexInsertAt(index.get(), slot, slot + 1U,
                                               static_cast<uint64_t>(slot) * kPageSize, kPageSize));
    }
    ASSERT_EQ(index->num_mapped, VIRTIO_GPU_SLOT_INDEX_CAPACITY);

    // With all 4,096 slots taken, a new resource is rejected whatever slot it
    // asks for, and the index does not change.
    const uint32_t new_res = VIRTIO_GPU_SLOT_INDEX_CAPACITY + 1U;
    const uint64_t new_offset = static_cast<uint64_t>(VIRTIO_GPU_SLOT_INDEX_CAPACITY) * kPageSize;
    auto full_index = std::make_unique<VirtioGpuSlotIndex>();
    std::memcpy(full_index.get(), index.get(), sizeof(*index));
    for (const uint32_t slot : {0U, 2U, VIRTIO_GPU_SLOT_INDEX_CAPACITY - 1U}) {
        EXPECT_FALSE(VirtioGpuSlotIndexInsertAt(index.get(), slot, new_res, new_offset, kPageSize))
                << "slot " << slot;
    }
    EXPECT_EQ(std::memcmp(index.get(), full_index.get(), sizeof(*index)), 0);
    EXPECT_TRUE(VirtioGpuSlotIndexVerify(index.get()));

    // Freeing slot 2 makes room for one mapping, in that slot only.
    ASSERT_EQ(VirtioGpuSlotIndexRemove(index.get(), 3U), 2);
    EXPECT_FALSE(VirtioGpuSlotIndexInsertAt(index.get(), 7U, new_res, new_offset, kPageSize));
    ASSERT_TRUE(VirtioGpuSlotIndexInsertAt(index.get(), 2U, new_res, new_offset, kPageSize));
    EXPECT_EQ(VirtioGpuSlotIndexFind(index.get(), new_res), 2);
    EXPECT_EQ(index->num_mapped, VIRTIO_GPU_SLOT_INDEX_CAPACITY);
    EXPECT_TRUE(VirtioGpuSlotIndexVerify(index.get()));

    // Removing every mapping from the full table leaves it all zero again.
    ASSERT_EQ(VirtioGpuSlotIndexRemove(index.get(), new_res), 2);
    for (uint32_t slot = 0U; slot < VIRTIO_GPU_SLOT_INDEX_CAPACITY; slot++) {
        if (slot == 2U) {
            continue;
        }
        ASSERT_EQ(VirtioGpuSlotIndexRemove(index.get(), slot + 1U), static_cast<int32_t>(slot));
    }
    auto zero_index = std::make_unique<VirtioGpuSlotIndex>();
    std::memset(zero_index.get(), 0, sizeof(*zero_index));
    EXPECT_EQ(std::memcmp(index.get(), zero_index.get(), sizeof(*index)), 0);
}

TEST(VirtioGpuSlotIndexTest, BarRangeChecksFollowSwapWithLastRemoval) {
    auto index = std::make_unique<VirtioGpuSlotIndex>();
    VirtioGpuSlotIndexInit(index.get());

    // Three 4-page mappings, 16 pages apart, at active_slots positions 0, 1, 2.
    const uint64_t size = 4ULL * kPageSize;
    const uint64_t first_offset = 0ULL;
    const uint64_t middle_offset = 16ULL * kPageSize;
    const uint64_t last_offset = 32ULL * kPageSize;
    ASSERT_TRUE(VirtioGpuSlotIndexInsertAt(index.get(), 5U, 11U, first_offset, size));
    ASSERT_TRUE(VirtioGpuSlotIndexInsertAt(index.get(), 6U, 12U, middle_offset, size));
    ASSERT_TRUE(VirtioGpuSlotIndexInsertAt(index.get(), 7U, 13U, last_offset, size));
    for (const uint64_t offset : {first_offset, middle_offset, last_offset}) {
        EXPECT_FALSE(VirtioGpuSlotIndexBarRangeValid(index.get(), kDefaultBarSize, offset, size))
                << "offset " << offset;
    }

    // Removing the first mapping moves the last one into position 0.
    ASSERT_EQ(VirtioGpuSlotIndexRemove(index.get(), 11U), 5);
    ASSERT_EQ(index->num_mapped, 2U);
    ASSERT_EQ(index->active_slots[0].resource_id, 13U);
    ASSERT_EQ(index->slot_to_active_pos[7U], 0U);
    EXPECT_TRUE(VirtioGpuSlotIndexVerify(index.get()));

    // The removed range is free again.
    EXPECT_TRUE(VirtioGpuSlotIndexBarRangeValid(index.get(), kDefaultBarSize, first_offset, size));
    // The moved mapping still rejects ranges equal to it, inside it, and
    // across either of its ends, and accepts the ranges that only touch it.
    EXPECT_FALSE(VirtioGpuSlotIndexBarRangeValid(index.get(), kDefaultBarSize, last_offset, size));
    EXPECT_FALSE(VirtioGpuSlotIndexBarRangeValid(index.get(), kDefaultBarSize,
                                                 last_offset + kPageSize, kPageSize));
    EXPECT_FALSE(VirtioGpuSlotIndexBarRangeValid(index.get(), kDefaultBarSize,
                                                 last_offset - kPageSize, 2ULL * kPageSize));
    EXPECT_FALSE(VirtioGpuSlotIndexBarRangeValid(index.get(), kDefaultBarSize,
                                                 last_offset + size - kPageSize, 2ULL * kPageSize));
    EXPECT_TRUE(VirtioGpuSlotIndexBarRangeValid(index.get(), kDefaultBarSize,
                                                last_offset - kPageSize, kPageSize));
    EXPECT_TRUE(VirtioGpuSlotIndexBarRangeValid(index.get(), kDefaultBarSize, last_offset + size,
                                                kPageSize));
    // The mapping that did not move still rejects its own range.
    EXPECT_FALSE(
            VirtioGpuSlotIndexBarRangeValid(index.get(), kDefaultBarSize, middle_offset, size));

    // Once the freed range is mapped again, it is rejected again.
    ASSERT_TRUE(VirtioGpuSlotIndexInsertAt(index.get(), 5U, 14U, first_offset, size));
    EXPECT_FALSE(VirtioGpuSlotIndexBarRangeValid(index.get(), kDefaultBarSize, first_offset, size));

    // Removing the mapping at the last position (no swap) frees its range only.
    ASSERT_EQ(index->active_slots[2].resource_id, 14U);
    ASSERT_EQ(VirtioGpuSlotIndexRemove(index.get(), 14U), 5);
    EXPECT_TRUE(VirtioGpuSlotIndexBarRangeValid(index.get(), kDefaultBarSize, first_offset, size));
    EXPECT_FALSE(
            VirtioGpuSlotIndexBarRangeValid(index.get(), kDefaultBarSize, middle_offset, size));
    EXPECT_FALSE(VirtioGpuSlotIndexBarRangeValid(index.get(), kDefaultBarSize, last_offset, size));
    EXPECT_TRUE(VirtioGpuSlotIndexVerify(index.get()));
}

TEST(VirtioGpuSlotIndexTest, VerifyRejectsEachKindOfCorruption) {
    const std::unique_ptr<VirtioGpuSlotIndex> valid = MakeIndexWithThreeMappings();
    ASSERT_TRUE(VirtioGpuSlotIndexVerify(valid.get()));

    // Each entry breaks exactly one thing in a copy of `valid`; see
    // MakeIndexWithThreeMappings() for the slots, resources and positions.
    const Corruption corruptions[] = {
        {"num_mapped above the capacity",
         [](VirtioGpuSlotIndex* index) {
             index->num_mapped = VIRTIO_GPU_SLOT_INDEX_CAPACITY + 1U;
         }},
        {"num_mapped one more than the mappings",
         [](VirtioGpuSlotIndex* index) { index->num_mapped++; }},
        {"used_bitmap marks free slot 5",
         [](VirtioGpuSlotIndex* index) { index->used_bitmap[0] |= 1ULL << 5U; }},
        {"used_bitmap misses mapped slot 3",
         [](VirtioGpuSlotIndex* index) { index->used_bitmap[0] &= ~(1ULL << 3U); }},
        {"used_bitmap bit of slot 3 moved to free slot 5",
         [](VirtioGpuSlotIndex* index) { index->used_bitmap[0] ^= (1ULL << 3U) | (1ULL << 5U); }},
        {"hash_table entry of resource 102 dropped",
         [](VirtioGpuSlotIndex* index) { index->hash_table[BucketOf(*index, 102U)] = {}; }},
        {"hash_table has an extra entry for unmapped resource 999 on mapped slot 70",
         [](VirtioGpuSlotIndex* index) { AddHashEntryOnly(index, 999U, 70U); }},
        {"empty hash_table bucket keeps a stale slot",
         [](VirtioGpuSlotIndex* index) { index->hash_table[FirstEmptyBucket(*index)].slot = 7U; }},
        {"hash_table entry with a slot out of range",
         [](VirtioGpuSlotIndex* index) {
             index->hash_table[BucketOf(*index, 102U)].slot = VIRTIO_GPU_SLOT_INDEX_CAPACITY;
         }},
        {"hash_table entry of resource 101 points at the slot of resource 102",
         [](VirtioGpuSlotIndex* index) { index->hash_table[BucketOf(*index, 101U)].slot = 70U; }},
        {"slot_to_active_pos of slots 3 and 70 swapped",
         [](VirtioGpuSlotIndex* index) {
             std::swap(index->slot_to_active_pos[3U], index->slot_to_active_pos[70U]);
         }},
        {"active_slots entry with size 0",
         [](VirtioGpuSlotIndex* index) { index->active_slots[1].size = 0ULL; }},
        {"active_slots entry whose offset + size overflows",
         [](VirtioGpuSlotIndex* index) { index->active_slots[1].offset = UINT64_MAX; }},
        {"active_slots entry with resource_id 0",
         [](VirtioGpuSlotIndex* index) { index->active_slots[1].resource_id = 0U; }},
        {"active_slots entry with a slot out of range",
         [](VirtioGpuSlotIndex* index) {
             index->active_slots[1].slot = VIRTIO_GPU_SLOT_INDEX_CAPACITY;
         }},
        {"active_slots entry points at free slot 9",
         [](VirtioGpuSlotIndex* index) { index->active_slots[1].slot = 9U; }},
        {"active_slots entry with a resource_id that hash_table does not have",
         [](VirtioGpuSlotIndex* index) { index->active_slots[1].resource_id = 999U; }},
    };

    for (const Corruption& corruption : corruptions) {
        SCOPED_TRACE(corruption.name);
        auto index = std::make_unique<VirtioGpuSlotIndex>();
        std::memcpy(index.get(), valid.get(), sizeof(*index));
        corruption.apply(index.get());
        EXPECT_FALSE(VirtioGpuSlotIndexVerify(index.get()));
    }
}

TEST(VirtioGpuSlotIndexTest, VerifyRejectsHoleInProbeChain) {
    // Two resources that hash to bucket 100: the second one lands in bucket 101.
    const std::vector<uint32_t> keys = FindKeysHashingToBucket(100U, 2U);
    ASSERT_EQ(keys.size(), 2U);
    auto index = std::make_unique<VirtioGpuSlotIndex>();
    VirtioGpuSlotIndexInit(index.get());
    ASSERT_TRUE(VirtioGpuSlotIndexInsertAt(index.get(), 1U, keys[0], 0ULL, kPageSize));
    ASSERT_TRUE(VirtioGpuSlotIndexInsertAt(index.get(), 2U, keys[1], kPageSize, kPageSize));
    ASSERT_EQ(index->hash_table[100U].resource_id, keys[0]);
    ASSERT_EQ(index->hash_table[101U].resource_id, keys[1]);

    // Removing the first one shifts the second one back into bucket 100.
    ASSERT_EQ(VirtioGpuSlotIndexRemove(index.get(), keys[0]), 1);
    ASSERT_EQ(index->hash_table[100U].resource_id, keys[1]);
    ASSERT_EQ(index->hash_table[101U].resource_id, 0U);
    ASSERT_TRUE(VirtioGpuSlotIndexVerify(index.get()));

    // Undo that shift: the entry is back in bucket 101, behind the empty
    // bucket 100 where lookups for it start and stop.
    index->hash_table[101U] = index->hash_table[100U];
    index->hash_table[100U] = {};
    EXPECT_EQ(VirtioGpuSlotIndexFind(index.get(), keys[1]), VIRTIO_GPU_SLOT_INDEX_NONE);
    EXPECT_FALSE(VirtioGpuSlotIndexVerify(index.get()));
}

TEST(VirtioGpuSlotIndexTest, RandomizedChurn500kMatchesReferenceWithoutTombstoneDecay) {
    auto index = std::make_unique<VirtioGpuSlotIndex>();
    VirtioGpuSlotIndexInit(index.get());

    struct RefEntry {
        uint32_t slot;
        uint64_t offset;
        uint64_t size;
    };
    std::unordered_map<uint32_t, RefEntry> ref_by_res;
    std::vector<uint32_t> active_keys;

    std::mt19937 rng(0xC0FFEE42U);
    uint32_t res_counter = 1U;

    for (uint32_t step = 0U; step < 500000U; step++) {
        const bool do_insert =
                active_keys.empty() || (active_keys.size() < 512U && (rng() % 100U) < 55U);
        if (do_insert) {
            const uint32_t res_id = res_counter++;
            const int32_t slot = VirtioGpuSlotIndexAllocFreeSlot(index.get(), res_id);
            ASSERT_GE(slot, 0);
            const uint64_t offset = static_cast<uint64_t>(slot) * (64ULL * kPageSize);
            const uint64_t size = ((rng() % 8U) + 1U) * kPageSize;
            ASSERT_TRUE(
                    VirtioGpuSlotIndexBarRangeValid(index.get(), kDefaultBarSize, offset, size));
            ASSERT_TRUE(VirtioGpuSlotIndexInsertAt(index.get(), static_cast<uint32_t>(slot), res_id,
                                                   offset, size));
            ref_by_res[res_id] = {static_cast<uint32_t>(slot), offset, size};
            active_keys.push_back(res_id);
        } else {
            const size_t pick = rng() % active_keys.size();
            const uint32_t res_id = active_keys[pick];
            const uint32_t expected_slot = ref_by_res[res_id].slot;
            ASSERT_EQ(VirtioGpuSlotIndexFind(index.get(), res_id),
                      static_cast<int32_t>(expected_slot));
            ASSERT_EQ(VirtioGpuSlotIndexRemove(index.get(), res_id),
                      static_cast<int32_t>(expected_slot));
            ref_by_res.erase(res_id);
            active_keys[pick] = active_keys.back();
            active_keys.pop_back();
        }

        // Unmapped resource_id miss probe (mirrors 2D/3D RESOURCE_UNREF).
        const uint32_t unmapped_id = res_counter + (step & 255U) + 1U;
        ASSERT_EQ(VirtioGpuSlotIndexFind(index.get(), unmapped_id), VIRTIO_GPU_SLOT_INDEX_NONE);

        if ((step % 50000U) == 49999U) {
            ASSERT_TRUE(VirtioGpuSlotIndexVerify(index.get()));
        }
    }

    for (uint32_t res_id : active_keys) {
        ASSERT_EQ(VirtioGpuSlotIndexRemove(index.get(), res_id),
                  static_cast<int32_t>(ref_by_res[res_id].slot));
    }
    EXPECT_EQ(index->num_mapped, 0U);
    ASSERT_TRUE(VirtioGpuSlotIndexVerify(index.get()));

    auto zero_index = std::make_unique<VirtioGpuSlotIndex>();
    std::memset(zero_index.get(), 0, sizeof(*zero_index));
    EXPECT_EQ(std::memcmp(index.get(), zero_index.get(), sizeof(*index)), 0);
}

}  // namespace
