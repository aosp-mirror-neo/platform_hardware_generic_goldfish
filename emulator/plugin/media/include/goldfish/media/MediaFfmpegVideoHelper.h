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

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "goldfish/media/MediaSnapshotState.h"
#include "goldfish/media/MediaVideoHelper.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/frame.h>
#include <libavutil/hwcontext.h>
#include <libswscale/swscale.h>
}

namespace goldfish::media {

// Decoder on top of FFmpeg's libavcodec: software, or a libavcodec hwaccel
// (VideoToolbox, D3D11VA, CUDA/NVDEC, VAAPI) whose frames are read back to
// system memory. Output frames are always converted to 8-bit I420 in the
// floor-chroma layout of I420FrameSize() (10-bit input is downconverted).
//
// Hardware decoding is best effort: whatever fails (no usable device, the
// decoder never offers the hardware format, a hardware error mid-stream)
// ends in software decoding, see MediaVideoHelper for the fallback contract.
class MediaFfmpegVideoHelper : public MediaVideoHelper {
  public:
    struct HwOptions {
        // Try a hardware device at Init(); false = software only.
        bool enabled = false;
        // Backend-specific device name handed to av_hwdevice_ctx_create()
        // (a VAAPI render node like /dev/dri/renderD128); empty = FFmpeg's
        // default.
        std::string device;
        // Device types to try in order; empty = HwDeviceTypePriority().
        std::vector<AVHWDeviceType> device_types;
        // Prefix of the INFO / WARNING log lines ("h264 decoder 3").
        std::string log_tag;

        // Test hooks.
        // Behave as if the decoder never offered the hardware pixel format.
        bool pretend_hw_format_unavailable = false;
        // Before sending the Nth packet (0-based, counted since Init()),
        // fail the way a hardware decoder failing mid-stream does: reopen in
        // software and request the fallback replay. Works without a GPU.
        int simulate_hw_failure_at_packet = -1;
        // On the first Flush(), fail the way a hardware decoder failing
        // during EOS drain does: reopen in software and request replay.
        bool simulate_hw_failure_on_flush = false;
    };

    // `type` is 8 (VP8), 9 (VP9), 264 (H.264) or 265 (HEVC). Without
    // HwOptions the helper decodes in software.
    MediaFfmpegVideoHelper(int type, int threads);
    MediaFfmpegVideoHelper(int type, int threads, HwOptions hw);
    ~MediaFfmpegVideoHelper() override;

    MediaFfmpegVideoHelper(const MediaFfmpegVideoHelper&) = delete;
    MediaFfmpegVideoHelper& operator=(const MediaFfmpegVideoHelper&) = delete;

    // return true if success; false otherwise
    bool Init() override;
    void Decode(const uint8_t* frame, size_t size, uint64_t input_pts) override;
    void Flush() override;
    void DeInit() override;

    bool TakeSoftwareFallbackRequest() override;
    std::string BackendName() const override;
    uint32_t BackendTag() const override;

    // True while a hardware device is attached to the decoder (before the
    // first frame this only means the device exists; the decoder may still
    // pick software in get_format).
    bool IsHardwareDecoding() const { return hw_device_type_ != AV_HWDEVICE_TYPE_NONE; }

    // Size of the frame reordering buffer in the decoder.
    int FrameReorderBufferSize() const;

    // Runs the readback / conversion of a decoded frame exactly as the
    // decoder output path does (hardware readback, cropping, I420 layout).
    // Fails when the frame is not convertible. For tests.
    bool ConvertFrameForTesting(AVFrame* frame, MediaSnapshotState::FrameInfo* out);

  private:
    // Opens codec_ctx_ for codec_; `hw` attaches the hardware device.
    bool OpenCodec(bool hw);
    // Tries the hardware device types; true if one was attached.
    bool AttachHwDevice(std::string* why_not);
    static AVPixelFormat GetFormat(AVCodecContext* ctx, const AVPixelFormat* formats);
    // Hardware decoding failed: reopen in software and request the replay.
    void FallbackToSoftware(const std::string& reason);
    // Produces the FrameInfo of `frame` (which may be a hardware frame, read
    // back to I420). Returns false if the frame cannot be converted;
    // `*hw_error` tells whether the hardware readback is what failed.
    bool ConvertFrame(AVFrame* frame, MediaSnapshotState::FrameInfo* out, bool* hw_error);
    // Converts the software frame `src` into decoded_frame_ (I420).
    bool CopyFrame(const AVFrame* src);
    bool CopyFrameWithSwscale(const AVFrame* src, int w, int h);
    void FetchAllFrames();

    std::vector<uint8_t> decoded_frame_;
    std::vector<uint8_t> decoded_frame16_;
    // Scratch chroma planes for CopyFrameWithSwscale (ceil-sized, see there).
    std::vector<uint8_t> sws_chroma_;

    int type_ = 0;
    int thread_count_ = 1;
    HwOptions hw_;

    // ffmpeg stuff
    const AVCodec* codec_ = nullptr;
    AVCodecContext* codec_ctx_ = nullptr;
    AVFrame* frame_ = nullptr;
    AVFrame* sw_frame_ = nullptr;  // readback target for hardware frames
    AVPacket* packet_ = nullptr;
    SwsContext* sws_ctx_ = nullptr;

    // Hardware state: the attached device type (NONE in software mode) and
    // the pixel format its frames carry.
    AVHWDeviceType hw_device_type_ = AV_HWDEVICE_TYPE_NONE;
    AVPixelFormat hw_pix_fmt_ = AV_PIX_FMT_NONE;
    bool hw_format_selected_ = false;  // get_format picked hw_pix_fmt_
    bool hw_failed_ = false;           // never try hardware again
    bool fallback_pending_ = false;    // owner must replay, see base class
    int packets_sent_ = 0;
};

}  // namespace goldfish::media
