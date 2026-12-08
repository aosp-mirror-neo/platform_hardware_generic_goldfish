/* Copyright 2025 The Android Open Source Project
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

#include "goldfish/avd/gralloc_impl.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string_view>

#include "absl/log/log.h"

#include "goldfish/imaging/query_info.h"
#include "goldfish/legacy/goldfish_gpu/goldfish_gpu.h"
#include "goldfish/parsing/from_chars.h"
#include "gralloc_impl_internal.h"

extern "C" {
#include "goldfish/devices/virtio_gpu_gfxstream/virtio_gpu_glue.h"
}  // extern "C"

namespace goldfish::avd {
using ::goldfish::devices::camera::GrallocDetailsPtr;
using ::goldfish::devices::camera::GrallocType;
using ::goldfish::devices::camera::IGrallocDetails;
using ::goldfish::imaging::AndroidPixelFormat;
using ::goldfish::imaging::ImageFormat;
using ::goldfish::imaging::ImageRef;
using ::goldfish::parsing::FromChars;

namespace {
struct GrallocStub : public IGrallocDetails {
    GrallocStub() { LOG(WARNING) << "A host gralloc wrapper is not implemented"; }

    GrallocType GetType() const override { return GrallocType::kNone; }

    ImageFormat GetImageFormat(AndroidPixelFormat apf) const override {
        (void)apf;
        return ImageFormat::kNone;
    }

    bool IsRangeValid(std::string_view handle_str, size_t size) const override {
        (void)handle_str;
        (void)size;
        return false;
    }

    int Transfer(std::string_view handle_str, const ImageRef& img) const override {
        (void)handle_str;
        (void)img;
        return -1;
    }
};

struct VirtioGpuImpl : public IGrallocDetails {
    explicit VirtioGpuImpl(struct VirtioGpuGlue* g) : gpu(g) {}

    GrallocType GetType() const override { return GrallocType::kVirtioGpu; }

    ImageFormat GetImageFormat(const AndroidPixelFormat apf) const override {
        switch (apf) {
        case AndroidPixelFormat::kRgba8888:
            return ImageFormat::kRgba8888;

        case AndroidPixelFormat::kYcbcr420888:
            return ImageFormat::kYuV420NV12;

        case AndroidPixelFormat::kUnspecified:
            break;
        }

        return ImageFormat::kNone;
    }

    bool IsRangeValid(const std::string_view handle_str, const size_t size) const override {
        (void)handle_str;
        (void)size;
        return true;
    }

    int Transfer(const std::string_view handle_str, const ImageRef& img) const override {
        const std::optional<uint32_t> maybe_resource_id = FromChars<uint32_t>(handle_str);
        if (!maybe_resource_id) {
            return -1;
        }

        const auto img_size = img.GetSize();
        const auto img_data = img.GetData();
        return virtioGpuGlueImageTransfer(gpu, maybe_resource_id.value(), img_size.width,
                                          img_size.height, GetStride(img), img_data.first,
                                          img_data.second);
    }

    struct VirtioGpuGlue* gpu;
};

struct GoldfishAddressSpaceImpl final : public IGrallocDetails {
    explicit GoldfishAddressSpaceImpl(legacy::IGoldfishGpu& g) : gpu(g) {}

    GrallocType GetType() const override { return GrallocType::kGoldfishAddressSpace; }

    ImageFormat GetImageFormat(const AndroidPixelFormat apf) const override {
        switch (apf) {
        case AndroidPixelFormat::kRgba8888:
            return ImageFormat::kRgba8888;

        case AndroidPixelFormat::kYcbcr420888:
            return ImageFormat::kYuV4203P;

        case AndroidPixelFormat::kUnspecified:
            break;
        }

        return ImageFormat::kNone;
    }

    bool IsRangeValid(const std::string_view handle_str, const size_t size) const override {
        const std::optional<uint64_t> maybe_offset = FromChars<uint64_t>(handle_str);
        if (!maybe_offset) {
            return false;
        }
        return gpu.IsBar1MappingValid(*maybe_offset, static_cast<uint64_t>(size));
    }

    int Transfer(const std::string_view handle_str, const ImageRef& img) const override {
        const std::optional<uint64_t> maybe_offset = FromChars<uint64_t>(handle_str);
        if (!maybe_offset) {
            return -1;
        }

        const auto [data, size] = img.GetData();
        return gpu.WriteBar1Mapping(*maybe_offset, data, size) ? 0 : -1;
    }

    legacy::IGoldfishGpu& gpu;
};
}  // namespace

GrallocDetailsPtr CreateGoldfishAddressSpaceGralloc(legacy::IGoldfishGpu& gpu) {
    return std::make_shared<GoldfishAddressSpaceImpl>(gpu);
}

GrallocDetailsPtr GetGrallocImpl() {
    if (struct VirtioGpuGlue* g = virtioGpuGlueGetInstance(); g) {
        return std::make_shared<VirtioGpuImpl>(g);
    }

    if (legacy::IGoldfishGpu& gpu = legacy::GetGoldfishGpu(); gpu.HasBar1Access()) {
        return CreateGoldfishAddressSpaceGralloc(gpu);
    }

    return std::make_shared<GrallocStub>();
}

}  // namespace goldfish::avd
