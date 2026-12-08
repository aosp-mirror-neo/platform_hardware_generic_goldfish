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

#include <benchmark/benchmark.h>

#include <cstdint>
#include <cstring>
#include <memory>

#include "virtio_gpu_slot_index.h"

namespace {

constexpr uint32_t kMaxSlots = VIRTIO_GPU_SLOT_INDEX_CAPACITY;
constexpr uint64_t kBarSize = 4ULL << 30U;
constexpr uint64_t kBlobStride = 64ULL << 10U;
constexpr uint64_t kBlobSize = 16ULL << 10U;

// Matches the cache footprint of QEMU's `struct MemoryRegionInfo` (320 bytes:
// hwaddr offset + uint32_t resource_id + embedded MemoryRegion).
struct alignas(64) FakeMemoryRegionInfo {
    uint64_t offset;
    uint32_t resource_id;
    uint32_t pad;
    uint64_t mr_size;
    void* container;
    uint8_t mr_body[320U - 32U];
};
static_assert(sizeof(FakeMemoryRegionInfo) == 320U);

struct LegacySlotTable {
    FakeMemoryRegionInfo regions[kMaxSlots];
    uint8_t hostmem_sentinel;
    uint32_t num_mapped;
};

int32_t LegacyFindSlot(const LegacySlotTable* table, uint32_t resource_id) {
    uint32_t idx = resource_id % kMaxSlots;
    for (uint32_t n = kMaxSlots; n > 0U; --n, idx = (idx + 1U) % kMaxSlots) {
        if (table->regions[idx].resource_id == resource_id) {
            return static_cast<int32_t>(idx);
        }
    }
    return -1;
}

bool LegacyBarRangeValid(const LegacySlotTable* table, uint64_t offset, uint64_t size) {
    if (size == 0U || offset > kBarSize || size > kBarSize - offset) {
        return false;
    }
    const uint64_t end = offset + size;
    for (uint32_t i = 0U; i < kMaxSlots; i++) {
        const FakeMemoryRegionInfo* entry = &table->regions[i];
        if (entry->resource_id == 0U || entry->container != &table->hostmem_sentinel) {
            continue;
        }
        const uint64_t entry_end = entry->offset + entry->mr_size;
        if (offset < entry_end && entry->offset < end) {
            return false;
        }
    }
    return true;
}

bool LegacyMapSlot(LegacySlotTable* table, uint32_t resource_id, uint64_t offset, uint64_t size) {
    if (LegacyFindSlot(table, resource_id) >= 0 || !LegacyBarRangeValid(table, offset, size)) {
        return false;
    }
    uint32_t idx = resource_id % kMaxSlots;
    for (uint32_t step = 0U; step < kMaxSlots; step++, idx = (idx + 1U) % kMaxSlots) {
        if (table->regions[idx].resource_id != 0U) {
            continue;
        }
        table->regions[idx].resource_id = resource_id;
        table->regions[idx].offset = offset;
        table->regions[idx].mr_size = size;
        table->regions[idx].container = &table->hostmem_sentinel;
        table->num_mapped++;
        return true;
    }
    return false;
}

bool LegacyUnmapResource(LegacySlotTable* table, uint32_t resource_id) {
    const int32_t slot = LegacyFindSlot(table, resource_id);
    if (slot < 0) {
        return false;
    }
    table->regions[slot].resource_id = 0U;
    table->regions[slot].container = nullptr;
    table->num_mapped--;
    return true;
}

void PopulateLegacyTable(LegacySlotTable* table, uint32_t count) {
    std::memset(table, 0, sizeof(*table));
    for (uint32_t i = 0U; i < count; i++) {
        const uint32_t res_id = i + 1U;
        (void)LegacyMapSlot(table, res_id, static_cast<uint64_t>(i) * kBlobStride, kBlobSize);
    }
}

void PopulateSlotIndex(VirtioGpuSlotIndex* index, uint32_t count) {
    VirtioGpuSlotIndexInit(index);
    for (uint32_t i = 0U; i < count; i++) {
        const uint32_t res_id = i + 1U;
        const int32_t slot = VirtioGpuSlotIndexAllocFreeSlot(index, res_id);
        (void)VirtioGpuSlotIndexInsertAt(index, static_cast<uint32_t>(slot), res_id,
                                         static_cast<uint64_t>(i) * kBlobStride, kBlobSize);
    }
}

// 1a. Baseline RESOURCE_UNREF miss scan across 4,096 x 320B MemoryRegionInfo entries.
void BmLegacyUnrefUnmappedMiss(benchmark::State& state) {
    const auto active_blobs = static_cast<uint32_t>(state.range(0));
    auto table = std::make_unique<LegacySlotTable>();
    PopulateLegacyTable(table.get(), active_blobs);
    uint32_t probe_id = 100000U;

    for (auto _ : state) {
        const bool unmapped = LegacyUnmapResource(table.get(), probe_id++);
        benchmark::DoNotOptimize(unmapped);
    }
}

// 1b. Indexed RESOURCE_UNREF miss lookup via VirtioGpuSlotIndex.
void BmSlotIndexUnrefUnmappedMiss(benchmark::State& state) {
    const auto active_blobs = static_cast<uint32_t>(state.range(0));
    auto index = std::make_unique<VirtioGpuSlotIndex>();
    PopulateSlotIndex(index.get(), active_blobs);
    uint32_t probe_id = 100000U;

    for (auto _ : state) {
        const int32_t slot = VirtioGpuSlotIndexFind(index.get(), probe_id++);
        benchmark::DoNotOptimize(slot);
    }
}

// 2a. Baseline MAP_BLOB + UNMAP_BLOB slot-management cycle (duplicate check +
// BAR overlap scan + free-slot probe + unmap probe).
void BmLegacyMapUnmapBlobCycle(benchmark::State& state) {
    const auto active_blobs = static_cast<uint32_t>(state.range(0));
    auto table = std::make_unique<LegacySlotTable>();
    PopulateLegacyTable(table.get(), active_blobs);
    const uint64_t offset = static_cast<uint64_t>(active_blobs + 4U) * kBlobStride;
    uint32_t res_id = 200000U;

    for (auto _ : state) {
        const uint32_t id = res_id++;
        const bool mapped = LegacyMapSlot(table.get(), id, offset, kBlobSize);
        const bool unmapped = LegacyUnmapResource(table.get(), id);
        benchmark::DoNotOptimize(mapped);
        benchmark::DoNotOptimize(unmapped);
    }
}

// 2b. Indexed MAP_BLOB + UNMAP_BLOB slot-management cycle via VirtioGpuSlotIndex.
void BmSlotIndexMapUnmapBlobCycle(benchmark::State& state) {
    const auto active_blobs = static_cast<uint32_t>(state.range(0));
    auto index = std::make_unique<VirtioGpuSlotIndex>();
    PopulateSlotIndex(index.get(), active_blobs);
    const uint64_t offset = static_cast<uint64_t>(active_blobs + 4U) * kBlobStride;
    uint32_t res_id = 200000U;

    for (auto _ : state) {
        const uint32_t id = res_id++;
        const bool dup = VirtioGpuSlotIndexFind(index.get(), id) >= 0;
        const bool valid =
                VirtioGpuSlotIndexBarRangeValid(index.get(), kBarSize, offset, kBlobSize);
        const int32_t slot = VirtioGpuSlotIndexAllocFreeSlot(index.get(), id);
        const bool mapped = (!dup && valid && slot >= 0) &&
                            VirtioGpuSlotIndexInsertAt(index.get(), static_cast<uint32_t>(slot), id,
                                                       offset, kBlobSize);
        const int32_t removed = VirtioGpuSlotIndexRemove(index.get(), id);
        benchmark::DoNotOptimize(mapped);
        benchmark::DoNotOptimize(removed);
    }
}

BENCHMARK(BmLegacyUnrefUnmappedMiss)->Arg(0)->Arg(16)->Arg(64)->Arg(256)->Arg(1024);
BENCHMARK(BmSlotIndexUnrefUnmappedMiss)->Arg(0)->Arg(16)->Arg(64)->Arg(256)->Arg(1024);
BENCHMARK(BmLegacyMapUnmapBlobCycle)->Arg(0)->Arg(16)->Arg(64)->Arg(256)->Arg(1024);
BENCHMARK(BmSlotIndexMapUnmapBlobCycle)->Arg(0)->Arg(16)->Arg(64)->Arg(256)->Arg(1024);

}  // namespace

BENCHMARK_MAIN();
