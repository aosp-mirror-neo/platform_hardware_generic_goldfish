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

#include "x265_dynamic_encoder.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>

#include "absl/base/no_destructor.h"
#include "absl/log/log.h"
#include "absl/strings/str_cat.h"

extern "C" {
#include <libavutil/avutil.h>
#include <libavutil/pixfmt.h>
}

#include "encoder_frame_convert.h"
#include "goldfish/os/dynamic_library.h"

namespace goldfish::media {
namespace {

#if !defined(_WIN32)
struct X265Nal {
    uint32_t type;
    uint32_t size_bytes;
    uint8_t* payload;
};

constexpr int kX265TypeAuto = 0x0000;
constexpr int kX265TypeIdr = 0x0001;

struct X265DynamicApi {
    goldfish::os::DynamicLibrary library;
    void* (*param_alloc)() = nullptr;
    void (*param_free)(void*) = nullptr;
    int (*param_default_preset)(void*, const char*, const char*) = nullptr;
    int (*param_parse)(void*, const char*, const char*) = nullptr;
    void* (*picture_alloc)() = nullptr;
    void (*picture_free)(void*) = nullptr;
    void (*picture_init)(void*, void*) = nullptr;
    void* (*encoder_open)(void*) = nullptr;
    int (*encoder_headers)(void*, X265Nal**, uint32_t*) = nullptr;
    int (*encoder_encode)(void*, X265Nal**, uint32_t*, void*, void*) = nullptr;
    void (*encoder_close)(void*) = nullptr;

    bool Available() const { return encoder_open != nullptr; }
};

void CollectX265Nals(const X265Nal* nals, uint32_t num_nals, X265EncodedOutput* out) {
    out->data.clear();
    out->is_key = false;
    for (uint32_t i = 0; i < num_nals; ++i) {
        out->data.insert(out->data.end(), nals[i].payload, nals[i].payload + nals[i].size_bytes);
        if (nals[i].type >= 16 && nals[i].type <= 21) {
            out->is_key = true;
        }
    }
}

const X265DynamicApi& GetX265Api() {
    static const absl::NoDestructor<X265DynamicApi> kApi([]() {
        X265DynamicApi a;
        const char* libs[] = {"libx265.so.215", "libx265.so", "libx265.dylib"};
        for (const char* lib : libs) {
            goldfish::os::DynamicLibrary candidate(lib);
            if (candidate.ok()) {
                a.library = std::move(candidate);
                break;
            }
        }
        if (!a.library.ok()) {
            return a;
        }
        a.param_alloc = reinterpret_cast<void* (*)()>(a.library["x265_param_alloc"]);
        a.param_free = reinterpret_cast<void (*)(void*)>(a.library["x265_param_free"]);
        a.param_default_preset = reinterpret_cast<int (*)(void*, const char*, const char*)>(
                a.library["x265_param_default_preset"]);
        a.param_parse = reinterpret_cast<int (*)(void*, const char*, const char*)>(
                a.library["x265_param_parse"]);
        a.picture_alloc = reinterpret_cast<void* (*)()>(a.library["x265_picture_alloc"]);
        a.picture_free = reinterpret_cast<void (*)(void*)>(a.library["x265_picture_free"]);
        a.picture_init = reinterpret_cast<void (*)(void*, void*)>(a.library["x265_picture_init"]);
        a.encoder_headers = reinterpret_cast<int (*)(void*, X265Nal**, uint32_t*)>(
                a.library["x265_encoder_headers"]);
        a.encoder_encode = reinterpret_cast<int (*)(void*, X265Nal**, uint32_t*, void*, void*)>(
                a.library["x265_encoder_encode"]);
        a.encoder_close = reinterpret_cast<void (*)(void*)>(a.library["x265_encoder_close"]);

        // Only accept verified libx265 ABI builds (150..215) whose 64-bit
        // x265_picture layout has been validated; newer ABI builds fall back to
        // the self-contained HEVC I_PCM encoder.
        for (int build = 215; a.encoder_open == nullptr && build >= 150; --build) {
            const std::string sym = absl::StrCat("x265_encoder_open_", build);
            a.encoder_open = reinterpret_cast<void* (*)(void*)>(a.library[sym.c_str()]);
        }
        if (!a.param_alloc || !a.param_free || !a.param_default_preset || !a.param_parse ||
            !a.picture_alloc || !a.picture_free || !a.picture_init || !a.encoder_open ||
            !a.encoder_headers || !a.encoder_encode || !a.encoder_close) {
            a.encoder_open = nullptr;
        }
        return a;
    }());
    return *kApi;
}
#endif  // !defined(_WIN32)

}  // namespace

X265DynamicEncoder::~X265DynamicEncoder() {
    Close();
}

void X265DynamicEncoder::Close() {
#if !defined(_WIN32)
    if (encoder_ != nullptr) {
        GetX265Api().encoder_close(encoder_);
        encoder_ = nullptr;
    }
    if (pic_out_ != nullptr) {
        GetX265Api().picture_free(pic_out_);
        pic_out_ = nullptr;
    }
    if (pic_in_ != nullptr) {
        GetX265Api().picture_free(pic_in_);
        pic_in_ = nullptr;
    }
    if (param_ != nullptr) {
        GetX265Api().param_free(param_);
        param_ = nullptr;
    }
    coded_width_ = 0;
    coded_height_ = 0;
    planes_off_ = 0;
    stride_off_ = 0;
    slice_type_off_ = 0;
#endif
}

bool X265DynamicEncoder::Open(const X265EncoderConfig& config) {
    Close();
#if defined(_WIN32)
    (void)config;
    return false;
#else
    const X265DynamicApi& api = GetX265Api();
    if (!api.Available()) {
        return false;
    }
    // libx265 requires dimensions >= 64x64 and even; fall back to I_PCM for tiny frames.
    if (config.coded_width < 64 || config.coded_height < 64) {
        return false;
    }
    param_ = api.param_alloc();
    if (param_ == nullptr) {
        return false;
    }
    api.param_default_preset(param_, "ultrafast", "zerolatency");
    api.param_parse(param_, "input-res",
                    absl::StrCat(config.coded_width, "x", config.coded_height).c_str());
    api.param_parse(param_, "fps", absl::StrCat(config.fps, "/1").c_str());
    api.param_parse(param_, "input-csp", "i420");
    api.param_parse(param_, "repeat-headers", "1");
    api.param_parse(param_, "annexb", "1");
    api.param_parse(param_, "bframes", "0");
    api.param_parse(param_, "pools", "none");
    api.param_parse(param_, "frame-threads", "1");
    api.param_parse(param_, "keyint", absl::StrCat(config.gop_size).c_str());
    api.param_parse(param_, "bitrate",
                    absl::StrCat(std::max<uint32_t>(10U, config.bitrate_bps / 1000U)).c_str());
    api.param_parse(param_, "log-level", "none");
    api.param_parse(param_, "profile", "main");
    if (config.level_idc >= 30U && config.level_idc <= 186U) {
        const uint32_t major = config.level_idc / 30U;
        const uint32_t minor = (config.level_idc % 30U) / 3U;
        api.param_parse(param_, "level-idc", absl::StrCat(major, ".", minor).c_str());
        api.param_parse(param_, "high-tier", "0");
    }
    const AVColorRange av_range = AvColorRangeFromC2(config.color_range);
    if (av_range == AVCOL_RANGE_JPEG) {
        api.param_parse(param_, "range", "full");
    } else if (av_range == AVCOL_RANGE_MPEG) {
        api.param_parse(param_, "range", "limited");
    }
    const AVColorPrimaries av_prim = AvColorPrimariesFromC2(config.color_primaries);
    if (av_prim != AVCOL_PRI_UNSPECIFIED) {
        api.param_parse(param_, "colorprim", absl::StrCat(static_cast<int>(av_prim)).c_str());
    }
    const AVColorTransferCharacteristic av_trc = AvColorTransferFromC2(config.color_transfer);
    if (av_trc != AVCOL_TRC_UNSPECIFIED) {
        api.param_parse(param_, "transfer", absl::StrCat(static_cast<int>(av_trc)).c_str());
    }
    const AVColorSpace av_spc = AvColorSpaceFromC2(config.color_matrix, config.color_primaries);
    if (av_spc != AVCOL_SPC_UNSPECIFIED) {
        api.param_parse(param_, "colormatrix", absl::StrCat(static_cast<int>(av_spc)).c_str());
    }

    encoder_ = api.encoder_open(param_);
    if (encoder_ == nullptr) {
        Close();
        return false;
    }
    pic_in_ = api.picture_alloc();
    pic_out_ = api.picture_alloc();
    if (pic_in_ == nullptr || pic_out_ == nullptr) {
        Close();
        return false;
    }
    api.picture_init(param_, pic_in_);
    // x265_picture_init zeroes the struct and sets bitDepth=8 and
    // colorSpace=1 (X265_CSP_I420) 12 bytes later. Restrict acceptance to
    // verified 64-bit x265_picture layouts (builds <= 215); if host libx265
    // defaults to 10-bit or has an unexpected ABI layout, fail cleanly so HEVC
    // falls back to I_PCM.
    if constexpr (sizeof(void*) != 8) {
        Close();
        return false;
    }
    constexpr size_t kVerifiedBitDepthOffsets[] = {0x3CU, 0x44U, 0x50U};
    const auto* base = static_cast<const uint8_t*>(pic_in_);
    bool found_layout = false;
    size_t bit_depth_off = 0;
    for (const size_t off : kVerifiedBitDepthOffsets) {
        int32_t bd = 0;
        int32_t csp = 0;
        std::memcpy(&bd, base + off, sizeof(bd));
        std::memcpy(&csp, base + off + 12U, sizeof(csp));
        if (bd == 8 && csp == 1) {
            bit_depth_off = off;
            found_layout = true;
            break;
        }
    }
    if (!found_layout) {
        LOG(WARNING) << "MediaVideoEncoder: unexpected libx265 x265_picture layout "
                        "(bitDepth=8, colorSpace=1 not found); falling back to I_PCM";
        Close();
        return false;
    }
    const bool four_planes = (bit_depth_off >= 0x50);
    const size_t stride_bytes = four_planes ? 16U : 12U;
    const size_t planes_bytes = four_planes ? 32U : 24U;
    if (bit_depth_off < stride_bytes + planes_bytes) {
        LOG(WARNING) << "MediaVideoEncoder: invalid libx265 x265_picture layout offset "
                     << bit_depth_off << "; falling back to I_PCM";
        Close();
        return false;
    }
    stride_off_ = bit_depth_off - stride_bytes;
    planes_off_ = stride_off_ - planes_bytes;
    slice_type_off_ = bit_depth_off + 4U;
    coded_width_ = config.coded_width;
    coded_height_ = config.coded_height;
    return true;
#endif
}

bool X265DynamicEncoder::EncodeI420(const uint8_t* i420, uint64_t pts_us, bool force_key,
                                    X265EncodedOutput* out) {
#if defined(_WIN32)
    (void)i420;
    (void)pts_us;
    (void)force_key;
    (void)out;
    return false;
#else
    if (encoder_ == nullptr || param_ == nullptr || pic_in_ == nullptr || pic_out_ == nullptr) {
        return false;
    }
    const X265DynamicApi& api = GetX265Api();

    api.picture_init(param_, pic_in_);
    api.picture_init(param_, pic_out_);
    const int64_t no_pts = AV_NOPTS_VALUE;
    std::memcpy(pic_out_, &no_pts, sizeof(no_pts));

    auto* base = static_cast<uint8_t*>(pic_in_);
    const uint8_t* p0 = i420;
    const uint8_t* p1 = p0 + static_cast<size_t>(coded_width_) * coded_height_;
    const uint8_t* p2 = p1 + static_cast<size_t>(coded_width_ / 2U) * (coded_height_ / 2U);
    const int32_t s0 = static_cast<int32_t>(coded_width_);
    const int32_t s1 = static_cast<int32_t>(coded_width_ / 2U);
    const int32_t s2 = static_cast<int32_t>(coded_width_ / 2U);
    const int64_t pts = static_cast<int64_t>(pts_us);
    const int32_t slice_type = force_key ? kX265TypeIdr : kX265TypeAuto;

    std::memcpy(base + 0, &pts, sizeof(pts));
    std::memcpy(base + planes_off_ + 0 * sizeof(void*), &p0, sizeof(p0));
    std::memcpy(base + planes_off_ + 1 * sizeof(void*), &p1, sizeof(p1));
    std::memcpy(base + planes_off_ + 2 * sizeof(void*), &p2, sizeof(p2));
    std::memcpy(base + stride_off_ + 0 * sizeof(int32_t), &s0, sizeof(s0));
    std::memcpy(base + stride_off_ + 1 * sizeof(int32_t), &s1, sizeof(s1));
    std::memcpy(base + stride_off_ + 2 * sizeof(int32_t), &s2, sizeof(s2));
    std::memcpy(base + slice_type_off_, &slice_type, sizeof(slice_type));

    X265Nal* nals = nullptr;
    uint32_t num_nals = 0;
    const int ret = api.encoder_encode(encoder_, &nals, &num_nals, pic_in_, pic_out_);
    if (ret < 0) {
        LOG(ERROR) << "MediaVideoEncoder: x265_encoder_encode failed (ret=" << ret << ")";
        return false;
    }
    int64_t out_pts = AV_NOPTS_VALUE;
    std::memcpy(&out_pts, pic_out_, sizeof(out_pts));
    out->pts_us = (out_pts != AV_NOPTS_VALUE) ? static_cast<uint64_t>(out_pts) : pts_us;
    CollectX265Nals(nals, num_nals, out);
    return true;
#endif
}

bool X265DynamicEncoder::Flush(std::vector<X265EncodedOutput>* out) {
#if defined(_WIN32)
    (void)out;
    return true;
#else
    if (encoder_ == nullptr || param_ == nullptr || pic_out_ == nullptr) {
        return true;
    }
    const X265DynamicApi& api = GetX265Api();
    for (;;) {
        api.picture_init(param_, pic_out_);
        const int64_t no_pts = AV_NOPTS_VALUE;
        std::memcpy(pic_out_, &no_pts, sizeof(no_pts));
        X265Nal* nals = nullptr;
        uint32_t num_nals = 0;
        const int ret = api.encoder_encode(encoder_, &nals, &num_nals, nullptr, pic_out_);
        if (ret < 0) {
            LOG(ERROR) << "MediaVideoEncoder: x265_encoder_encode(flush) failed (ret=" << ret
                       << ")";
            return false;
        }
        if (ret == 0 || num_nals == 0) {
            break;
        }
        X265EncodedOutput item;
        int64_t out_pts = AV_NOPTS_VALUE;
        std::memcpy(&out_pts, pic_out_, sizeof(out_pts));
        item.pts_us = (out_pts != AV_NOPTS_VALUE) ? static_cast<uint64_t>(out_pts) : 0;
        CollectX265Nals(nals, num_nals, &item);
        if (!item.data.empty()) {
            out->push_back(std::move(item));
        }
    }
    return true;
#endif
}

}  // namespace goldfish::media
