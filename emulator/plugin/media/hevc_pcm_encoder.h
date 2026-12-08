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
#pragma once

#include <cstdint>
#include <vector>

namespace goldfish::media {

// Self-contained HEVC Main Profile I_PCM Annex-B fallback encoder.
// Used only when neither a hardware HEVC encoder nor libx265 is present on the
// host. Generates standards-compliant HEVC Main Profile Annex-B bitstreams
// (VPS + SPS with pcm_enabled_flag=1 + PPS + IDR_W_RADL slice of 16x16 I_PCM
// CTUs) that FFmpeg's ff_hevc_decoder and Android's libhevc decode losslessly.
std::vector<uint8_t> EncodeHevcPcmFrame(const uint8_t* i420, uint32_t width, uint32_t height,
                                        uint32_t coded_width, uint32_t coded_height,
                                        uint32_t level_idc);

}  // namespace goldfish::media
