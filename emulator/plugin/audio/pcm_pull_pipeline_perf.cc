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

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

#include "goldfish/audio/pcm_format.h"
#include "goldfish/audio/pcm_pull_pipeline.h"

namespace goldfish::audio {
namespace {

constexpr uint32_t kSampleRate48Khz = 48000;
constexpr uint32_t kSampleRate44k1Hz = 44100;
constexpr uint32_t kMonoChannels = 1;
constexpr uint32_t kStereoChannels = 2;
constexpr int64_t kTenMsFramesAt48Khz = 480;
constexpr size_t kSourceRingFrames = 4096;
constexpr float kSinePhaseStep = 0.05F;
constexpr float kSineAmplitude = 0.8F;

GuestPcmFormat MatchingGuestFormat(SampleFormat format) {
    switch (format) {
    case SampleFormat::kU8:
        return GuestPcmFormat::kU8;
    case SampleFormat::kS16:
        return GuestPcmFormat::kS16;
    case SampleFormat::kS32:
        return GuestPcmFormat::kS32;
    case SampleFormat::kF32:
        return GuestPcmFormat::kF32;
    }
}

std::vector<uint8_t> MakeEncodedSourceRing(AudioStreamConfig src_config, size_t ring_frames) {
    const size_t total_samples = ring_frames * size_t{src_config.channels};
    std::vector<float> float_samples(total_samples);
    for (size_t i = 0; i < total_samples; ++i) {
        float_samples[i] = std::sin(static_cast<float>(i) * kSinePhaseStep) * kSineAmplitude;
    }

    const size_t src_bpf = size_t{src_config.channels} * BytesPerSample(src_config.format);
    std::vector<uint8_t> encoded(ring_frames * src_bpf);
    EncodeGuestSamples(GuestAudioConfig{.sample_rate_hz = src_config.sample_rate_hz,
                                        .channels = src_config.channels,
                                        .format = MatchingGuestFormat(src_config.format)},
                       float_samples.data(), total_samples, encoded.data());
    return encoded;
}

class EncodedSourceRingFixture {
  public:
    EncodedSourceRingFixture(AudioStreamConfig src_config, GuestAudioConfig dst_config)
            : src_bpf_(size_t{src_config.channels} * BytesPerSample(src_config.format))
            , raw_ring_(MakeEncodedSourceRing(src_config, kSourceRingFrames))
            , pipeline_(src_config, dst_config) {}

    PcmPullPipeline& Pipeline() { return pipeline_; }

    PcmPullPipeline::PullSourceFn MakePullSourceFn() {
        return [this](void* dst, size_t max_frames) -> size_t {
            return ReadFrames(dst, max_frames);
        };
    }

  private:
    size_t ReadFrames(void* dst, size_t max_frames) {
        size_t remaining = max_frames;
        auto* out = static_cast<uint8_t*>(dst);
        while (remaining > 0) {
            const size_t take = std::min(remaining, kSourceRingFrames - cursor_);
            std::memcpy(out, raw_ring_.data() + cursor_ * src_bpf_, take * src_bpf_);
            out += take * src_bpf_;
            remaining -= take;
            cursor_ = (cursor_ + take) % kSourceRingFrames;
        }
        return max_frames;
    }

    size_t src_bpf_ = 0;
    std::vector<uint8_t> raw_ring_;
    PcmPullPipeline pipeline_;
    size_t cursor_ = 0;
};

void RunMixIntoBenchmark(benchmark::State& state, AudioStreamConfig src_config,
                         GuestAudioConfig dst_config) {
    const size_t frames = static_cast<size_t>(state.range(0));
    EncodedSourceRingFixture fixture(src_config, dst_config);
    const PcmPullPipeline::PullSourceFn pull_source = fixture.MakePullSourceFn();
    const size_t output_samples = frames * size_t{dst_config.channels};
    std::vector<float> mix(output_samples, 0.0F);
    // Warm up any resampler state before timed iterations.
    fixture.Pipeline().MixInto(frames, mix.data(), pull_source, /*input_muted=*/false,
                               /*input_gain=*/1.0F);

    for (auto _ : state) {
        std::fill(mix.begin(), mix.end(), 0.0F);
        fixture.Pipeline().MixInto(frames, mix.data(), pull_source, /*input_muted=*/false,
                                   /*input_gain=*/1.0F);
        benchmark::DoNotOptimize(mix.data());
        benchmark::ClobberMemory();
    }
    state.SetItemsProcessed(state.iterations() * static_cast<int64_t>(output_samples));
    state.SetBytesProcessed(state.iterations() *
                            static_cast<int64_t>(output_samples * sizeof(float)));
}

void BmMixIntoMonoS16ToStereo(benchmark::State& state) {
    RunMixIntoBenchmark(state,
                        AudioStreamConfig{.sample_rate_hz = kSampleRate48Khz,
                                          .channels = kMonoChannels,
                                          .format = SampleFormat::kS16},
                        GuestAudioConfig{.sample_rate_hz = kSampleRate48Khz,
                                         .channels = kStereoChannels,
                                         .format = GuestPcmFormat::kS16});
}

void BmMixIntoStereoS16ToStereo(benchmark::State& state) {
    RunMixIntoBenchmark(state,
                        AudioStreamConfig{.sample_rate_hz = kSampleRate48Khz,
                                          .channels = kStereoChannels,
                                          .format = SampleFormat::kS16},
                        GuestAudioConfig{.sample_rate_hz = kSampleRate48Khz,
                                         .channels = kStereoChannels,
                                         .format = GuestPcmFormat::kS16});
}

void BmMixIntoMonoS16ToMono(benchmark::State& state) {
    RunMixIntoBenchmark(state,
                        AudioStreamConfig{.sample_rate_hz = kSampleRate48Khz,
                                          .channels = kMonoChannels,
                                          .format = SampleFormat::kS16},
                        GuestAudioConfig{.sample_rate_hz = kSampleRate48Khz,
                                         .channels = kMonoChannels,
                                         .format = GuestPcmFormat::kS16});
}

void BmMixIntoStereoS16ToMono(benchmark::State& state) {
    RunMixIntoBenchmark(state,
                        AudioStreamConfig{.sample_rate_hz = kSampleRate48Khz,
                                          .channels = kStereoChannels,
                                          .format = SampleFormat::kS16},
                        GuestAudioConfig{.sample_rate_hz = kSampleRate48Khz,
                                         .channels = kMonoChannels,
                                         .format = GuestPcmFormat::kS16});
}

void BmMixIntoStereoS32ToStereo(benchmark::State& state) {
    RunMixIntoBenchmark(state,
                        AudioStreamConfig{.sample_rate_hz = kSampleRate48Khz,
                                          .channels = kStereoChannels,
                                          .format = SampleFormat::kS32},
                        GuestAudioConfig{.sample_rate_hz = kSampleRate48Khz,
                                         .channels = kStereoChannels,
                                         .format = GuestPcmFormat::kS16});
}

void BmMixIntoMonoS32ToMono(benchmark::State& state) {
    RunMixIntoBenchmark(state,
                        AudioStreamConfig{.sample_rate_hz = kSampleRate48Khz,
                                          .channels = kMonoChannels,
                                          .format = SampleFormat::kS32},
                        GuestAudioConfig{.sample_rate_hz = kSampleRate48Khz,
                                         .channels = kMonoChannels,
                                         .format = GuestPcmFormat::kS16});
}

void BmMixIntoResample44k1To48kStereo(benchmark::State& state) {
    RunMixIntoBenchmark(state,
                        AudioStreamConfig{.sample_rate_hz = kSampleRate44k1Hz,
                                          .channels = kStereoChannels,
                                          .format = SampleFormat::kS16},
                        GuestAudioConfig{.sample_rate_hz = kSampleRate48Khz,
                                         .channels = kStereoChannels,
                                         .format = GuestPcmFormat::kS16});
}

void RunPullBenchmark(benchmark::State& state, AudioStreamConfig src_config,
                      GuestAudioConfig dst_config) {
    const size_t frames = static_cast<size_t>(state.range(0));
    EncodedSourceRingFixture fixture(src_config, dst_config);
    const PcmPullPipeline::PullSourceFn pull_source = fixture.MakePullSourceFn();
    std::vector<uint8_t> dst_pcm(frames * fixture.Pipeline().target_bytes_per_frame());

    for (auto _ : state) {
        fixture.Pipeline().Pull(frames, dst_pcm.data(), pull_source, /*input_muted=*/false,
                                /*input_gain=*/1.0F);
        benchmark::DoNotOptimize(dst_pcm.data());
        benchmark::ClobberMemory();
    }
    state.SetItemsProcessed(state.iterations() *
                            static_cast<int64_t>(frames * size_t{dst_config.channels}));
    state.SetBytesProcessed(state.iterations() * static_cast<int64_t>(dst_pcm.size()));
}

void BmPullMonoS16ToStereoS16(benchmark::State& state) {
    RunPullBenchmark(state,
                     AudioStreamConfig{.sample_rate_hz = kSampleRate48Khz,
                                       .channels = kMonoChannels,
                                       .format = SampleFormat::kS16},
                     GuestAudioConfig{.sample_rate_hz = kSampleRate48Khz,
                                      .channels = kStereoChannels,
                                      .format = GuestPcmFormat::kS16});
}

void BmPullStereoS32ToStereoS16(benchmark::State& state) {
    RunPullBenchmark(state,
                     AudioStreamConfig{.sample_rate_hz = kSampleRate48Khz,
                                       .channels = kStereoChannels,
                                       .format = SampleFormat::kS32},
                     GuestAudioConfig{.sample_rate_hz = kSampleRate48Khz,
                                      .channels = kStereoChannels,
                                      .format = GuestPcmFormat::kS16});
}

BENCHMARK(BmMixIntoMonoS16ToStereo)->Arg(kTenMsFramesAt48Khz);
BENCHMARK(BmMixIntoStereoS16ToStereo)->Arg(kTenMsFramesAt48Khz);
BENCHMARK(BmMixIntoMonoS16ToMono)->Arg(kTenMsFramesAt48Khz);
BENCHMARK(BmMixIntoStereoS16ToMono)->Arg(kTenMsFramesAt48Khz);
BENCHMARK(BmMixIntoStereoS32ToStereo)->Arg(kTenMsFramesAt48Khz);
BENCHMARK(BmMixIntoMonoS32ToMono)->Arg(kTenMsFramesAt48Khz);
BENCHMARK(BmMixIntoResample44k1To48kStereo)->Arg(kTenMsFramesAt48Khz);
BENCHMARK(BmPullMonoS16ToStereoS16)->Arg(kTenMsFramesAt48Khz);
BENCHMARK(BmPullStereoS32ToStereoS16)->Arg(kTenMsFramesAt48Khz);

}  // namespace
}  // namespace goldfish::audio

BENCHMARK_MAIN();
