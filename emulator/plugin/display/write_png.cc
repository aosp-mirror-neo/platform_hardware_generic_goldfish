/* Copyright (C) 2026 The Android Open Source Project
**
** This software is licensed under the terms of the GNU General Public
** License version 2, as published by the Free Software Foundation, and
** may be copied, distributed, and modified under those terms.
**
** This program is distributed in the hope that it will be useful,
** but WITHOUT ANY WARRANTY; without even the implied warranty of
** MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
** GNU General Public License for more details.
*/

#include "goldfish/display/write_png.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <vector>

#include "png.h"

namespace goldfish::display {
namespace {

constexpr size_t kMaxPngDimension = 0x7FFFFFFFU;
constexpr size_t kMinEstimatedPngBytes = 4096U;
constexpr size_t kMaxInitialReserveBytes = static_cast<size_t>(16U) * 1024U * 1024U;
constexpr size_t kEstimatedCompressionDivisor = 8U;

bool ComputeEstimatedPngBytes(size_t n_channels, size_t width, size_t height,
                              size_t* estimated_bytes) {
    if ((n_channels != 3U && n_channels != 4U) || width == 0U || height == 0U ||
        width > kMaxPngDimension || height > kMaxPngDimension) {
        return false;
    }
    if (width > std::numeric_limits<size_t>::max() / n_channels) {
        return false;
    }
    const size_t stride = width * n_channels;
    if (height > std::numeric_limits<size_t>::max() / stride) {
        return false;
    }
    const size_t raw_bytes = stride * height;
    *estimated_bytes = std::clamp<size_t>(raw_bytes / kEstimatedCompressionDivisor,
                                          kMinEstimatedPngBytes, kMaxInitialReserveBytes);
    return true;
}

bool WritePngUserFunction(png_structp p, png_infop pi, unsigned int n_channels, unsigned int width,
                          unsigned int height, const void* pixels) {
    if (setjmp(png_jmpbuf(p)) != 0) {
        return false;
    }

    constexpr int kZBestSpeed = 1;
    png_set_compression_level(p, kZBestSpeed);
    png_set_filter(p, PNG_FILTER_TYPE_BASE, PNG_FILTER_NONE);

    png_set_IHDR(p, pi, width, height, 8,
                 n_channels == 3U ? PNG_COLOR_TYPE_RGB : PNG_COLOR_TYPE_RGB_ALPHA,
                 PNG_INTERLACE_NONE, PNG_COMPRESSION_TYPE_DEFAULT, PNG_FILTER_TYPE_DEFAULT);
    png_write_info(p, pi);

    const auto* upixels = static_cast<const uint8_t*>(pixels);
    const size_t stride = static_cast<size_t>(n_channels) * width;
    for (unsigned int i = 0U; i < height; ++i) {
        png_write_row(p, upixels + (static_cast<size_t>(i) * stride));
    }
    png_write_end(p, nullptr);
    return true;
}

bool EncodePngWithCallback(unsigned int n_channels, unsigned int width, unsigned int height,
                           const void* pixels, void* io_ptr, png_rw_ptr write_fn) {
    png_structp p = png_create_write_struct(PNG_LIBPNG_VER_STRING, nullptr, nullptr, nullptr);
    if (p == nullptr) {
        return false;
    }
    png_infop pi = png_create_info_struct(p);
    if (pi == nullptr) {
        png_destroy_write_struct(&p, nullptr);
        return false;
    }
    png_set_write_fn(p, io_ptr, write_fn, [](png_structp /*png_ptr*/) {});
    const bool result = WritePngUserFunction(p, pi, n_channels, width, height, pixels);
    png_destroy_write_struct(&p, &pi);
    return result;
}

void WritePngChunkToVector(png_structp png_ptr, png_bytep data, png_size_t length) {
    if (length == 0U) {
        return;
    }
    auto* vec = static_cast<std::vector<uint8_t>*>(png_get_io_ptr(png_ptr));
    vec->insert(vec->end(), data, data + length);
}

void WritePngChunkToString(png_structp png_ptr, png_bytep data, png_size_t length) {
    if (length == 0U) {
        return;
    }
    auto* str = static_cast<std::string*>(png_get_io_ptr(png_ptr));
    str->append(reinterpret_cast<const char*>(data), length);
}

template <typename OutputBuffer>
bool EncodePngInto(unsigned int n_channels, unsigned int width, unsigned int height,
                   const void* pixels, OutputBuffer* out, png_rw_ptr write_fn) {
    out->clear();
    size_t estimated_bytes = 0U;
    if (pixels == nullptr ||
        !ComputeEstimatedPngBytes(n_channels, width, height, &estimated_bytes)) {
        return false;
    }
    out->reserve(estimated_bytes);
    if (!EncodePngWithCallback(n_channels, width, height, pixels, out, write_fn)) {
        out->clear();
        return false;
    }
    return true;
}

}  // namespace

bool write_png(unsigned int n_channels, unsigned int width, unsigned int height, const void* pixels,
               std::vector<uint8_t>& png_data) {
    return EncodePngInto(n_channels, width, height, pixels, &png_data, WritePngChunkToVector);
}

bool write_png(unsigned int n_channels, unsigned int width, unsigned int height, const void* pixels,
               std::string& out) {
    return EncodePngInto(n_channels, width, height, pixels, &out, WritePngChunkToString);
}

}  // namespace goldfish::display
