// Copyright (C) 2021 The Android Open Source Project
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

#include "goldfish/media/MediaHostRenderer.h"

#include "absl/log/log.h"
#include "absl/strings/str_cat.h"

namespace goldfish::media {

absl::Status MediaHostRenderer::RenderToHostColorBuffer(
        int host_color_buffer_id, unsigned int output_width, unsigned int output_height,
        const uint8_t* decoded_frame, size_t decoded_frame_size, const MetadataParam* metadata) {
    VLOG(2) << "rendering to host color buffer " << host_color_buffer_id;
    if (host_color_buffer_id < 0) {
        return absl::InvalidArgumentError(
                absl::StrCat("negative host color buffer id ", host_color_buffer_id));
    }
    if (sink_ == nullptr) {
        return absl::FailedPreconditionError("no MediaFrameSink: GPU upload is not available");
    }
    if (decoded_frame == nullptr || output_width == 0 || output_height == 0) {
        return absl::InvalidArgumentError("empty decoded frame");
    }
    const size_t size = I420FrameSize(output_width, output_height);
    if (decoded_frame_size < size) {
        return absl::InvalidArgumentError(
                absl::StrCat("decoded frame of ", decoded_frame_size, " bytes is smaller than a ",
                             output_width, "x", output_height, " I420 frame (", size, " bytes)"));
    }
    return sink_->UploadI420(static_cast<uint32_t>(host_color_buffer_id), output_width,
                             output_height, decoded_frame, size, ColorMetadataOf(metadata));
}

// static
MediaColorMetadata MediaHostRenderer::ColorMetadataOf(const MetadataParam* metadata) {
    MediaColorMetadata meta;
    // Only type 1 metadata carries color aspects (see gfxstream's
    // YUVConverter::checkAndUpdateColorAspectsChanged).
    if (metadata != nullptr && metadata->type == 1) {
        meta.primaries = metadata->primaries == 3 ? 4U : static_cast<uint32_t>(metadata->primaries);
        meta.range = static_cast<uint32_t>(metadata->range);
        meta.transfer = static_cast<uint32_t>(metadata->transfer);
    }
    return meta;
}

}  // namespace goldfish::media
