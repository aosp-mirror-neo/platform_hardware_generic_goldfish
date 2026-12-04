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

// Pixel format conversions of software AVFrames into the tightly packed
// layouts the host decoder hands out: the guest's 8-bit I420
// (GoldfishMediaDefs.h, floor-sized chroma) and its 16-bit variant I42016.
// Used by the readback of MediaFfmpegVideoHelper.

#pragma once

#include <cstdint>
#include <vector>

extern "C" {
#include <libavutil/frame.h>
}

namespace goldfish::media {

// True for the formats the two functions below convert without libswscale:
// YUV420P / YUVJ420P / YUV420P10LE / NV12 / P010LE.
bool IsNativelyConvertibleFormat(int av_pix_fmt);

// Writes `src` (width x height, one of the formats above; 10-bit samples
// are downconverted to 8) into the I420FrameSize(width, height) layout.
// Returns false for other formats or an empty frame.
bool ConvertFrameToI420(const AVFrame* src, std::vector<uint8_t>* out);

// Writes a 10-bit `src` (YUV420P10LE, P010LE, or GRAY10LE) into the
// I42016FrameSize(width, height) planar uint16_t layout (10-bit values in
// the LSBs). Returns false for 8-bit/unsupported formats or an empty frame.
bool ConvertFrameToI42016(const AVFrame* src, std::vector<uint8_t>* out);

}  // namespace goldfish::media
