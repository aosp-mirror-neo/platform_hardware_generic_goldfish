// Copyright (C) 2022 The Android Open Source Project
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

#include <cstdint>
#include <memory>

#include "goldfish/media/GoldfishMediaDefs.h"
#include "goldfish/media/MediaCodec.h"
#include "goldfish/media/media_codec_options.h"
#include "goldfish/media/media_frame_sink.h"

namespace goldfish::media {

class MediaHevcDecoder : public MediaCodec {
  public:
    // `sink` may be null; decoded frames are then always copied back to the
    // guest. It must outlive the decoder.
    static std::unique_ptr<MediaHevcDecoder> Create(MediaFrameSink* sink,
                                                    MediaCodecOptions options = {});
    ~MediaHevcDecoder() override = default;

    enum class PixelFormat : uint8_t {
        YUV420P = 0,
        UYVY422 = 1,
        BGRA8888 = 2,
        YUV420P16 = 3,
    };
    enum class Err : int {
        NoErr = 0,
        NoDecodedFrame = -1,
        InitContextFailed = -2,
        DecoderRestarted = -3,  // Can happen when receiving a new set of VPS/SPS/PPS frames
        NALUIgnored = -4,       // Can happen if we receive picture data w/o the SPS/PPS NALUs.
    };

  protected:
    MediaHevcDecoder() = default;
};

}  // namespace goldfish::media
