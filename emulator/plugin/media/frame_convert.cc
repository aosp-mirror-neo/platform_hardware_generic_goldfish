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

#include "goldfish/media/frame_convert.h"

#include <cstddef>
#include <cstring>

#include "goldfish/media/GoldfishMediaDefs.h"

extern "C" {
#include <libavutil/pixfmt.h>
}

namespace goldfish::media {

namespace {

// Row copy of 8-bit samples.
void CopyPlane(uint8_t* dst, size_t dst_pitch, const uint8_t* plane, int linesize, int width,
               int height) {
    for (int i = 0; i < height; ++i) {
        std::memcpy(dst + static_cast<size_t>(i) * dst_pitch,
                    plane + static_cast<ptrdiff_t>(i) * linesize, static_cast<size_t>(width));
    }
}

// 16-bit samples downconverted to 8 (`shift` bits dropped).
void CopyPlane16(uint8_t* dst, size_t dst_pitch, const uint8_t* plane, int linesize, int width,
                 int height, int shift) {
    for (int j = 0; j < height; ++j) {
        const uint8_t* row = plane + static_cast<ptrdiff_t>(j) * linesize;
        uint8_t* dst_row = dst + static_cast<size_t>(j) * dst_pitch;
        for (int i = 0; i < width; ++i) {
            uint16_t sample = 0;
            std::memcpy(&sample, row + static_cast<size_t>(i) * sizeof(uint16_t), sizeof(sample));
            dst_row[i] = static_cast<uint8_t>(sample >> shift);
        }
    }
}

// Interleaved UV rows (NV12-like, `bytes` per sample) split into U and V.
void SplitUv(uint8_t* dst_u, uint8_t* dst_v, const uint8_t* plane, int linesize, int width,
             int height, int bytes, int shift) {
    for (int j = 0; j < height; ++j) {
        const uint8_t* row = plane + static_cast<ptrdiff_t>(j) * linesize;
        for (int i = 0; i < width; ++i) {
            const size_t dst_idx = static_cast<size_t>(i) + static_cast<size_t>(j) * width;
            if (bytes == 1) {
                dst_u[dst_idx] = row[static_cast<size_t>(i) * 2];
                dst_v[dst_idx] = row[static_cast<size_t>(i) * 2 + 1];
            } else {
                uint16_t u = 0;
                uint16_t v = 0;
                std::memcpy(&u, row + static_cast<size_t>(i) * 4, sizeof(u));
                std::memcpy(&v, row + static_cast<size_t>(i) * 4 + 2, sizeof(v));
                dst_u[dst_idx] = static_cast<uint8_t>(u >> shift);
                dst_v[dst_idx] = static_cast<uint8_t>(v >> shift);
            }
        }
    }
}

// 16-bit planar copy with optional right-shift (0 for YUV420P10LE, 6 for P010LE).
void CopyPlane16To16(uint8_t* dst, const uint8_t* plane, int linesize, int width, int height,
                     int shift) {
    const size_t row_bytes = static_cast<size_t>(width) * sizeof(uint16_t);
    for (int j = 0; j < height; ++j) {
        const uint8_t* src_row = plane + static_cast<ptrdiff_t>(j) * linesize;
        uint8_t* dst_row = dst + static_cast<size_t>(j) * row_bytes;
        if (shift == 0) {
            std::memcpy(dst_row, src_row, row_bytes);
        } else {
            for (int i = 0; i < width; ++i) {
                uint16_t sample = 0;
                std::memcpy(&sample, src_row + static_cast<size_t>(i) * sizeof(uint16_t),
                            sizeof(sample));
                const uint16_t shifted = static_cast<uint16_t>(sample >> shift);
                std::memcpy(dst_row + static_cast<size_t>(i) * sizeof(uint16_t), &shifted,
                            sizeof(shifted));
            }
        }
    }
}

// Interleaved 16-bit UV (P010LE, 10 bits in MSBs) split into planar U/V uint16_t (10 bits in LSBs).
void SplitP010UvTo16(uint8_t* dst_u, uint8_t* dst_v, const uint8_t* plane, int linesize, int width,
                     int height) {
    const size_t row_bytes = static_cast<size_t>(width) * sizeof(uint16_t);
    for (int j = 0; j < height; ++j) {
        const uint8_t* src_row = plane + static_cast<ptrdiff_t>(j) * linesize;
        uint8_t* u_row = dst_u + static_cast<size_t>(j) * row_bytes;
        uint8_t* v_row = dst_v + static_cast<size_t>(j) * row_bytes;
        for (int i = 0; i < width; ++i) {
            uint16_t u = 0;
            uint16_t v = 0;
            std::memcpy(&u, src_row + static_cast<size_t>(i) * 4, sizeof(u));
            std::memcpy(&v, src_row + static_cast<size_t>(i) * 4 + 2, sizeof(v));
            const uint16_t u10 = static_cast<uint16_t>(u >> 6);
            const uint16_t v10 = static_cast<uint16_t>(v >> 6);
            std::memcpy(u_row + static_cast<size_t>(i) * sizeof(uint16_t), &u10, sizeof(u10));
            std::memcpy(v_row + static_cast<size_t>(i) * sizeof(uint16_t), &v10, sizeof(v10));
        }
    }
}

void FillPlane16(uint8_t* dst, size_t count, uint16_t value) {
    for (size_t i = 0; i < count; ++i) {
        std::memcpy(dst + i * sizeof(uint16_t), &value, sizeof(value));
    }
}

}  // namespace

bool IsNativelyConvertibleFormat(int av_pix_fmt) {
    switch (av_pix_fmt) {
    case AV_PIX_FMT_YUV420P:
    case AV_PIX_FMT_YUVJ420P:
    case AV_PIX_FMT_YUV420P10LE:
    case AV_PIX_FMT_NV12:
    case AV_PIX_FMT_P010LE:
        return true;
    default:
        return false;
    }
}

bool ConvertFrameToI420(const AVFrame* src, std::vector<uint8_t>* out) {
    if (src == nullptr || out == nullptr) {
        return false;
    }
    const int w = src->width;
    const int h = src->height;
    if (w <= 0 || h <= 0 || src->data[0] == nullptr) {
        return false;
    }
    const size_t y_size = static_cast<size_t>(w) * h;
    const int uv_w = w / 2;
    const int uv_h = h / 2;
    switch (src->format) {
    case AV_PIX_FMT_YUV420P10LE:
        if (src->data[1] == nullptr || src->data[2] == nullptr) {
            return false;
        }
        out->assign(I420FrameSize(w, h), 0);
        CopyPlane16(out->data(), static_cast<size_t>(w), src->data[0], src->linesize[0], w, h, 2);
        CopyPlane16(out->data() + y_size, static_cast<size_t>(uv_w), src->data[1], src->linesize[1],
                    uv_w, uv_h, 2);
        CopyPlane16(out->data() + y_size + I420ChromaPlaneSize(w, h), static_cast<size_t>(uv_w),
                    src->data[2], src->linesize[2], uv_w, uv_h, 2);
        return true;
    case AV_PIX_FMT_YUV420P:
    case AV_PIX_FMT_YUVJ420P:
        if (src->data[1] == nullptr || src->data[2] == nullptr) {
            return false;
        }
        out->assign(I420FrameSize(w, h), 0);
        CopyPlane(out->data(), static_cast<size_t>(w), src->data[0], src->linesize[0], w, h);
        CopyPlane(out->data() + y_size, static_cast<size_t>(uv_w), src->data[1], src->linesize[1],
                  uv_w, uv_h);
        CopyPlane(out->data() + y_size + I420ChromaPlaneSize(w, h), static_cast<size_t>(uv_w),
                  src->data[2], src->linesize[2], uv_w, uv_h);
        return true;
    case AV_PIX_FMT_NV12:
        if (src->data[1] == nullptr) {
            return false;
        }
        out->assign(I420FrameSize(w, h), 0);
        CopyPlane(out->data(), static_cast<size_t>(w), src->data[0], src->linesize[0], w, h);
        SplitUv(out->data() + y_size, out->data() + y_size + I420ChromaPlaneSize(w, h),
                src->data[1], src->linesize[1], uv_w, uv_h, 1, 0);
        return true;
    case AV_PIX_FMT_P010LE:
        if (src->data[1] == nullptr) {
            return false;
        }
        out->assign(I420FrameSize(w, h), 0);
        // 16-bit samples with the 10 significant bits on top.
        CopyPlane16(out->data(), static_cast<size_t>(w), src->data[0], src->linesize[0], w, h, 8);
        SplitUv(out->data() + y_size, out->data() + y_size + I420ChromaPlaneSize(w, h),
                src->data[1], src->linesize[1], uv_w, uv_h, 2, 8);
        return true;
    default:
        return false;
    }
}

bool ConvertFrameToI42016(const AVFrame* src, std::vector<uint8_t>* out) {
    const int w = src->width;
    const int h = src->height;
    if (w <= 0 || h <= 0 || src->data[0] == nullptr) {
        return false;
    }
    const size_t y_bytes = static_cast<size_t>(w) * h * sizeof(uint16_t);
    const int uv_w = (w + 1) / 2;
    const int uv_h = (h + 1) / 2;
    const size_t uv_bytes = I42016ChromaPlaneSize(w, h);
    switch (src->format) {
    case AV_PIX_FMT_YUV420P10LE: {
        if (src->data[1] == nullptr || src->data[2] == nullptr) {
            return false;
        }
        out->assign(I42016FrameSize(w, h), 0);
        uint8_t* dst_y = out->data();
        uint8_t* dst_u = dst_y + y_bytes;
        uint8_t* dst_v = dst_u + uv_bytes;
        CopyPlane16To16(dst_y, src->data[0], src->linesize[0], w, h, 0);
        CopyPlane16To16(dst_u, src->data[1], src->linesize[1], uv_w, uv_h, 0);
        CopyPlane16To16(dst_v, src->data[2], src->linesize[2], uv_w, uv_h, 0);
        return true;
    }
    case AV_PIX_FMT_P010LE: {
        if (src->data[1] == nullptr) {
            return false;
        }
        out->assign(I42016FrameSize(w, h), 0);
        uint8_t* dst_y = out->data();
        uint8_t* dst_u = dst_y + y_bytes;
        uint8_t* dst_v = dst_u + uv_bytes;
        CopyPlane16To16(dst_y, src->data[0], src->linesize[0], w, h, 6);
        SplitP010UvTo16(dst_u, dst_v, src->data[1], src->linesize[1], uv_w, uv_h);
        return true;
    }
    case AV_PIX_FMT_GRAY10LE: {
        out->assign(I42016FrameSize(w, h), 0);
        uint8_t* dst_y = out->data();
        uint8_t* dst_u = dst_y + y_bytes;
        uint8_t* dst_v = dst_u + uv_bytes;
        CopyPlane16To16(dst_y, src->data[0], src->linesize[0], w, h, 0);
        const size_t uv_samples = static_cast<size_t>(uv_w) * uv_h;
        FillPlane16(dst_u, uv_samples, 512);
        FillPlane16(dst_v, uv_samples, 512);
        return true;
    }
    default:
        return false;
    }
}

}  // namespace goldfish::media
