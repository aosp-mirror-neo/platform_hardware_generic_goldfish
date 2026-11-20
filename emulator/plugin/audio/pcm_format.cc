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

#include "goldfish/audio/pcm_format.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>

namespace goldfish::audio {
namespace {

template <typename Float>
int32_t RoundToInt32(Float scaled) {
    return static_cast<int32_t>(scaled + std::copysign(Float{0.5}, scaled));
}

template <typename Float>
Float ClampFloat(Float value, Float lo, Float hi) {
    return std::max(std::min(value, hi), lo);
}

uint8_t EncodeS8(float sample) {
    const float clamped = ClampFloat(sample * 128.0F, -128.0F, 127.0F);
    const auto v = static_cast<int8_t>(RoundToInt32(clamped));
    return std::bit_cast<uint8_t>(v);
}

uint8_t EncodeU8(float sample) {
    return static_cast<uint8_t>(EncodeS8(sample) ^ 0x80U);
}

uint16_t EncodeS16(float sample) {
    const float clamped = ClampFloat(sample * 32768.0F, -32768.0F, 32767.0F);
    const auto s = static_cast<int16_t>(RoundToInt32(clamped));
    return std::bit_cast<uint16_t>(s);
}

uint16_t EncodeU16(float sample) {
    return static_cast<uint16_t>(EncodeS16(sample) ^ 0x8000U);
}

uint32_t EncodeS32(float sample) {
    if (sample >= 1.0F) {
        return 0x7fffffffU;
    }
    const float clamped = std::max(sample * 2147483648.0F, -2147483648.0F);
    return std::bit_cast<uint32_t>(RoundToInt32(clamped));
}

uint32_t EncodeU32(float sample) {
    return EncodeS32(sample) ^ 0x80000000U;
}

uint32_t EncodeF32(float sample) {
    return std::bit_cast<uint32_t>(ClampFloat(sample, -1.0F, 1.0F));
}

uint8_t ScaleS8(uint8_t raw, float gain) {
    const float decoded = static_cast<float>(std::bit_cast<int8_t>(raw)) * (1.0F / 128.0F);
    return EncodeS8(decoded * gain);
}

uint8_t ScaleU8(uint8_t raw, float gain) {
    return static_cast<uint8_t>(ScaleS8(static_cast<uint8_t>(raw ^ 0x80U), gain) ^ 0x80U);
}

uint16_t ScaleS16(uint16_t raw, float gain) {
    const float decoded = static_cast<float>(std::bit_cast<int16_t>(raw)) * (1.0F / 32768.0F);
    return EncodeS16(decoded * gain);
}

uint16_t ScaleU16(uint16_t raw, float gain) {
    return static_cast<uint16_t>(ScaleS16(static_cast<uint16_t>(raw ^ 0x8000U), gain) ^ 0x8000U);
}

uint32_t ScaleS32(uint32_t raw, float gain) {
    // Keep double precision so 32-bit integer samples do not lose their low 8
    // bits to a 24-bit float mantissa, while clamping before inline rounding
    // avoids out-of-line std::llround calls and long long overflow on large
    // finite gains.
    constexpr double kMinScaledBeforeRound =
            static_cast<double>(std::numeric_limits<int32_t>::min()) + 0.5;
    constexpr double kMaxScaledBeforeRound =
            static_cast<double>(std::numeric_limits<int32_t>::max()) - 0.5;
    const double scaled =
            static_cast<double>(std::bit_cast<int32_t>(raw)) * static_cast<double>(gain);
    const double clamped = ClampFloat(scaled, kMinScaledBeforeRound, kMaxScaledBeforeRound);
    return std::bit_cast<uint32_t>(RoundToInt32(clamped));
}

uint32_t ScaleU32(uint32_t raw, float gain) {
    return ScaleS32(raw ^ 0x80000000U, gain) ^ 0x80000000U;
}

uint32_t ScaleF32(uint32_t raw, float gain) {
    const float f = std::bit_cast<float>(raw);
    const float decoded = std::isnan(f) ? 0.0F : f;
    return EncodeF32(decoded * gain);
}

template <typename Word, bool kSwapEndian>
Word ReadSampleWord(const uint8_t* src) {
    Word raw = 0;
    std::memcpy(&raw, src, sizeof(Word));
    if constexpr (sizeof(Word) > 1 && kSwapEndian) {
        raw = std::byteswap(raw);
    }
    return raw;
}

template <typename Word, bool kSwapEndian>
void WriteSampleWord(Word raw, uint8_t* dst) {
    if constexpr (sizeof(Word) > 1 && kSwapEndian) {
        raw = std::byteswap(raw);
    }
    std::memcpy(dst, &raw, sizeof(Word));
}

template <typename Word>
void WriteSampleWord(Word raw, bool swap_endian, uint8_t* dst) {
    if (swap_endian) {
        WriteSampleWord<Word, true>(raw, dst);
    } else {
        WriteSampleWord<Word, false>(raw, dst);
    }
}

template <bool kSwapEndian, auto kEncodeSample>
void EncodeSamplesLoop(const float* samples, size_t sample_count, uint8_t* dst) {
    using Word = decltype(kEncodeSample(0.0F));
    for (size_t i = 0; i < sample_count; ++i) {
        WriteSampleWord<Word, kSwapEndian>(kEncodeSample(samples[i]), dst + i * sizeof(Word));
    }
}

template <auto kEncodeSample>
void DispatchEndianSamplesLoop(bool swap_endian, const float* samples, size_t sample_count,
                               uint8_t* dst) {
    if (swap_endian) {
        EncodeSamplesLoop<true, kEncodeSample>(samples, sample_count, dst);
    } else {
        EncodeSamplesLoop<false, kEncodeSample>(samples, sample_count, dst);
    }
}

template <bool kSwapEndian, auto kScaleSample>
void ScaleSamplesLoop(uint8_t* bytes, size_t sample_count, float gain) {
    using Word = decltype(kScaleSample({}, 0.0F));
    for (size_t i = 0; i < sample_count; ++i) {
        uint8_t* sample_ptr = bytes + i * sizeof(Word);
        const Word raw = ReadSampleWord<Word, kSwapEndian>(sample_ptr);
        WriteSampleWord<Word, kSwapEndian>(kScaleSample(raw, gain), sample_ptr);
    }
}

template <auto kScaleSample>
void DispatchEndianScaleLoop(bool swap_endian, uint8_t* bytes, size_t sample_count, float gain) {
    if (swap_endian) {
        ScaleSamplesLoop<true, kScaleSample>(bytes, sample_count, gain);
    } else {
        ScaleSamplesLoop<false, kScaleSample>(bytes, sample_count, gain);
    }
}

}  // namespace

void EncodeGuestSample(GuestPcmFormat format, bool swap_endian, float sample, uint8_t* dst) {
    switch (format) {
    case GuestPcmFormat::kS8:
        WriteSampleWord(EncodeS8(sample), /*swap_endian=*/false, dst);
        return;
    case GuestPcmFormat::kU8:
        WriteSampleWord(EncodeU8(sample), /*swap_endian=*/false, dst);
        return;
    case GuestPcmFormat::kS16:
        WriteSampleWord(EncodeS16(sample), swap_endian, dst);
        return;
    case GuestPcmFormat::kU16:
        WriteSampleWord(EncodeU16(sample), swap_endian, dst);
        return;
    case GuestPcmFormat::kS32:
        WriteSampleWord(EncodeS32(sample), swap_endian, dst);
        return;
    case GuestPcmFormat::kU32:
        WriteSampleWord(EncodeU32(sample), swap_endian, dst);
        return;
    case GuestPcmFormat::kF32:
        WriteSampleWord(EncodeF32(sample), swap_endian, dst);
        return;
    }
}

void EncodeGuestSamples(const GuestAudioConfig& config, const float* samples, size_t sample_count,
                        uint8_t* dst) {
    const bool swap_endian = config.big_endian != (std::endian::native == std::endian::big);
    switch (config.format) {
    case GuestPcmFormat::kS8:
        EncodeSamplesLoop<false, EncodeS8>(samples, sample_count, dst);
        return;
    case GuestPcmFormat::kU8:
        EncodeSamplesLoop<false, EncodeU8>(samples, sample_count, dst);
        return;
    case GuestPcmFormat::kS16:
        DispatchEndianSamplesLoop<EncodeS16>(swap_endian, samples, sample_count, dst);
        return;
    case GuestPcmFormat::kU16:
        DispatchEndianSamplesLoop<EncodeU16>(swap_endian, samples, sample_count, dst);
        return;
    case GuestPcmFormat::kS32:
        DispatchEndianSamplesLoop<EncodeS32>(swap_endian, samples, sample_count, dst);
        return;
    case GuestPcmFormat::kU32:
        DispatchEndianSamplesLoop<EncodeU32>(swap_endian, samples, sample_count, dst);
        return;
    case GuestPcmFormat::kF32:
        DispatchEndianSamplesLoop<EncodeF32>(swap_endian, samples, sample_count, dst);
        return;
    }
}

void FillSourceSilence(SampleFormat format, void* dst, size_t byte_count) {
    if (byte_count == 0) {
        return;
    }
    const int fill = (format == SampleFormat::kU8) ? 0x80 : 0x00;
    std::memset(dst, fill, byte_count);
}

void FillGuestSilence(GuestPcmFormat format, bool big_endian, void* dst, size_t byte_count) {
    if (byte_count == 0) {
        return;
    }
    auto* out = static_cast<uint8_t*>(dst);
    switch (format) {
    case GuestPcmFormat::kU8:
        std::memset(out, 0x80, byte_count);
        return;
    case GuestPcmFormat::kS8:
    case GuestPcmFormat::kS16:
    case GuestPcmFormat::kS32:
    case GuestPcmFormat::kF32:
        std::memset(out, 0x00, byte_count);
        return;
    case GuestPcmFormat::kU16: {
        const uint8_t hi = big_endian ? 0x80 : 0x00;
        const uint8_t lo = big_endian ? 0x00 : 0x80;
        size_t i = 0;
        for (; i + 1 < byte_count; i += 2) {
            out[i] = hi;
            out[i + 1] = lo;
        }
        if (i < byte_count) {
            out[i] = 0;
        }
        return;
    }
    case GuestPcmFormat::kU32: {
        const std::array<uint8_t, 4> pattern =
                big_endian ? std::array<uint8_t, 4>{0x80, 0x00, 0x00, 0x00}
                           : std::array<uint8_t, 4>{0x00, 0x00, 0x00, 0x80};
        size_t i = 0;
        for (; i + 3 < byte_count; i += 4) {
            std::memcpy(out + i, pattern.data(), pattern.size());
        }
        for (; i < byte_count; ++i) {
            out[i] = 0;
        }
        return;
    }
    }
}

void ScaleGuestPcmBuffer(GuestPcmFormat format, bool big_endian, float gain, void* buffer,
                         size_t byte_count) {
    if (byte_count == 0 || buffer == nullptr || gain == 1.0F) {
        return;
    }
    if (!std::isfinite(gain) || gain <= 0.0F) {
        FillGuestSilence(format, big_endian, buffer, byte_count);
        return;
    }

    auto* bytes = static_cast<uint8_t*>(buffer);
    const size_t sample_count = byte_count / BytesPerGuestSample(format);
    const bool swap_endian = big_endian != (std::endian::native == std::endian::big);

    switch (format) {
    case GuestPcmFormat::kS8:
        ScaleSamplesLoop<false, ScaleS8>(bytes, sample_count, gain);
        return;
    case GuestPcmFormat::kU8:
        ScaleSamplesLoop<false, ScaleU8>(bytes, sample_count, gain);
        return;
    case GuestPcmFormat::kS16:
        DispatchEndianScaleLoop<ScaleS16>(swap_endian, bytes, sample_count, gain);
        return;
    case GuestPcmFormat::kU16:
        DispatchEndianScaleLoop<ScaleU16>(swap_endian, bytes, sample_count, gain);
        return;
    case GuestPcmFormat::kS32:
        DispatchEndianScaleLoop<ScaleS32>(swap_endian, bytes, sample_count, gain);
        return;
    case GuestPcmFormat::kU32:
        DispatchEndianScaleLoop<ScaleU32>(swap_endian, bytes, sample_count, gain);
        return;
    case GuestPcmFormat::kF32:
        DispatchEndianScaleLoop<ScaleF32>(swap_endian, bytes, sample_count, gain);
        return;
    }
}

}  // namespace goldfish::audio
