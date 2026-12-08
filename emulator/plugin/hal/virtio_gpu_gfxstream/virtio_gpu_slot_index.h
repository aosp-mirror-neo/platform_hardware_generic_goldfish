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

/**
 * @file
 * @brief Index of the hostmem BAR blob mappings of virtio-gpu-gfxstream, with
 *        O(1) lookup by resource ID.
 *
 * Maps a resource ID to the slot of the device's MemoryRegionInfo array that
 * holds its mapping, and tracks which slots are in use and which BAR ranges
 * they cover. It keeps three views of the same set of mappings:
 *   - an open-addressed hash table from resource ID to slot,
 *   - a bitmap of the slots in use, and
 *   - a dense table of the BAR ranges of the slots in use.
 *
 * Replaces O(MAX_SLOTS) scans over the device's 4,096-entry MemoryRegionInfo
 * array during RESOURCE_UNREF, MAP_BLOB, UNMAP_BLOB, and device reset while
 * keeping the VMState slot array layout unchanged.
 *
 * Preconditions: every function requires a non-NULL `index` and does not
 * check it. Zero-initialized storage is a valid empty VirtioGpuSlotIndex.
 *
 * Thread safety: none. The index takes no lock; callers must serialize all
 * calls on one index. The virtio-gpu-gfxstream device does that by using its
 * index only with the BQL (Big QEMU Lock) held.
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Number of slots the index tracks.
 *
 * A power of two. Must equal QEMU's MAX_SLOTS, which virtio_gpu_gfxstream.c
 * checks at build time.
 */
#define VIRTIO_GPU_SLOT_INDEX_CAPACITY 4096U

/**
 * @brief Number of buckets in VirtioGpuSlotIndex::hash_table.
 *
 * A power of two and twice the capacity, so the table is never more than half
 * full and probe sequences stay short.
 */
#define VIRTIO_GPU_SLOT_INDEX_HASH_SIZE 8192U

/** @brief Number of 64-bit words in VirtioGpuSlotIndex::used_bitmap. */
#define VIRTIO_GPU_SLOT_INDEX_BITMAP_WORDS (VIRTIO_GPU_SLOT_INDEX_CAPACITY / 64U)

/** @brief Returned in place of a slot number when there is no such slot. */
#define VIRTIO_GPU_SLOT_INDEX_NONE (-1)

/** @brief One bucket of VirtioGpuSlotIndex::hash_table. */
struct VirtioGpuSlotHashEntry {
    uint32_t resource_id;  ///< Resource ID stored in the bucket; 0 if the bucket is empty.
    uint16_t slot;         ///< Slot that maps resource_id; 0 if the bucket is empty.
    uint16_t reserved;     ///< Padding; kept 0.
};

/** @brief BAR range of one slot in use; an element of VirtioGpuSlotIndex::active_slots. */
struct VirtioGpuActiveSlot {
    uint64_t offset;       ///< Start of the mapping in the hostmem BAR, in bytes.
    uint64_t size;         ///< Length of the mapping in bytes; never 0.
    uint32_t resource_id;  ///< Resource ID mapped by the slot; never 0.
    uint16_t slot;         ///< The slot, in [0, VIRTIO_GPU_SLOT_INDEX_CAPACITY).
    uint16_t reserved;     ///< Padding; kept 0.
};

/**
 * @brief The index: three views of the same set of mappings.
 *
 * VirtioGpuSlotIndexVerify() checks that the views agree. Entries that are not
 * in use are zero in every array, so an empty index is all zero bytes.
 */
struct VirtioGpuSlotIndex {
    /**
     * Open-addressed hash table from resource ID to slot, with linear probing.
     * Removal shifts later entries back instead of leaving tombstones, so a
     * lookup always ends at the first empty bucket.
     */
    struct VirtioGpuSlotHashEntry hash_table[VIRTIO_GPU_SLOT_INDEX_HASH_SIZE];
    /** Bit `s % 64` of word `s / 64` is set iff slot `s` is in use. */
    uint64_t used_bitmap[VIRTIO_GPU_SLOT_INDEX_BITMAP_WORDS];
    /**
     * BAR ranges of the slots in use, packed into the first num_mapped entries
     * in no particular order.
     */
    struct VirtioGpuActiveSlot active_slots[VIRTIO_GPU_SLOT_INDEX_CAPACITY];
    /** Position in active_slots of each slot in use; 0 for a free slot. */
    uint16_t slot_to_active_pos[VIRTIO_GPU_SLOT_INDEX_CAPACITY];
    /** Number of slots in use. */
    uint32_t num_mapped;
};

/** @brief Makes `index` empty by zero-filling it. */
void VirtioGpuSlotIndexInit(struct VirtioGpuSlotIndex* index);

/**
 * @brief Finds the slot that maps `resource_id`.
 *
 * @return The slot, in [0, VIRTIO_GPU_SLOT_INDEX_CAPACITY), or
 *         VIRTIO_GPU_SLOT_INDEX_NONE if `resource_id` is 0 or not mapped.
 */
int32_t VirtioGpuSlotIndexFind(const struct VirtioGpuSlotIndex* index, uint32_t resource_id);

/**
 * @brief Tells whether `slot` is in use.
 *
 * @return true iff `slot` is below VIRTIO_GPU_SLOT_INDEX_CAPACITY and in use.
 */
bool VirtioGpuSlotIndexIsSlotUsed(const struct VirtioGpuSlotIndex* index, uint32_t slot);

/**
 * @brief Chooses the slot for a new mapping of `resource_id`.
 *
 * Takes the first free slot at or after
 * `resource_id % VIRTIO_GPU_SLOT_INDEX_CAPACITY`, wrapping around after the
 * last slot. Does not change `index`: the slot stays free until
 * VirtioGpuSlotIndexInsertAt() records the mapping.
 *
 * @return The slot, or VIRTIO_GPU_SLOT_INDEX_NONE if `resource_id` is 0 or no
 *         slot is free.
 */
int32_t VirtioGpuSlotIndexAllocFreeSlot(const struct VirtioGpuSlotIndex* index,
                                        uint32_t resource_id);

/**
 * @brief Checks whether a new mapping can go at `[offset, offset + size)`.
 *
 * `offset` and `size` are in bytes; `bar_size` is the size of the hostmem BAR
 * in bytes. Compares the range with every slot in use, so the cost grows with
 * VirtioGpuSlotIndex::num_mapped.
 *
 * @return true iff the range is not empty, lies within `[0, bar_size)`, and
 *         overlaps no slot in use.
 */
bool VirtioGpuSlotIndexBarRangeValid(const struct VirtioGpuSlotIndex* index, uint64_t bar_size,
                                     uint64_t offset, uint64_t size);

/**
 * @brief Records that `slot` maps `resource_id` at `[offset, offset + size)`.
 *
 * Does not compare the range with the BAR size or with other slots; call
 * VirtioGpuSlotIndexBarRangeValid() first.
 *
 * @return true if the mapping was recorded. false, with `index` unchanged, if
 *         `resource_id` is 0, `size` is 0, `offset + size` overflows uint64_t,
 *         `slot` is out of range or in use, or `resource_id` is already
 *         mapped.
 */
bool VirtioGpuSlotIndexInsertAt(struct VirtioGpuSlotIndex* index, uint32_t slot,
                                uint32_t resource_id, uint64_t offset, uint64_t size);

/**
 * @brief Removes the mapping of `resource_id` and frees its slot.
 *
 * @return The slot that was freed, or VIRTIO_GPU_SLOT_INDEX_NONE, with `index`
 *         unchanged, if `resource_id` is 0 or not mapped.
 */
int32_t VirtioGpuSlotIndexRemove(struct VirtioGpuSlotIndex* index, uint32_t resource_id);

/**
 * @brief Checks that the views in `index` agree with each other.
 *
 * Walks the whole hash table, so it is meant for lifecycle transitions and
 * tests, not for per-command paths.
 *
 * @return true iff hash_table, used_bitmap, active_slots, and
 *         slot_to_active_pos all describe the same num_mapped mappings.
 */
bool VirtioGpuSlotIndexVerify(const struct VirtioGpuSlotIndex* index);

#ifdef __cplusplus
}  // extern "C"
#endif
