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

#include <string_view>

#include "android/camera/camera_image_provider_api.h"
#include "goldfish/devices/camera/camera_protocol_base.h"
#include "goldfish/devices/camera/gralloc_details.h"

namespace goldfish::devices::camera {

using imaging::AndroidPixelFormat;
using imaging::ImageFormat;
using namespace std::string_view_literals;

struct CameraDeviceBase : public CameraProtocolBase {
    CameraDeviceBase(SocketPtr socket, void* imageProvider, const CameraImageProviderVtbl& vtbl,
                     GrallocDetailsPtr grallocDetails);

    ~CameraDeviceBase() override;

    static constexpr std::string_view kServiceName = "camera"sv;

  protected:
    bool startCapturingImpl(const CameraImageProviderStreamConfig* streams,
                            const size_t nStreams) const;
    bool captureImpl(const CameraImageProviderCaptureOpts& opts,
                     const CameraImageProviderStreamCaptureInfo* scis, const size_t scisSize);
    void stopCapturingImpl() const;
    ImageFormat getImageFormatFromAndroid(AndroidPixelFormat) const;
    bool isRangeValid(std::string_view handleStr, size_t size) const;
    int transferImage(std::string_view handleStr, const imaging::ImageRef& img) const;

    virtual int imageSink(const CameraImageProviderStreamCaptureInfo& sci,
                          const void* framebufferPtr, size_t framebufferSize);

  private:
    static int imageSinkStatic(void* that, const CameraImageProviderStreamCaptureInfo* sci,
                               const void* framebufferPtr, const size_t framebuffer_size);

    void* const mImageProvider;
    const CameraImageProviderVtbl& mImageProviderVtbl;
    const GrallocDetailsPtr mGrallocDetails;
};

}  // namespace goldfish::devices::camera