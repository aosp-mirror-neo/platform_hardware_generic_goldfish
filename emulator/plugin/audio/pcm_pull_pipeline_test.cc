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

#include "goldfish/audio/pcm_pull_pipeline.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <numbers>
#include <vector>

namespace goldfish::audio {
namespace {

TEST(PcmPullPipelineTest, MatchingFormatsKeepExactSamplesAndPadUnderrun) {
    PcmPullPipeline pipeline(
            AudioStreamConfig{.sample_rate_hz = 48000, .channels = 1, .format = SampleFormat::kS16},
            GuestAudioConfig{
                .sample_rate_hz = 48000, .channels = 1, .format = GuestPcmFormat::kS16});

    std::vector<int16_t> out(6, 9999);
    pipeline.Pull(out.size(), out.data(), [](void* dst, size_t max_frames) -> size_t {
        EXPECT_EQ(max_frames, 6U);
        const int16_t samples[4] = {1000, -2000, 3000, -4000};
        std::memcpy(dst, samples, sizeof(samples));
        return 4;  // Simulate partial underrun of 2 frames.
    });

    const std::vector<int16_t> expected = {1000, -2000, 3000, -4000, 0, 0};
    EXPECT_EQ(out, expected);
}

TEST(PcmPullPipelineTest, UnsignedUnderrunPadsWithMidpointSilence) {
    PcmPullPipeline u8_pipeline(
            AudioStreamConfig{.sample_rate_hz = 16000, .channels = 1, .format = SampleFormat::kU8},
            GuestAudioConfig{
                .sample_rate_hz = 16000, .channels = 1, .format = GuestPcmFormat::kU8});

    std::vector<uint8_t> u8_out(4, 0x00);
    u8_pipeline.Pull(4, u8_out.data(), [](void*, size_t) -> size_t { return 0; });
    EXPECT_EQ(u8_out, (std::vector<uint8_t>{0x80, 0x80, 0x80, 0x80}));

    PcmPullPipeline u16_be_pipeline(
            AudioStreamConfig{.sample_rate_hz = 16000, .channels = 1, .format = SampleFormat::kS16},
            GuestAudioConfig{.sample_rate_hz = 16000,
                             .channels = 1,
                             .format = GuestPcmFormat::kU16,
                             .big_endian = true});

    std::vector<uint8_t> u16_bytes(4, 0x00);
    u16_be_pipeline.Pull(2, u16_bytes.data(), [](void*, size_t) -> size_t { return 0; });
    // Big-endian 0x8000 -> [0x80, 0x00, 0x80, 0x00].
    EXPECT_EQ(u16_bytes, (std::vector<uint8_t>{0x80, 0x00, 0x80, 0x00}));
}

TEST(PcmPullPipelineTest, StereoFloatToMonoS16DownmixesCorrectly) {
    PcmPullPipeline pipeline(
            AudioStreamConfig{.sample_rate_hz = 48000, .channels = 2, .format = SampleFormat::kF32},
            GuestAudioConfig{
                .sample_rate_hz = 48000, .channels = 1, .format = GuestPcmFormat::kS16});

    std::vector<int16_t> out(3, 0);
    pipeline.Pull(3, out.data(), [](void* dst, size_t max_frames) -> size_t {
        EXPECT_EQ(max_frames, 3U);
        // Frame 0: (0.5, 0.5) -> 0.5 (~16384)
        // Frame 1: (1.0, -1.0) -> 0.0 (0)
        // Frame 2: (-0.5, -0.5) -> -0.5 (-16384)
        const float src[6] = {0.5F, 0.5F, 1.0F, -1.0F, -0.5F, -0.5F};
        std::memcpy(dst, src, sizeof(src));
        return 3;
    });

    EXPECT_NEAR(out[0], 16384, 2);
    EXPECT_EQ(out[1], 0);
    EXPECT_NEAR(out[2], -16384, 2);
}

TEST(PcmPullPipelineTest, MonoS16ToStereoF32UpmixesAndAppliesGuestVolume) {
    PcmPullPipeline pipeline(
            AudioStreamConfig{.sample_rate_hz = 16000, .channels = 1, .format = SampleFormat::kS16},
            GuestAudioConfig{
                .sample_rate_hz = 16000, .channels = 2, .format = GuestPcmFormat::kF32});

    GuestChannelVolume vol;
    vol.mute = false;
    vol.channels = 2;
    vol.gain[0] = 255;  // Full gain on left.
    vol.gain[1] = 128;  // ~Half gain on right.
    pipeline.SetVolume(vol);

    std::vector<float> out(4, 0.0F);
    pipeline.Pull(2, out.data(), [](void* dst, size_t max_frames) -> size_t {
        EXPECT_EQ(max_frames, 2U);
        const int16_t src[2] = {16384, -16384};  // +0.5, -0.5
        std::memcpy(dst, src, sizeof(src));
        return 2;
    });

    EXPECT_NEAR(out[0], 0.5F, 0.005F);
    EXPECT_NEAR(out[1], 0.5F * (128.0F / 255.0F), 0.005F);
    EXPECT_NEAR(out[2], -0.5F, 0.005F);
    EXPECT_NEAR(out[3], -0.5F * (128.0F / 255.0F), 0.005F);

    vol.mute = true;
    pipeline.SetVolume(vol);
    pipeline.Pull(2, out.data(), [](void* dst, size_t /*max_frames*/) -> size_t {
        const int16_t src[2] = {32767, 32767};
        std::memcpy(dst, src, sizeof(src));
        return 2;
    });
    EXPECT_EQ(out, (std::vector<float>{0.0F, 0.0F, 0.0F, 0.0F}));
}

TEST(PcmPullPipelineTest, Resamples48KhzStereoTo16KhzMonoPreserving1KhzSineTone) {
    // WebRTC inbound audio (48 kHz stereo S16) -> Android voice recognition (16 kHz mono S16).
    PcmPullPipeline pipeline(
            AudioStreamConfig{.sample_rate_hz = 48000, .channels = 2, .format = SampleFormat::kS16},
            GuestAudioConfig{
                .sample_rate_hz = 16000, .channels = 1, .format = GuestPcmFormat::kS16});

    size_t source_cursor = 0;
    constexpr double kToneHz = 1000.0;
    constexpr double kAmplitude = 20000.0;

    auto pull_sine = [&source_cursor](void* dst, size_t max_frames) -> size_t {
        auto* out = static_cast<int16_t*>(dst);
        for (size_t i = 0; i < max_frames; ++i) {
            const double t = static_cast<double>(source_cursor + i) / 48000.0;
            const auto sample = static_cast<int16_t>(
                    std::lround(kAmplitude * std::sin(2.0 * std::numbers::pi * kToneHz * t)));
            out[2 * i] = sample;
            out[2 * i + 1] = sample;
        }
        source_cursor += max_frames;
        return max_frames;
    };

    // Pull in odd-sized guest chunks (137 frames) to exercise resampler boundary continuity.
    std::vector<int16_t> guest_pcm;
    guest_pcm.reserve(1600);
    for (int iter = 0; iter < 12; ++iter) {
        std::vector<int16_t> chunk(137, 0);
        pipeline.Pull(chunk.size(), chunk.data(), pull_sine);
        guest_pcm.insert(guest_pcm.end(), chunk.begin(), chunk.end());
    }

    // Skip initial 64 frames of sinc filter warm-up delay and measure zero-crossings & RMS
    // over 1000 steady-state samples at 16 kHz (1 kHz = 16 samples/period -> ~125 zero-crossings).
    constexpr size_t kStart = 64;
    constexpr size_t kWindow = 1000;
    double sum_sq = 0.0;
    size_t zero_crossings = 0;
    for (size_t i = kStart; i < kStart + kWindow; ++i) {
        const double s = static_cast<double>(guest_pcm[i]);
        sum_sq += s * s;
        if ((guest_pcm[i - 1] < 0 && guest_pcm[i] >= 0) ||
            (guest_pcm[i - 1] >= 0 && guest_pcm[i] < 0)) {
            ++zero_crossings;
        }
    }

    const double rms = std::sqrt(sum_sq / static_cast<double>(kWindow));
    const double expected_rms = kAmplitude / std::numbers::sqrt2;
    EXPECT_NEAR(rms, expected_rms, expected_rms * 0.05);
    EXPECT_NEAR(static_cast<double>(zero_crossings), 125.0, 3.0);
}

TEST(PcmPullPipelineTest, ResamplesStereo44100ToStereo48000KeepingChannelsIndependent) {
    // Left channel = +0.5 DC, Right channel = -0.5 DC across stereo -> stereo sinc resampling.
    PcmPullPipeline pipeline(
            AudioStreamConfig{.sample_rate_hz = 44100, .channels = 2, .format = SampleFormat::kF32},
            GuestAudioConfig{
                .sample_rate_hz = 48000, .channels = 2, .format = GuestPcmFormat::kF32});

    std::vector<float> out(size_t{480} * 2, 0.0F);
    pipeline.Pull(480, out.data(), [](void* dst, size_t max_frames) -> size_t {
        auto* f = static_cast<float*>(dst);
        for (size_t i = 0; i < max_frames; ++i) {
            f[2 * i] = 0.5F;
            f[2 * i + 1] = -0.5F;
        }
        return max_frames;
    });

    // After filter group delay (~32 frames), left must converge to +0.5F and right to -0.5F.
    for (size_t frame = 64; frame < 480; ++frame) {
        EXPECT_NEAR(out[2 * frame], 0.5F, 0.02F);
        EXPECT_NEAR(out[2 * frame + 1], -0.5F, 0.02F);
    }
}

TEST(PcmPullPipelineTest, RemixesMultiChannelFourToTwoAndTwoToFourAndFourToMono) {
    // 1. 4-channel -> 2-channel modular folding:
    //    dst_ch0 = (src_ch0 + src_ch2) / 2, dst_ch1 = (src_ch1 + src_ch3) / 2.
    {
        PcmPullPipeline downmix_4_to_2(
                AudioStreamConfig{
                    .sample_rate_hz = 48000, .channels = 4, .format = SampleFormat::kF32},
                GuestAudioConfig{
                    .sample_rate_hz = 48000, .channels = 2, .format = GuestPcmFormat::kF32});
        std::array<float, 4> out{};
        downmix_4_to_2.Pull(2, out.data(), [](void* dst, size_t /*max_frames*/) -> size_t {
            const float src[8] = {
                0.2F, 0.4F, 0.6F, 0.8F, -0.2F, -0.4F, -0.6F, -0.8F,
            };
            std::memcpy(dst, src, sizeof(src));
            return 2;
        });
        EXPECT_NEAR(out[0], 0.4F, 1e-5F);
        EXPECT_NEAR(out[1], 0.6F, 1e-5F);
        EXPECT_NEAR(out[2], -0.4F, 1e-5F);
        EXPECT_NEAR(out[3], -0.6F, 1e-5F);
    }

    // 2. 2-channel -> 4-channel modular upmix:
    //    dst_ch0 = src_ch0, dst_ch1 = src_ch1, dst_ch2 = src_ch0, dst_ch3 = src_ch1.
    {
        PcmPullPipeline upmix_2_to_4(
                AudioStreamConfig{
                    .sample_rate_hz = 48000, .channels = 2, .format = SampleFormat::kF32},
                GuestAudioConfig{
                    .sample_rate_hz = 48000, .channels = 4, .format = GuestPcmFormat::kF32});
        std::array<float, 4> out{};
        upmix_2_to_4.Pull(1, out.data(), [](void* dst, size_t /*max_frames*/) -> size_t {
            const float src[2] = {0.25F, -0.75F};
            std::memcpy(dst, src, sizeof(src));
            return 1;
        });
        EXPECT_FLOAT_EQ(out[0], 0.25F);
        EXPECT_FLOAT_EQ(out[1], -0.75F);
        EXPECT_FLOAT_EQ(out[2], 0.25F);
        EXPECT_FLOAT_EQ(out[3], -0.75F);
    }

    // 3. 4-channel -> 1-channel mono average.
    {
        PcmPullPipeline downmix_4_to_1(
                AudioStreamConfig{
                    .sample_rate_hz = 48000, .channels = 4, .format = SampleFormat::kF32},
                GuestAudioConfig{
                    .sample_rate_hz = 48000, .channels = 1, .format = GuestPcmFormat::kF32});
        float out = 0.0F;
        downmix_4_to_1.Pull(1, &out, [](void* dst, size_t /*max_frames*/) -> size_t {
            const float src[4] = {0.1F, 0.3F, 0.5F, 0.7F};
            std::memcpy(dst, src, sizeof(src));
            return 1;
        });
        EXPECT_NEAR(out, 0.4F, 1e-5F);
    }
}

TEST(PcmPullPipelineTest, EncodesBigEndianGuestFormatsAndSanitizesNonFiniteFloats) {
    // Big-endian S16 with NaN sanitization and saturation clamping.
    {
        PcmPullPipeline s16_be(
                AudioStreamConfig{
                    .sample_rate_hz = 48000, .channels = 1, .format = SampleFormat::kF32},
                GuestAudioConfig{.sample_rate_hz = 48000,
                                 .channels = 1,
                                 .format = GuestPcmFormat::kS16,
                                 .big_endian = true});
        std::array<uint8_t, 8> raw{};
        s16_be.Pull(4, raw.data(), [](void* dst, size_t /*max_frames*/) -> size_t {
            const float src[4] = {
                0.5F,
                std::numeric_limits<float>::quiet_NaN(),
                2.5F,
                -2.5F,
            };
            std::memcpy(dst, src, sizeof(src));
            return 4;
        });
        // Frame 0: +0.5F -> 0x4000 big-endian.
        EXPECT_EQ(raw[0], 0x40);
        EXPECT_EQ(raw[1], 0x00);
        // Frame 1: NaN -> 0.0F -> 0x0000.
        EXPECT_EQ(raw[2], 0x00);
        EXPECT_EQ(raw[3], 0x00);
        // Frame 2: +2.5F -> clamped +1.0F -> 0x7FFF big-endian.
        EXPECT_EQ(raw[4], 0x7F);
        EXPECT_EQ(raw[5], 0xFF);
        // Frame 3: -2.5F -> clamped -1.0F -> 0x8000 big-endian.
        EXPECT_EQ(raw[6], 0x80);
        EXPECT_EQ(raw[7], 0x00);
    }

    // Big-endian U16 and U32 short-read silence padding must byte-swap the unsigned midpoint
    // (0x8000 -> {0x80, 0x00} and 0x80000000 -> {0x80, 0x00, 0x00, 0x00}).
    {
        std::array<uint8_t, 4> u16_be_silence = {0xFF, 0xFF, 0xFF, 0xFF};
        FillGuestSilence(GuestPcmFormat::kU16, /*big_endian=*/true, u16_be_silence.data(),
                         u16_be_silence.size());
        EXPECT_EQ(u16_be_silence, (std::array<uint8_t, 4>{0x80, 0x00, 0x80, 0x00}));

        std::array<uint8_t, 4> u32_be_silence = {0xFF, 0xFF, 0xFF, 0xFF};
        FillGuestSilence(GuestPcmFormat::kU32, /*big_endian=*/true, u32_be_silence.data(),
                         u32_be_silence.size());
        EXPECT_EQ(u32_be_silence, (std::array<uint8_t, 4>{0x80, 0x00, 0x00, 0x00}));
    }
}

TEST(PcmPullPipelineTest, InputMutedAdvancesSourceWhileOutputtingGuestFormatSilence) {
    PcmPullPipeline same_format_pipeline(
            AudioStreamConfig{.sample_rate_hz = 48000, .channels = 1, .format = SampleFormat::kS16},
            GuestAudioConfig{
                .sample_rate_hz = 48000, .channels = 1, .format = GuestPcmFormat::kS16});

    size_t pulled_frames = 0;
    std::vector<int16_t> s16_out(8, 1234);
    same_format_pipeline.Pull(
            s16_out.size(), s16_out.data(),
            [&pulled_frames](void* dst, size_t max_frames) -> size_t {
                pulled_frames += max_frames;
                auto* s = static_cast<int16_t*>(dst);
                std::fill(s, s + max_frames, static_cast<int16_t>(20000));
                return max_frames;
            },
            /*input_muted=*/true, /*input_gain=*/1.0F);
    EXPECT_EQ(pulled_frames, 8U);
    EXPECT_EQ(s16_out, std::vector<int16_t>(8, 0));

    // Also verify unsigned U8 midpoint silence when muted across sample-rate conversion.
    PcmPullPipeline resampled_u8(
            AudioStreamConfig{.sample_rate_hz = 48000, .channels = 1, .format = SampleFormat::kS16},
            GuestAudioConfig{
                .sample_rate_hz = 16000, .channels = 1, .format = GuestPcmFormat::kU8});
    size_t resampled_source_pulled = 0;
    std::vector<uint8_t> u8_out(160, 0x00);
    resampled_u8.Pull(
            u8_out.size(), u8_out.data(),
            [&resampled_source_pulled](void* dst, size_t max_frames) -> size_t {
                resampled_source_pulled += max_frames;
                auto* s = static_cast<int16_t*>(dst);
                std::fill(s, s + max_frames, static_cast<int16_t>(25000));
                return max_frames;
            },
            /*input_muted=*/true, /*input_gain=*/2.0F);
    EXPECT_GT(resampled_source_pulled, 0U);
    EXPECT_EQ(u8_out, std::vector<uint8_t>(160, 0x80));
}

TEST(PcmPullPipelineTest, InputGainScalesAndClampsWithSaturation) {
    PcmPullPipeline pipeline(
            AudioStreamConfig{.sample_rate_hz = 48000, .channels = 1, .format = SampleFormat::kS16},
            GuestAudioConfig{
                .sample_rate_hz = 48000, .channels = 1, .format = GuestPcmFormat::kS16});

    std::vector<int16_t> half_gain_out(2, 0);
    pipeline.Pull(
            2, half_gain_out.data(),
            [](void* dst, size_t /*max_frames*/) -> size_t {
                const int16_t src[2] = {20000, -10000};
                std::memcpy(dst, src, sizeof(src));
                return 2;
            },
            /*input_muted=*/false, /*input_gain=*/0.5F);
    EXPECT_NEAR(half_gain_out[0], 10000, 2);
    EXPECT_NEAR(half_gain_out[1], -5000, 2);

    std::vector<int16_t> boosted_out(2, 0);
    pipeline.Pull(
            2, boosted_out.data(),
            [](void* dst, size_t /*max_frames*/) -> size_t {
                const int16_t src[2] = {24000, -24000};
                std::memcpy(dst, src, sizeof(src));
                return 2;
            },
            /*input_muted=*/false, /*input_gain=*/4.0F);
    EXPECT_EQ(boosted_out[0], 32767);
    EXPECT_EQ(boosted_out[1], -32768);
}

TEST(PcmPullPipelineTest, ScaleGuestPcmBufferScalesAndClampsInPlace) {
    std::vector<int16_t> samples = {10000, -20000, 30000};
    ScaleGuestPcmBuffer(GuestPcmFormat::kS16, /*big_endian=*/false, 1.5F, samples.data(),
                        samples.size() * sizeof(int16_t));
    EXPECT_NEAR(samples[0], 15000, 2);
    EXPECT_NEAR(samples[1], -30000, 2);
    EXPECT_EQ(samples[2], 32767);

    std::vector<int8_t> s8_samples = {64, -100};
    ScaleGuestPcmBuffer(GuestPcmFormat::kS8, /*big_endian=*/false, 1.5F, s8_samples.data(),
                        s8_samples.size());
    EXPECT_EQ(s8_samples[0], 96);
    EXPECT_EQ(s8_samples[1], -128);

    std::vector<uint8_t> u8_samples = {192, 64};
    ScaleGuestPcmBuffer(GuestPcmFormat::kU8, /*big_endian=*/false, 0.5F, u8_samples.data(),
                        u8_samples.size());
    EXPECT_EQ(u8_samples, (std::vector<uint8_t>{160, 96}));
    ScaleGuestPcmBuffer(GuestPcmFormat::kU8, /*big_endian=*/false, 0.0F, u8_samples.data(),
                        u8_samples.size());
    EXPECT_EQ(u8_samples, (std::vector<uint8_t>{0x80, 0x80}));

    // Big-endian S16 and U16 scaling.
    std::array<uint8_t, 2> s16_be = {0x40, 0x00};  // +16384 in big-endian.
    ScaleGuestPcmBuffer(GuestPcmFormat::kS16, /*big_endian=*/true, 0.5F, s16_be.data(),
                        s16_be.size());
    EXPECT_EQ(s16_be, (std::array<uint8_t, 2>{0x20, 0x00}));

    std::array<uint8_t, 2> u16_be = {0xC0, 0x00};  // 32768 + 16384 in big-endian.
    ScaleGuestPcmBuffer(GuestPcmFormat::kU16, /*big_endian=*/true, 0.5F, u16_be.data(),
                        u16_be.size());
    EXPECT_EQ(u16_be, (std::array<uint8_t, 2>{0xA0, 0x00}));

    // 32-bit signed and unsigned PCM scaling must retain full 32-bit precision (no 24-bit float
    // mantissa truncation of the lower 8 bits).
    std::vector<int32_t> s32_samples = {0x40000123, -0x40000124};
    ScaleGuestPcmBuffer(GuestPcmFormat::kS32, /*big_endian=*/false, 0.5F, s32_samples.data(),
                        s32_samples.size() * sizeof(int32_t));
    EXPECT_NEAR(s32_samples[0], 0x20000092, 1);
    EXPECT_NEAR(s32_samples[1], -0x20000092, 1);

    std::vector<uint32_t> u32_samples = {0x80000000U + 0x40000123U};
    ScaleGuestPcmBuffer(GuestPcmFormat::kU32, /*big_endian=*/false, 0.5F, u32_samples.data(),
                        u32_samples.size() * sizeof(uint32_t));
    EXPECT_NEAR(u32_samples[0], 0x80000000U + 0x20000092U, 1U);

    // Float32 scaling sanitizes NaN to 0.0F and clamps saturation to [-1.0F, 1.0F].
    std::vector<float> f32_samples = {
        0.25F,
        std::numeric_limits<float>::quiet_NaN(),
        0.8F,
        -0.8F,
    };
    ScaleGuestPcmBuffer(GuestPcmFormat::kF32, /*big_endian=*/false, 2.0F, f32_samples.data(),
                        f32_samples.size() * sizeof(float));
    EXPECT_FLOAT_EQ(f32_samples[0], 0.5F);
    EXPECT_FLOAT_EQ(f32_samples[1], 0.0F);
    EXPECT_FLOAT_EQ(f32_samples[2], 1.0F);
    EXPECT_FLOAT_EQ(f32_samples[3], -1.0F);

    // Big-endian S32, U32, and F32 scaling.
    std::array<uint8_t, 4> s32_be = {0x40, 0x00, 0x01, 0x20};
    ScaleGuestPcmBuffer(GuestPcmFormat::kS32, /*big_endian=*/true, 0.5F, s32_be.data(),
                        s32_be.size());
    EXPECT_EQ(s32_be, (std::array<uint8_t, 4>{0x20, 0x00, 0x00, 0x90}));

    std::array<uint8_t, 4> u32_be = {0xC0, 0x00, 0x01, 0x20};
    ScaleGuestPcmBuffer(GuestPcmFormat::kU32, /*big_endian=*/true, 0.5F, u32_be.data(),
                        u32_be.size());
    EXPECT_EQ(u32_be, (std::array<uint8_t, 4>{0xA0, 0x00, 0x00, 0x90}));

    std::array<uint8_t, 4> f32_be = {0x3E, 0x80, 0x00, 0x00};  // +0.25F in big-endian IEEE-754.
    ScaleGuestPcmBuffer(GuestPcmFormat::kF32, /*big_endian=*/true, 2.0F, f32_be.data(),
                        f32_be.size());
    EXPECT_EQ(f32_be, (std::array<uint8_t, 4>{0x3F, 0x00, 0x00, 0x00}));  // +0.5F in big-endian.
}

// Returns a source that fills every requested frame with @p value and counts the frames.
PcmPullPipeline::PullSourceFn ConstantS16(int16_t value, size_t* pulled) {
    return [value, pulled](void* dst, size_t max_frames) -> size_t {
        auto* samples = static_cast<int16_t*>(dst);
        std::fill(samples, samples + max_frames, value);
        *pulled += max_frames;
        return max_frames;
    };
}

TEST(PcmPullPipelineTest, MixIntoSumsSourcesOfDifferentFormats) {
    const GuestAudioConfig guest{
        .sample_rate_hz = 48000, .channels = 2, .format = GuestPcmFormat::kS16};
    PcmPullPipeline mono_s16(
            AudioStreamConfig{.sample_rate_hz = 48000, .channels = 1, .format = SampleFormat::kS16},
            guest);
    PcmPullPipeline stereo_f32(
            AudioStreamConfig{.sample_rate_hz = 48000, .channels = 2, .format = SampleFormat::kF32},
            guest);
    constexpr size_t kFrames = 4;
    std::vector<float> mix(kFrames * 2, 0.0F);
    size_t pulled = 0;

    mono_s16.MixInto(kFrames, mix.data(), ConstantS16(8192, &pulled), false,
                     1.0F);  // 0.25 on both channels.
    stereo_f32.MixInto(
            kFrames, mix.data(),
            [](void* dst, size_t max_frames) -> size_t {
                auto* samples = static_cast<float*>(dst);
                for (size_t i = 0; i < max_frames; ++i) {
                    samples[2 * i] = 0.5F;
                    samples[2 * i + 1] = -0.5F;
                }
                return max_frames;
            },
            false, 1.0F);

    EXPECT_EQ(pulled, kFrames);
    for (size_t i = 0; i < kFrames; ++i) {
        EXPECT_FLOAT_EQ(mix[2 * i], 0.75F);
        EXPECT_FLOAT_EQ(mix[2 * i + 1], -0.25F);
    }
}

TEST(PcmPullPipelineTest, MixIntoAppliesInputGainAndGuestVolumeWithoutClamping) {
    PcmPullPipeline pipeline(
            AudioStreamConfig{.sample_rate_hz = 48000, .channels = 1, .format = SampleFormat::kS16},
            GuestAudioConfig{
                .sample_rate_hz = 48000, .channels = 2, .format = GuestPcmFormat::kS16});
    GuestChannelVolume volume{.channels = 2};
    volume.gain[1] = 0;  // Right channel muted by guest volume.
    pipeline.SetVolume(volume);
    std::vector<float> mix = {0.5F, 0.5F};
    size_t pulled = 0;

    pipeline.MixInto(1, mix.data(), ConstantS16(16384, &pulled), /*input_muted=*/false,
                     /*input_gain=*/4.0F);

    EXPECT_FLOAT_EQ(mix[0], 2.5F);  // 0.5 + 0.5 * 4: sums are clamped only when encoding.
    EXPECT_FLOAT_EQ(mix[1], 0.5F);
}

TEST(PcmPullPipelineTest, MutedMixIntoAdvancesSourceAndResamplerButAddsNothing) {
    PcmPullPipeline pipeline(
            AudioStreamConfig{.sample_rate_hz = 48000, .channels = 1, .format = SampleFormat::kS16},
            GuestAudioConfig{
                .sample_rate_hz = 16000, .channels = 1, .format = GuestPcmFormat::kS16});
    std::vector<float> mix(160, 0.125F);
    size_t pulled = 0;

    pipeline.MixInto(mix.size(), mix.data(), ConstantS16(20000, &pulled), /*input_muted=*/true,
                     1.0F);

    EXPECT_GT(pulled, 0U);
    EXPECT_THAT(mix, ::testing::Each(0.125F));
}

TEST(PcmPullPipelineTest, MixIntoMonoStereoAndMultiChannelApplyPerChannelGains) {
    // 1. Mono -> mono (dst_channels == 1) with odd frame count and non-zero initial mix.
    {
        constexpr size_t kFrames = 19;
        PcmPullPipeline mono_to_mono(
                AudioStreamConfig{
                    .sample_rate_hz = 48000, .channels = 1, .format = SampleFormat::kF32},
                GuestAudioConfig{
                    .sample_rate_hz = 48000, .channels = 1, .format = GuestPcmFormat::kF32});
        GuestChannelVolume volume{.channels = 1};
        volume.gain[0] = 204;  // 204 / 255 == 0.8F
        mono_to_mono.SetVolume(volume);

        std::vector<float> mix(kFrames);
        for (size_t frame = 0; frame < kFrames; ++frame) {
            mix[frame] = 0.1F * static_cast<float>(frame);
        }
        mono_to_mono.MixInto(
                kFrames, mix.data(),
                [](void* dst, size_t max_frames) -> size_t {
                    auto* samples = static_cast<float*>(dst);
                    for (size_t frame = 0; frame < max_frames; ++frame) {
                        samples[frame] = 0.25F;
                    }
                    return max_frames;
                },
                /*input_muted=*/false, /*input_gain=*/0.5F);
        for (size_t frame = 0; frame < kFrames; ++frame) {
            EXPECT_NEAR(mix[frame], 0.1F * static_cast<float>(frame) + 0.1F, 1e-6F)
                    << "at frame " << frame;
        }
    }

    // 2. Mono -> stereo (dst_channels == 2, shared plane) with asymmetric channel gains.
    {
        constexpr size_t kFrames = 19;
        PcmPullPipeline mono_to_stereo(
                AudioStreamConfig{
                    .sample_rate_hz = 48000, .channels = 1, .format = SampleFormat::kF32},
                GuestAudioConfig{
                    .sample_rate_hz = 48000, .channels = 2, .format = GuestPcmFormat::kF32});
        GuestChannelVolume volume{.channels = 2};
        volume.gain[0] = 255;  // 1.0F
        volume.gain[1] = 51;   // 0.2F
        mono_to_stereo.SetVolume(volume);

        std::vector<float> mix(kFrames * 2U, 0.25F);
        mono_to_stereo.MixInto(
                kFrames, mix.data(),
                [](void* dst, size_t max_frames) -> size_t {
                    auto* samples = static_cast<float*>(dst);
                    for (size_t frame = 0; frame < max_frames; ++frame) {
                        samples[frame] = (frame % 2U == 0U) ? 0.5F : -0.5F;
                    }
                    return max_frames;
                },
                /*input_muted=*/false, /*input_gain=*/1.5F);
        for (size_t frame = 0; frame < kFrames; ++frame) {
            const float sample = (frame % 2U == 0U) ? 0.5F : -0.5F;
            EXPECT_NEAR(mix[2 * frame], 0.25F + sample * 1.5F, 1e-6F) << "at frame " << frame;
            EXPECT_NEAR(mix[2 * frame + 1], 0.25F + sample * 0.3F, 1e-6F) << "at frame " << frame;
        }
    }

    // 3. Stereo -> stereo (dst_channels == 2, distinct planes) with asymmetric channel gains.
    {
        constexpr size_t kFrames = 19;
        PcmPullPipeline stereo_to_stereo(
                AudioStreamConfig{
                    .sample_rate_hz = 48000, .channels = 2, .format = SampleFormat::kF32},
                GuestAudioConfig{
                    .sample_rate_hz = 48000, .channels = 2, .format = GuestPcmFormat::kF32});
        GuestChannelVolume volume{.channels = 2};
        volume.gain[0] = 204;  // 0.8F
        volume.gain[1] = 102;  // 0.4F
        stereo_to_stereo.SetVolume(volume);

        std::vector<float> mix(kFrames * 2U, -0.125F);
        stereo_to_stereo.MixInto(
                kFrames, mix.data(),
                [](void* dst, size_t max_frames) -> size_t {
                    auto* samples = static_cast<float*>(dst);
                    for (size_t frame = 0; frame < max_frames; ++frame) {
                        samples[2 * frame] = 0.5F;
                        samples[2 * frame + 1] = -0.25F;
                    }
                    return max_frames;
                },
                /*input_muted=*/false, /*input_gain=*/1.25F);
        for (size_t frame = 0; frame < kFrames; ++frame) {
            EXPECT_NEAR(mix[2 * frame], -0.125F + 0.5F, 1e-6F) << "at frame " << frame;
            EXPECT_NEAR(mix[2 * frame + 1], -0.125F - 0.125F, 1e-6F) << "at frame " << frame;
        }
    }

    // 4. 3-channel -> 5-channel modular wrap (dst_channels > 2) with per-channel gains.
    {
        constexpr size_t kFrames = 17;
        PcmPullPipeline three_to_five(
                AudioStreamConfig{
                    .sample_rate_hz = 48000, .channels = 3, .format = SampleFormat::kF32},
                GuestAudioConfig{
                    .sample_rate_hz = 48000, .channels = 5, .format = GuestPcmFormat::kF32});
        GuestChannelVolume volume{.channels = 5};
        volume.gain[0] = 255;  // 1.0F
        volume.gain[1] = 204;  // 0.8F
        volume.gain[2] = 153;  // 0.6F
        volume.gain[3] = 102;  // 0.4F (wraps to src ch 0)
        volume.gain[4] = 51;   // 0.2F (wraps to src ch 1)
        three_to_five.SetVolume(volume);

        std::vector<float> mix(kFrames * 5U, 0.1F);
        three_to_five.MixInto(
                kFrames, mix.data(),
                [](void* dst, size_t max_frames) -> size_t {
                    auto* samples = static_cast<float*>(dst);
                    for (size_t frame = 0; frame < max_frames; ++frame) {
                        samples[3 * frame] = 0.5F;
                        samples[3 * frame + 1] = -0.5F;
                        samples[3 * frame + 2] = 0.25F;
                    }
                    return max_frames;
                },
                /*input_muted=*/false, /*input_gain=*/1.0F);
        for (size_t frame = 0; frame < kFrames; ++frame) {
            EXPECT_NEAR(mix[5 * frame], 0.1F + 0.5F * 1.0F, 1e-6F) << "at frame " << frame;
            EXPECT_NEAR(mix[5 * frame + 1], 0.1F - 0.5F * 0.8F, 1e-6F) << "at frame " << frame;
            EXPECT_NEAR(mix[5 * frame + 2], 0.1F + 0.25F * 0.6F, 1e-6F) << "at frame " << frame;
            EXPECT_NEAR(mix[5 * frame + 3], 0.1F + 0.5F * 0.4F, 1e-6F) << "at frame " << frame;
            EXPECT_NEAR(mix[5 * frame + 4], 0.1F - 0.5F * 0.2F, 1e-6F) << "at frame " << frame;
        }
    }
}

TEST(PcmPullPipelineTest, MixIntoStepsAcrossMultipleScratchChunks) {
    // Request > 512 frames (kDefaultChunkFrames) to exercise multi-step pointer advancement.
    constexpr size_t kTotalFrames = 1205;
    PcmPullPipeline pipeline(
            AudioStreamConfig{.sample_rate_hz = 48000, .channels = 1, .format = SampleFormat::kS16},
            GuestAudioConfig{
                .sample_rate_hz = 48000, .channels = 2, .format = GuestPcmFormat::kS16});

    std::vector<float> mix(kTotalFrames * 2U, 0.125F);
    size_t cursor = 0;
    pipeline.MixInto(
            kTotalFrames, mix.data(),
            [&cursor](void* dst, size_t max_frames) -> size_t {
                auto* samples = static_cast<int16_t*>(dst);
                for (size_t i = 0; i < max_frames; ++i) {
                    samples[i] = static_cast<int16_t>((cursor + i) % 1024U);
                }
                cursor += max_frames;
                return max_frames;
            },
            /*input_muted=*/false, /*input_gain=*/1.0F);

    EXPECT_EQ(cursor, kTotalFrames);
    for (size_t frame = 0; frame < kTotalFrames; ++frame) {
        const float expected = 0.125F + static_cast<float>(frame % 1024U) / 32768.0F;
        EXPECT_FLOAT_EQ(mix[2 * frame], expected) << "at frame " << frame;
        EXPECT_FLOAT_EQ(mix[2 * frame + 1], expected) << "at frame " << frame;
    }
}

TEST(PcmPullPipelineTest, DeinterleavesStereoAndMultiChannelAcrossOddFramesAndUnderruns) {
    // 1. Stereo S16 -> Stereo F32 across > 512 frames with odd tail and final-chunk underrun.
    {
        constexpr size_t kTotalFrames = 1043;
        constexpr size_t kAvailableFrames = 1037;
        PcmPullPipeline stereo_pipeline(
                AudioStreamConfig{
                    .sample_rate_hz = 48000, .channels = 2, .format = SampleFormat::kS16},
                GuestAudioConfig{
                    .sample_rate_hz = 48000, .channels = 2, .format = GuestPcmFormat::kF32});

        std::vector<float> out(kTotalFrames * 2U, 99.0F);
        size_t cursor = 0;
        stereo_pipeline.Pull(kTotalFrames, out.data(),
                             [&cursor](void* dst, size_t max_frames) -> size_t {
                                 if (cursor >= kAvailableFrames) {
                                     return 0;
                                 }
                                 const size_t got = std::min(max_frames, kAvailableFrames - cursor);
                                 auto* samples = static_cast<int16_t*>(dst);
                                 for (size_t i = 0; i < got; ++i) {
                                     const auto base = static_cast<int16_t>((cursor + i) % 512U);
                                     samples[2 * i] = base;
                                     samples[2 * i + 1] = static_cast<int16_t>(-base);
                                 }
                                 cursor += got;
                                 return got;
                             });

        for (size_t frame = 0; frame < kTotalFrames; ++frame) {
            const float expected =
                    frame < kAvailableFrames ? static_cast<float>(frame % 512U) / 32768.0F : 0.0F;
            EXPECT_FLOAT_EQ(out[2 * frame], expected) << "at frame " << frame;
            EXPECT_FLOAT_EQ(out[2 * frame + 1], -expected) << "at frame " << frame;
        }
    }

    // 2. 3-channel F32 -> 3-channel F32 with odd frame count (multi-channel deinterleave).
    {
        constexpr size_t kFrames = 19;
        PcmPullPipeline tri_pipeline(
                AudioStreamConfig{
                    .sample_rate_hz = 48000, .channels = 3, .format = SampleFormat::kF32},
                GuestAudioConfig{
                    .sample_rate_hz = 48000, .channels = 3, .format = GuestPcmFormat::kF32});

        std::vector<float> out(kFrames * 3U, 0.0F);
        tri_pipeline.Pull(kFrames, out.data(), [](void* dst, size_t max_frames) -> size_t {
            auto* samples = static_cast<float*>(dst);
            for (size_t frame = 0; frame < max_frames; ++frame) {
                const float base = static_cast<float>(frame + 1U) * 0.01F;
                samples[3 * frame] = base;
                samples[3 * frame + 1] = -base;
                samples[3 * frame + 2] = base * 2.0F;
            }
            return max_frames;
        });

        for (size_t frame = 0; frame < kFrames; ++frame) {
            const float base = static_cast<float>(frame + 1U) * 0.01F;
            EXPECT_FLOAT_EQ(out[3 * frame], base) << "at frame " << frame;
            EXPECT_FLOAT_EQ(out[3 * frame + 1], -base) << "at frame " << frame;
            EXPECT_FLOAT_EQ(out[3 * frame + 2], base * 2.0F) << "at frame " << frame;
        }
    }
}

TEST(PcmPullPipelineTest, DownmixesStereoAndAsymmetricMultiChannelAcrossOddFrames) {
    // 1. Stereo S16 -> Mono F32 across odd frame count (SIMD vector + scalar tail).
    {
        constexpr size_t kFrames = 23;
        PcmPullPipeline stereo_to_mono(
                AudioStreamConfig{
                    .sample_rate_hz = 48000, .channels = 2, .format = SampleFormat::kS16},
                GuestAudioConfig{
                    .sample_rate_hz = 48000, .channels = 1, .format = GuestPcmFormat::kF32});

        std::vector<float> out(kFrames, 99.0F);
        stereo_to_mono.Pull(kFrames, out.data(), [](void* dst, size_t max_frames) -> size_t {
            auto* samples = static_cast<int16_t*>(dst);
            for (size_t frame = 0; frame < max_frames; ++frame) {
                samples[2 * frame] = static_cast<int16_t>(frame * 256U);
                samples[2 * frame + 1] = static_cast<int16_t>(frame * 512U);
            }
            return max_frames;
        });

        for (size_t frame = 0; frame < kFrames; ++frame) {
            const float left = static_cast<float>(frame * 256U) / 32768.0F;
            const float right = static_cast<float>(frame * 512U) / 32768.0F;
            EXPECT_FLOAT_EQ(out[frame], (left + right) * 0.5F) << "at frame " << frame;
        }
    }

    // 2. 5-channel F32 -> 3-channel F32 modular downmix with asymmetric contributor counts:
    //    dst_ch0 = (src_ch0 + src_ch3) / 2, dst_ch1 = (src_ch1 + src_ch4) / 2, dst_ch2 = src_ch2.
    {
        constexpr size_t kFrames = 17;
        PcmPullPipeline five_to_three(
                AudioStreamConfig{
                    .sample_rate_hz = 48000, .channels = 5, .format = SampleFormat::kF32},
                GuestAudioConfig{
                    .sample_rate_hz = 48000, .channels = 3, .format = GuestPcmFormat::kF32});

        std::vector<float> out(kFrames * 3U, 0.0F);
        five_to_three.Pull(kFrames, out.data(), [](void* dst, size_t max_frames) -> size_t {
            auto* samples = static_cast<float*>(dst);
            for (size_t frame = 0; frame < max_frames; ++frame) {
                const float scale = (frame % 2U == 0U) ? 1.0F : -1.0F;
                samples[5 * frame] = 0.1F * scale;
                samples[5 * frame + 1] = 0.2F * scale;
                samples[5 * frame + 2] = 0.3F * scale;
                samples[5 * frame + 3] = 0.5F * scale;
                samples[5 * frame + 4] = 0.6F * scale;
            }
            return max_frames;
        });

        for (size_t frame = 0; frame < kFrames; ++frame) {
            const float scale = (frame % 2U == 0U) ? 1.0F : -1.0F;
            EXPECT_NEAR(out[3 * frame], 0.3F * scale, 1e-6F) << "at frame " << frame;
            EXPECT_NEAR(out[3 * frame + 1], 0.4F * scale, 1e-6F) << "at frame " << frame;
            EXPECT_NEAR(out[3 * frame + 2], 0.3F * scale, 1e-6F) << "at frame " << frame;
        }
    }
}

TEST(PcmPullPipelineTest, DecodesS32BoundaryAndTieBreakSamplesBitExactAcrossOddFrames) {
    // 19 source samples + 2 underrun silence frames = 21 odd frames (exercises 8-wide SIMD + tail).
    constexpr std::array<int32_t, 19> kSamples = {
        std::numeric_limits<int32_t>::min(),
        std::numeric_limits<int32_t>::min() + 1,
        -1073741824,
        -0x40000180,
        -0x40000080,
        -65536,
        -1,
        0,
        1,
        65536,
        0x40000080,
        0x40000180,
        1073741824,
        std::numeric_limits<int32_t>::max() - 128,
        std::numeric_limits<int32_t>::max() - 1,
        std::numeric_limits<int32_t>::max(),
        0x12345678,
        -0x12345678,
        0x7FFFFF80,
    };
    constexpr size_t kTotalFrames = 21;

    PcmPullPipeline mono_s32_pipeline(
            AudioStreamConfig{.sample_rate_hz = 48000, .channels = 1, .format = SampleFormat::kS32},
            GuestAudioConfig{
                .sample_rate_hz = 48000, .channels = 1, .format = GuestPcmFormat::kS16});

    std::vector<float> mix(kTotalFrames, 0.0F);
    mono_s32_pipeline.MixInto(
            kTotalFrames, mix.data(),
            [&kSamples](void* dst, size_t max_frames) -> size_t {
                EXPECT_EQ(max_frames, size_t{kTotalFrames});
                std::memcpy(dst, kSamples.data(), kSamples.size() * sizeof(int32_t));
                return kSamples.size();
            },
            /*input_muted=*/false, /*input_gain=*/1.0F);

    for (size_t i = 0; i < kSamples.size(); ++i) {
        const float expected =
                static_cast<float>(static_cast<double>(kSamples[i]) * (1.0 / 2147483648.0));
        EXPECT_EQ(std::bit_cast<uint32_t>(mix[i]), std::bit_cast<uint32_t>(expected))
                << "at sample " << i << " (" << kSamples[i] << ")";
    }
    EXPECT_FLOAT_EQ(mix[19], 0.0F);
    EXPECT_FLOAT_EQ(mix[20], 0.0F);

    // End-to-end Pull() with S32 extremes clamps INT32_MIN -> -32768 and INT32_MAX -> 32767.
    std::array<int16_t, 2> s16_extremes{};
    mono_s32_pipeline.Pull(s16_extremes.size(), s16_extremes.data(),
                           [](void* dst, size_t /*max_frames*/) -> size_t {
                               const int32_t extremes[2] = {
                                   std::numeric_limits<int32_t>::min(),
                                   std::numeric_limits<int32_t>::max(),
                               };
                               std::memcpy(dst, extremes, sizeof(extremes));
                               return 2;
                           });
    EXPECT_EQ(s16_extremes[0], -32768);
    EXPECT_EQ(s16_extremes[1], 32767);
}

TEST(PcmPullPipelineTest, EncodeGuestSamplesMatchesSingleSampleEncodingAcrossAllFormatsAndEndians) {
    const std::vector<float> samples = {
        -2.5F,
        -1.0F,
        -0.9999695F,
        -0.5F,
        -0.5F / 128.0F,
        -0.5F / 32768.0F,
        -1.0e-7F,
        -0.0F,
        0.0F,
        1.0e-7F,
        0.5F / 32768.0F,
        0.5F / 128.0F,
        0.5F,
        0.9999695F,
        1.0F,
        2.5F,
        -std::numeric_limits<float>::infinity(),
        std::numeric_limits<float>::infinity(),
    };

    constexpr std::array<GuestPcmFormat, 7> kFormats = {
        GuestPcmFormat::kS8,  GuestPcmFormat::kU8,  GuestPcmFormat::kS16, GuestPcmFormat::kU16,
        GuestPcmFormat::kS32, GuestPcmFormat::kU32, GuestPcmFormat::kF32,
    };

    for (const GuestPcmFormat format : kFormats) {
        const size_t bps = BytesPerGuestSample(format);
        for (const bool big_endian : {false, true}) {
            const GuestAudioConfig config{
                .sample_rate_hz = 48000,
                .channels = 2,
                .format = format,
                .big_endian = big_endian,
            };
            const bool swap_endian = big_endian != (std::endian::native == std::endian::big);

            std::vector<uint8_t> actual(samples.size() * bps, 0xAA);
            EncodeGuestSamples(config, samples.data(), samples.size(), actual.data());

            std::vector<uint8_t> expected(samples.size() * bps, 0x55);
            for (size_t i = 0; i < samples.size(); ++i) {
                EncodeGuestSample(format, swap_endian, samples[i], expected.data() + i * bps);
            }
            EXPECT_EQ(actual, expected);
        }
    }
}

TEST(PcmPullPipelineTest, ScaleGuestPcmBufferSaturatesAndRounds32BitSamplesAcrossOddLengths) {
    // 19 samples (4 * 4 + 3) exercises both 4-wide SIMD loops and scalar tails.
    constexpr std::array<int32_t, 19> kSamples = {
        std::numeric_limits<int32_t>::min(),
        std::numeric_limits<int32_t>::min() + 1,
        -1500000000,
        -0x40000124,
        -0x40000123,
        -65535,
        -3,
        -1,
        0,
        1,
        3,
        65535,
        0x40000123,
        0x40000124,
        1500000000,
        std::numeric_limits<int32_t>::max() - 1,
        std::numeric_limits<int32_t>::max(),
        0x12345679,
        -0x12345679,
    };
    constexpr uint32_t kUnsignedSignBit = 0x80000000U;
    constexpr std::array<float, 4> kGains = {0.5F, 0.75F, 1.5F, 1.0e12F};

    auto reference_scale_s32 = [](int32_t sample, float gain) -> int32_t {
        const double scaled = static_cast<double>(sample) * static_cast<double>(gain);
        if (scaled <= static_cast<double>(std::numeric_limits<int32_t>::min())) {
            return std::numeric_limits<int32_t>::min();
        }
        if (scaled >= static_cast<double>(std::numeric_limits<int32_t>::max())) {
            return std::numeric_limits<int32_t>::max();
        }
        return static_cast<int32_t>(std::llround(scaled));
    };

    for (const float gain : kGains) {
        for (const bool big_endian : {false, true}) {
            const bool swap_endian = big_endian != (std::endian::native == std::endian::big);

            std::array<uint32_t, kSamples.size()> s32_words{};
            std::array<uint32_t, kSamples.size()> u32_words{};
            for (size_t i = 0; i < kSamples.size(); ++i) {
                const uint32_t raw_s32 = std::bit_cast<uint32_t>(kSamples[i]);
                const uint32_t raw_u32 = raw_s32 ^ kUnsignedSignBit;
                s32_words[i] = swap_endian ? std::byteswap(raw_s32) : raw_s32;
                u32_words[i] = swap_endian ? std::byteswap(raw_u32) : raw_u32;
            }

            ScaleGuestPcmBuffer(GuestPcmFormat::kS32, big_endian, gain, s32_words.data(),
                                s32_words.size() * sizeof(uint32_t));
            ScaleGuestPcmBuffer(GuestPcmFormat::kU32, big_endian, gain, u32_words.data(),
                                u32_words.size() * sizeof(uint32_t));

            for (size_t i = 0; i < kSamples.size(); ++i) {
                const uint32_t expected_s32 =
                        std::bit_cast<uint32_t>(reference_scale_s32(kSamples[i], gain));
                const uint32_t expected_u32 = expected_s32 ^ kUnsignedSignBit;
                const uint32_t actual_s32 =
                        swap_endian ? std::byteswap(s32_words[i]) : s32_words[i];
                const uint32_t actual_u32 =
                        swap_endian ? std::byteswap(u32_words[i]) : u32_words[i];
                EXPECT_EQ(actual_s32, expected_s32)
                        << "S32 mismatch at sample " << i << ", gain=" << gain
                        << ", big_endian=" << big_endian;
                EXPECT_EQ(actual_u32, expected_u32)
                        << "U32 mismatch at sample " << i << ", gain=" << gain
                        << ", big_endian=" << big_endian;
            }
        }
    }
}

}  // namespace
}  // namespace goldfish::audio
