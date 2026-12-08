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

#include "virtio_gpu_slot_index.h"

#include <string.h>

#if !defined(__GNUC__) && !defined(__clang__) && defined(_MSC_VER) && \
        (defined(_M_X64) || defined(_M_ARM64))
#include <intrin.h>
#endif

static uint32_t VirtioGpuHashResourceId(uint32_t resource_id) {
    /* MurmurHash3 fmix32 finalizer: bijective 32-bit avalanche. */
    uint32_t h = resource_id;
    h ^= h >> 16U;
    h *= 0x85ebca6bU;
    h ^= h >> 13U;
    h *= 0xc2b2ae35U;
    h ^= h >> 16U;
    return h & (VIRTIO_GPU_SLOT_INDEX_HASH_SIZE - 1U);
}

static uint32_t VirtioGpuCtz64(uint64_t mask) {
#if defined(__GNUC__) || defined(__clang__)
    return (uint32_t)__builtin_ctzll(mask);
#elif defined(_MSC_VER) && (defined(_M_X64) || defined(_M_ARM64))
    unsigned long bit_index = 0UL;
    _BitScanForward64(&bit_index, mask);
    return (uint32_t)bit_index;
#else
    uint32_t bit = 0U;
    while ((mask & 1ULL) == 0ULL) {
        mask >>= 1U;
        bit++;
    }
    return bit;
#endif
}

static uint32_t VirtioGpuPopcount64(uint64_t word) {
#if defined(__GNUC__) || defined(__clang__)
    return (uint32_t)__builtin_popcountll(word);
#else
    uint32_t count = 0U;
    while (word != 0ULL) {
        word &= (word - 1ULL);
        count++;
    }
    return count;
#endif
}

void VirtioGpuSlotIndexInit(struct VirtioGpuSlotIndex* index) {
    memset(index, 0, sizeof(*index));
}

int32_t VirtioGpuSlotIndexFind(const struct VirtioGpuSlotIndex* index, uint32_t resource_id) {
    if (resource_id == 0U || index->num_mapped == 0U) {
        return VIRTIO_GPU_SLOT_INDEX_NONE;
    }

    const uint32_t mask = VIRTIO_GPU_SLOT_INDEX_HASH_SIZE - 1U;
    uint32_t bucket = VirtioGpuHashResourceId(resource_id);
    for (uint32_t probes = 0U; probes < VIRTIO_GPU_SLOT_INDEX_HASH_SIZE; probes++) {
        const uint32_t entry_res = index->hash_table[bucket].resource_id;
        if (entry_res == resource_id) {
            return (int32_t)index->hash_table[bucket].slot;
        }
        if (entry_res == 0U) {
            return VIRTIO_GPU_SLOT_INDEX_NONE;
        }
        bucket = (bucket + 1U) & mask;
    }
    return VIRTIO_GPU_SLOT_INDEX_NONE;
}

bool VirtioGpuSlotIndexIsSlotUsed(const struct VirtioGpuSlotIndex* index, uint32_t slot) {
    if (slot >= VIRTIO_GPU_SLOT_INDEX_CAPACITY) {
        return false;
    }
    return ((index->used_bitmap[slot >> 6U] >> (slot & 63U)) & 1ULL) != 0ULL;
}

int32_t VirtioGpuSlotIndexAllocFreeSlot(const struct VirtioGpuSlotIndex* index,
                                        uint32_t resource_id) {
    if (resource_id == 0U || index->num_mapped >= VIRTIO_GPU_SLOT_INDEX_CAPACITY) {
        return VIRTIO_GPU_SLOT_INDEX_NONE;
    }

    const uint32_t start_slot = resource_id & (VIRTIO_GPU_SLOT_INDEX_CAPACITY - 1U);
    const uint32_t start_word = start_slot >> 6U;
    const uint32_t start_bit = start_slot & 63U;
    const uint64_t first_mask = (~index->used_bitmap[start_word]) & (~0ULL << start_bit);
    if (first_mask != 0ULL) {
        return (int32_t)((start_word << 6U) + VirtioGpuCtz64(first_mask));
    }

    const uint32_t word_mask = VIRTIO_GPU_SLOT_INDEX_BITMAP_WORDS - 1U;
    for (uint32_t step = 1U; step <= VIRTIO_GPU_SLOT_INDEX_BITMAP_WORDS; step++) {
        const uint32_t word_idx = (start_word + step) & word_mask;
        const uint64_t free_bits = ~index->used_bitmap[word_idx];
        if (free_bits != 0ULL) {
            return (int32_t)((word_idx << 6U) + VirtioGpuCtz64(free_bits));
        }
    }
    return VIRTIO_GPU_SLOT_INDEX_NONE;
}

bool VirtioGpuSlotIndexBarRangeValid(const struct VirtioGpuSlotIndex* index, uint64_t bar_size,
                                     uint64_t offset, uint64_t size) {
    if (bar_size == 0U || size == 0U || offset > bar_size || size > bar_size - offset) {
        return false;
    }

    const uint64_t end = offset + size;
    for (uint32_t i = 0U; i < index->num_mapped; i++) {
        const struct VirtioGpuActiveSlot* entry = &index->active_slots[i];
        const uint64_t entry_end = entry->offset + entry->size;
        if (offset < entry_end && entry->offset < end) {
            return false;
        }
    }
    return true;
}

bool VirtioGpuSlotIndexInsertAt(struct VirtioGpuSlotIndex* index, uint32_t slot,
                                uint32_t resource_id, uint64_t offset, uint64_t size) {
    if (resource_id == 0U || size == 0U || offset > UINT64_MAX - size) {
        return false;
    }
    if (slot >= VIRTIO_GPU_SLOT_INDEX_CAPACITY ||
        index->num_mapped >= VIRTIO_GPU_SLOT_INDEX_CAPACITY) {
        return false;
    }
    if (VirtioGpuSlotIndexIsSlotUsed(index, slot)) {
        return false;
    }

    const uint32_t mask = VIRTIO_GPU_SLOT_INDEX_HASH_SIZE - 1U;
    uint32_t bucket = VirtioGpuHashResourceId(resource_id);
    for (uint32_t probes = 0U; probes < VIRTIO_GPU_SLOT_INDEX_HASH_SIZE; probes++) {
        const uint32_t entry_res = index->hash_table[bucket].resource_id;
        if (entry_res == resource_id) {
            return false;
        }
        if (entry_res == 0U) {
            index->hash_table[bucket].resource_id = resource_id;
            index->hash_table[bucket].slot = (uint16_t)slot;
            index->hash_table[bucket].reserved = 0U;
            index->used_bitmap[slot >> 6U] |= (1ULL << (slot & 63U));

            const uint32_t active_pos = index->num_mapped;
            index->active_slots[active_pos] = (struct VirtioGpuActiveSlot){
                .offset = offset,
                .size = size,
                .resource_id = resource_id,
                .slot = (uint16_t)slot,
                .reserved = 0U,
            };
            index->slot_to_active_pos[slot] = (uint16_t)active_pos;
            index->num_mapped = active_pos + 1U;
            return true;
        }
        bucket = (bucket + 1U) & mask;
    }
    return false;
}

int32_t VirtioGpuSlotIndexRemove(struct VirtioGpuSlotIndex* index, uint32_t resource_id) {
    if (resource_id == 0U || index->num_mapped == 0U) {
        return VIRTIO_GPU_SLOT_INDEX_NONE;
    }

    const uint32_t mask = VIRTIO_GPU_SLOT_INDEX_HASH_SIZE - 1U;
    uint32_t bucket = VirtioGpuHashResourceId(resource_id);
    uint32_t probes = 0U;
    for (; probes < VIRTIO_GPU_SLOT_INDEX_HASH_SIZE; probes++) {
        const uint32_t entry_res = index->hash_table[bucket].resource_id;
        if (entry_res == resource_id) {
            break;
        }
        if (entry_res == 0U) {
            return VIRTIO_GPU_SLOT_INDEX_NONE;
        }
        bucket = (bucket + 1U) & mask;
    }
    if (probes == VIRTIO_GPU_SLOT_INDEX_HASH_SIZE) {
        return VIRTIO_GPU_SLOT_INDEX_NONE;
    }

    const uint32_t slot = index->hash_table[bucket].slot;

    /*
     * Knuth TAOCP Vol. 3 Sec. 6.4 Algorithm R backward-shift deletion:
     * compacts probe chains in place without tombstones so misses always
     * terminate on the first empty bucket.
     */
    uint32_t hole = bucket;
    uint32_t cur = (hole + 1U) & mask;
    while (index->hash_table[cur].resource_id != 0U) {
        const uint32_t natural = VirtioGpuHashResourceId(index->hash_table[cur].resource_id);
        if (((hole - natural) & mask) <= ((cur - natural) & mask)) {
            index->hash_table[hole] = index->hash_table[cur];
            hole = cur;
        }
        cur = (cur + 1U) & mask;
    }
    index->hash_table[hole] = (struct VirtioGpuSlotHashEntry){0};

    index->used_bitmap[slot >> 6U] &= ~(1ULL << (slot & 63U));

    const uint32_t active_pos = index->slot_to_active_pos[slot];
    const uint32_t last_pos = index->num_mapped - 1U;
    if (active_pos != last_pos) {
        const struct VirtioGpuActiveSlot moved = index->active_slots[last_pos];
        index->active_slots[active_pos] = moved;
        index->slot_to_active_pos[moved.slot] = (uint16_t)active_pos;
    }
    index->active_slots[last_pos] = (struct VirtioGpuActiveSlot){0};
    index->slot_to_active_pos[slot] = 0U;
    index->num_mapped = last_pos;
    return (int32_t)slot;
}

bool VirtioGpuSlotIndexVerify(const struct VirtioGpuSlotIndex* index) {
    if (index->num_mapped > VIRTIO_GPU_SLOT_INDEX_CAPACITY) {
        return false;
    }

    uint32_t bitmap_count = 0U;
    for (uint32_t w = 0U; w < VIRTIO_GPU_SLOT_INDEX_BITMAP_WORDS; w++) {
        bitmap_count += VirtioGpuPopcount64(index->used_bitmap[w]);
    }
    if (bitmap_count != index->num_mapped) {
        return false;
    }

    uint32_t hash_count = 0U;
    for (uint32_t h = 0U; h < VIRTIO_GPU_SLOT_INDEX_HASH_SIZE; h++) {
        const struct VirtioGpuSlotHashEntry* he = &index->hash_table[h];
        if (he->resource_id == 0U) {
            if (he->slot != 0U) {
                return false;
            }
            continue;
        }
        hash_count++;
        if (he->slot >= VIRTIO_GPU_SLOT_INDEX_CAPACITY ||
            !VirtioGpuSlotIndexIsSlotUsed(index, he->slot)) {
            return false;
        }
        if (VirtioGpuSlotIndexFind(index, he->resource_id) != (int32_t)he->slot) {
            return false;
        }
    }
    if (hash_count != index->num_mapped) {
        return false;
    }

    for (uint32_t pos = 0U; pos < index->num_mapped; pos++) {
        const struct VirtioGpuActiveSlot* active = &index->active_slots[pos];
        if (active->resource_id == 0U || active->size == 0U ||
            active->offset > UINT64_MAX - active->size) {
            return false;
        }
        if (active->slot >= VIRTIO_GPU_SLOT_INDEX_CAPACITY ||
            !VirtioGpuSlotIndexIsSlotUsed(index, active->slot)) {
            return false;
        }
        if (index->slot_to_active_pos[active->slot] != pos) {
            return false;
        }
        if (VirtioGpuSlotIndexFind(index, active->resource_id) != (int32_t)active->slot) {
            return false;
        }
    }
    return true;
}
