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

#include "goldfish_address_space.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "absl/base/thread_annotations.h"
#include "absl/status/status.h"
#include "absl/status/status_matchers.h"
#include "absl/status/statusor.h"

#include "android/base/bazel_info.h"
#include "android/status/status_matcher_macros.h"
#include "goldfish/archive/deque_archive.h"
#include "goldfish/archive/reader.h"
#include "goldfish/archive/writer.h"
#include "goldfish/legacy/common/fake_bar1_mapper.h"
#include "goldfish/legacy/common/fake_guest_memory.h"
#include "goldfish/legacy/common/fake_qemu_file.h"
#include "goldfish/legacy/goldfish_gpu/fake_goldfish_gpu.h"
#include "goldfish/media/GoldfishMediaDefs.h"
#include "goldfish/media/media_codec_core.h"
#include "goldfish/media/media_test_helpers.h"

namespace goldfish::legacy {
namespace {

using ::absl_testing::StatusIs;
using ::testing::HasSubstr;

class TestGoldfishGpu : public FakeGoldfishGpu {
  public:
    TestGoldfishGpu() : TestGoldfishGpu(false) {}
    explicit TestGoldfishGpu(bool keep_stale_callbacks)
            : asg_backing_(kAsgTotalAllocationSize + 131072ULL, 0)
            , keep_stale_callbacks_(keep_stale_callbacks) {}

    void SetMemoryMappingCallbacks(MapUserMemoryCallback map_cb, UnmapUserMemoryCallback unmap_cb,
                                   ResolveDmaHostAddrCallback resolve_cb) override {
        if (map_cb == nullptr && keep_stale_callbacks_) {
            return;
        }
        map_user_memory_cb = std::move(map_cb);
        unmap_user_memory_cb = std::move(unmap_cb);
        resolve_dma_cb = std::move(resolve_cb);
    }

    void SetBar1AccessCallbacks(IsBar1MappingValidCallback is_valid_cb,
                                WriteBar1MappingCallback write_cb) override {
        if (is_valid_cb == nullptr && write_cb == nullptr && keep_stale_callbacks_) {
            return;
        }
        is_bar1_valid_cb = std::move(is_valid_cb);
        write_bar1_cb = std::move(write_cb);
    }

    bool HasBar1Access() const override {
        return static_cast<bool>(is_bar1_valid_cb) && static_cast<bool>(write_bar1_cb);
    }

    bool IsBar1MappingValid(uint64_t bar_offset, uint64_t size) const override {
        return is_bar1_valid_cb ? is_bar1_valid_cb(bar_offset, size) : false;
    }

    bool WriteBar1Mapping(uint64_t bar_offset, const void* src, size_t size) override {
        return write_bar1_cb ? write_bar1_cb(bar_offset, src, size) : false;
    }

    absl::StatusOr<AsgBlob> CreateAsgBlob(uint64_t size) override {
        uintptr_t raw = reinterpret_cast<uintptr_t>(asg_backing_.data());
        uintptr_t aligned = (raw + 65535ULL) & ~static_cast<uintptr_t>(65535ULL);
        AsgBlob blob;
        blob.external_addr = reinterpret_cast<uint8_t*>(aligned);
        blob.size = size;
        blob.context_handle = 7;
        blob.blob_id = 11;
        create_asg_calls++;
        return blob;
    }

    absl::Status StartAsg(const AsgBlob& /*blob*/) override {
        start_asg_calls++;
        return absl::OkStatus();
    }

    absl::Status PingAsg(const AsgBlob& /*blob*/) override {
        ping_asg_calls++;
        return absl::OkStatus();
    }

    void CloseAsg(const AsgBlob& /*blob*/) override { destroy_asg_calls++; }

    // The GPU's own VMState sections drive its snapshot; the device must never call these.
    absl::Status Quiesce(std::string_view /*snapshot_name*/) override {
        gpu_snapshot_calls++;
        return absl::OkStatus();
    }
    absl::StatusOr<std::vector<uint8_t>> Save(std::string_view /*snapshot_name*/) override {
        gpu_snapshot_calls++;
        return std::vector<uint8_t>{};
    }
    absl::Status PostSave(std::string_view /*snapshot_name*/) override {
        gpu_snapshot_calls++;
        return absl::OkStatus();
    }
    absl::Status PreLoad(std::string_view /*snapshot_name*/) override {
        gpu_snapshot_calls++;
        return absl::OkStatus();
    }
    absl::Status Load(std::string_view /*snapshot_name*/, const uint8_t* /*meta_data*/,
                      size_t /*meta_size*/) override {
        gpu_snapshot_calls++;
        return absl::OkStatus();
    }
    absl::Status PostLoad(std::string_view /*snapshot_name*/) override {
        gpu_snapshot_calls++;
        return absl::OkStatus();
    }

    absl::Status UploadYuv420Frame(uint32_t handle, uint32_t width, uint32_t height,
                                   const uint8_t* i420, size_t size, const YuvColorAspects& aspects)
            ABSL_LOCKS_EXCLUDED(gpu_mu) override {
        if (on_before_yuv_upload) {
            on_before_yuv_upload();
        }
        if (lock_gpu_on_upload) {
            absl::MutexLock lock(&gpu_mu);
            return FakeGoldfishGpu::UploadYuv420Frame(handle, width, height, i420, size, aspects);
        }
        return FakeGoldfishGpu::UploadYuv420Frame(handle, width, height, i420, size, aspects);
    }

    MapUserMemoryCallback map_user_memory_cb;
    UnmapUserMemoryCallback unmap_user_memory_cb;
    ResolveDmaHostAddrCallback resolve_dma_cb;
    IsBar1MappingValidCallback is_bar1_valid_cb;
    WriteBar1MappingCallback write_bar1_cb;
    absl::Mutex gpu_mu;
    bool lock_gpu_on_upload = false;
    std::function<void()> on_before_yuv_upload;
    int create_asg_calls = 0;
    int start_asg_calls = 0;
    int ping_asg_calls = 0;
    int destroy_asg_calls = 0;
    int gpu_snapshot_calls = 0;

  private:
    std::vector<uint8_t> asg_backing_;
    const bool keep_stale_callbacks_ = false;
};

TEST(GoldfishAddressSpaceTest, AllocateAndDeallocateGuestBlockAndMapUserMemory) {
    auto mem = std::make_unique<FakeGuestMemory>(0x10000);
    auto bar1_state = std::make_shared<FakeBar1State>();
    auto bar1 = std::make_unique<FakeBar1Mapper>(bar1_state);
    TestGoldfishGpu gpu;
    int irq_pulses = 0;

    GoldfishAddressSpaceDevice dev(
            std::move(mem), std::move(bar1),
            [&irq_pulses](bool high) {
                if (high) {
                    irq_pulses++;
                }
            },
            gpu);

    dev.Write(kAsRegBlockSizeLow, 0x4000);
    dev.Write(kAsRegBlockSizeHigh, 0);
    dev.Write(kAsRegCommand, kAsCmdAllocateBlock);
    EXPECT_EQ(dev.Read(kAsRegStatus), kAsStatusOk);
    EXPECT_EQ(irq_pulses, 1);

    uint64_t offset = (static_cast<uint64_t>(dev.Read(kAsRegBlockOffsetHigh)) << 32) |
                      dev.Read(kAsRegBlockOffsetLow);
    EXPECT_EQ(offset, 0U);

    alignas(4096) uint8_t host_buf[16384]{};
    const uint64_t gpa = bar1_state->guest_phys_base + offset;
    ASSERT_TRUE(gpu.map_user_memory_cb(gpa, host_buf, sizeof(host_buf)));
    EXPECT_EQ(gpu.resolve_dma_cb(gpa + 128), host_buf + 128);

    ASSERT_TRUE(gpu.unmap_user_memory_cb(gpa, sizeof(host_buf)));
    EXPECT_EQ(gpu.resolve_dma_cb(gpa), nullptr);

    dev.Write(kAsRegBlockOffsetLow, static_cast<uint32_t>(offset));
    dev.Write(kAsRegBlockOffsetHigh, static_cast<uint32_t>(offset >> 32));
    dev.Write(kAsRegCommand, kAsCmdDeallocateBlock);
    EXPECT_EQ(dev.Read(kAsRegStatus), kAsStatusOk);
}

TEST(GoldfishAddressSpaceTest, GraphicsAsgSubdeviceDefersDestroyUntilRcuRetirement) {
    auto mem = std::make_unique<FakeGuestMemory>(0x10000);
    FakeGuestMemory* mem_ptr = mem.get();
    auto bar1_state = std::make_shared<FakeBar1State>();
    bar1_state->defer_rcu = true;
    auto bar1 = std::make_unique<FakeBar1Mapper>(bar1_state);
    TestGoldfishGpu gpu;

    {
        GoldfishAddressSpaceDevice dev(std::move(mem), std::move(bar1), [](bool /*high*/) {}, gpu);

        dev.Write(kAsRegCommand, kAsCmdGenHandle);
        uint32_t handle = dev.Read(kAsRegHandle);
        ASSERT_NE(handle, 0U);

        constexpr uint64_t kPingGpa = 0x1000;
        dev.Write(kAsRegPingInfoAddrLow, static_cast<uint32_t>(kPingGpa));
        dev.Write(kAsRegPingInfoAddrHigh, 0);
        dev.Write(kAsRegCommand, kAsCmdTellPingInfoAddr);

        AddressSpacePing ping{};
        ping.metadata = static_cast<uint64_t>(AddressSpaceSubdeviceType::kGraphics);
        mem_ptr->Put(kPingGpa, ping);
        dev.Write(kAsRegPing, handle);
        EXPECT_EQ(gpu.create_asg_calls, 1);

        ping = AddressSpacePing{};
        ping.metadata = kAsgCmdSetVersion;
        ping.size = 1;
        mem_ptr->Put(kPingGpa, ping);
        dev.Write(kAsRegPing, handle);
        ping = mem_ptr->Get<AddressSpacePing>(kPingGpa);
        EXPECT_EQ(ping.metadata, 0ULL);
        EXPECT_EQ(ping.size, 1ULL);
        EXPECT_EQ(gpu.start_asg_calls, 1);

        ping = AddressSpacePing{};
        ping.metadata = kAsgCmdNotifyAvailable;
        mem_ptr->Put(kPingGpa, ping);
        dev.Write(kAsRegPing, handle);
        EXPECT_EQ(gpu.ping_asg_calls, 1);
    }

    // Device has been destroyed, but RCU has not yet retired the BAR 1 subregion.
    EXPECT_EQ(gpu.destroy_asg_calls, 0);
    bar1_state->FlushRcu();
    EXPECT_EQ(gpu.destroy_asg_calls, 1);
}

TEST(GoldfishAddressSpaceTest, StaleGpuCallbacksAfterDeviceDestructionAreSafeNoOps) {
    auto bar1_state = std::make_shared<FakeBar1State>();
    TestGoldfishGpu gpu(/*keep_stale_callbacks=*/true);
    alignas(4096) uint8_t host_buf[16384]{};
    const uint64_t gpa = bar1_state->guest_phys_base;

    {
        auto mem = std::make_unique<FakeGuestMemory>(0x10000);
        auto bar1 = std::make_unique<FakeBar1Mapper>(bar1_state);
        GoldfishAddressSpaceDevice dev(std::move(mem), std::move(bar1), [](bool /*high*/) {}, gpu);

        dev.Write(kAsRegBlockSizeLow, 0x4000);
        dev.Write(kAsRegBlockSizeHigh, 0);
        dev.Write(kAsRegCommand, kAsCmdAllocateBlock);
        ASSERT_TRUE(gpu.map_user_memory_cb(gpa, host_buf, sizeof(host_buf)));
        ASSERT_EQ(gpu.resolve_dma_cb(gpa), host_buf);
    }

    // After GoldfishAddressSpaceDevice destruction, stale callbacks must not UAF.
    EXPECT_FALSE(gpu.map_user_memory_cb(gpa, host_buf, sizeof(host_buf)));
    EXPECT_FALSE(gpu.unmap_user_memory_cb(gpa, sizeof(host_buf)));
    EXPECT_EQ(gpu.resolve_dma_cb(gpa), nullptr);
    EXPECT_FALSE(gpu.is_bar1_valid_cb(0, sizeof(host_buf)));
    const uint8_t sample = 0xAB;
    EXPECT_FALSE(gpu.write_bar1_cb(0, &sample, sizeof(sample)));
}

TEST(GoldfishAddressSpaceTest, ConcurrentResolveDmaHostAddrWhileMappingAndUnmapping) {
    auto mem = std::make_unique<FakeGuestMemory>(0x10000);
    auto bar1_state = std::make_shared<FakeBar1State>();
    auto bar1 = std::make_unique<FakeBar1Mapper>(bar1_state);
    TestGoldfishGpu gpu;

    GoldfishAddressSpaceDevice dev(std::move(mem), std::move(bar1), [](bool /*high*/) {}, gpu);

    dev.Write(kAsRegBlockSizeLow, 0x20000);
    dev.Write(kAsRegBlockSizeHigh, 0);
    dev.Write(kAsRegCommand, kAsCmdAllocateBlock);
    ASSERT_EQ(dev.Read(kAsRegStatus), kAsStatusOk);

    alignas(4096) uint8_t host_buf[16384]{};
    const uint64_t gpa = bar1_state->guest_phys_base;
    std::atomic<bool> done{false};

    std::thread reader([&]() {
        while (!done.load(std::memory_order_relaxed)) {
            void* p = gpu.resolve_dma_cb(gpa + 64);
            if (p != nullptr) {
                EXPECT_EQ(p, host_buf + 64);
            }
        }
    });

    for (int i = 0; i < 100; ++i) {
        ASSERT_TRUE(gpu.map_user_memory_cb(gpa, host_buf, sizeof(host_buf)));
        ASSERT_TRUE(gpu.unmap_user_memory_cb(gpa, sizeof(host_buf)));
    }
    done.store(true, std::memory_order_relaxed);
    reader.join();
}

TEST(GoldfishAddressSpaceTest, Bar1AllocatorBottomUpAndTopDownCollisionAndCoalescing) {
    constexpr uint64_t kTotalSize = 64ULL * 1024ULL;
    constexpr uint64_t kMinAlign = 4096ULL;
    Bar1Allocator alloc(kTotalSize, kMinAlign);

    // Bottom-up guest block allocations start from 0.
    const auto g1 = alloc.AllocateGuestBlock(8192ULL, 4096ULL);
    ASSERT_TRUE(g1.has_value());
    EXPECT_EQ(*g1, 0ULL);
    EXPECT_TRUE(alloc.IsInsideGuestBlock(0ULL, 8192ULL));
    EXPECT_EQ(alloc.GuestBlockSize(0ULL), 8192ULL);

    // Next guest block with 16 KiB alignment skips [8 KiB, 16 KiB) and lands at 16 KiB.
    const auto g2 = alloc.AllocateGuestBlock(16384ULL, 16384ULL);
    ASSERT_TRUE(g2.has_value());
    EXPECT_EQ(*g2, 16384ULL);
    EXPECT_TRUE(alloc.IsInsideGuestBlock(16384ULL, 16384ULL));

    // Top-down host region allocation starts from the top (64 KiB - 16 KiB = 48 KiB).
    const auto h1 = alloc.AllocateHostRegion(16384ULL, 16384ULL);
    ASSERT_TRUE(h1.has_value());
    EXPECT_EQ(*h1, 48ULL * 1024ULL);
    // Host regions must NOT be treated as guest blocks.
    EXPECT_FALSE(alloc.IsInsideGuestBlock(*h1, 16384ULL));
    EXPECT_FALSE(alloc.GuestBlockSize(*h1).has_value());

    // Remaining free spans are [8 KiB, 16 KiB) (8 KiB) and [32 KiB, 48 KiB) (16 KiB).
    // A 20 KiB allocation from either end must fail without colliding.
    EXPECT_FALSE(alloc.AllocateGuestBlock(20ULL * 1024ULL, 4096ULL).has_value());
    EXPECT_FALSE(alloc.AllocateHostRegion(20ULL * 1024ULL, 4096ULL).has_value());

    // An 8 KiB guest allocation fits into the [8 KiB, 16 KiB) gap.
    const auto g3 = alloc.AllocateGuestBlock(8192ULL, 4096ULL);
    ASSERT_TRUE(g3.has_value());
    EXPECT_EQ(*g3, 8192ULL);

    // Free g1, g3, g2, and h1; adjacent free spans must coalesce back into [0, 64 KiB).
    EXPECT_TRUE(alloc.Free(*g1));
    EXPECT_TRUE(alloc.Free(*g2));
    EXPECT_TRUE(alloc.Free(*g3));
    EXPECT_TRUE(alloc.Free(*h1));
    EXPECT_FALSE(alloc.Free(*h1));

    const auto full = alloc.AllocateGuestBlock(kTotalSize, kMinAlign);
    ASSERT_TRUE(full.has_value());
    EXPECT_EQ(*full, 0ULL);
}

TEST(GoldfishAddressSpaceTest, HostMemoryAllocatorSubdeviceAllocateAndUnallocate) {
    auto mem = std::make_unique<FakeGuestMemory>(0x10000);
    FakeGuestMemory* mem_ptr = mem.get();
    auto bar1_state = std::make_shared<FakeBar1State>();
    bar1_state->defer_rcu = true;
    auto bar1 = std::make_unique<FakeBar1Mapper>(bar1_state);
    TestGoldfishGpu gpu;

    GoldfishAddressSpaceDevice dev(std::move(mem), std::move(bar1), [](bool /*high*/) {}, gpu);

    // First allocate a guest block in BAR 1.
    dev.Write(kAsRegBlockSizeLow, 0x8000);
    dev.Write(kAsRegBlockSizeHigh, 0);
    dev.Write(kAsRegCommand, kAsCmdAllocateBlock);
    ASSERT_EQ(dev.Read(kAsRegStatus), kAsStatusOk);
    const uint64_t block_offset = (static_cast<uint64_t>(dev.Read(kAsRegBlockOffsetHigh)) << 32) |
                                  dev.Read(kAsRegBlockOffsetLow);

    // Open HostMemoryAllocatorSubdevice (type 5).
    dev.Write(kAsRegCommand, kAsCmdGenHandle);
    const uint32_t handle = dev.Read(kAsRegHandle);
    ASSERT_NE(handle, 0U);

    constexpr uint64_t kPingGpa = 0x1000;
    dev.Write(kAsRegPingInfoAddrLow, static_cast<uint32_t>(kPingGpa));
    dev.Write(kAsRegPingInfoAddrHigh, 0);
    dev.Write(kAsRegCommand, kAsCmdTellPingInfoAddr);
    ASSERT_EQ(dev.Read(kAsRegStatus), kAsStatusOk);

    AddressSpacePing ping{};
    ping.metadata = static_cast<uint64_t>(AddressSpaceSubdeviceType::kHostMemoryAllocator);
    mem_ptr->Put(kPingGpa, ping);
    dev.Write(kAsRegPing, handle);
    ASSERT_EQ(dev.Read(kAsRegStatus), kAsStatusOk);

    // Allocating outside the guest block must fail with -EINVAL.
    ping = AddressSpacePing{};
    ping.metadata = kHostMemCmdAllocate;
    ping.offset = 0x200000ULL;
    ping.size = 4096ULL;
    mem_ptr->Put(kPingGpa, ping);
    dev.Write(kAsRegPing, handle);
    EXPECT_EQ(mem_ptr->Get<AddressSpacePing>(kPingGpa).metadata,
              static_cast<uint64_t>(-static_cast<int64_t>(kAsErrnoEinval)));

    // Allocating inside the guest block (using GPA) succeeds and maps into BAR 1.
    const uint64_t target_gpa = bar1_state->guest_phys_base + block_offset + 4096ULL;
    ping = AddressSpacePing{};
    ping.metadata = kHostMemCmdAllocate;
    ping.offset = target_gpa;
    ping.size = 4096ULL;
    mem_ptr->Put(kPingGpa, ping);
    dev.Write(kAsRegPing, handle);
    EXPECT_EQ(mem_ptr->Get<AddressSpacePing>(kPingGpa).metadata, 0ULL);
    EXPECT_TRUE(bar1_state->mappings.contains(block_offset + 4096ULL));
    EXPECT_NE(gpu.resolve_dma_cb(target_gpa), nullptr);

    // Duplicate allocation at the same offset is rejected.
    mem_ptr->Put(kPingGpa, ping);
    dev.Write(kAsRegPing, handle);
    EXPECT_EQ(mem_ptr->Get<AddressSpacePing>(kPingGpa).metadata,
              static_cast<uint64_t>(-static_cast<int64_t>(kAsErrnoEinval)));

    // Unallocating removes the BAR 1 mapping and queues RCU retirement.
    ping = AddressSpacePing{};
    ping.metadata = kHostMemCmdUnallocate;
    ping.offset = target_gpa;
    mem_ptr->Put(kPingGpa, ping);
    dev.Write(kAsRegPing, handle);
    EXPECT_EQ(mem_ptr->Get<AddressSpacePing>(kPingGpa).metadata, 0ULL);
    EXPECT_FALSE(bar1_state->mappings.contains(block_offset + 4096ULL));
    EXPECT_EQ(gpu.resolve_dma_cb(target_gpa), nullptr);
    EXPECT_EQ(bar1_state->deferred_retire_cbs.size(), 1U);
    bar1_state->FlushRcu();
}

TEST(GoldfishAddressSpaceTest, SharedSlotsSubdeviceCarvingOwnerIsolationAndCoalescing) {
    auto mem = std::make_unique<FakeGuestMemory>(0x10000);
    FakeGuestMemory* mem_ptr = mem.get();
    auto bar1_state = std::make_shared<FakeBar1State>();
    bar1_state->defer_rcu = true;
    auto bar1 = std::make_unique<FakeBar1Mapper>(bar1_state);
    TestGoldfishGpu gpu;

    GoldfishAddressSpaceDevice dev(std::move(mem), std::move(bar1), [](bool /*high*/) {}, gpu);

    auto open_shared_slots = [&](uint64_t ping_gpa) -> uint32_t {
        dev.Write(kAsRegCommand, kAsCmdGenHandle);
        const uint32_t h = dev.Read(kAsRegHandle);
        dev.Write(kAsRegPingInfoAddrLow, static_cast<uint32_t>(ping_gpa));
        dev.Write(kAsRegPingInfoAddrHigh, 0);
        dev.Write(kAsRegCommand, kAsCmdTellPingInfoAddr);
        AddressSpacePing p{};
        p.metadata =
                static_cast<uint64_t>(AddressSpaceSubdeviceType::kSharedSlotsHostMemoryAllocator);
        mem_ptr->Put(ping_gpa, p);
        dev.Write(kAsRegPing, h);
        return h;
    };

    constexpr uint64_t kPingGpaA = 0x1000;
    constexpr uint64_t kPingGpaB = 0x2000;
    const uint32_t handle_a = open_shared_slots(kPingGpaA);
    const uint32_t handle_b = open_shared_slots(kPingGpaB);
    ASSERT_NE(handle_a, handle_b);

    // CheckIfSupported returns 0.
    AddressSpacePing ping{};
    ping.metadata = kSharedSlotsCmdCheckIfSupported;
    mem_ptr->Put(kPingGpaA, ping);
    dev.Write(kAsRegPing, handle_a);
    EXPECT_EQ(mem_ptr->Get<AddressSpacePing>(kPingGpaA).metadata, 0ULL);

    // Allocate 16 KiB on handle A and 16 KiB on handle B; both carve from the same 64 KiB block.
    ping = AddressSpacePing{.size = 16384ULL, .metadata = kSharedSlotsCmdAllocate};
    mem_ptr->Put(kPingGpaA, ping);
    dev.Write(kAsRegPing, handle_a);
    const auto alloc_a1 = mem_ptr->Get<AddressSpacePing>(kPingGpaA);
    ASSERT_EQ(alloc_a1.metadata, 0ULL);
    EXPECT_EQ(alloc_a1.size, 16384ULL);

    ping = AddressSpacePing{.size = 16384ULL, .metadata = kSharedSlotsCmdAllocate};
    mem_ptr->Put(kPingGpaB, ping);
    dev.Write(kAsRegPing, handle_b);
    const auto alloc_b1 = mem_ptr->Get<AddressSpacePing>(kPingGpaB);
    ASSERT_EQ(alloc_b1.metadata, 0ULL);
    EXPECT_EQ(alloc_b1.offset, alloc_a1.offset + 16384ULL);

    // Allocate a second 16 KiB sub-span on handle A so freeing alloc_a1 tests coalescing.
    ping = AddressSpacePing{.size = 16384ULL, .metadata = kSharedSlotsCmdAllocate};
    mem_ptr->Put(kPingGpaA, ping);
    dev.Write(kAsRegPing, handle_a);
    const auto alloc_a2 = mem_ptr->Get<AddressSpacePing>(kPingGpaA);
    ASSERT_EQ(alloc_a2.metadata, 0ULL);
    EXPECT_EQ(alloc_a2.offset, alloc_b1.offset + 16384ULL);
    EXPECT_EQ(bar1_state->mappings.size(), 1U);

    // Owner isolation: handle B cannot unallocate handle A's sub-span.
    ping = AddressSpacePing{.offset = alloc_a1.offset, .metadata = kSharedSlotsCmdUnallocate};
    mem_ptr->Put(kPingGpaB, ping);
    dev.Write(kAsRegPing, handle_b);
    EXPECT_EQ(mem_ptr->Get<AddressSpacePing>(kPingGpaB).metadata,
              static_cast<uint64_t>(-static_cast<int64_t>(kAsErrnoEinval)));

    // Destroying handle A triggers ReleaseOwner(handle_a), freeing alloc_a1 and alloc_a2 while
    // keeping the backing block alive for alloc_b1.
    dev.Write(kAsRegHandle, handle_a);
    dev.Write(kAsRegCommand, kAsCmdDestroyHandle);
    ASSERT_EQ(dev.Read(kAsRegStatus), kAsStatusOk);
    EXPECT_EQ(bar1_state->mappings.size(), 1U);

    // Unallocating handle B's remaining sub-span (using GPA translation) coalesces all sub-spans
    // and retires the entire 64 KiB backing block.
    ping = AddressSpacePing{.offset = bar1_state->guest_phys_base + alloc_b1.offset,
                            .metadata = kSharedSlotsCmdUnallocate};
    mem_ptr->Put(kPingGpaB, ping);
    dev.Write(kAsRegPing, handle_b);
    EXPECT_EQ(mem_ptr->Get<AddressSpacePing>(kPingGpaB).metadata, 0ULL);
    EXPECT_TRUE(bar1_state->mappings.empty());
    EXPECT_EQ(bar1_state->deferred_retire_cbs.size(), 1U);
    bar1_state->FlushRcu();
}

TEST(GoldfishAddressSpaceTest, GuestPageSize16KPropagatesToSharedSlotsAndBar1Allocator) {
    auto mem = std::make_unique<FakeGuestMemory>(0x10000);
    FakeGuestMemory* mem_ptr = mem.get();
    auto bar1_state = std::make_shared<FakeBar1State>();
    bar1_state->host_page_size = 4096ULL;
    auto bar1 = std::make_unique<FakeBar1Mapper>(bar1_state);
    TestGoldfishGpu gpu;

    GoldfishAddressSpaceDevice dev(std::move(mem), std::move(bar1), [](bool /*high*/) {}, gpu);

    // 16 KiB-page guest writes 16384 to GUEST_PAGE_SIZE on a 4 KiB-page host.
    dev.Write(kAsRegGuestPageSize, 16384U);
    EXPECT_EQ(dev.Read(kAsRegGuestPageSize), 16384U);

    // Guest block allocations must be aligned/padded to 16 KiB pages.
    dev.Write(kAsRegBlockSizeLow, 4096U);
    dev.Write(kAsRegBlockSizeHigh, 0U);
    dev.Write(kAsRegCommand, kAsCmdAllocateBlock);
    ASSERT_EQ(dev.Read(kAsRegStatus), kAsStatusOk);
    EXPECT_EQ(dev.Read(kAsRegBlockSizeLow), 32768U);

    dev.Write(kAsRegCommand, kAsCmdGenHandle);
    const uint32_t handle = dev.Read(kAsRegHandle);
    ASSERT_NE(handle, 0U);

    constexpr uint64_t kPingGpa = 0x1000;
    dev.Write(kAsRegPingInfoAddrLow, static_cast<uint32_t>(kPingGpa));
    dev.Write(kAsRegPingInfoAddrHigh, 0);
    dev.Write(kAsRegCommand, kAsCmdTellPingInfoAddr);

    AddressSpacePing ping{};
    ping.metadata =
            static_cast<uint64_t>(AddressSpaceSubdeviceType::kSharedSlotsHostMemoryAllocator);
    mem_ptr->Put(kPingGpa, ping);
    dev.Write(kAsRegPing, handle);

    // Allocate two 4 KiB requests; both must be rounded up and aligned to 16 KiB boundaries.
    ping = AddressSpacePing{};
    ping.metadata = kSharedSlotsCmdAllocate;
    ping.size = 4096ULL;
    mem_ptr->Put(kPingGpa, ping);
    dev.Write(kAsRegPing, handle);
    const auto first = mem_ptr->Get<AddressSpacePing>(kPingGpa);
    EXPECT_EQ(first.metadata, 0ULL);
    EXPECT_EQ(first.size, 16384ULL);
    EXPECT_EQ(first.offset % 16384ULL, 0ULL);

    ping = AddressSpacePing{};
    ping.metadata = kSharedSlotsCmdAllocate;
    ping.size = 4096ULL;
    mem_ptr->Put(kPingGpa, ping);
    dev.Write(kAsRegPing, handle);
    const auto second = mem_ptr->Get<AddressSpacePing>(kPingGpa);
    EXPECT_EQ(second.metadata, 0ULL);
    EXPECT_EQ(second.size, 16384ULL);
    EXPECT_EQ(second.offset % 16384ULL, 0ULL);
    EXPECT_EQ(second.offset, first.offset + 16384ULL);
}

TEST(GoldfishAddressSpaceTest, SnapshotSaveAndRestorePreservesAllSubdevicesAndAllocator) {
    auto mem1 = std::make_unique<FakeGuestMemory>(0x10000);
    FakeGuestMemory* mem1_ptr = mem1.get();
    auto bar1_state1 = std::make_shared<FakeBar1State>();
    auto bar1_1 = std::make_unique<FakeBar1Mapper>(bar1_state1);
    TestGoldfishGpu gpu1;
    GoldfishAddressSpaceDevice dev1(std::move(mem1), std::move(bar1_1), [](bool /*high*/) {}, gpu1);

    // 1. Allocate a guest block at offset 0.
    dev1.Write(kAsRegBlockSizeLow, 0x8000);
    dev1.Write(kAsRegBlockSizeHigh, 0);
    dev1.Write(kAsRegCommand, kAsCmdAllocateBlock);
    ASSERT_EQ(dev1.Read(kAsRegStatus), kAsStatusOk);
    const uint64_t guest_block_off =
            (static_cast<uint64_t>(dev1.Read(kAsRegBlockOffsetHigh)) << 32) |
            dev1.Read(kAsRegBlockOffsetLow);
    EXPECT_EQ(guest_block_off, 0ULL);

    // 2. Open GraphicsAsgSubdevice (handle 1).
    dev1.Write(kAsRegCommand, kAsCmdGenHandle);
    const uint32_t asg_handle = dev1.Read(kAsRegHandle);
    EXPECT_EQ(asg_handle, 1U);
    constexpr uint64_t kAsgPingGpa = 0x1000;
    dev1.Write(kAsRegPingInfoAddrLow, static_cast<uint32_t>(kAsgPingGpa));
    dev1.Write(kAsRegPingInfoAddrHigh, 0);
    dev1.Write(kAsRegCommand, kAsCmdTellPingInfoAddr);
    AddressSpacePing ping{};
    ping.metadata = static_cast<uint64_t>(AddressSpaceSubdeviceType::kGraphics);
    mem1_ptr->Put(kAsgPingGpa, ping);
    dev1.Write(kAsRegPing, asg_handle);

    ping = AddressSpacePing{.size = 1, .metadata = kAsgCmdSetVersion};
    mem1_ptr->Put(kAsgPingGpa, ping);
    dev1.Write(kAsRegPing, asg_handle);

    ping = AddressSpacePing{.metadata = kAsgCmdGetRing};
    mem1_ptr->Put(kAsgPingGpa, ping);
    dev1.Write(kAsRegPing, asg_handle);
    const uint64_t asg_bar_offset = mem1_ptr->Get<AddressSpacePing>(kAsgPingGpa).offset;
    void* asg_hva1 = gpu1.resolve_dma_cb(bar1_state1->guest_phys_base + asg_bar_offset);
    ASSERT_NE(asg_hva1, nullptr);
    static_cast<uint8_t*>(asg_hva1)[128] = 0x5A;

    // 3. Open HostMemoryAllocatorSubdevice (handle 2) and allocate 4 KiB inside guest block.
    dev1.Write(kAsRegCommand, kAsCmdGenHandle);
    const uint32_t hma_handle = dev1.Read(kAsRegHandle);
    EXPECT_EQ(hma_handle, 2U);
    constexpr uint64_t kHmaPingGpa = 0x2000;
    dev1.Write(kAsRegPingInfoAddrLow, static_cast<uint32_t>(kHmaPingGpa));
    dev1.Write(kAsRegPingInfoAddrHigh, 0);
    dev1.Write(kAsRegCommand, kAsCmdTellPingInfoAddr);
    ping = AddressSpacePing{
        .metadata = static_cast<uint64_t>(AddressSpaceSubdeviceType::kHostMemoryAllocator)};
    mem1_ptr->Put(kHmaPingGpa, ping);
    dev1.Write(kAsRegPing, hma_handle);

    const uint64_t hma_gpa = bar1_state1->guest_phys_base + guest_block_off + 4096ULL;
    ping = AddressSpacePing{.offset = hma_gpa, .size = 4096ULL, .metadata = kHostMemCmdAllocate};
    mem1_ptr->Put(kHmaPingGpa, ping);
    dev1.Write(kAsRegPing, hma_handle);
    ASSERT_EQ(mem1_ptr->Get<AddressSpacePing>(kHmaPingGpa).metadata, 0ULL);
    void* hma_hva1 = gpu1.resolve_dma_cb(hma_gpa);
    ASSERT_NE(hma_hva1, nullptr);
    static_cast<uint8_t*>(hma_hva1)[7] = 0xA5;

    // 4. Open SharedSlotsSubdevice (handle 3) and allocate 8 KiB.
    dev1.Write(kAsRegCommand, kAsCmdGenHandle);
    const uint32_t ss_handle = dev1.Read(kAsRegHandle);
    EXPECT_EQ(ss_handle, 3U);
    constexpr uint64_t kSsPingGpa = 0x3000;
    dev1.Write(kAsRegPingInfoAddrLow, static_cast<uint32_t>(kSsPingGpa));
    dev1.Write(kAsRegPingInfoAddrHigh, 0);
    dev1.Write(kAsRegCommand, kAsCmdTellPingInfoAddr);
    ping = AddressSpacePing{.metadata = static_cast<uint64_t>(
                                    AddressSpaceSubdeviceType::kSharedSlotsHostMemoryAllocator)};
    mem1_ptr->Put(kSsPingGpa, ping);
    dev1.Write(kAsRegPing, ss_handle);
    ping = AddressSpacePing{.size = 8192ULL, .metadata = kSharedSlotsCmdAllocate};
    mem1_ptr->Put(kSsPingGpa, ping);
    dev1.Write(kAsRegPing, ss_handle);
    const uint64_t ss_bar_off = mem1_ptr->Get<AddressSpacePing>(kSsPingGpa).offset;
    void* ss_hva1 = gpu1.resolve_dma_cb(bar1_state1->guest_phys_base + ss_bar_off);
    ASSERT_NE(ss_hva1, nullptr);
    static_cast<uint8_t*>(ss_hva1)[19] = 0x3C;

    archive::DequeArchive saved;
    dev1.SaveState(saved);
    ASSERT_FALSE(saved.Empty());
    EXPECT_EQ(gpu1.gpu_snapshot_calls, 0);

    // Restore into a second device instance.
    auto mem2 = std::make_unique<FakeGuestMemory>(0x10000);
    FakeGuestMemory* mem2_ptr = mem2.get();
    auto bar1_state2 = std::make_shared<FakeBar1State>();
    auto bar1_2 = std::make_unique<FakeBar1Mapper>(bar1_state2);
    TestGoldfishGpu gpu2;
    GoldfishAddressSpaceDevice dev2(std::move(mem2), std::move(bar1_2), [](bool /*high*/) {}, gpu2);

    ASSERT_OK(dev2.LoadState(saved));
    EXPECT_TRUE(saved.Empty());
    EXPECT_EQ(gpu2.gpu_snapshot_calls, 0);

    // Verify ASG ring+buffer data and PingAsg work without calling StartAsg again.
    void* asg_hva2 = gpu2.resolve_dma_cb(bar1_state2->guest_phys_base + asg_bar_offset);
    ASSERT_NE(asg_hva2, nullptr);
    EXPECT_EQ(static_cast<uint8_t*>(asg_hva2)[128], 0x5AU);
    ping = AddressSpacePing{.metadata = kAsgCmdNotifyAvailable};
    mem2_ptr->Put(kAsgPingGpa, ping);
    dev2.Write(kAsRegPing, asg_handle);
    EXPECT_EQ(gpu2.start_asg_calls, 0);
    EXPECT_EQ(gpu2.ping_asg_calls, 1);

    // Verify HostMemoryAllocatorSubdevice region data and unallocation.
    void* hma_hva2 = gpu2.resolve_dma_cb(hma_gpa);
    ASSERT_NE(hma_hva2, nullptr);
    EXPECT_EQ(static_cast<uint8_t*>(hma_hva2)[7], 0xA5U);

    // Verify SharedSlotsSubdevice region data.
    void* ss_hva2 = gpu2.resolve_dma_cb(bar1_state2->guest_phys_base + ss_bar_off);
    ASSERT_NE(ss_hva2, nullptr);
    EXPECT_EQ(static_cast<uint8_t*>(ss_hva2)[19], 0x3CU);

    // Verify Vulkan MapUserMemory into the restored guest block succeeds.
    alignas(4096) uint8_t vk_host_buf[4096]{};
    const uint64_t vk_gpa = bar1_state2->guest_phys_base + guest_block_off + 8192ULL;
    EXPECT_TRUE(gpu2.map_user_memory_cb(vk_gpa, vk_host_buf, sizeof(vk_host_buf)));
    EXPECT_EQ(gpu2.resolve_dma_cb(vk_gpa), vk_host_buf);

    // Next generated handle must be 4.
    dev2.Write(kAsRegCommand, kAsCmdGenHandle);
    EXPECT_EQ(dev2.Read(kAsRegHandle), 4U);
}

// A device plus the fakes it borrows, kept alive together for the bad-input snapshot tests.
struct PopulatedDevice {
    std::shared_ptr<FakeBar1State> bar1_state = std::make_shared<FakeBar1State>();
    TestGoldfishGpu gpu;
    FakeGuestMemory* mem = nullptr;
    std::unique_ptr<GoldfishAddressSpaceDevice> dev;  // Last: must die before `gpu`.
};

struct PopulateOptions {
    bool asg = false;
    bool host_memory = false;
    bool shared_slots = false;
};

uint32_t OpenSubdevice(GoldfishAddressSpaceDevice& dev, FakeGuestMemory& mem, uint64_t ping_gpa,
                       AddressSpaceSubdeviceType type) {
    dev.Write(kAsRegCommand, kAsCmdGenHandle);
    const uint32_t handle = dev.Read(kAsRegHandle);
    dev.Write(kAsRegPingInfoAddrLow, static_cast<uint32_t>(ping_gpa));
    dev.Write(kAsRegPingInfoAddrHigh, static_cast<uint32_t>(ping_gpa >> 32));
    dev.Write(kAsRegCommand, kAsCmdTellPingInfoAddr);
    AddressSpacePing ping{};
    ping.metadata = static_cast<uint64_t>(type);
    mem.Put(ping_gpa, ping);
    dev.Write(kAsRegPing, handle);
    return handle;
}

// Builds a device with a 32 KiB guest block and the requested subdevices, each holding at least
// one live allocation so the saved blob carries real payload bytes.
std::unique_ptr<PopulatedDevice> MakePopulatedDevice(const PopulateOptions& opts) {
    auto pd = std::make_unique<PopulatedDevice>();
    auto mem = std::make_unique<FakeGuestMemory>(0x10000);
    pd->mem = mem.get();
    pd->dev = std::make_unique<GoldfishAddressSpaceDevice>(
            std::move(mem), std::make_unique<FakeBar1Mapper>(pd->bar1_state), [](bool /*high*/) {},
            pd->gpu);
    GoldfishAddressSpaceDevice& dev = *pd->dev;

    dev.Write(kAsRegBlockSizeLow, 0x8000);
    dev.Write(kAsRegBlockSizeHigh, 0);
    dev.Write(kAsRegCommand, kAsCmdAllocateBlock);
    EXPECT_EQ(dev.Read(kAsRegStatus), kAsStatusOk);
    const uint64_t guest_block_off =
            (static_cast<uint64_t>(dev.Read(kAsRegBlockOffsetHigh)) << 32) |
            dev.Read(kAsRegBlockOffsetLow);

    if (opts.asg) {
        constexpr uint64_t kPingGpa = 0x1000;
        const uint32_t h =
                OpenSubdevice(dev, *pd->mem, kPingGpa, AddressSpaceSubdeviceType::kGraphics);
        pd->mem->Put(kPingGpa, AddressSpacePing{.size = 1, .metadata = kAsgCmdSetVersion});
        dev.Write(kAsRegPing, h);
        EXPECT_EQ(pd->mem->Get<AddressSpacePing>(kPingGpa).metadata, 0ULL);
    }
    if (opts.host_memory) {
        constexpr uint64_t kPingGpa = 0x2000;
        const uint32_t h = OpenSubdevice(dev, *pd->mem, kPingGpa,
                                         AddressSpaceSubdeviceType::kHostMemoryAllocator);
        const uint64_t gpa = pd->bar1_state->guest_phys_base + guest_block_off + 4096ULL;
        pd->mem->Put(
                kPingGpa,
                AddressSpacePing{.offset = gpa, .size = 4096ULL, .metadata = kHostMemCmdAllocate});
        dev.Write(kAsRegPing, h);
        EXPECT_EQ(pd->mem->Get<AddressSpacePing>(kPingGpa).metadata, 0ULL);
    }
    if (opts.shared_slots) {
        constexpr uint64_t kPingGpa = 0x3000;
        const uint32_t h =
                OpenSubdevice(dev, *pd->mem, kPingGpa,
                              AddressSpaceSubdeviceType::kSharedSlotsHostMemoryAllocator);
        pd->mem->Put(kPingGpa,
                     AddressSpacePing{.size = 8192ULL, .metadata = kSharedSlotsCmdAllocate});
        dev.Write(kAsRegPing, h);
        EXPECT_EQ(pd->mem->Get<AddressSpacePing>(kPingGpa).metadata, 0ULL);
    }
    return pd;
}

// Parsed representation of a snapshot written by `SaveState(archive::IWriter&)` so bad-input
// tests can mutate individual fields without hardcoding VarInt byte offsets.
struct ParsedSnapshot {
    struct SpanEntry {
        uint64_t offset = 0;
        uint64_t size = 0;
        bool allocated = false;
        bool guest_block = false;
    };
    struct SharedSlotSpan {
        uint64_t rel_off = 0;
        uint64_t size = 0;
        uint32_t owner_id = 0;
        bool free = false;
    };
    struct SharedSlotBlock {
        uint64_t bar_offset = 0;
        uint64_t size = 0;
        std::vector<uint8_t> bytes;
        std::optional<uint32_t> span_count_override;
        std::vector<SharedSlotSpan> spans;
    };
    struct HostMemoryRegion {
        uint64_t bar_offset = 0;
        uint64_t size = 0;
        std::optional<uint64_t> size_override;
        std::vector<uint8_t> bytes;
    };
    struct HandleEntry {
        uint32_t handle = 0;
        uint64_t ping_gpa = 0;
        uint32_t type = 0;
        // GraphicsAsgSubdevice fields:
        uint64_t asg_bar_offset = 0;
        uint32_t asg_context_handle = 0;
        uint64_t asg_blob_size = 0;
        bool asg_consumer_started = false;
        std::vector<uint8_t> asg_bytes;
        // HostMemoryAllocatorSubdevice fields:
        std::optional<uint32_t> region_count_override;
        std::vector<HostMemoryRegion> regions;
    };

    uint32_t magic = 0;
    uint32_t version = 0;
    uint64_t effective_page_size = 0;
    uint64_t block_size = 0;
    uint64_t block_offset = 0;
    uint64_t ping_info_addr = 0;
    uint64_t phys_start = 0;
    uint32_t status = 0;
    uint32_t guest_page_size = 0;
    uint32_t handle = 0;
    uint64_t min_align = 0;
    std::optional<uint32_t> span_count_override;
    std::vector<SpanEntry> spans;
    std::optional<uint32_t> block_count_override;
    std::vector<SharedSlotBlock> blocks;
    uint32_t last_handle_id = 0;
    std::optional<uint32_t> handle_count_override;
    std::vector<HandleEntry> handles;

    static ParsedSnapshot FromDevice(const GoldfishAddressSpaceDevice& dev) {
        archive::DequeArchive ar;
        dev.SaveState(ar);
        ParsedSnapshot p;
        uint32_t span_count = 0;
        EXPECT_OK(archive::ReadValue(ar, p.magic, p.version, p.effective_page_size, p.block_size,
                                     p.block_offset, p.ping_info_addr, p.phys_start, p.status,
                                     p.guest_page_size, p.handle, p.min_align, span_count));
        p.spans.resize(span_count);
        for (SpanEntry& s : p.spans) {
            EXPECT_OK(archive::ReadValue(ar, s.offset, s.size, s.allocated, s.guest_block));
        }
        uint32_t block_count = 0;
        EXPECT_OK(archive::ReadValue(ar, block_count));
        p.blocks.resize(block_count);
        for (SharedSlotBlock& b : p.blocks) {
            EXPECT_OK(archive::ReadValue(ar, b.bar_offset, b.size));
            b.bytes.resize(static_cast<size_t>(b.size));
            if (!b.bytes.empty()) {
                EXPECT_OK(ar.Read(b.bytes.data(), b.bytes.size()));
            }
            uint32_t b_spans = 0;
            EXPECT_OK(archive::ReadValue(ar, b_spans));
            b.spans.resize(b_spans);
            for (SharedSlotSpan& sp : b.spans) {
                EXPECT_OK(archive::ReadValue(ar, sp.rel_off, sp.size, sp.owner_id, sp.free));
            }
        }
        uint32_t handle_count = 0;
        EXPECT_OK(archive::ReadValue(ar, p.last_handle_id, handle_count));
        p.handles.resize(handle_count);
        for (HandleEntry& h : p.handles) {
            EXPECT_OK(archive::ReadValue(ar, h.handle, h.ping_gpa, h.type));
            const auto sub_type = static_cast<AddressSpaceSubdeviceType>(h.type);
            if (sub_type == AddressSpaceSubdeviceType::kGraphics) {
                EXPECT_OK(archive::ReadValue(ar, h.asg_bar_offset, h.asg_context_handle,
                                             h.asg_blob_size, h.asg_consumer_started));
                h.asg_bytes.resize(static_cast<size_t>(h.asg_blob_size));
                if (!h.asg_bytes.empty()) {
                    EXPECT_OK(ar.Read(h.asg_bytes.data(), h.asg_bytes.size()));
                }
            } else if (sub_type == AddressSpaceSubdeviceType::kHostMemoryAllocator) {
                uint32_t region_count = 0;
                EXPECT_OK(archive::ReadValue(ar, region_count));
                h.regions.resize(region_count);
                for (HostMemoryRegion& reg : h.regions) {
                    EXPECT_OK(archive::ReadValue(ar, reg.bar_offset, reg.size));
                    reg.bytes.resize(static_cast<size_t>(reg.size));
                    if (!reg.bytes.empty()) {
                        EXPECT_OK(ar.Read(reg.bytes.data(), reg.bytes.size()));
                    }
                }
            }
        }
        EXPECT_TRUE(ar.Empty());
        return p;
    }

    archive::DequeArchive ToArchive() const {
        archive::DequeArchive w;
        w << magic << version << effective_page_size << block_size << block_offset << ping_info_addr
          << phys_start << status << guest_page_size << handle << min_align
          << span_count_override.value_or(static_cast<uint32_t>(spans.size()));
        for (const SpanEntry& s : spans) {
            w << s.offset << s.size << s.allocated << s.guest_block;
        }
        w << block_count_override.value_or(static_cast<uint32_t>(blocks.size()));
        for (const SharedSlotBlock& b : blocks) {
            w << b.bar_offset << b.size;
            if (!b.bytes.empty()) {
                w.Write(b.bytes.data(), b.bytes.size());
            }
            w << b.span_count_override.value_or(static_cast<uint32_t>(b.spans.size()));
            for (const SharedSlotSpan& sp : b.spans) {
                w << sp.rel_off << sp.size << sp.owner_id << sp.free;
            }
        }
        w << last_handle_id
          << handle_count_override.value_or(static_cast<uint32_t>(handles.size()));
        for (const HandleEntry& h : handles) {
            w << h.handle << h.ping_gpa << h.type;
            const auto sub_type = static_cast<AddressSpaceSubdeviceType>(h.type);
            if (sub_type == AddressSpaceSubdeviceType::kGraphics) {
                w << h.asg_bar_offset << h.asg_context_handle << h.asg_blob_size
                  << h.asg_consumer_started;
                if (!h.asg_bytes.empty()) {
                    w.Write(h.asg_bytes.data(), h.asg_bytes.size());
                }
            } else if (sub_type == AddressSpaceSubdeviceType::kHostMemoryAllocator) {
                w << h.region_count_override.value_or(static_cast<uint32_t>(h.regions.size()));
                for (const HostMemoryRegion& reg : h.regions) {
                    w << reg.bar_offset << reg.size_override.value_or(reg.size);
                    if (!reg.bytes.empty()) {
                        w.Write(reg.bytes.data(), reg.bytes.size());
                    }
                }
            }
        }
        return w;
    }
};

// Zero-copy IReader over a contiguous byte slice so prefix truncation tests can check prefixes of
// a 1 MiB+ snapshot without copying the buffer on every iteration.
class SliceReader final : public archive::IReader {
  public:
    SliceReader(const uint8_t* data, size_t size) : data_(data), size_(size) {}

    absl::Status Read(void* dst, size_t size) override {
        if (size > size_ - pos_) {
            return absl::UnavailableError("Not enough bytes in SliceReader");
        }
        if (size > 0) {
            std::memcpy(dst, data_ + pos_, size);
            pos_ += size;
        }
        return absl::OkStatus();
    }

  private:
    const uint8_t* const data_;
    const size_t size_;
    size_t pos_ = 0;
};

// Feeds truncated prefixes of `saved` to a fresh device and checks each one is rejected cleanly
// and that the device still loads the complete archive afterwards.
void ExpectEveryPrefixRejected(const archive::DequeArchive& saved) {
    const std::vector<uint8_t> bytes(saved.storage.begin(), saved.storage.end());
    auto target = MakePopulatedDevice(PopulateOptions{});
    for (size_t n = 0; n < bytes.size(); ++n) {
        // Test every byte in the first and last 512 bytes (headers, counts, subdevice records,
        // boundaries) and sample every 4 KiB page across the bulk payload interior.
        if (n >= 512 && n + 512 < bytes.size() && (n % 4096) != 0) {
            continue;
        }
        SliceReader prefix(bytes.data(), n);
        const absl::Status st = target->dev->LoadState(prefix);
        if (st.ok()) {
            ADD_FAILURE() << "prefix of " << n << " of " << bytes.size() << " bytes loaded";
            break;
        }
        if (st.code() != absl::StatusCode::kDataLoss) {
            ADD_FAILURE() << "prefix of " << n << " bytes: " << st;
            break;
        }
    }
    archive::DequeArchive full = saved;
    ASSERT_OK(target->dev->LoadState(full));
    EXPECT_TRUE(full.Empty());
}

TEST(GoldfishAddressSpaceTest, LoadStateRejectsEveryTruncatedPrefixWithAsgAndHostMemory) {
    auto source = MakePopulatedDevice(PopulateOptions{.asg = true, .host_memory = true});
    archive::DequeArchive saved;
    source->dev->SaveState(saved);
    ASSERT_GT(saved.storage.size(), kAsgTotalAllocationSize + 4096ULL);
    ExpectEveryPrefixRejected(saved);
}

TEST(GoldfishAddressSpaceTest, LoadStateRejectsEveryTruncatedPrefixWithSharedSlotsAndHostMemory) {
    auto source = MakePopulatedDevice(PopulateOptions{.host_memory = true, .shared_slots = true});
    archive::DequeArchive saved;
    source->dev->SaveState(saved);
    ASSERT_GT(saved.storage.size(), 64ULL * 1024ULL + 4096ULL);
    ExpectEveryPrefixRejected(saved);
}

TEST(GoldfishAddressSpaceTest, LoadStateRejectsBadHeader) {
    auto source = MakePopulatedDevice(PopulateOptions{.host_memory = true});
    const ParsedSnapshot snap = ParsedSnapshot::FromDevice(*source->dev);
    auto target = MakePopulatedDevice(PopulateOptions{});

    archive::DequeArchive empty;
    EXPECT_THAT(target->dev->LoadState(empty), StatusIs(absl::StatusCode::kDataLoss));

    ParsedSnapshot bad_magic = snap;
    bad_magic.magic = 0x12345678U;
    archive::DequeArchive bad_magic_ar = bad_magic.ToArchive();
    EXPECT_THAT(target->dev->LoadState(bad_magic_ar),
                StatusIs(absl::StatusCode::kDataLoss, HasSubstr("magic")));

    ParsedSnapshot bad_version = snap;
    bad_version.version = 2U;
    archive::DequeArchive bad_version_ar = bad_version.ToArchive();
    EXPECT_THAT(target->dev->LoadState(bad_version_ar),
                StatusIs(absl::StatusCode::kFailedPrecondition, HasSubstr("version 2")));

    archive::DequeArchive good_ar = snap.ToArchive();
    ASSERT_OK(target->dev->LoadState(good_ar));
    EXPECT_TRUE(good_ar.Empty());
}

// A host-owned block (ASG ring+buffer, SharedSlots backing) must be restored exactly onto the
// host-region span the allocator snapshot describes. If a corrupt snapshot points it at a guest
// block, the subdevice's teardown would later Free() the guest's block out from under it.
TEST(GoldfishAddressSpaceTest, LoadStateRejectsHostBlocksThatAreNotHostRegions) {
    auto source = MakePopulatedDevice(
            PopulateOptions{.asg = true, .host_memory = true, .shared_slots = true});
    const ParsedSnapshot snap = ParsedSnapshot::FromDevice(*source->dev);
    ASSERT_FALSE(snap.handles.empty());
    ASSERT_EQ(static_cast<AddressSpaceSubdeviceType>(snap.handles[0].type),
              AddressSpaceSubdeviceType::kGraphics);
    ASSERT_FALSE(snap.blocks.empty());
    auto target = MakePopulatedDevice(PopulateOptions{});

    // Guest blocks are allocated bottom-up, so offset 0 is the populated guest block.
    ParsedSnapshot bad_asg = snap;
    bad_asg.handles[0].asg_bar_offset = 0ULL;
    archive::DequeArchive ar = bad_asg.ToArchive();
    EXPECT_THAT(target->dev->LoadState(ar),
                StatusIs(absl::StatusCode::kDataLoss,
                         HasSubstr("asg bar_offset 0 size " +
                                   std::to_string(kAsgTotalAllocationSize) +
                                   " is not a host region")));
    // Rejected before the GPU was asked for a blob, and the device is back in reset state.
    EXPECT_EQ(target->gpu.destroy_asg_calls, 0);
    EXPECT_TRUE(target->bar1_state->mappings.empty());

    ParsedSnapshot bad_block = snap;
    bad_block.blocks[0].bar_offset = 0ULL;
    ar = bad_block.ToArchive();
    EXPECT_THAT(target->dev->LoadState(ar),
                StatusIs(absl::StatusCode::kDataLoss,
                         HasSubstr("shared_slots block 0 bar_offset 0 size 65536 is not a host "
                                   "region")));
    EXPECT_TRUE(target->bar1_state->mappings.empty());

    // An ASG offset that is page-aligned, inside BAR 1, but one page off the real host region.
    ParsedSnapshot shifted_asg = snap;
    shifted_asg.handles[0].asg_bar_offset -= 4096ULL;
    ar = shifted_asg.ToArchive();
    EXPECT_THAT(target->dev->LoadState(ar),
                StatusIs(absl::StatusCode::kDataLoss, HasSubstr("is not a host region")));
    EXPECT_TRUE(target->bar1_state->mappings.empty());

    ar = snap.ToArchive();
    ASSERT_OK(target->dev->LoadState(ar));
    EXPECT_TRUE(ar.Empty());
    EXPECT_FALSE(target->bar1_state->mappings.empty());
}

// A load that fails *after* an ASG subdevice was already rebuilt must release that subdevice
// (GPU blob closed, BAR 1 mapping gone) and leave the device in reset state.
TEST(GoldfishAddressSpaceTest, FailedLoadAfterAsgRestoreReleasesTheAsg) {
    auto source = MakePopulatedDevice(PopulateOptions{.asg = true, .host_memory = true});
    const ParsedSnapshot snap = ParsedSnapshot::FromDevice(*source->dev);
    ASSERT_EQ(snap.handles.size(), 2U);
    ASSERT_EQ(static_cast<AddressSpaceSubdeviceType>(snap.handles[0].type),
              AddressSpaceSubdeviceType::kGraphics);
    ASSERT_EQ(static_cast<AddressSpaceSubdeviceType>(snap.handles[1].type),
              AddressSpaceSubdeviceType::kHostMemoryAllocator);
    ASSERT_FALSE(snap.handles[1].regions.empty());
    auto target = MakePopulatedDevice(PopulateOptions{});

    ParsedSnapshot bad = snap;
    bad.handles[1].regions[0].bar_offset = 0x10000000ULL;  // not inside any guest block
    archive::DequeArchive ar = bad.ToArchive();
    const int destroyed_before = target->gpu.destroy_asg_calls;
    EXPECT_THAT(target->dev->LoadState(ar), StatusIs(absl::StatusCode::kNotFound));
    target->bar1_state->FlushRcu();
    EXPECT_EQ(target->gpu.destroy_asg_calls, destroyed_before + 1)
            << "the ASG rebuilt before the failure must be closed again";
    EXPECT_TRUE(target->bar1_state->mappings.empty());

    ar = snap.ToArchive();
    ASSERT_OK(target->dev->LoadState(ar));
    EXPECT_TRUE(ar.Empty());
}

TEST(GoldfishAddressSpaceTest, LoadStateRejectsHugeCountsNamingTheLimit) {
    auto source = MakePopulatedDevice(
            PopulateOptions{.asg = true, .host_memory = true, .shared_slots = true});
    const ParsedSnapshot snap = ParsedSnapshot::FromDevice(*source->dev);
    ASSERT_FALSE(snap.blocks.empty());
    ASSERT_GE(snap.handles.size(), 2U);
    ASSERT_FALSE(snap.handles[1].regions.empty());
    auto target = MakePopulatedDevice(PopulateOptions{});

    ParsedSnapshot bad = snap;
    bad.span_count_override = 0xffffffffU;
    archive::DequeArchive ar = bad.ToArchive();
    EXPECT_THAT(target->dev->LoadState(ar),
                StatusIs(absl::StatusCode::kDataLoss,
                         HasSubstr("span_count 4294967295 exceeds 262145")));

    bad = snap;
    bad.block_count_override = 0xffffffffU;
    ar = bad.ToArchive();
    EXPECT_THAT(target->dev->LoadState(ar),
                StatusIs(absl::StatusCode::kDataLoss,
                         HasSubstr("block_count 4294967295 exceeds 262145")));

    bad = snap;
    bad.blocks[0].span_count_override = 0xffffffffU;
    ar = bad.ToArchive();
    EXPECT_THAT(target->dev->LoadState(ar),
                StatusIs(absl::StatusCode::kDataLoss,
                         HasSubstr("span_count 4294967295 is outside [1, 17]")));

    bad = snap;
    bad.handle_count_override = 0xffffffffU;
    ar = bad.ToArchive();
    EXPECT_THAT(target->dev->LoadState(ar),
                StatusIs(absl::StatusCode::kDataLoss,
                         HasSubstr("handle_count 4294967295 exceeds 65536")));

    bad = snap;
    bad.handles[1].region_count_override = 0xffffffffU;
    ar = bad.ToArchive();
    EXPECT_THAT(target->dev->LoadState(ar),
                StatusIs(absl::StatusCode::kDataLoss,
                         HasSubstr("region_count 4294967295 exceeds 262145")));

    // A region size larger than the bytes that follow (but still inside the guest block) is
    // rejected when the stream ends early.
    bad = snap;
    bad.handles[1].regions[0].size_override = 8192ULL;
    // Truncate the archive right after the 4096-byte region payload so the 8192-byte read hits EOF.
    bad.handles.resize(2);
    ar = bad.ToArchive();
    EXPECT_THAT(target->dev->LoadState(ar),
                StatusIs(absl::StatusCode::kDataLoss,
                         HasSubstr("truncated host_memory region 0 bytes")));

    // A region whose offset is not inside any restored guest block names the offset.
    bad = snap;
    bad.handles[1].regions[0].bar_offset = 0x10000000ULL;
    ar = bad.ToArchive();
    EXPECT_THAT(target->dev->LoadState(ar),
                StatusIs(absl::StatusCode::kNotFound,
                         HasSubstr("bar_offset 268435456 size 4096 is not inside")));

    ar = snap.ToArchive();
    ASSERT_OK(target->dev->LoadState(ar));
    EXPECT_TRUE(ar.Empty());
}

// HostMemoryAllocatorSubdevice::Restore() must reject host_memory regions that are not aligned to
// the page size or that overlap a region restored earlier, and leave no BAR 1 mappings behind.
TEST(GoldfishAddressSpaceTest, LoadStateRejectsMisalignedAndOverlappingHostMemoryRegions) {
    auto source = MakePopulatedDevice(PopulateOptions{.host_memory = true});
    const ParsedSnapshot snap = ParsedSnapshot::FromDevice(*source->dev);
    ASSERT_EQ(snap.handles.size(), 1U);
    ASSERT_EQ(static_cast<AddressSpaceSubdeviceType>(snap.handles[0].type),
              AddressSpaceSubdeviceType::kHostMemoryAllocator);
    ASSERT_EQ(snap.handles[0].regions.size(), 1U);
    const ParsedSnapshot::HostMemoryRegion& region = snap.handles[0].regions[0];
    ASSERT_EQ(region.bar_offset, 4096ULL);
    ASSERT_EQ(region.size, 4096ULL);
    auto target = MakePopulatedDevice(PopulateOptions{});

    // Misaligned bar_offset (still inside the guest block).
    ParsedSnapshot bad = snap;
    bad.handles[0].regions[0].bar_offset += 1ULL;
    archive::DequeArchive ar = bad.ToArchive();
    EXPECT_THAT(target->dev->LoadState(ar),
                StatusIs(absl::StatusCode::kDataLoss,
                         HasSubstr("host_memory region 0 bar_offset 4097 size 4096 is not "
                                   "aligned to page_size")));
    EXPECT_TRUE(target->bar1_state->mappings.empty());

    // Misaligned size. Rejected before the region payload is read.
    bad = snap;
    bad.handles[0].regions[0].size_override = 4095ULL;
    ar = bad.ToArchive();
    EXPECT_THAT(target->dev->LoadState(ar),
                StatusIs(absl::StatusCode::kDataLoss,
                         HasSubstr("host_memory region 0 bar_offset 4096 size 4095 is not "
                                   "aligned to page_size")));
    EXPECT_TRUE(target->bar1_state->mappings.empty());

    // Two regions at the same bar_offset.
    bad = snap;
    bad.handles[0].regions.push_back(region);
    ar = bad.ToArchive();
    EXPECT_THAT(target->dev->LoadState(ar),
                StatusIs(absl::StatusCode::kDataLoss,
                         HasSubstr("host_memory region 1 bar_offset 4096 size 4096 overlaps an "
                                   "existing host_memory region")));
    target->bar1_state->FlushRcu();
    EXPECT_TRUE(target->bar1_state->mappings.empty());

    // A region at a different bar_offset whose range covers the first region.
    bad = snap;
    ParsedSnapshot::HostMemoryRegion covering;
    covering.bar_offset = 0ULL;
    covering.size = 8192ULL;
    covering.bytes.assign(8192U, 0xA5U);
    bad.handles[0].regions.push_back(covering);
    ar = bad.ToArchive();
    EXPECT_THAT(target->dev->LoadState(ar),
                StatusIs(absl::StatusCode::kDataLoss,
                         HasSubstr("host_memory region 1 bar_offset 0 size 8192 overlaps an "
                                   "existing host_memory region")));
    target->bar1_state->FlushRcu();
    EXPECT_TRUE(target->bar1_state->mappings.empty());

    ar = snap.ToArchive();
    ASSERT_OK(target->dev->LoadState(ar));
    EXPECT_TRUE(ar.Empty());
    EXPECT_FALSE(target->bar1_state->mappings.empty());
}

TEST(GoldfishAddressSpaceTest, CoreSaveAndLoadRoundTripsThroughQemuFile) {
    auto source = MakePopulatedDevice(PopulateOptions{.host_memory = true});
    QEMUFile file;
    const IMmioDevice* core1 = source->dev.get();
    ASSERT_TRUE(GoldfishAddressSpaceCoreSave(core1, &file));
    EXPECT_FALSE(file.archive.Empty());

    auto target = MakePopulatedDevice(PopulateOptions{});
    IMmioDevice* core2 = target->dev.get();
    ASSERT_TRUE(GoldfishAddressSpaceCoreLoad(core2, &file));
    EXPECT_TRUE(file.archive.Empty());
}

TEST(GoldfishAddressSpaceTest, GraphicsAsgSubdeviceAlignsAllocationTo16KHostAndGuestPageSize) {
    for (const uint64_t host_page_size : {4096ULL, 16384ULL}) {
        SCOPED_TRACE(testing::Message() << "host_page_size=" << host_page_size);

        auto mem1 = std::make_unique<FakeGuestMemory>(0x10000);
        FakeGuestMemory* mem1_ptr = mem1.get();
        auto bar1_state1 = std::make_shared<FakeBar1State>();
        bar1_state1->host_page_size = host_page_size;
        auto bar1_1 = std::make_unique<FakeBar1Mapper>(bar1_state1);
        TestGoldfishGpu gpu1;
        GoldfishAddressSpaceDevice dev1(
                std::move(mem1), std::move(bar1_1), [](bool /*high*/) {}, gpu1);
        dev1.Write(kAsRegGuestPageSize, 16384U);

        constexpr uint64_t kAsgPingGpa = 0x1000;
        const uint32_t asg_handle =
                OpenSubdevice(dev1, *mem1_ptr, kAsgPingGpa, AddressSpaceSubdeviceType::kGraphics);
        ASSERT_NE(asg_handle, 0U);
        EXPECT_EQ(gpu1.create_asg_calls, 1);

        // BAR 1 mapping must be 16 KiB-aligned in both offset and size.
        ASSERT_EQ(bar1_state1->mappings.size(), 1U);
        const auto& [mapped_off, mapping] = *bar1_state1->mappings.begin();
        EXPECT_EQ(mapped_off % 16384ULL, 0ULL);
        EXPECT_EQ(mapping.size, 1064960ULL);
        EXPECT_EQ(mapping.size % 16384ULL, 0ULL);

        // GetBuffer spans the full [mapped_off, mapped_off + 1064960) region so a 16 KiB-page guest
        // kernel's shared_blocks check covers the 16 KiB-rounded ring VMA at
        // mapped_off + kAsgBufferSize.
        mem1_ptr->Put(kAsgPingGpa, AddressSpacePing{.metadata = kAsgCmdGetBuffer});
        dev1.Write(kAsRegPing, asg_handle);
        const auto buf_ping = mem1_ptr->Get<AddressSpacePing>(kAsgPingGpa);
        EXPECT_EQ(buf_ping.offset, mapped_off);
        EXPECT_EQ(buf_ping.metadata, mapped_off);
        EXPECT_EQ(buf_ping.size, 1064960ULL);

        mem1_ptr->Put(kAsgPingGpa, AddressSpacePing{.metadata = kAsgCmdGetRing});
        dev1.Write(kAsRegPing, asg_handle);
        const auto ring_ping = mem1_ptr->Get<AddressSpacePing>(kAsgPingGpa);
        EXPECT_EQ(ring_ping.offset, mapped_off + kAsgBufferSize);
        EXPECT_EQ(ring_ping.metadata, mapped_off + kAsgBufferSize);
        EXPECT_EQ(ring_ping.size, kAsgRingStorageSize);
        EXPECT_EQ(ring_ping.offset % 16384ULL, 0ULL);
        EXPECT_LE(ring_ping.offset + 16384ULL, buf_ping.offset + buf_ping.size);

        mem1_ptr->Put(kAsgPingGpa, AddressSpacePing{.size = 1, .metadata = kAsgCmdSetVersion});
        dev1.Write(kAsRegPing, asg_handle);
        EXPECT_EQ(mem1_ptr->Get<AddressSpacePing>(kAsgPingGpa).metadata, 0ULL);

        archive::DequeArchive saved;
        dev1.SaveState(saved);
        ASSERT_FALSE(saved.Empty());

        auto mem2 = std::make_unique<FakeGuestMemory>(0x10000);
        FakeGuestMemory* mem2_ptr = mem2.get();
        auto bar1_state2 = std::make_shared<FakeBar1State>();
        bar1_state2->host_page_size = host_page_size;
        auto bar1_2 = std::make_unique<FakeBar1Mapper>(bar1_state2);
        TestGoldfishGpu gpu2;
        GoldfishAddressSpaceDevice dev2(
                std::move(mem2), std::move(bar1_2), [](bool /*high*/) {}, gpu2);
        ASSERT_OK(dev2.LoadState(saved));
        EXPECT_TRUE(saved.Empty());
        ASSERT_EQ(bar1_state2->mappings.size(), 1U);
        EXPECT_EQ(bar1_state2->mappings.at(mapped_off).size, 1064960ULL);

        mem2_ptr->Put(kAsgPingGpa, AddressSpacePing{.metadata = kAsgCmdGetBuffer});
        dev2.Write(kAsRegPing, asg_handle);
        EXPECT_EQ(mem2_ptr->Get<AddressSpacePing>(kAsgPingGpa).size, 1064960ULL);
    }
}

TEST(GoldfishAddressSpaceTest, GraphicsAsgSubdeviceReportsExactBufferSizeFor4KGuests) {
    // Verify both 4 KiB and 16 KiB host page sizes with a 4 KiB guest: kAsgCmdGetBuffer must
    // return kAsgBufferSize (1 MiB) so AddressSpaceStream's mmap/munmap sizes match (b/590785517).
    for (const uint64_t host_page_size : {4096ULL, 16384ULL}) {
        SCOPED_TRACE(testing::Message() << "host_page_size=" << host_page_size);
        const uint64_t expected_mapping_size =
                host_page_size == 16384ULL ? 1064960ULL : kAsgTotalAllocationSize;

        auto mem1 = std::make_unique<FakeGuestMemory>(0x10000);
        FakeGuestMemory* mem1_ptr = mem1.get();
        auto bar1_state1 = std::make_shared<FakeBar1State>();
        bar1_state1->host_page_size = host_page_size;
        auto bar1_1 = std::make_unique<FakeBar1Mapper>(bar1_state1);
        TestGoldfishGpu gpu1;
        GoldfishAddressSpaceDevice dev1(
                std::move(mem1), std::move(bar1_1), [](bool /*high*/) {}, gpu1);
        dev1.Write(kAsRegGuestPageSize, 4096U);

        constexpr uint64_t kAsgPingGpa = 0x1000;
        const uint32_t asg_handle =
                OpenSubdevice(dev1, *mem1_ptr, kAsgPingGpa, AddressSpaceSubdeviceType::kGraphics);
        ASSERT_NE(asg_handle, 0U);

        ASSERT_EQ(bar1_state1->mappings.size(), 1U);
        const auto& [mapped_off, mapping] = *bar1_state1->mappings.begin();
        EXPECT_EQ(mapped_off % host_page_size, 0ULL);
        EXPECT_EQ(mapping.size, expected_mapping_size);

        mem1_ptr->Put(kAsgPingGpa, AddressSpacePing{.metadata = kAsgCmdGetBuffer});
        dev1.Write(kAsRegPing, asg_handle);
        const auto buf_ping = mem1_ptr->Get<AddressSpacePing>(kAsgPingGpa);
        EXPECT_EQ(buf_ping.offset, mapped_off);
        EXPECT_EQ(buf_ping.metadata, mapped_off);
        EXPECT_EQ(buf_ping.size, kAsgBufferSize);

        mem1_ptr->Put(kAsgPingGpa, AddressSpacePing{.metadata = kAsgCmdGetRing});
        dev1.Write(kAsRegPing, asg_handle);
        const auto ring_ping = mem1_ptr->Get<AddressSpacePing>(kAsgPingGpa);
        EXPECT_EQ(ring_ping.offset, mapped_off + kAsgBufferSize);
        EXPECT_EQ(ring_ping.metadata, mapped_off + kAsgBufferSize);
        EXPECT_EQ(ring_ping.size, kAsgRingStorageSize);

        archive::DequeArchive saved;
        dev1.SaveState(saved);
        ASSERT_FALSE(saved.Empty());

        auto mem2 = std::make_unique<FakeGuestMemory>(0x10000);
        FakeGuestMemory* mem2_ptr = mem2.get();
        auto bar1_state2 = std::make_shared<FakeBar1State>();
        bar1_state2->host_page_size = host_page_size;
        auto bar1_2 = std::make_unique<FakeBar1Mapper>(bar1_state2);
        TestGoldfishGpu gpu2;
        GoldfishAddressSpaceDevice dev2(
                std::move(mem2), std::move(bar1_2), [](bool /*high*/) {}, gpu2);
        ASSERT_OK(dev2.LoadState(saved));
        EXPECT_TRUE(saved.Empty());

        mem2_ptr->Put(kAsgPingGpa, AddressSpacePing{.metadata = kAsgCmdGetBuffer});
        dev2.Write(kAsRegPing, asg_handle);
        EXPECT_EQ(mem2_ptr->Get<AddressSpacePing>(kAsgPingGpa).size, kAsgBufferSize);
    }
}

// ============================================================================
// kMedia subdevice: host video decoding driven exactly as the guest's
// GoldfishMediaTransport / C2 decoders do it (MMIO registers + ping block +
// BAR 1 shared region).
// ============================================================================

constexpr uint32_t kMediaWidth = 64;
constexpr uint32_t kMediaHeight = 64;
constexpr int kMediaFrames = 4;
constexpr size_t kMediaFrameSize = kMediaWidth * kMediaHeight * 3 / 2;
constexpr uint32_t kMediaVersion200 = 200;
constexpr uint32_t kMediaSlot = 5;
constexpr size_t kMediaReturnOffset = 256;
constexpr size_t kMediaInputOffset = 4096;
constexpr size_t kMediaOutputOffset = 4096 + 512 * 1024;
constexpr int32_t kNoColorBuffer = -1;
constexpr uint32_t kMediaColorBuffer = 7;
constexpr uint64_t kMediaRegionSize = media::MediaCodecCore::kRegionSize;

uint64_t Fnv1a64(const uint8_t* data, size_t size) {
    uint64_t hash = 0xcbf29ce484222325ULL;
    for (size_t i = 0; i < size; ++i) {
        hash ^= data[i];
        hash *= 0x100000001b3ULL;
    }
    return hash;
}

// The H.264 clip from //emulator/plugin/media:testdata split into Annex-B NAL
// units (start code included), which is how the guest C2 decoder sends it.
std::vector<std::vector<uint8_t>> LoadH264Nalus() {
    const std::vector<uint8_t> stream =
            goldfish::media::testing::LoadTestDataFile("test_64x64_4f.h264");
    std::vector<std::vector<uint8_t>> nalus = goldfish::media::testing::SplitAnnexBNalus(stream);
    EXPECT_GT(nalus.size(), 4U);
    return nalus;
}

struct MediaFrame {
    uint32_t width = 0;
    uint32_t height = 0;
    uint64_t pts = 0;
    uint64_t checksum = 0;
};

// One device plus the guest-side bookkeeping of GoldfishMediaTransportImpl:
// the region block, the handle and its ping block.
class MediaDevice {
  public:
    static constexpr uint64_t kPingGpa = 0x1000;

    MediaDevice() {
        auto mem = std::make_unique<FakeGuestMemory>(0x10000);
        mem_ = mem.get();
        dev_ = std::make_unique<GoldfishAddressSpaceDevice>(
                std::move(mem), std::make_unique<FakeBar1Mapper>(bar1_state_), [](bool /*high*/) {},
                gpu_);
    }

    GoldfishAddressSpaceDevice& Dev() { return *dev_; }
    FakeGuestMemory& Mem() { return *mem_; }
    FakeBar1State& Bar1State() { return *bar1_state_; }
    std::shared_ptr<FakeBar1State> Bar1StatePtr() const { return bar1_state_; }
    TestGoldfishGpu& Gpu() { return gpu_; }
    uint32_t Handle() const { return handle_; }
    uint64_t BlockOffset() const { return block_offset_; }
    uint64_t RegionGpa() const { return bar1_state_->guest_phys_base + block_offset_; }

    // GoldfishAddressSpaceBlockProvider: one block of kRegionSize bytes.
    void AllocateRegionBlock(uint64_t size = kMediaRegionSize) {
        dev_->Write(kAsRegBlockSizeLow, static_cast<uint32_t>(size));
        dev_->Write(kAsRegBlockSizeHigh, static_cast<uint32_t>(size >> 32));
        dev_->Write(kAsRegCommand, kAsCmdAllocateBlock);
        ASSERT_EQ(dev_->Read(kAsRegStatus), kAsStatusOk);
        block_offset_ = (static_cast<uint64_t>(dev_->Read(kAsRegBlockOffsetHigh)) << 32) |
                        dev_->Read(kAsRegBlockOffsetLow);
    }

    void GenHandle() {
        dev_->Write(kAsRegCommand, kAsCmdGenHandle);
        ASSERT_EQ(dev_->Read(kAsRegStatus), kAsStatusOk);
        handle_ = dev_->Read(kAsRegHandle);
        ASSERT_NE(handle_, 0U);
        dev_->Write(kAsRegPingInfoAddrLow, static_cast<uint32_t>(kPingGpa));
        dev_->Write(kAsRegPingInfoAddrHigh, 0);
        dev_->Write(kAsRegCommand, kAsCmdTellPingInfoAddr);
        ASSERT_EQ(dev_->Read(kAsRegStatus), kAsStatusOk);
    }

    // The creating ping: metadata = kMedia, offset = the region's guest address.
    uint32_t OpenMedia(uint64_t offset) {
        AddressSpacePing ping{};
        ping.metadata = static_cast<uint64_t>(AddressSpaceSubdeviceType::kMedia);
        ping.offset = offset;
        mem_->Put(kPingGpa, ping);
        dev_->Write(kAsRegPing, handle_);
        return dev_->Read(kAsRegStatus);
    }

    void DestroyHandle() {
        dev_->Write(kAsRegHandle, handle_);
        dev_->Write(kAsRegCommand, kAsCmdDestroyHandle);
        ASSERT_EQ(dev_->Read(kAsRegStatus), kAsStatusOk);
    }

    // After LoadState(): the guest keeps its block offset and handle.
    void Adopt(uint64_t block_offset, uint32_t handle) {
        block_offset_ = block_offset;
        handle_ = handle;
    }

    // What the guest sees through its mmap of BAR 1.
    uint8_t* Region() {
        auto it = bar1_state_->mappings.find(block_offset_);
        if (it == bar1_state_->mappings.end()) {
            return nullptr;
        }
        return static_cast<uint8_t*>(it->second.hva);
    }

  private:
    FakeGuestMemory* mem_ = nullptr;
    std::shared_ptr<FakeBar1State> bar1_state_ = std::make_shared<FakeBar1State>();
    TestGoldfishGpu gpu_;
    std::unique_ptr<GoldfishAddressSpaceDevice> dev_;
    uint64_t block_offset_ = 0;
    uint32_t handle_ = 0;
};

// Writes the H.264 parameter blocks of goldfish_media_utils / C2GoldfishAvcDec
// into the slot and pings through the device's MMIO path.
class H264Guest {
  public:
    explicit H264Guest(MediaDevice* device) : device_(device) {}

    // After a snapshot load the same guest continues against the new device.
    void SetDevice(MediaDevice* device) { device_ = device; }

    void InitContext() {
        ClearParams();
        WriteParam<uint32_t>(0, kMediaVersion200);
        WriteParam<uint32_t>(8, kMediaWidth);
        WriteParam<uint32_t>(16, kMediaHeight);
        WriteParam<uint32_t>(24, kMediaWidth);
        WriteParam<uint32_t>(32, kMediaHeight);
        WriteParam<uint8_t>(40, 0);  // YUV420P
        Ping(media::MediaOperation::InitContext);
        id_ = ReadReturn<uint64_t>(0);
        ASSERT_NE(id_, 0U);
    }

    void DecodeImage(const std::vector<uint8_t>& nalu, uint64_t pts) {
        ASSERT_LE(nalu.size(), kMediaOutputOffset - kMediaInputOffset);
        std::memcpy(Slot() + kMediaInputOffset, nalu.data(), nalu.size());
        DecodeImageAt(kMediaInputOffset, nalu.size(), pts);
        EXPECT_EQ(ReadReturn<uint64_t>(0), nalu.size());
        EXPECT_EQ(ReadReturn<int32_t>(8), 0);
    }

    // DecodeImage with a raw (possibly hostile) slot-relative data offset and
    // size; the caller inspects the return block via DecodeImageResult().
    void DecodeImageAt(uint64_t data_offset, uint64_t size, uint64_t pts) {
        ClearParams();
        WriteParam<uint64_t>(0, id_);
        WriteParam<uint64_t>(8, data_offset);
        WriteParam<uint64_t>(16, size);
        WriteParam<uint64_t>(24, pts);
        Ping(media::MediaOperation::DecodeImage);
    }

    // Consumed bytes and error code of the last DecodeImage.
    std::pair<uint64_t, int32_t> DecodeImageResult() {
        return {ReadReturn<uint64_t>(0), ReadReturn<int32_t>(8)};
    }

    bool GetImage(int32_t color_buffer, MediaFrame* frame) {
        std::memset(Slot() + kMediaOutputOffset, 0, kMediaFrameSize);
        return GetImageAt(kMediaOutputOffset, color_buffer, frame);
    }

    // GetImage with a raw (possibly hostile) slot-relative output offset.
    bool GetImageAt(uint64_t output_offset, int32_t color_buffer, MediaFrame* frame) {
        ClearParams();
        WriteParam<uint64_t>(0, id_);
        WriteParam<uint64_t>(8, output_offset);
        WriteParam<int32_t>(16, color_buffer);
        Ping(media::MediaOperation::GetImage);
        const int32_t err = ReadReturn<int32_t>(0);
        if (err < 0) {
            EXPECT_EQ(err, -1);  // Err::NoDecodedFrame
            return false;
        }
        frame->width = ReadReturn<uint32_t>(8);
        frame->height = ReadReturn<uint32_t>(16);
        frame->pts = ReadReturn<uint64_t>(24);
        EXPECT_EQ(static_cast<size_t>(err), kMediaFrameSize);
        EXPECT_LE(output_offset, Capacity() - kMediaFrameSize);
        frame->checksum = Fnv1a64(Slot() + output_offset, kMediaFrameSize);
        return true;
    }

    // Bytes addressable from the slot base to the end of the mapped region.
    static constexpr uint64_t Capacity() {
        return kMediaRegionSize - (static_cast<uint64_t>(kMediaSlot) << 20);
    }

    std::vector<MediaFrame> DrainFrames(int32_t color_buffer) {
        std::vector<MediaFrame> frames;
        MediaFrame frame;
        while (GetImage(color_buffer, &frame)) {
            frames.push_back(frame);
            frame = MediaFrame{};
        }
        return frames;
    }

    void Flush() {
        ClearParams();
        WriteParam<uint64_t>(0, id_);
        Ping(media::MediaOperation::Flush);
    }

    void DestroyContext() {
        ClearParams();
        WriteParam<uint64_t>(0, id_);
        Ping(media::MediaOperation::DestroyContext);
    }

    // Feeds NAL units [begin, end), collecting the frames available after each.
    void Feed(const std::vector<std::vector<uint8_t>>& nalus, size_t begin, size_t end,
              int32_t color_buffer, std::vector<MediaFrame>* frames) {
        for (size_t i = begin; i < end; ++i) {
            DecodeImage(nalus[i], 1000 * (i + 1));
            for (const MediaFrame& f : DrainFrames(color_buffer)) {
                frames->push_back(f);
            }
        }
    }

    // Whole clip; `color_buffer` < 0 is guest CPU rendering, otherwise the
    // host uploads to that ColorBuffer and leaves the output area untouched.
    std::vector<MediaFrame> DecodeClip(const std::vector<std::vector<uint8_t>>& nalus,
                                       int32_t color_buffer) {
        InitContext();
        std::vector<MediaFrame> frames;
        Feed(nalus, 0, nalus.size(), color_buffer, &frames);
        Flush();
        for (const MediaFrame& f : DrainFrames(color_buffer)) {
            frames.push_back(f);
        }
        DestroyContext();
        return frames;
    }

  private:
    uint8_t* Slot() {
        uint8_t* region = device_->Region();
        EXPECT_NE(region, nullptr) << "media region is not mapped";
        return region + (static_cast<size_t>(kMediaSlot) << 20);
    }

    void ClearParams() { std::memset(Slot(), 0, kMediaInputOffset); }

    template <class T>
    void WriteParam(size_t offset, T value) {
        std::memcpy(Slot() + offset, &value, sizeof(value));
    }

    template <class T>
    T ReadReturn(size_t offset) {
        T value;
        std::memcpy(&value, Slot() + kMediaReturnOffset + offset, sizeof(value));
        return value;
    }

    void Ping(media::MediaOperation op) {
        const uint64_t metadata = (static_cast<uint64_t>(media::MediaCodecType::H264Codec) << 56) |
                                  (static_cast<uint64_t>(kMediaSlot) << 8) |
                                  static_cast<uint64_t>(op);
        AddressSpacePing ping{};
        ping.metadata = metadata;
        device_->Mem().Put(MediaDevice::kPingGpa, ping);
        device_->Dev().Write(kAsRegPing, device_->Handle());
        ASSERT_EQ(device_->Dev().Read(kAsRegStatus), kAsStatusOk);
        // Results travel through the shared region; the ping block is echoed back.
        EXPECT_EQ(device_->Mem().Get<AddressSpacePing>(MediaDevice::kPingGpa).metadata, metadata);
    }

    MediaDevice* device_;
    uint64_t id_ = 0;
};

TEST(GoldfishAddressSpaceTest, MediaSubdeviceRejectsRegionOutsideGuestBlock) {
    MediaDevice md;
    md.GenHandle();

    // No guest block allocated at all.
    EXPECT_EQ(md.OpenMedia(md.Bar1State().guest_phys_base), kAsErrnoEinval);
    EXPECT_TRUE(md.Bar1State().mappings.empty());

    // A block that is too small for the 32 MiB + 4 KiB region.
    md.AllocateRegionBlock(0x8000);
    EXPECT_EQ(md.OpenMedia(md.RegionGpa()), kAsErrnoEinval);
    EXPECT_TRUE(md.Bar1State().mappings.empty());

    // A misaligned offset inside a large enough block.
    MediaDevice md2;
    md2.GenHandle();
    md2.AllocateRegionBlock();
    EXPECT_EQ(md2.OpenMedia(md2.RegionGpa() + 16), kAsErrnoEinval);
    // Beyond BAR 1.
    EXPECT_EQ(md2.OpenMedia(md2.Bar1State().guest_phys_base + md2.Bar1State().bar1_size),
              kAsErrnoEinval);
    EXPECT_TRUE(md2.Bar1State().mappings.empty());

    // The handle stays usable: the failed creation left no subdevice behind.
    EXPECT_EQ(md2.OpenMedia(md2.RegionGpa()), kAsStatusOk);
    ASSERT_TRUE(md2.Bar1State().mappings.contains(md2.BlockOffset()));
    EXPECT_EQ(md2.Bar1State().mappings[md2.BlockOffset()].size, kMediaRegionSize);
    EXPECT_EQ(md2.Mem().Get<AddressSpacePing>(MediaDevice::kPingGpa).metadata,
              static_cast<uint64_t>(AddressSpaceSubdeviceType::kMedia));
    // The region is mapped where the GPU's DMA resolver finds it too.
    EXPECT_EQ(md2.Gpu().resolve_dma_cb(md2.RegionGpa()), md2.Region());
}

TEST(GoldfishAddressSpaceTest, MediaSubdeviceDecodesH264ToGuestAndToGpu) {
    const std::vector<std::vector<uint8_t>> nalus = LoadH264Nalus();

    MediaDevice md;
    md.AllocateRegionBlock();
    md.GenHandle();
    ASSERT_EQ(md.OpenMedia(md.RegionGpa()), kAsStatusOk);
    H264Guest guest(&md);

    // (i) hostColorBufferId = -1: frames land in the slot's output area.
    const std::vector<MediaFrame> cpu_frames = guest.DecodeClip(nalus, kNoColorBuffer);
    ASSERT_EQ(cpu_frames.size(), static_cast<size_t>(kMediaFrames));
    for (int i = 0; i < kMediaFrames; ++i) {
        EXPECT_EQ(cpu_frames[i].width, kMediaWidth);
        EXPECT_EQ(cpu_frames[i].height, kMediaHeight);
        EXPECT_NE(cpu_frames[i].pts, 0U);
    }
    EXPECT_NE(cpu_frames[0].checksum, cpu_frames[1].checksum);
    EXPECT_TRUE(md.Gpu().yuv_uploads.empty());

    // (ii) hostColorBufferId = 7: the frames go to the GPU, same pixels.
    const std::vector<MediaFrame> gpu_frames = guest.DecodeClip(nalus, kMediaColorBuffer);
    ASSERT_EQ(gpu_frames.size(), static_cast<size_t>(kMediaFrames));
    ASSERT_EQ(md.Gpu().yuv_uploads.size(), static_cast<size_t>(kMediaFrames));
    for (int i = 0; i < kMediaFrames; ++i) {
        const FakeGoldfishGpu::YuvUpload& u = md.Gpu().yuv_uploads[i];
        EXPECT_EQ(u.handle, kMediaColorBuffer);
        EXPECT_EQ(u.width, kMediaWidth);
        EXPECT_EQ(u.height, kMediaHeight);
        EXPECT_EQ(u.checksum, cpu_frames[i].checksum) << "frame " << i;
        EXPECT_EQ(u.aspects.primaries, 4U);
        EXPECT_EQ(gpu_frames[i].pts, cpu_frames[i].pts);
        // Nothing was copied to the output area.
        EXPECT_NE(gpu_frames[i].checksum, cpu_frames[i].checksum) << "frame " << i;
    }

    // With no renderer (-gpu off) the upload fails. The guest renders from
    // the color buffer in this mode and would not look at a copy in its
    // output area, so the host reports "no frame" instead of pretending the
    // frame was delivered; the decoder stays usable.
    md.Gpu().yuv_upload_status = absl::FailedPreconditionError("renderer not started");
    const size_t uploads_before = md.Gpu().yuv_uploads.size();
    EXPECT_TRUE(guest.DecodeClip(nalus, kMediaColorBuffer).empty());
    EXPECT_EQ(md.Gpu().yuv_uploads.size(), uploads_before + kMediaFrames);
    md.Gpu().yuv_upload_status = absl::OkStatus();
    const std::vector<MediaFrame> after = guest.DecodeClip(nalus, kNoColorBuffer);
    ASSERT_EQ(after.size(), static_cast<size_t>(kMediaFrames));
    for (int i = 0; i < kMediaFrames; ++i) {
        EXPECT_EQ(after[i].checksum, cpu_frames[i].checksum) << "frame " << i;
    }
}

// Through the MMIO path, a hostile DecodeImage / GetImage offset in the
// parameter block never makes the host touch memory outside the mapped
// region (ASAN guards it): the request fails and decoding continues.
TEST(GoldfishAddressSpaceTest, MediaSubdeviceBoundsGuestOffsetsToRegion) {
    const std::vector<std::vector<uint8_t>> nalus = LoadH264Nalus();
    constexpr uint64_t kCapacity = H264Guest::Capacity();

    MediaDevice md;
    md.AllocateRegionBlock();
    md.GenHandle();
    ASSERT_EQ(md.OpenMedia(md.RegionGpa()), kAsStatusOk);
    H264Guest guest(&md);
    const std::vector<MediaFrame> reference = guest.DecodeClip(nalus, kNoColorBuffer);
    ASSERT_EQ(reference.size(), static_cast<size_t>(kMediaFrames));
    guest.InitContext();

    // DecodeImage reaching past the region: nothing consumed, error reported.
    guest.DecodeImageAt(kCapacity + 1, nalus[0].size(), /*pts=*/1);
    EXPECT_EQ(guest.DecodeImageResult(), std::make_pair(uint64_t{0}, int32_t{-4}));
    guest.DecodeImageAt(kMediaInputOffset, kCapacity, /*pts=*/1);
    EXPECT_EQ(guest.DecodeImageResult(), std::make_pair(uint64_t{0}, int32_t{-4}));
    guest.DecodeImageAt(std::numeric_limits<uint64_t>::max() - 8, 64, /*pts=*/1);
    EXPECT_EQ(guest.DecodeImageResult(), std::make_pair(uint64_t{0}, int32_t{-4}));

    // Decode the clip without fetching, then ask for the frames at offsets
    // they do not fit behind: each such request is refused and drops a frame.
    for (size_t i = 0; i < nalus.size(); ++i) {
        guest.DecodeImage(nalus[i], 1000 * (i + 1));
    }
    guest.Flush();
    MediaFrame frame;
    EXPECT_FALSE(guest.GetImageAt(kCapacity - kMediaFrameSize + 1, kNoColorBuffer, &frame));
    EXPECT_FALSE(guest.GetImageAt(std::numeric_limits<uint64_t>::max(), kNoColorBuffer, &frame));
    // A frame ending exactly at the region's end is delivered.
    ASSERT_TRUE(guest.GetImageAt(kCapacity - kMediaFrameSize, kNoColorBuffer, &frame));
    EXPECT_EQ(frame.pts, reference[2].pts);
    EXPECT_EQ(frame.checksum, reference[2].checksum);
    EXPECT_EQ(guest.DrainFrames(kNoColorBuffer).size(), 1U);
    guest.DestroyContext();

    // The decoder still works.
    const std::vector<MediaFrame> frames = guest.DecodeClip(nalus, kNoColorBuffer);
    ASSERT_EQ(frames.size(), static_cast<size_t>(kMediaFrames));
    EXPECT_EQ(frames[0].checksum, reference[0].checksum);
}

TEST(GoldfishAddressSpaceTest, MediaSubdeviceSnapshotResumesDecodingMidClip) {
    const std::vector<std::vector<uint8_t>> nalus = LoadH264Nalus();

    std::vector<MediaFrame> reference;
    {
        MediaDevice md;
        md.AllocateRegionBlock();
        md.GenHandle();
        ASSERT_EQ(md.OpenMedia(md.RegionGpa()), kAsStatusOk);
        reference = H264Guest(&md).DecodeClip(nalus, kNoColorBuffer);
    }
    ASSERT_EQ(reference.size(), static_cast<size_t>(kMediaFrames));

    auto md1 = std::make_unique<MediaDevice>();
    md1->AllocateRegionBlock();
    md1->GenHandle();
    ASSERT_EQ(md1->OpenMedia(md1->RegionGpa()), kAsStatusOk);
    H264Guest guest(md1.get());
    guest.InitContext();

    std::vector<MediaFrame> frames;
    size_t next = 0;
    while (frames.size() < 2 && next < nalus.size()) {
        guest.Feed(nalus, next, next + 1, kNoColorBuffer, &frames);
        ++next;
    }
    ASSERT_EQ(frames.size(), 2U);
    // A guest-visible marker in the region must survive the round trip too.
    md1->Region()[kMediaRegionSize - 1] = 0xA5;

    const uint64_t block_offset = md1->BlockOffset();
    const uint32_t handle = md1->Handle();
    archive::DequeArchive saved;
    md1->Dev().SaveState(saved);
    ASSERT_GT(saved.storage.size(), kMediaRegionSize);
    EXPECT_EQ(md1->Gpu().gpu_snapshot_calls, 0);
    md1.reset();

    MediaDevice md2;
    ASSERT_OK(md2.Dev().LoadState(saved));
    EXPECT_TRUE(saved.Empty());
    EXPECT_EQ(md2.Gpu().gpu_snapshot_calls, 0);
    md2.Adopt(block_offset, handle);
    // The region mapping came back at the same BAR 1 offset with its bytes.
    ASSERT_TRUE(md2.Bar1State().mappings.contains(block_offset));
    EXPECT_EQ(md2.Bar1State().mappings[block_offset].size, kMediaRegionSize);
    ASSERT_NE(md2.Region(), nullptr);
    EXPECT_EQ(md2.Region()[kMediaRegionSize - 1], 0xA5);
    EXPECT_EQ(md2.Gpu().resolve_dma_cb(md2.RegionGpa()), md2.Region());

    // The decoder context survived: the remaining NAL units decode against it
    // and the frames match a straight decode.
    guest.SetDevice(&md2);
    guest.Feed(nalus, next, nalus.size(), kNoColorBuffer, &frames);
    guest.Flush();
    for (const MediaFrame& f : guest.DrainFrames(kNoColorBuffer)) {
        frames.push_back(f);
    }
    guest.DestroyContext();
    ASSERT_EQ(frames.size(), static_cast<size_t>(kMediaFrames));
    for (int i = 0; i < kMediaFrames; ++i) {
        EXPECT_EQ(frames[i].checksum, reference[i].checksum) << "frame " << i;
        EXPECT_EQ(frames[i].pts, reference[i].pts) << "frame " << i;
    }

    // A second save of the restored device round-trips as well (no state is
    // lost by the load itself).
    archive::DequeArchive saved2;
    md2.Dev().SaveState(saved2);
    MediaDevice md3;
    ASSERT_OK(md3.Dev().LoadState(saved2));
    EXPECT_TRUE(saved2.Empty());
}

// Truncated or corrupt media records are rejected as DATA_LOSS and leave the
// device in its reset state, after which the full snapshot still loads. The
// 32 MiB region makes a byte-by-byte scan too slow, so the header, the start
// of the region, the region/decoder boundary and the tail are probed.
TEST(GoldfishAddressSpaceTest, MediaSubdeviceLoadRejectsTruncatedSnapshot) {
    const std::vector<std::vector<uint8_t>> nalus = LoadH264Nalus();
    archive::DequeArchive saved;
    {
        MediaDevice md;
        md.AllocateRegionBlock();
        md.GenHandle();
        ASSERT_EQ(md.OpenMedia(md.RegionGpa()), kAsStatusOk);
        H264Guest guest(&md);
        guest.InitContext();
        std::vector<MediaFrame> frames;
        guest.Feed(nalus, 0, 4, kNoColorBuffer, &frames);
        md.Dev().SaveState(saved);
    }
    const std::vector<uint8_t> bytes(saved.storage.begin(), saved.storage.end());
    ASSERT_GT(bytes.size(), kMediaRegionSize + 256);

    std::vector<size_t> probes;
    for (size_t n = 0; n < 160; ++n) {
        probes.push_back(n);
    }
    for (size_t n = bytes.size() - kMediaRegionSize - 64; n < bytes.size() - kMediaRegionSize + 64;
         ++n) {
        probes.push_back(n);
    }
    for (size_t n = bytes.size() - 200; n < bytes.size(); ++n) {
        probes.push_back(n);
    }
    MediaDevice target;
    for (const size_t n : probes) {
        SliceReader prefix(bytes.data(), n);
        const absl::Status st = target.Dev().LoadState(prefix);
        ASSERT_THAT(st, StatusIs(absl::StatusCode::kDataLoss)) << "prefix of " << n << " bytes";
        EXPECT_TRUE(target.Bar1State().mappings.empty()) << "prefix of " << n << " bytes";
    }
    archive::DequeArchive full = saved;
    ASSERT_OK(target.Dev().LoadState(full));
    EXPECT_TRUE(full.Empty());
    EXPECT_EQ(target.Bar1State().mappings.size(), 1U);
}

TEST(GoldfishAddressSpaceTest, MediaSubdeviceTeardownUnmapsRegionAfterRcu) {
    MediaDevice md;
    md.Bar1State().defer_rcu = true;
    md.AllocateRegionBlock();
    md.GenHandle();
    ASSERT_EQ(md.OpenMedia(md.RegionGpa()), kAsStatusOk);
    ASSERT_TRUE(md.Bar1State().mappings.contains(md.BlockOffset()));

    // Guest close -> DestroyHandle: the BAR 1 subregion goes away at once, the
    // host buffer only once RCU retired it (a vCPU may still be in the window).
    md.DestroyHandle();
    EXPECT_FALSE(md.Bar1State().mappings.contains(md.BlockOffset()));
    EXPECT_EQ(md.Gpu().resolve_dma_cb(md.RegionGpa()), nullptr);
    ASSERT_EQ(md.Bar1State().deferred_retire_cbs.size(), 1U);
    md.Bar1State().FlushRcu();

    // A ping on the destroyed handle is -EINVAL, not a crash.
    AddressSpacePing ping{};
    ping.metadata = static_cast<uint64_t>(media::MediaCodecType::H264Codec) << 56;
    md.Mem().Put(MediaDevice::kPingGpa, ping);
    md.Dev().Write(kAsRegPing, md.Handle());
    EXPECT_EQ(md.Dev().Read(kAsRegStatus), kAsErrnoEinval);

    // Device destruction tears down a live media subdevice the same way.
    auto md2 = std::make_unique<MediaDevice>();
    md2->Bar1State().defer_rcu = true;
    md2->AllocateRegionBlock();
    md2->GenHandle();
    ASSERT_EQ(md2->OpenMedia(md2->RegionGpa()), kAsStatusOk);
    const uint64_t block2 = md2->BlockOffset();
    // Keep the bar1 state alive past the device: MediaDevice owns it through a shared_ptr that
    // the FakeBar1Mapper also holds, so grab our own reference first.
    std::shared_ptr<FakeBar1State> keep = md2->Bar1StatePtr();
    md2.reset();
    EXPECT_FALSE(keep->mappings.contains(block2));
    ASSERT_EQ(keep->deferred_retire_cbs.size(), 1U);
    keep->FlushRcu();
}

TEST(GoldfishAddressSpaceTest, DeallocateBlockRejectsLiveMediaSubdeviceMapping) {
    MediaDevice md;
    md.AllocateRegionBlock();
    md.GenHandle();
    ASSERT_EQ(md.OpenMedia(md.RegionGpa()), kAsStatusOk);
    ASSERT_TRUE(md.Bar1State().mappings.contains(md.BlockOffset()));

    // Deallocating the BAR 1 guest block while MediaSubdevice maps inside it
    // must fail with EINVAL and keep both the mapping and block intact.
    md.Dev().Write(kAsRegBlockOffsetLow, static_cast<uint32_t>(md.BlockOffset()));
    md.Dev().Write(kAsRegBlockOffsetHigh, static_cast<uint32_t>(md.BlockOffset() >> 32));
    md.Dev().Write(kAsRegCommand, kAsCmdDeallocateBlock);
    EXPECT_EQ(md.Dev().Read(kAsRegStatus), kAsErrnoEinval);
    EXPECT_TRUE(md.Bar1State().mappings.contains(md.BlockOffset()));

    // Once the MediaSubdevice handle is closed, deallocating the block succeeds.
    md.DestroyHandle();
    EXPECT_FALSE(md.Bar1State().mappings.contains(md.BlockOffset()));
    md.Dev().Write(kAsRegBlockOffsetLow, static_cast<uint32_t>(md.BlockOffset()));
    md.Dev().Write(kAsRegBlockOffsetHigh, static_cast<uint32_t>(md.BlockOffset() >> 32));
    md.Dev().Write(kAsRegCommand, kAsCmdDeallocateBlock);
    EXPECT_EQ(md.Dev().Read(kAsRegStatus), kAsStatusOk);
}

class SignalGate {
  public:
    void Signal() {
        {
            std::lock_guard<std::mutex> lock(mu_);
            signaled_ = true;
        }
        cv_.notify_all();
    }

    bool Wait() {
        std::unique_lock<std::mutex> lock(mu_);
        return cv_.wait_for(lock, std::chrono::seconds(10), [this] { return signaled_; });
    }

  private:
    std::mutex mu_;
    std::condition_variable cv_;
    bool signaled_ = false;
};

// Reproduces the legacy GoldfishGpu lock order (`gpu_mu` / FrameBuffer::m_lock
// -> QEMU BQL): a vCPU MMIO thread enters ExecutePing holding `bql_mu` and
// uploads a decoded YUV frame (`UploadYuv420Frame`, acquiring `gpu_mu`), while
// a concurrent gfxstream render thread holds `gpu_mu` and calls
// MapUserMemory/UnmapUserMemory (`RunUnderBql`, acquiring `bql_mu`). Without
// `RunWithoutBql` in ExecutePing this deterministically deadlocks; with it,
// both threads and a subsequent BQL-held snapshot SaveState/LoadState complete
// without deadlock or Abseil Mutex cycle violations.
TEST(GoldfishAddressSpaceTest, MediaSubdeviceUploadDropsBqlPreventingRenderThreadDeadlock) {
    const std::vector<std::vector<uint8_t>> nalus = LoadH264Nalus();

    MediaDevice md;
    md.AllocateRegionBlock();
    // Allocate a separate 16 KiB guest block for the render thread's host-visible
    // Vulkan user-memory mapping.
    md.Dev().Write(kAsRegBlockSizeLow, 0x4000U);
    md.Dev().Write(kAsRegBlockSizeHigh, 0U);
    md.Dev().Write(kAsRegCommand, kAsCmdAllocateBlock);
    ASSERT_EQ(md.Dev().Read(kAsRegStatus), kAsStatusOk);
    const uint64_t vk_block_offset =
            (static_cast<uint64_t>(md.Dev().Read(kAsRegBlockOffsetHigh)) << 32) |
            md.Dev().Read(kAsRegBlockOffsetLow);
    const uint64_t vk_gpa = md.Bar1State().guest_phys_base + vk_block_offset;

    md.GenHandle();
    ASSERT_EQ(md.OpenMedia(md.RegionGpa()), kAsStatusOk);
    H264Guest guest(&md);
    md.Bar1State().RunUnderBql([&] {
        guest.InitContext();
        for (size_t i = 0; i < nalus.size(); ++i) {
            guest.DecodeImage(nalus[i], 1000ULL * static_cast<uint64_t>(i + 1));
        }
        guest.Flush();
    });

    md.Gpu().lock_gpu_on_upload = true;
    SignalGate render_holds_gpu_mu;
    SignalGate upload_entered;
    SignalGate vcpu_done;
    SignalGate render_done;

    md.Gpu().on_before_yuv_upload = [&]() {
        EXPECT_FALSE(md.Bar1State().IsBqlLockedByCurrentThread())
                << "UploadYuv420Frame must never be called with the QEMU BQL held";
        upload_entered.Signal();
    };

    alignas(4096) uint8_t vk_host_buf[4096]{};
    std::thread render_thread([&]() {
        {
            absl::MutexLock gpu_lock(&md.Gpu().gpu_mu);
            render_holds_gpu_mu.Signal();
            EXPECT_TRUE(upload_entered.Wait()) << "vCPU thread never reached UploadYuv420Frame";
            // Acquire `bql_mu` while holding `gpu_mu` (gfxstream render-thread lock order).
            EXPECT_TRUE(md.Gpu().map_user_memory_cb(vk_gpa, vk_host_buf, sizeof(vk_host_buf)));
            EXPECT_EQ(md.Gpu().resolve_dma_cb(vk_gpa), vk_host_buf);
            EXPECT_TRUE(md.Gpu().unmap_user_memory_cb(vk_gpa, sizeof(vk_host_buf)));
        }
        render_done.Signal();
    });

    ASSERT_TRUE(render_holds_gpu_mu.Wait());
    MediaFrame frame{};
    bool got_frame = false;
    std::thread vcpu_thread([&]() {
        md.Bar1State().RunUnderBql([&] {
            ASSERT_TRUE(md.Bar1State().IsBqlLockedByCurrentThread());
            got_frame = guest.GetImage(kMediaColorBuffer, &frame);
            EXPECT_TRUE(md.Bar1State().IsBqlLockedByCurrentThread());
        });
        vcpu_done.Signal();
    });

    EXPECT_TRUE(render_done.Wait()) << "render thread deadlocked waiting for BQL";
    EXPECT_TRUE(vcpu_done.Wait()) << "vCPU thread deadlocked waiting for gpu_mu / BQL";
    render_thread.join();
    vcpu_thread.join();
    md.Gpu().on_before_yuv_upload = nullptr;

    EXPECT_TRUE(got_frame);
    EXPECT_EQ(md.Gpu().yuv_uploads.size(), 1U);

    // Verify BQL-held SaveState / LoadState also preserves strict lock order
    // (no `bql_mu -> ping_mu_ -> gpu_mu -> bql_mu` cycle).
    archive::DequeArchive saved;
    md.Bar1State().RunUnderBql([&] { md.Dev().SaveState(saved); });
    ASSERT_FALSE(saved.Empty());

    MediaDevice md_restored;
    md_restored.Bar1State().RunUnderBql([&] { ASSERT_OK(md_restored.Dev().LoadState(saved)); });
    EXPECT_TRUE(saved.Empty());
}

// While vCPU 1 has dropped the BQL inside an in-flight MediaSubdevice::Ping(),
// a concurrent vCPU 2 must:
// 1. still be prevented from deallocating the backing guest block before
//    DestroyHandle (`HasMappingInRange` returns true);
// 2. safely execute DestroyHandle + RCU retirement + DeallocateBlock + BAR 1
//    slot reuse without freeing the pinned host buffer out from under vCPU 1's
//    in-flight Ping() or letting vCPU 1 clobber the closed handle on exit.
TEST(GoldfishAddressSpaceTest,
     MediaSubdeviceConcurrentDestroyHandleAndDeallocateBlockDuringInFlightPing) {
    const std::vector<std::vector<uint8_t>> nalus = LoadH264Nalus();

    MediaDevice md;
    md.Bar1State().defer_rcu = true;
    md.AllocateRegionBlock();
    md.GenHandle();
    ASSERT_EQ(md.OpenMedia(md.RegionGpa()), kAsStatusOk);
    const uint64_t media_block_offset = md.BlockOffset();
    const uint32_t media_handle = md.Handle();

    H264Guest guest(&md);
    md.Bar1State().RunUnderBql([&] {
        guest.InitContext();
        for (size_t i = 0; i < nalus.size(); ++i) {
            guest.DecodeImage(nalus[i], 1000ULL * static_cast<uint64_t>(i + 1));
        }
        guest.Flush();
    });

    SignalGate upload_in_flight;
    SignalGate allow_upload_finish;
    SignalGate vcpu1_done;

    md.Gpu().lock_gpu_on_upload = true;
    md.Gpu().on_before_yuv_upload = [&]() {
        EXPECT_FALSE(md.Bar1State().IsBqlLockedByCurrentThread());
        upload_in_flight.Signal();
        EXPECT_TRUE(allow_upload_finish.Wait());
    };

    // Frame GetImage manually into kPingGpa so we can inspect kAsRegStatus and
    // verify the ping block is not clobbered after concurrent handle close.
    constexpr uint64_t kGetImageMetadata =
            (static_cast<uint64_t>(media::MediaCodecType::H264Codec) << 56) |
            (static_cast<uint64_t>(kMediaSlot) << 8) |
            static_cast<uint64_t>(media::MediaOperation::GetImage);
    uint8_t* slot_ptr = md.Region() + (static_cast<size_t>(kMediaSlot) << 20);
    uint64_t decoder_id = 0;
    // Flush left decoder_id in params[0]; read it before clearing the slot header.
    std::memcpy(&decoder_id, slot_ptr, sizeof(decoder_id));
    ASSERT_NE(decoder_id, 0ULL);
    std::memset(slot_ptr, 0, kMediaInputOffset);
    const uint64_t out_off = kMediaOutputOffset;
    const int32_t cb_handle = static_cast<int32_t>(kMediaColorBuffer);
    std::memcpy(slot_ptr + 0, &decoder_id, sizeof(decoder_id));
    std::memcpy(slot_ptr + 8, &out_off, sizeof(out_off));
    std::memcpy(slot_ptr + 16, &cb_handle, sizeof(cb_handle));

    AddressSpacePing initial_ping{};
    initial_ping.metadata = kGetImageMetadata;
    md.Mem().Put(MediaDevice::kPingGpa, initial_ping);

    uint32_t vcpu1_status = kAsStatusOk;
    std::thread vcpu1([&]() {
        md.Bar1State().RunUnderBql([&] {
            md.Dev().Write(kAsRegPing, media_handle);
            vcpu1_status = md.Dev().Read(kAsRegStatus);
        });
        vcpu1_done.Signal();
    });

    ASSERT_TRUE(upload_in_flight.Wait());

    alignas(4096) uint8_t reused_host_buf[4096];
    std::memset(reused_host_buf, 0xCC, sizeof(reused_host_buf));
    constexpr uint64_t kSentinel = 0xDEADBEEFCAFEBABEULL;

    md.Bar1State().RunUnderBql([&] {
        // 1. DeallocateBlock while handle is still open must fail with EINVAL.
        md.Dev().Write(kAsRegBlockOffsetLow, static_cast<uint32_t>(media_block_offset));
        md.Dev().Write(kAsRegBlockOffsetHigh, static_cast<uint32_t>(media_block_offset >> 32));
        md.Dev().Write(kAsRegCommand, kAsCmdDeallocateBlock);
        EXPECT_EQ(md.Dev().Read(kAsRegStatus), kAsErrnoEinval);

        // 2. DestroyHandle unmaps BAR 1 immediately; RCU retires its reference.
        md.DestroyHandle();
        EXPECT_FALSE(md.Bar1State().mappings.contains(media_block_offset));
        md.Bar1State().FlushRcu();

        // 3. DeallocateBlock now succeeds, and a new block + mapping can reuse
        //    offset 0 while vCPU 1 is still finishing Ping() on its pinned buffer.
        md.Dev().Write(kAsRegBlockOffsetLow, static_cast<uint32_t>(media_block_offset));
        md.Dev().Write(kAsRegBlockOffsetHigh, static_cast<uint32_t>(media_block_offset >> 32));
        md.Dev().Write(kAsRegCommand, kAsCmdDeallocateBlock);
        ASSERT_EQ(md.Dev().Read(kAsRegStatus), kAsStatusOk);

        md.Dev().Write(kAsRegBlockSizeLow, 0x4000U);
        md.Dev().Write(kAsRegBlockSizeHigh, 0U);
        md.Dev().Write(kAsRegCommand, kAsCmdAllocateBlock);
        ASSERT_EQ(md.Dev().Read(kAsRegStatus), kAsStatusOk);
        const uint64_t new_gpa = md.Bar1State().guest_phys_base + media_block_offset;
        ASSERT_TRUE(md.Gpu().map_user_memory_cb(new_gpa, reused_host_buf, sizeof(reused_host_buf)));

        // Overwrite kPingGpa with a sentinel so we verify vCPU 1 does not write
        // a stale ping reply after noticing the handle was destroyed.
        AddressSpacePing sentinel_ping{};
        sentinel_ping.metadata = kSentinel;
        md.Mem().Put(MediaDevice::kPingGpa, sentinel_ping);
    });

    allow_upload_finish.Signal();
    ASSERT_TRUE(vcpu1_done.Wait());
    vcpu1.join();
    md.Gpu().on_before_yuv_upload = nullptr;

    EXPECT_EQ(vcpu1_status, kAsErrnoEinval);
    EXPECT_EQ(md.Mem().Get<AddressSpacePing>(MediaDevice::kPingGpa).metadata, kSentinel);
    for (uint8_t byte : reused_host_buf) {
        ASSERT_EQ(byte, 0xCCU);
    }
}

// Bounded stress test: two vCPU threads ping the same MediaSubdevice on
// distinct slots while a gfxstream render thread concurrently acquires `gpu_mu`
// and maps/unmaps host-visible memory under `bql_mu`.
TEST(GoldfishAddressSpaceTest, MediaSubdeviceConcurrentMultiVcpuPingsAndRenderMappings) {
    const std::vector<std::vector<uint8_t>> nalus = LoadH264Nalus();

    MediaDevice md;
    md.AllocateRegionBlock();
    md.Dev().Write(kAsRegBlockSizeLow, 0x4000U);
    md.Dev().Write(kAsRegBlockSizeHigh, 0U);
    md.Dev().Write(kAsRegCommand, kAsCmdAllocateBlock);
    ASSERT_EQ(md.Dev().Read(kAsRegStatus), kAsStatusOk);
    const uint64_t vk_offset = (static_cast<uint64_t>(md.Dev().Read(kAsRegBlockOffsetHigh)) << 32) |
                               md.Dev().Read(kAsRegBlockOffsetLow);
    const uint64_t vk_gpa = md.Bar1State().guest_phys_base + vk_offset;

    md.GenHandle();
    ASSERT_EQ(md.OpenMedia(md.RegionGpa()), kAsStatusOk);
    md.Gpu().lock_gpu_on_upload = true;

    constexpr uint64_t kPingGpaB = 0x2000;
    md.Dev().Write(kAsRegCommand, kAsCmdGenHandle);
    const uint32_t media_handle_b = md.Dev().Read(kAsRegHandle);
    md.Dev().Write(kAsRegPingInfoAddrLow, static_cast<uint32_t>(kPingGpaB));
    md.Dev().Write(kAsRegPingInfoAddrHigh, 0U);
    md.Dev().Write(kAsRegCommand, kAsCmdTellPingInfoAddr);
    // Allocate a second media region block for handle B so two vCPUs decode &
    // upload concurrently through GoldfishAddressSpaceDevice.
    md.Dev().Write(kAsRegBlockSizeLow, static_cast<uint32_t>(kMediaRegionSize));
    md.Dev().Write(kAsRegBlockSizeHigh, static_cast<uint32_t>(kMediaRegionSize >> 32));
    md.Dev().Write(kAsRegCommand, kAsCmdAllocateBlock);
    ASSERT_EQ(md.Dev().Read(kAsRegStatus), kAsStatusOk);
    const uint64_t block_b = (static_cast<uint64_t>(md.Dev().Read(kAsRegBlockOffsetHigh)) << 32) |
                             md.Dev().Read(kAsRegBlockOffsetLow);
    AddressSpacePing open_b{};
    open_b.metadata = static_cast<uint64_t>(AddressSpaceSubdeviceType::kMedia);
    open_b.offset = md.Bar1State().guest_phys_base + block_b;
    md.Mem().Put(kPingGpaB, open_b);
    md.Dev().Write(kAsRegPing, media_handle_b);
    ASSERT_EQ(md.Dev().Read(kAsRegStatus), kAsStatusOk);

    std::atomic<bool> go{false};
    std::atomic<bool> stop_render{false};
    alignas(4096) uint8_t vk_host_buf[4096]{};

    std::thread render_thread([&]() {
        while (!go.load(std::memory_order_acquire)) {
        }
        while (!stop_render.load(std::memory_order_relaxed)) {
            absl::MutexLock gpu_lock(&md.Gpu().gpu_mu);
            ASSERT_TRUE(md.Gpu().map_user_memory_cb(vk_gpa, vk_host_buf, sizeof(vk_host_buf)));
            ASSERT_TRUE(md.Gpu().unmap_user_memory_cb(vk_gpa, sizeof(vk_host_buf)));
        }
    });

    std::thread vcpu_a([&]() {
        while (!go.load(std::memory_order_acquire)) {
        }
        H264Guest guest(&md);
        for (int iter = 0; iter < 5; ++iter) {
            md.Bar1State().RunUnderBql([&] {
                const std::vector<MediaFrame> frames = guest.DecodeClip(nalus, kMediaColorBuffer);
                EXPECT_EQ(frames.size(), static_cast<size_t>(kMediaFrames));
            });
        }
    });

    std::thread vcpu_b([&]() {
        while (!go.load(std::memory_order_acquire)) {
        }
        // Exercise concurrent pings while BQL transitions rapidly across threads.
        for (int iter = 0; iter < 25; ++iter) {
            md.Bar1State().RunUnderBql([&] {
                AddressSpacePing p{};
                p.metadata = (static_cast<uint64_t>(media::MediaCodecType::H264Codec) << 56) |
                             (static_cast<uint64_t>(1U) << 8) |
                             static_cast<uint64_t>(media::MediaOperation::Flush);
                md.Mem().Put(kPingGpaB, p);
                md.Dev().Write(kAsRegPing, media_handle_b);
                EXPECT_EQ(md.Dev().Read(kAsRegStatus), kAsStatusOk);
            });
        }
    });

    go.store(true, std::memory_order_release);
    vcpu_a.join();
    vcpu_b.join();

    // Also contend directly on the same MediaSubdevice handle (`ping_mu_`) from
    // two vCPU threads while the render thread continues mapping under BQL.
    std::atomic<bool> go_same{false};
    auto ping_same_handle = [&](uint32_t slot_idx) {
        while (!go_same.load(std::memory_order_acquire)) {
        }
        for (int iter = 0; iter < 25; ++iter) {
            md.Bar1State().RunUnderBql([&] {
                AddressSpacePing p{};
                p.metadata = (static_cast<uint64_t>(media::MediaCodecType::H264Codec) << 56) |
                             (static_cast<uint64_t>(slot_idx) << 8) |
                             static_cast<uint64_t>(media::MediaOperation::Flush);
                md.Mem().Put(MediaDevice::kPingGpa, p);
                md.Dev().Write(kAsRegPing, md.Handle());
                EXPECT_EQ(md.Dev().Read(kAsRegStatus), kAsStatusOk);
            });
        }
    };
    std::thread same_a([&] { ping_same_handle(2U); });
    std::thread same_b([&] { ping_same_handle(3U); });
    go_same.store(true, std::memory_order_release);
    same_a.join();
    same_b.join();

    stop_render.store(true, std::memory_order_relaxed);
    render_thread.join();
    EXPECT_EQ(md.Gpu().yuv_uploads.size(), size_t{5} * static_cast<size_t>(kMediaFrames));
}

TEST(GoldfishAddressSpaceTest, Bar1OffsetValidationAndWriteBoundsOverflowAndContiguousRejection) {
    auto mem = std::make_unique<FakeGuestMemory>(0x10000);
    auto bar1_state = std::make_shared<FakeBar1State>();
    auto bar1 = std::make_unique<FakeBar1Mapper>(bar1_state);
    TestGoldfishGpu gpu;

    GoldfishAddressSpaceDevice dev(std::move(mem), std::move(bar1), [](bool /*high*/) {}, gpu);
    EXPECT_TRUE(gpu.HasBar1Access());

    // Allocate a guest block covering two adjacent 4 KiB mappings plus a gap.
    dev.Write(kAsRegBlockSizeLow, 0x10000);
    dev.Write(kAsRegBlockSizeHigh, 0);
    dev.Write(kAsRegCommand, kAsCmdAllocateBlock);
    ASSERT_EQ(dev.Read(kAsRegStatus), kAsStatusOk);

    alignas(4096) uint8_t buf_a[4096]{};
    alignas(4096) uint8_t buf_b[4096]{};
    alignas(4096) uint8_t buf_c[4096]{};
    const uint64_t base_gpa = bar1_state->guest_phys_base;
    ASSERT_TRUE(gpu.map_user_memory_cb(base_gpa + 0x0000, buf_a, sizeof(buf_a)));
    ASSERT_TRUE(gpu.map_user_memory_cb(base_gpa + 0x1000, buf_b, sizeof(buf_b)));
    ASSERT_TRUE(gpu.map_user_memory_cb(base_gpa + 0x3000, buf_c, sizeof(buf_c)));

    const std::vector<uint8_t> data(4096, 0x5A);

    // Valid exact/interior writes inside mapping A.
    EXPECT_TRUE(gpu.IsBar1MappingValid(0x0000, 4096));
    EXPECT_TRUE(gpu.WriteBar1Mapping(0x0000, data.data(), 4096));
    EXPECT_EQ(buf_a[0], 0x5A);
    EXPECT_EQ(buf_a[4095], 0x5A);

    // Zero-size inside mapping succeeds (even with null src), while unmapped end-of-mapping fails.
    EXPECT_TRUE(gpu.IsBar1MappingValid(0x0000 + 4095, 0));
    EXPECT_TRUE(gpu.WriteBar1Mapping(0x0000 + 4095, nullptr, 0));
    EXPECT_TRUE(gpu.IsBar1MappingValid(0x1000, 0));   // start of contiguous mapping B
    EXPECT_FALSE(gpu.IsBar1MappingValid(0x2000, 0));  // end of B / unmapped hole between B and C
    EXPECT_FALSE(gpu.IsBar1MappingValid(0x4000, 0));  // end of C (unmapped)

    // Null src with non-zero size fails without touching memory.
    EXPECT_FALSE(gpu.WriteBar1Mapping(0x0000, nullptr, 16));

    // Spanning two adjacent mappings [0x0000, 0x1000) and [0x1000, 0x2000) must fail.
    EXPECT_FALSE(gpu.IsBar1MappingValid(0x0000, 4097));
    EXPECT_FALSE(gpu.IsBar1MappingValid(0x0F00, 0x200));
    EXPECT_FALSE(gpu.WriteBar1Mapping(0x0F00, data.data(), 0x200));
    EXPECT_EQ(buf_b[0], 0U);

    // Unmapped hole [0x2000, 0x3000) fails.
    EXPECT_FALSE(gpu.IsBar1MappingValid(0x2000, 1));
    EXPECT_FALSE(gpu.WriteBar1Mapping(0x2000, data.data(), 1));

    // Integer overflow and out-of-window offsets fail cleanly.
    EXPECT_FALSE(gpu.IsBar1MappingValid(std::numeric_limits<uint64_t>::max(), 1));
    EXPECT_FALSE(gpu.IsBar1MappingValid(0, std::numeric_limits<uint64_t>::max()));
    EXPECT_FALSE(gpu.IsBar1MappingValid(bar1_state->bar1_size, 1));
    EXPECT_FALSE(gpu.IsBar1MappingValid(bar1_state->bar1_size - 16, 32));
    EXPECT_FALSE(gpu.WriteBar1Mapping(bar1_state->bar1_size - 16, data.data(), 32));

    // Unmapping A invalidates offset 0 immediately.
    ASSERT_TRUE(gpu.unmap_user_memory_cb(base_gpa + 0x0000, sizeof(buf_a)));
    EXPECT_FALSE(gpu.IsBar1MappingValid(0x0000, 1));
    EXPECT_FALSE(gpu.WriteBar1Mapping(0x0000, data.data(), 1));
}

TEST(GoldfishAddressSpaceTest, SharedSlotsTopDownOffsetAbovePhysBaseWritesCorrectly) {
    auto mem = std::make_unique<FakeGuestMemory>(0x10000);
    FakeGuestMemory* mem_ptr = mem.get();
    auto bar1_state = std::make_shared<FakeBar1State>();
    // Configure guest_phys_base (256 MiB) < bar1_size (1 GiB) so top-down SharedSlots
    // BAR-relative offsets (~1 GiB - 64 KiB) are numerically >= bar1_phys_base.
    bar1_state->bar1_size = 1ULL << 30;
    bar1_state->guest_phys_base = 256ULL << 20;
    auto bar1 = std::make_unique<FakeBar1Mapper>(bar1_state);
    TestGoldfishGpu gpu;

    GoldfishAddressSpaceDevice dev(std::move(mem), std::move(bar1), [](bool /*high*/) {}, gpu);

    constexpr uint64_t kPingGpa = 0x1000;
    const uint32_t handle = OpenSubdevice(
            dev, *mem_ptr, kPingGpa, AddressSpaceSubdeviceType::kSharedSlotsHostMemoryAllocator);
    ASSERT_NE(handle, 0U);

    AddressSpacePing ping{};
    ping.metadata = kSharedSlotsCmdAllocate;
    ping.size = 4096;
    mem_ptr->Put(kPingGpa, ping);
    dev.Write(kAsRegPing, handle);
    ping = mem_ptr->Get<AddressSpacePing>(kPingGpa);
    ASSERT_EQ(ping.metadata, 0ULL);
    ASSERT_GE(ping.offset, bar1_state->guest_phys_base);

    const std::vector<uint8_t> frame = {0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88};
    ASSERT_TRUE(gpu.IsBar1MappingValid(ping.offset, frame.size()));
    ASSERT_TRUE(gpu.WriteBar1Mapping(ping.offset, frame.data(), frame.size()));

    // Verify bytes landed directly in the SharedSlots backing block mapped into BAR 1.
    ASSERT_EQ(bar1_state->mappings.size(), 1U);
    const auto& [block_off, mapping] = *bar1_state->mappings.begin();
    ASSERT_GE(ping.offset, block_off);
    const uint64_t rel = ping.offset - block_off;
    ASSERT_LE(rel + frame.size(), mapping.size);
    const auto* written = static_cast<const uint8_t*>(mapping.hva) + rel;
    EXPECT_EQ(std::memcmp(written, frame.data(), frame.size()), 0);
}

TEST(GoldfishAddressSpaceTest, ConcurrentWriteBar1OffsetWhileMappingAndUnmapping) {
    auto mem = std::make_unique<FakeGuestMemory>(0x10000);
    FakeGuestMemory* mem_ptr = mem.get();
    auto bar1_state = std::make_shared<FakeBar1State>();
    // Free backing buffers immediately on UnmapAndRetire so any race or write outside
    // Bar1MappingTable::mu_ triggers ASAN heap-use-after-free / TSAN data race.
    bar1_state->defer_rcu = false;
    auto bar1 = std::make_unique<FakeBar1Mapper>(bar1_state);
    TestGoldfishGpu gpu;

    GoldfishAddressSpaceDevice dev(std::move(mem), std::move(bar1), [](bool /*high*/) {}, gpu);

    dev.Write(kAsRegBlockSizeLow, 0x10000);
    dev.Write(kAsRegBlockSizeHigh, 0);
    dev.Write(kAsRegCommand, kAsCmdAllocateBlock);
    ASSERT_EQ(dev.Read(kAsRegStatus), kAsStatusOk);
    const uint64_t block_offset = (static_cast<uint64_t>(dev.Read(kAsRegBlockOffsetHigh)) << 32) |
                                  dev.Read(kAsRegBlockOffsetLow);

    constexpr uint64_t kPingGpa = 0x1000;
    const uint32_t handle =
            OpenSubdevice(dev, *mem_ptr, kPingGpa, AddressSpaceSubdeviceType::kHostMemoryAllocator);
    ASSERT_NE(handle, 0U);

    std::atomic<bool> start_barrier{false};
    std::atomic<bool> done{false};
    std::atomic<int> successful_writes{0};
    constexpr size_t kWriteSize = 4096;
    const std::vector<uint8_t> payload(kWriteSize, 0xCC);

    auto writer_fn = [&]() {
        while (!start_barrier.load(std::memory_order_acquire)) {
        }
        while (!done.load(std::memory_order_acquire)) {
            (void)gpu.IsBar1MappingValid(block_offset, kWriteSize);
            if (gpu.WriteBar1Mapping(block_offset, payload.data(), payload.size())) {
                successful_writes.fetch_add(1, std::memory_order_relaxed);
            }
        }
    };

    std::thread writer1(writer_fn);
    std::thread writer2(writer_fn);
    start_barrier.store(true, std::memory_order_release);

    for (int i = 0; i < 200; ++i) {
        AddressSpacePing ping{};
        ping.metadata = kHostMemCmdAllocate;
        ping.offset = block_offset;
        ping.size = kWriteSize;
        mem_ptr->Put(kPingGpa, ping);
        dev.Write(kAsRegPing, handle);
        ASSERT_EQ(mem_ptr->Get<AddressSpacePing>(kPingGpa).metadata, 0ULL);

        ping = AddressSpacePing{};
        ping.metadata = kHostMemCmdUnallocate;
        ping.offset = block_offset;
        mem_ptr->Put(kPingGpa, ping);
        dev.Write(kAsRegPing, handle);
        ASSERT_EQ(mem_ptr->Get<AddressSpacePing>(kPingGpa).metadata, 0ULL);
    }

    done.store(true, std::memory_order_release);
    writer1.join();
    writer2.join();
    // Unmapped at the end.
    EXPECT_FALSE(gpu.IsBar1MappingValid(block_offset, kWriteSize));
    EXPECT_FALSE(gpu.WriteBar1Mapping(block_offset, payload.data(), payload.size()));
    EXPECT_GE(successful_writes.load(std::memory_order_relaxed), 0);
}

TEST(GoldfishAddressSpaceTest,
     HostMemoryAllocatorSubdeviceUnmapsOnGuestBlockDeallocateAndPreventsStaleMapping) {
    auto mem = std::make_unique<FakeGuestMemory>(0x10000);
    FakeGuestMemory* mem_ptr = mem.get();
    auto bar1_state = std::make_shared<FakeBar1State>();
    bar1_state->host_page_size = 16384ULL;
    bar1_state->defer_rcu = true;
    auto bar1 = std::make_unique<FakeBar1Mapper>(bar1_state);
    TestGoldfishGpu gpu;

    GoldfishAddressSpaceDevice dev(std::move(mem), std::move(bar1), [](bool /*high*/) {}, gpu);

    // 1. Allocate a guest block at BAR 1 offset 0.
    dev.Write(kAsRegBlockSizeLow, 16384U);
    dev.Write(kAsRegBlockSizeHigh, 0U);
    dev.Write(kAsRegCommand, kAsCmdAllocateBlock);
    ASSERT_EQ(dev.Read(kAsRegStatus), kAsStatusOk);
    const uint64_t block_offset = (static_cast<uint64_t>(dev.Read(kAsRegBlockOffsetHigh)) << 32) |
                                  dev.Read(kAsRegBlockOffsetLow);
    ASSERT_EQ(block_offset, 0ULL);

    // 2. Open two HostMemoryAllocatorSubdevice (type 5) handles.
    constexpr uint64_t kPingGpa1 = 0x1000;
    constexpr uint64_t kPingGpa2 = 0x2000;
    const uint32_t handle1 = OpenSubdevice(dev, *mem_ptr, kPingGpa1,
                                           AddressSpaceSubdeviceType::kHostMemoryAllocator);
    const uint32_t handle2 = OpenSubdevice(dev, *mem_ptr, kPingGpa2,
                                           AddressSpaceSubdeviceType::kHostMemoryAllocator);
    ASSERT_NE(handle1, 0U);
    ASSERT_NE(handle2, 0U);

    // 3. Map 16 KiB via handle1 at offset 0.
    const uint64_t target_gpa = bar1_state->guest_phys_base + block_offset;
    mem_ptr->Put(kPingGpa1,
                 AddressSpacePing{
                     .offset = target_gpa, .size = 16384ULL, .metadata = kHostMemCmdAllocate});
    dev.Write(kAsRegPing, handle1);
    ASSERT_EQ(mem_ptr->Get<AddressSpacePing>(kPingGpa1).metadata, 0ULL);
    ASSERT_TRUE(bar1_state->mappings.contains(block_offset));
    void* old_hva = gpu.resolve_dma_cb(target_gpa);
    ASSERT_NE(old_hva, nullptr);
    static_cast<uint8_t*>(old_hva)[0] = 0xAB;

    // 4. Deallocate the guest block BEFORE calling kHostMemCmdUnallocate (b/581433550 sequence).
    // The Stage-2 BAR 1 mapping must be removed synchronously before the BAR 1 offset is freed.
    dev.Write(kAsRegBlockOffsetLow, static_cast<uint32_t>(block_offset));
    dev.Write(kAsRegBlockOffsetHigh, static_cast<uint32_t>(block_offset >> 32));
    dev.Write(kAsRegCommand, kAsCmdDeallocateBlock);
    ASSERT_EQ(dev.Read(kAsRegStatus), kAsStatusOk);
    EXPECT_FALSE(bar1_state->mappings.contains(block_offset));
    EXPECT_EQ(gpu.resolve_dma_cb(target_gpa), nullptr);
    EXPECT_EQ(bar1_state->deferred_retire_cbs.size(), 1U);
    bar1_state->FlushRcu();

    // 5. Re-allocate a new guest block; it recycles BAR 1 offset 0 with no stale mapping present.
    dev.Write(kAsRegBlockSizeLow, 16384U);
    dev.Write(kAsRegBlockSizeHigh, 0U);
    dev.Write(kAsRegCommand, kAsCmdAllocateBlock);
    ASSERT_EQ(dev.Read(kAsRegStatus), kAsStatusOk);
    const uint64_t reused_offset = (static_cast<uint64_t>(dev.Read(kAsRegBlockOffsetHigh)) << 32) |
                                   dev.Read(kAsRegBlockOffsetLow);
    ASSERT_EQ(reused_offset, block_offset);
    EXPECT_FALSE(bar1_state->mappings.contains(reused_offset));
    EXPECT_EQ(gpu.resolve_dma_cb(target_gpa), nullptr);

    // 6. Map a fresh zero-initialized buffer via handle2 at the recycled offset.
    mem_ptr->Put(kPingGpa2,
                 AddressSpacePing{
                     .offset = target_gpa, .size = 16384ULL, .metadata = kHostMemCmdAllocate});
    dev.Write(kAsRegPing, handle2);
    ASSERT_EQ(mem_ptr->Get<AddressSpacePing>(kPingGpa2).metadata, 0ULL);
    void* new_hva = gpu.resolve_dma_cb(target_gpa);
    ASSERT_NE(new_hva, nullptr);
    EXPECT_EQ(static_cast<uint8_t*>(new_hva)[0], 0U);

    // 7. A delayed/stale kHostMemCmdUnallocate on handle1 must fail with -EINVAL and must NOT
    // unmap handle2's active mapping at the recycled offset.
    mem_ptr->Put(kPingGpa1,
                 AddressSpacePing{.offset = target_gpa, .metadata = kHostMemCmdUnallocate});
    dev.Write(kAsRegPing, handle1);
    EXPECT_EQ(mem_ptr->Get<AddressSpacePing>(kPingGpa1).metadata,
              static_cast<uint64_t>(-static_cast<int64_t>(kAsErrnoEinval)));
    EXPECT_TRUE(bar1_state->mappings.contains(reused_offset));
    EXPECT_EQ(gpu.resolve_dma_cb(target_gpa), new_hva);
}

TEST(GoldfishAddressSpaceTest,
     HostMemoryAllocatorSubdeviceDeallocateBlockUnmapsOnlyOverlappingRegions) {
    auto mem = std::make_unique<FakeGuestMemory>(0x10000);
    FakeGuestMemory* mem_ptr = mem.get();
    auto bar1_state = std::make_shared<FakeBar1State>();
    bar1_state->host_page_size = 4096ULL;
    auto bar1 = std::make_unique<FakeBar1Mapper>(bar1_state);
    TestGoldfishGpu gpu;

    GoldfishAddressSpaceDevice dev(std::move(mem), std::move(bar1), [](bool /*high*/) {}, gpu);

    // Allocate two distinct guest blocks.
    dev.Write(kAsRegBlockSizeLow, 0x8000U);
    dev.Write(kAsRegBlockSizeHigh, 0U);
    dev.Write(kAsRegCommand, kAsCmdAllocateBlock);
    ASSERT_EQ(dev.Read(kAsRegStatus), kAsStatusOk);
    const uint64_t block_a = (static_cast<uint64_t>(dev.Read(kAsRegBlockOffsetHigh)) << 32) |
                             dev.Read(kAsRegBlockOffsetLow);

    dev.Write(kAsRegBlockSizeLow, 0x4000U);
    dev.Write(kAsRegBlockSizeHigh, 0U);
    dev.Write(kAsRegCommand, kAsCmdAllocateBlock);
    ASSERT_EQ(dev.Read(kAsRegStatus), kAsStatusOk);
    const uint64_t block_b = (static_cast<uint64_t>(dev.Read(kAsRegBlockOffsetHigh)) << 32) |
                             dev.Read(kAsRegBlockOffsetLow);
    ASSERT_NE(block_a, block_b);

    constexpr uint64_t kPingGpa = 0x1000;
    const uint32_t handle =
            OpenSubdevice(dev, *mem_ptr, kPingGpa, AddressSpaceSubdeviceType::kHostMemoryAllocator);
    ASSERT_NE(handle, 0U);

    // Map two regions inside block_a and one inside block_b.
    const uint64_t a_off0 = block_a;
    const uint64_t a_off1 = block_a + 0x4000ULL;
    const uint64_t b_off0 = block_b;
    for (uint64_t off : {a_off0, a_off1, b_off0}) {
        mem_ptr->Put(kPingGpa, AddressSpacePing{.offset = bar1_state->guest_phys_base + off,
                                                .size = 4096ULL,
                                                .metadata = kHostMemCmdAllocate});
        dev.Write(kAsRegPing, handle);
        ASSERT_EQ(mem_ptr->Get<AddressSpacePing>(kPingGpa).metadata, 0ULL);
    }
    EXPECT_EQ(bar1_state->mappings.size(), 3U);

    // Deallocate block_a: both block_a regions must be unmapped, while block_b stays mapped.
    dev.Write(kAsRegBlockOffsetLow, static_cast<uint32_t>(block_a));
    dev.Write(kAsRegBlockOffsetHigh, static_cast<uint32_t>(block_a >> 32));
    dev.Write(kAsRegCommand, kAsCmdDeallocateBlock);
    ASSERT_EQ(dev.Read(kAsRegStatus), kAsStatusOk);

    EXPECT_FALSE(bar1_state->mappings.contains(a_off0));
    EXPECT_FALSE(bar1_state->mappings.contains(a_off1));
    EXPECT_TRUE(bar1_state->mappings.contains(b_off0));
    EXPECT_NE(gpu.resolve_dma_cb(bar1_state->guest_phys_base + b_off0), nullptr);
}

TEST(GoldfishAddressSpaceTest,
     HostMemoryAllocatorSubdeviceRejectsOverlappingMisalignedAndOverflowRequests) {
    auto mem = std::make_unique<FakeGuestMemory>(0x10000);
    FakeGuestMemory* mem_ptr = mem.get();
    auto bar1_state = std::make_shared<FakeBar1State>();
    bar1_state->host_page_size = 16384ULL;
    auto bar1 = std::make_unique<FakeBar1Mapper>(bar1_state);
    TestGoldfishGpu gpu;

    GoldfishAddressSpaceDevice dev(std::move(mem), std::move(bar1), [](bool /*high*/) {}, gpu);

    dev.Write(kAsRegBlockSizeLow, 0x10000U);  // 64 KiB
    dev.Write(kAsRegBlockSizeHigh, 0U);
    dev.Write(kAsRegCommand, kAsCmdAllocateBlock);
    ASSERT_EQ(dev.Read(kAsRegStatus), kAsStatusOk);
    const uint64_t block_offset = (static_cast<uint64_t>(dev.Read(kAsRegBlockOffsetHigh)) << 32) |
                                  dev.Read(kAsRegBlockOffsetLow);

    constexpr uint64_t kPingGpa = 0x1000;
    const uint32_t handle =
            OpenSubdevice(dev, *mem_ptr, kPingGpa, AddressSpaceSubdeviceType::kHostMemoryAllocator);
    ASSERT_NE(handle, 0U);
    const uint64_t expected_einval = static_cast<uint64_t>(-static_cast<int64_t>(kAsErrnoEinval));

    // Overflowing size on page roundup must be rejected.
    mem_ptr->Put(kPingGpa, AddressSpacePing{.offset = bar1_state->guest_phys_base + block_offset,
                                            .size = std::numeric_limits<uint64_t>::max() - 10ULL,
                                            .metadata = kHostMemCmdAllocate});
    dev.Write(kAsRegPing, handle);
    EXPECT_EQ(mem_ptr->Get<AddressSpacePing>(kPingGpa).metadata, expected_einval);

    // Offset not aligned to 16 KiB effective page size must be rejected.
    mem_ptr->Put(kPingGpa,
                 AddressSpacePing{.offset = bar1_state->guest_phys_base + block_offset + 4096ULL,
                                  .size = 16384ULL,
                                  .metadata = kHostMemCmdAllocate});
    dev.Write(kAsRegPing, handle);
    EXPECT_EQ(mem_ptr->Get<AddressSpacePing>(kPingGpa).metadata, expected_einval);

    // Map [0, 32 KiB).
    mem_ptr->Put(kPingGpa, AddressSpacePing{.offset = bar1_state->guest_phys_base + block_offset,
                                            .size = 32768ULL,
                                            .metadata = kHostMemCmdAllocate});
    dev.Write(kAsRegPing, handle);
    ASSERT_EQ(mem_ptr->Get<AddressSpacePing>(kPingGpa).metadata, 0ULL);

    // Overlapping [16 KiB, 32 KiB) must be rejected without disturbing [0, 32 KiB).
    mem_ptr->Put(kPingGpa,
                 AddressSpacePing{.offset = bar1_state->guest_phys_base + block_offset + 16384ULL,
                                  .size = 16384ULL,
                                  .metadata = kHostMemCmdAllocate});
    dev.Write(kAsRegPing, handle);
    EXPECT_EQ(mem_ptr->Get<AddressSpacePing>(kPingGpa).metadata, expected_einval);
    EXPECT_TRUE(bar1_state->mappings.contains(block_offset));

    // Non-overlapping [32 KiB, 48 KiB) succeeds.
    mem_ptr->Put(kPingGpa,
                 AddressSpacePing{.offset = bar1_state->guest_phys_base + block_offset + 32768ULL,
                                  .size = 16384ULL,
                                  .metadata = kHostMemCmdAllocate});
    dev.Write(kAsRegPing, handle);
    EXPECT_EQ(mem_ptr->Get<AddressSpacePing>(kPingGpa).metadata, 0ULL);
    EXPECT_TRUE(bar1_state->mappings.contains(block_offset + 32768ULL));
}

}  // namespace
}  // namespace goldfish::legacy
