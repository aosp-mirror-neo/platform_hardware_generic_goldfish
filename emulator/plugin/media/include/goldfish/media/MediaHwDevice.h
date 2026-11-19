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

#pragma once

#include <functional>
#include <string>
#include <utility>
#include <vector>

#include "absl/base/thread_annotations.h"
#include "absl/container/flat_hash_map.h"
#include "absl/synchronization/mutex.h"

extern "C" {
#include <libavutil/buffer.h>
#include <libavutil/hwcontext.h>
}

namespace goldfish::media {

// The FFmpeg hardware device types to try on this host, best first:
// VideoToolbox on macOS; D3D11VA then CUDA on Windows; CUDA then VAAPI on
// Linux. A type whose backend is not compiled into our FFmpeg simply fails
// to create and the next one is tried.
std::vector<AVHWDeviceType> HwDeviceTypePriority();

// Process-wide cache of FFmpeg hardware device contexts, one per device
// type, so every decoder instance shares a single GPU device (creating a
// CUDA context or opening a VAAPI render node per guest codec instance would
// be slow and wasteful). Failures are cached too: a backend that is not
// available on this host is only probed once per process.
class HwDeviceRegistry {
  public:
    // av_hwdevice_ctx_create() signature; tests inject a fake.
    using CreateFn = std::function<int(AVBufferRef** device_ctx, AVHWDeviceType type,
                                       const char* device, AVDictionary* opts, int flags)>;

    // The shared registry of the process.
    static HwDeviceRegistry& Get();

    // A registry with its own device table; `create` defaults to
    // av_hwdevice_ctx_create(). Tests use this to check the sharing and
    // reference counting without a GPU.
    explicit HwDeviceRegistry(CreateFn create = nullptr);
    ~HwDeviceRegistry();

    HwDeviceRegistry(const HwDeviceRegistry&) = delete;
    HwDeviceRegistry& operator=(const HwDeviceRegistry&) = delete;

    // Returns a new reference (the caller owns it: av_buffer_unref()) to the
    // shared device for (`type`, `device`), creating it on first use with
    // `device` (the backend-specific device name, e.g. a VAAPI render node;
    // empty = the FFmpeg default), or nullptr with `*error` describing why the
    // backend is unavailable.
    AVBufferRef* Acquire(AVHWDeviceType type, const std::string& device, std::string* error)
            ABSL_LOCKS_EXCLUDED(mutex_);

    // Number of device contexts currently cached (tests).
    size_t SizeForTesting() ABSL_LOCKS_EXCLUDED(mutex_);

  private:
    struct Entry {
        AVBufferRef* device = nullptr;  // null when creation failed
        std::string error;
    };

    const bool check_compiled_in_;  // false with an injected CreateFn
    const CreateFn create_;
    absl::Mutex mutex_;
    absl::flat_hash_map<std::pair<int, std::string>, Entry> devices_ ABSL_GUARDED_BY(mutex_);
};

}  // namespace goldfish::media
