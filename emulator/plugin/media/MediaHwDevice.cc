// Copyright (C) 2026 The Android Open Source Project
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

#include "goldfish/media/MediaHwDevice.h"

#include <utility>

#include "absl/base/no_destructor.h"
#include "absl/log/log.h"
#include "absl/strings/str_cat.h"

#include "MediaFfmpegUtils.h"

extern "C" {
#include <libavutil/error.h>
}

namespace goldfish::media {

namespace {

// Whether our FFmpeg has the hwcontext backend of `type` at all.
bool IsCompiledIn(AVHWDeviceType type) {
    for (AVHWDeviceType t = av_hwdevice_iterate_types(AV_HWDEVICE_TYPE_NONE);
         t != AV_HWDEVICE_TYPE_NONE; t = av_hwdevice_iterate_types(t)) {
        if (t == type) {
            return true;
        }
    }
    return false;
}

}  // namespace

std::vector<AVHWDeviceType> HwDeviceTypePriority() {
#if defined(__APPLE__)
    return {AV_HWDEVICE_TYPE_VIDEOTOOLBOX};
#elif defined(_WIN32)
    return {AV_HWDEVICE_TYPE_D3D11VA, AV_HWDEVICE_TYPE_CUDA};
#else
    return {AV_HWDEVICE_TYPE_CUDA, AV_HWDEVICE_TYPE_VAAPI};
#endif
}

// static
HwDeviceRegistry& HwDeviceRegistry::Get() {
    static absl::NoDestructor<HwDeviceRegistry> registry;
    return *registry;
}

HwDeviceRegistry::HwDeviceRegistry(CreateFn create)
        : check_compiled_in_(create == nullptr)
        , create_(create != nullptr ? std::move(create) : &av_hwdevice_ctx_create) {}

HwDeviceRegistry::~HwDeviceRegistry() {
    absl::MutexLock lock(&mutex_);
    for (auto& [type, entry] : devices_) {
        av_buffer_unref(&entry.device);
    }
    devices_.clear();
}

AVBufferRef* HwDeviceRegistry::Acquire(AVHWDeviceType type, const std::string& device,
                                       std::string* error) {
    const char* type_name = HwDeviceTypeName(type);
    absl::MutexLock lock(&mutex_);
    const std::pair<int, std::string> key{static_cast<int>(type), device};
    auto it = devices_.find(key);
    if (it == devices_.end()) {
        Entry entry;
        // Device creation can take a while (CUDA context, DRM render node):
        // it runs under the lock so concurrent decoders wait for the single
        // shared device instead of each creating one.
        int err = 0;
        if (check_compiled_in_ && !IsCompiledIn(type)) {
            // av_hwdevice_ctx_create() would only say ENOMEM for these.
            entry.error = "not compiled into this FFmpeg";
            err = AVERROR(ENOSYS);
        } else {
            err = create_(&entry.device, type, device.empty() ? nullptr : device.c_str(), nullptr,
                          0);
            if (err < 0) {
                entry.error = AvErrorString(err);
            }
        }
        if (err < 0) {
            av_buffer_unref(&entry.device);
            LOG(WARNING) << "hardware video decoding via " << type_name
                         << " is unavailable on this host"
                         << (device.empty() ? "" : absl::StrCat(" (device ", device, ")")) << ": "
                         << entry.error;
        } else {
            LOG(INFO) << "created shared " << type_name << " video decoding device"
                      << (device.empty() ? "" : absl::StrCat(" ", device));
        }
        it = devices_.emplace(key, std::move(entry)).first;
    }
    if (it->second.device == nullptr) {
        if (error != nullptr) {
            *error = it->second.error;
        }
        return nullptr;
    }
    AVBufferRef* ref = av_buffer_ref(it->second.device);
    if (ref == nullptr && error != nullptr) {
        *error = "out of memory";
    }
    return ref;
}

size_t HwDeviceRegistry::SizeForTesting() {
    absl::MutexLock lock(&mutex_);
    return devices_.size();
}

}  // namespace goldfish::media
