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

#include <string>

namespace goldfish::media {

// How the host video codecs (decoders and encoders) are set up; the transports
// pass it down to every codec instance they create.
struct MediaCodecOptions {
    // Try hardware acceleration (FFmpeg hwaccel decoders / HW encoders:
    // VideoToolbox / D3D11VA / CUDA / VAAPI) before software. The emulator
    // turns it on unless the user passed -no-hw-video-decode; it is off by
    // default here so that tests run deterministically in software.
    bool allow_hw_decode = false;
    // Backend-specific device for av_hwdevice_ctx_create(): the VAAPI render
    // node on Linux (ANDROID_EMU_VAAPI_DEVICE). Empty = FFmpeg's default.
    std::string hw_device;
    // Test hook, see MediaFfmpegVideoHelper::HwOptions: every decoder fails
    // "in hardware" before its Nth packet and falls back to software.
    int simulate_hw_failure_at_packet = -1;
    // Test hook: fail "in hardware" on the first Flush() and fall back to
    // software.
    bool simulate_hw_failure_on_flush = false;
};

}  // namespace goldfish::media
