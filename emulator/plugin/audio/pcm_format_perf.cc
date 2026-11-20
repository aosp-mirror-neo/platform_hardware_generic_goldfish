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

#include <benchmark/benchmark.h>

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "goldfish/audio/pcm_format.h"

namespace goldfish::audio {
namespace {

constexpr uint32_t kDefaultSampleRateHz = 48000;
constexpr uint32_t kStereoChannels = 2;
constexpr int64_t kTenMsFramesAt48Khz = 480;
constexpr float kSinePhaseStep = 0.05F;
constexpr float kSineAmplitude = 0.9F;
constexpr float kScaleGain = 0.75F;

template <GuestPcmFormat kFormat, bool kBigEndian>
void BmEncodeGuestSamples(benchmark::State& state) {
    const size_t frames = static_cast<size_t>(state.range(0));
    const size_t sample_count = frames * kStereoChannels;
    std::vector<float> input(sample_count);
    for (size_t i = 0; i < sample_count; ++i) {
        input[i] = std::sin(static_cast<float>(i) * kSinePhaseStep) * kSineAmplitude;
    }

    const GuestAudioConfig config{
        .sample_rate_hz = kDefaultSampleRateHz,
        .channels = kStereoChannels,
        .format = kFormat,
        .big_endian = kBigEndian,
    };
    std::vector<uint8_t> output(sample_count * BytesPerGuestSample(kFormat));

    for (auto _ : state) {
        EncodeGuestSamples(config, input.data(), sample_count, output.data());
        benchmark::DoNotOptimize(output.data());
        benchmark::ClobberMemory();
    }
    state.SetItemsProcessed(state.iterations() * static_cast<int64_t>(sample_count));
    state.SetBytesProcessed(state.iterations() * static_cast<int64_t>(output.size()));
}

template <GuestPcmFormat kFormat, bool kBigEndian>
void BmScaleGuestPcmBuffer(benchmark::State& state) {
    const size_t frames = static_cast<size_t>(state.range(0));
    const size_t sample_count = frames * kStereoChannels;
    std::vector<float> input(sample_count);
    for (size_t i = 0; i < sample_count; ++i) {
        input[i] = std::sin(static_cast<float>(i) * kSinePhaseStep) * kSineAmplitude;
    }

    const GuestAudioConfig config{
        .sample_rate_hz = kDefaultSampleRateHz,
        .channels = kStereoChannels,
        .format = kFormat,
        .big_endian = kBigEndian,
    };
    std::vector<uint8_t> buffer(sample_count * BytesPerGuestSample(kFormat));
    EncodeGuestSamples(config, input.data(), sample_count, buffer.data());

    for (auto _ : state) {
        ScaleGuestPcmBuffer(kFormat, kBigEndian, kScaleGain, buffer.data(), buffer.size());
        benchmark::DoNotOptimize(buffer.data());
        benchmark::ClobberMemory();
    }
    state.SetItemsProcessed(state.iterations() * static_cast<int64_t>(sample_count));
    state.SetBytesProcessed(state.iterations() * static_cast<int64_t>(buffer.size()));
}

BENCHMARK(BmEncodeGuestSamples<GuestPcmFormat::kS16, false>)->Arg(kTenMsFramesAt48Khz);
BENCHMARK(BmEncodeGuestSamples<GuestPcmFormat::kS16, true>)->Arg(kTenMsFramesAt48Khz);
BENCHMARK(BmEncodeGuestSamples<GuestPcmFormat::kS32, false>)->Arg(kTenMsFramesAt48Khz);
BENCHMARK(BmEncodeGuestSamples<GuestPcmFormat::kF32, false>)->Arg(kTenMsFramesAt48Khz);
BENCHMARK(BmEncodeGuestSamples<GuestPcmFormat::kU8, false>)->Arg(kTenMsFramesAt48Khz);

BENCHMARK(BmScaleGuestPcmBuffer<GuestPcmFormat::kS16, false>)->Arg(kTenMsFramesAt48Khz);
BENCHMARK(BmScaleGuestPcmBuffer<GuestPcmFormat::kS16, true>)->Arg(kTenMsFramesAt48Khz);
BENCHMARK(BmScaleGuestPcmBuffer<GuestPcmFormat::kS32, false>)->Arg(kTenMsFramesAt48Khz);
BENCHMARK(BmScaleGuestPcmBuffer<GuestPcmFormat::kS32, true>)->Arg(kTenMsFramesAt48Khz);
BENCHMARK(BmScaleGuestPcmBuffer<GuestPcmFormat::kU32, false>)->Arg(kTenMsFramesAt48Khz);
BENCHMARK(BmScaleGuestPcmBuffer<GuestPcmFormat::kF32, false>)->Arg(kTenMsFramesAt48Khz);
BENCHMARK(BmScaleGuestPcmBuffer<GuestPcmFormat::kU8, false>)->Arg(kTenMsFramesAt48Khz);

}  // namespace
}  // namespace goldfish::audio

BENCHMARK_MAIN();
