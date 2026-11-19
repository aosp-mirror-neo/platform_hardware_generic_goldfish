// Copyright (C) 2019 The Android Open Source Project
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

#include <memory>

#include "goldfish/media/GoldfishMediaDefs.h"
#include "goldfish/media/MediaCodec.h"
#include "goldfish/media/VpxPingInfoParser.h"
#include "goldfish/media/media_codec_options.h"
#include "goldfish/media/media_frame_sink.h"

namespace goldfish::media {

// Host side of the guest's VP8 / VP9 / AV1 decoders (all share one MediaCodec).
class MediaVpxDecoder : public MediaCodec {
  public:
    using InitContextParam = VpxPingInfoParser::InitContextParam;
    using DecodeFrameParam = VpxPingInfoParser::DecodeFrameParam;
    using GetImageParam = VpxPingInfoParser::GetImageParam;

    // `sink` may be null; decoded frames are then always copied back to the
    // guest. It must outlive the decoder.
    static std::unique_ptr<MediaVpxDecoder> Create(MediaFrameSink* sink,
                                                   MediaCodecOptions options = {});
    ~MediaVpxDecoder() override = default;

  protected:
    MediaVpxDecoder() = default;
};

}  // namespace goldfish::media
