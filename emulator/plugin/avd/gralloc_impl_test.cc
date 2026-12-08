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

#include "goldfish/avd/gralloc_impl.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "emulator/plugin/legacy/goldfish_address_space/goldfish_address_space.h"
#include "goldfish/imaging/android_pixel_format.h"
#include "goldfish/imaging/image_ref.h"
#include "goldfish/legacy/common/fake_bar1_mapper.h"
#include "goldfish/legacy/common/fake_guest_memory.h"
#include "goldfish/legacy/goldfish_gpu/fake_goldfish_gpu.h"
#include "goldfish/legacy/goldfish_gpu/goldfish_gpu.h"
#include "gralloc_impl_internal.h"

namespace goldfish::avd {
namespace {

using ::goldfish::devices::camera::GrallocDetailsPtr;
using ::goldfish::devices::camera::GrallocType;
using ::goldfish::imaging::AndroidPixelFormat;
using ::goldfish::imaging::ImageFormat;
using ::goldfish::imaging::ImageRef;
using ::goldfish::imaging::Rect;

class RoutingGoldfishGpu final : public legacy::FakeGoldfishGpu {
  public:
    void SetBar1AccessCallbacks(legacy::IsBar1MappingValidCallback is_valid_cb,
                                legacy::WriteBar1MappingCallback write_cb) override {
        is_valid_cb_ = std::move(is_valid_cb);
        write_cb_ = std::move(write_cb);
    }

    bool HasBar1Access() const override {
        return static_cast<bool>(is_valid_cb_) && static_cast<bool>(write_cb_);
    }

    bool IsBar1MappingValid(uint64_t bar_offset, uint64_t size) const override {
        return is_valid_cb_ ? is_valid_cb_(bar_offset, size) : false;
    }

    bool WriteBar1Mapping(uint64_t bar_offset, const void* src, size_t size) override {
        return write_cb_ ? write_cb_(bar_offset, src, size) : false;
    }

  private:
    legacy::IsBar1MappingValidCallback is_valid_cb_;
    legacy::WriteBar1MappingCallback write_cb_;
};

class GrallocImplTest : public ::testing::Test {
  protected:
    void SetUp() override { legacy::GetGoldfishGpu().SetBar1AccessCallbacks(nullptr, nullptr); }

    void TearDown() override { legacy::GetGoldfishGpu().SetBar1AccessCallbacks(nullptr, nullptr); }
};

TEST_F(GrallocImplTest, GoldfishAddressSpaceGrallocTransfersViaSharedSlotsBar1) {
    auto mem = std::make_unique<legacy::FakeGuestMemory>(0x10000);
    legacy::FakeGuestMemory* mem_ptr = mem.get();
    auto bar1_state = std::make_shared<legacy::FakeBar1State>();
    // Intentionally < bar1_size for top-down SharedSlots.
    bar1_state->guest_phys_base = 256ULL << 20;
    auto bar1 = std::make_unique<legacy::FakeBar1Mapper>(bar1_state);
    RoutingGoldfishGpu gpu;

    legacy::GoldfishAddressSpaceDevice dev(std::move(mem), std::move(bar1), [](bool) {}, gpu);
    ASSERT_TRUE(gpu.HasBar1Access());

    // Open SharedSlotsHostMemoryAllocator and allocate a 176x144 packed YUV420 frame buffer.
    dev.Write(legacy::kAsRegCommand, legacy::kAsCmdGenHandle);
    const uint32_t handle = dev.Read(legacy::kAsRegHandle);
    ASSERT_NE(handle, 0U);

    constexpr uint64_t kPingGpa = 0x1000;
    dev.Write(legacy::kAsRegPingInfoAddrLow, static_cast<uint32_t>(kPingGpa));
    dev.Write(legacy::kAsRegPingInfoAddrHigh, 0);
    dev.Write(legacy::kAsRegCommand, legacy::kAsCmdTellPingInfoAddr);

    legacy::AddressSpacePing ping{};
    ping.metadata = static_cast<uint64_t>(
            legacy::AddressSpaceSubdeviceType::kSharedSlotsHostMemoryAllocator);
    mem_ptr->Put(kPingGpa, ping);
    dev.Write(legacy::kAsRegPing, handle);
    ASSERT_EQ(dev.Read(legacy::kAsRegStatus), legacy::kAsStatusOk);

    constexpr size_t kFrameSize = 176U * 144U * 3U / 2U;  // 38016 bytes
    ping = legacy::AddressSpacePing{};
    ping.metadata = legacy::kSharedSlotsCmdAllocate;
    ping.size = kFrameSize;
    mem_ptr->Put(kPingGpa, ping);
    dev.Write(legacy::kAsRegPing, handle);
    ping = mem_ptr->Get<legacy::AddressSpacePing>(kPingGpa);
    ASSERT_EQ(ping.metadata, 0ULL);
    ASSERT_GE(ping.offset, bar1_state->guest_phys_base);

    GrallocDetailsPtr gralloc = CreateGoldfishAddressSpaceGralloc(gpu);
    ASSERT_NE(gralloc, nullptr);
    EXPECT_EQ(gralloc->GetType(), GrallocType::kGoldfishAddressSpace);
    EXPECT_EQ(gralloc->GetImageFormat(AndroidPixelFormat::kRgba8888), ImageFormat::kRgba8888);
    EXPECT_EQ(gralloc->GetImageFormat(AndroidPixelFormat::kYcbcr420888), ImageFormat::kYuV4203P);
    EXPECT_EQ(gralloc->GetImageFormat(AndroidPixelFormat::kUnspecified), ImageFormat::kNone);

    const std::string offset_str = std::to_string(ping.offset);
    EXPECT_TRUE(gralloc->IsRangeValid(offset_str, kFrameSize));
    EXPECT_FALSE(gralloc->IsRangeValid("not-a-number", kFrameSize));
    EXPECT_FALSE(gralloc->IsRangeValid("0", kFrameSize));
    EXPECT_FALSE(gralloc->IsRangeValid(offset_str, ping.size + 65536U));

    std::vector<uint8_t> pixels(kFrameSize);
    for (size_t i = 0; i < pixels.size(); ++i) {
        pixels[i] = static_cast<uint8_t>((i * 7U + 3U) & 0xFFU);
    }
    const ImageRef img(ImageFormat::kYuV4203P, Rect<uint32_t>(176, 144), pixels.data(),
                       pixels.size());
    EXPECT_EQ(gralloc->Transfer(offset_str, img), 0);
    EXPECT_NE(gralloc->Transfer("bad", img), 0);
    EXPECT_NE(gralloc->Transfer("0", img), 0);

    ASSERT_EQ(bar1_state->mappings.size(), 1U);
    const auto& [block_off, mapping] = *bar1_state->mappings.begin();
    const uint8_t* written = static_cast<const uint8_t*>(mapping.hva) + (ping.offset - block_off);
    EXPECT_EQ(std::memcmp(written, pixels.data(), pixels.size()), 0);
}

TEST_F(GrallocImplTest, GetGrallocImplFallsBackToStubWhenNoDeviceIsActive) {
    GrallocDetailsPtr stub = GetGrallocImpl();
    ASSERT_NE(stub, nullptr);
    EXPECT_EQ(stub->GetType(), GrallocType::kNone);
    EXPECT_FALSE(stub->IsRangeValid("0", 16));
    EXPECT_EQ(stub->GetImageFormat(AndroidPixelFormat::kRgba8888), ImageFormat::kNone);
    EXPECT_NE(stub->Transfer("0", ImageRef()), 0);
}

TEST_F(GrallocImplTest, GetGrallocImplReturnsGasWrapperWhenBar1AccessRegistered) {
    uint8_t buf[64]{};
    legacy::GetGoldfishGpu().SetBar1AccessCallbacks(
            [](uint64_t off, uint64_t sz) { return off == 4096ULL && sz <= sizeof(buf); },
            [&buf](uint64_t off, const void* src, size_t sz) {
                if (off != 4096ULL || sz > sizeof(buf) || (src == nullptr && sz > 0)) {
                    return false;
                }
                if (sz > 0) {
                    std::memcpy(buf, src, sz);
                }
                return true;
            });

    GrallocDetailsPtr gralloc = GetGrallocImpl();
    ASSERT_NE(gralloc, nullptr);
    EXPECT_EQ(gralloc->GetType(), GrallocType::kGoldfishAddressSpace);
    EXPECT_TRUE(gralloc->IsRangeValid("4096", 16));
    const uint8_t data[16] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
    EXPECT_EQ(gralloc->Transfer("4096", ImageRef(ImageFormat::kRgba8888, Rect<uint32_t>(2, 2), data,
                                                 sizeof(data))),
              0);
    EXPECT_EQ(std::memcmp(buf, data, sizeof(data)), 0);
}

}  // namespace
}  // namespace goldfish::avd
