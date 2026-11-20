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

#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string_view>

#include "goldfish/imaging/android_pixel_format.h"
#include "goldfish/imaging/image_ref.h"

namespace goldfish::devices::camera {

/*
 * Identifies the host gralloc backend so the camera device factory can choose
 * the matching guest wire protocol.
 */
enum class GrallocType : uint8_t {
    kNone = 0,
    kVirtioGpu = 1,             // Minigbm / virtio-gpu-gfxstream (resource IDs)
    kGoldfishAddressSpace = 2,  // Legacy goldfish_address_space (BAR1 offsets)
};

/*
 * Interface to abstract gralloc-specific details for the camera device.
 * It allows to decouple camera device from a specific gralloc implementation.
 */
struct IGrallocDetails {
    virtual ~IGrallocDetails() = default;

    /*
     * Returns the backend type backing this gralloc wrapper.
     */
    virtual GrallocType GetType() const = 0;

    /*
     * Returns the gralloc specific format for PixelFormat in Android.
     */
    virtual imaging::ImageFormat GetImageFormat(imaging::AndroidPixelFormat) const = 0;

    /*
     * Checks whether the buffer identified by `handle_str` can hold `size` bytes.
     * Implementations that validate lazily during `Transfer` may return true.
     */
    virtual bool IsRangeValid(std::string_view handle_str, size_t size) const = 0;

    /*
     * Transfers an image into the gralloc using the handle stored in `handle_str`.
     *
     * Returns non-zero if an error.
     */
    virtual int Transfer(std::string_view handle_str, const imaging::ImageRef& img) const = 0;
};

using GrallocDetailsPtr = std::shared_ptr<IGrallocDetails>;

}  // namespace goldfish::devices::camera
