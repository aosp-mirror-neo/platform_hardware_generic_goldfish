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

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <vector>

#include "absl/log/check.h"

#include "common_audio/resampler/sinc_resampler.h"

namespace goldfish::audio {
namespace {

constexpr size_t kDefaultChunkFrames = 512;
constexpr size_t kMinResamplerChunkFrames = 64;

void DecodeInterleavedToFloat(SampleFormat format, const uint8_t* src, size_t sample_count,
                              float* dst) {
    switch (format) {
    case SampleFormat::kU8:
        for (size_t i = 0; i < sample_count; ++i) {
            dst[i] = static_cast<float>(static_cast<int>(src[i]) - 128) * (1.0F / 128.0F);
        }
        return;
    case SampleFormat::kS16:
        for (size_t i = 0; i < sample_count; ++i) {
            int16_t s = 0;
            std::memcpy(&s, src + i * sizeof(int16_t), sizeof(int16_t));
            dst[i] = static_cast<float>(s) * (1.0F / 32768.0F);
        }
        return;
    case SampleFormat::kS32:
        for (size_t i = 0; i < sample_count; ++i) {
            int32_t s = 0;
            std::memcpy(&s, src + i * sizeof(int32_t), sizeof(int32_t));
            dst[i] = static_cast<float>(static_cast<double>(s) * (1.0 / 2147483648.0));
        }
        return;
    case SampleFormat::kF32:
        for (size_t i = 0; i < sample_count; ++i) {
            float s = 0.0F;
            std::memcpy(&s, src + i * sizeof(float), sizeof(float));
            dst[i] = std::isnan(s) ? 0.0F : std::clamp(s, -1.0F, 1.0F);
        }
        return;
    }
}

void DeinterleaveStereo(size_t frames, const float* __restrict src, float* __restrict left,
                        float* __restrict right) {
    for (size_t frame = 0; frame < frames; ++frame) {
        left[frame] = src[2 * frame];
        right[frame] = src[2 * frame + 1];
    }
}

void DeinterleaveMultiChannel(size_t frames, uint32_t channels, const float* __restrict src,
                              const std::array<float*, kMaxAudioChannels>& dst_planes) {
    for (size_t frame = 0; frame < frames; ++frame) {
        for (uint32_t ch = 0; ch < channels; ++ch) {
            dst_planes[ch][frame] = *src++;
        }
    }
}

void DeinterleaveToPlanes(size_t frames, uint32_t channels, const float* __restrict src,
                          const std::array<float*, kMaxAudioChannels>& dst_planes) {
    switch (channels) {
    case 2U:
        DeinterleaveStereo(frames, src, dst_planes[0], dst_planes[1]);
        return;
    default:
        DeinterleaveMultiChannel(frames, channels, src, dst_planes);
        return;
    }
}

void DownmixStereoToMono(size_t frames, const float* __restrict src, float* __restrict mono_dst) {
    for (size_t frame = 0; frame < frames; ++frame) {
        mono_dst[frame] = (src[2 * frame] + src[2 * frame + 1]) * 0.5F;
    }
}

void DownmixMultiChannelToMono(size_t frames, uint32_t src_channels, const float* __restrict src,
                               float* __restrict mono_dst) {
    const float inv_channels = 1.0F / static_cast<float>(src_channels);
    for (size_t frame = 0; frame < frames; ++frame) {
        float sum = 0.0F;
        for (uint32_t ch = 0; ch < src_channels; ++ch) {
            sum += *src++;
        }
        mono_dst[frame] = sum * inv_channels;
    }
}

void DownmixToMonoPlane(size_t frames, uint32_t src_channels, const float* __restrict src,
                        float* __restrict mono_dst) {
    switch (src_channels) {
    case 2U:
        DownmixStereoToMono(frames, src, mono_dst);
        return;
    default:
        DownmixMultiChannelToMono(frames, src_channels, src, mono_dst);
        return;
    }
}

float SumStridedChannels(const float* frame_src, uint32_t start_ch, uint32_t src_channels,
                         uint32_t stride) {
    float sum = 0.0F;
    for (uint32_t src_ch = start_ch; src_ch < src_channels; src_ch += stride) {
        sum += frame_src[src_ch];
    }
    return sum;
}

void DownmixModularToPlanes(size_t frames, uint32_t src_channels, uint32_t mid_channels,
                            const float* __restrict src,
                            const std::array<float*, kMaxAudioChannels>& dst_planes) {
    DCHECK_LT(mid_channels, src_channels);
    std::array<float, kMaxAudioChannels> inv_contributors{};
    for (uint32_t ch = 0; ch < mid_channels; ++ch) {
        const uint32_t count = ((src_channels - 1U - ch) / mid_channels) + 1U;
        inv_contributors[ch] = 1.0F / static_cast<float>(count);
    }

    for (size_t frame = 0; frame < frames; ++frame) {
        const float* frame_src = src + frame * src_channels;
        for (uint32_t ch = 0; ch < mid_channels; ++ch) {
            const float sum = SumStridedChannels(frame_src, ch, src_channels, mid_channels);
            dst_planes[ch][frame] = sum * inv_contributors[ch];
        }
    }
}

void MixMonoStep(size_t step_frames, const float* __restrict mono_src, float gain,
                 float* __restrict out) {
    for (size_t frame = 0; frame < step_frames; ++frame) {
        out[frame] += mono_src[frame] * gain;
    }
}

void MixMonoToStereoStep(size_t step_frames, const float* __restrict mono_src, float left_gain,
                         float right_gain, float* __restrict out) {
    for (size_t frame = 0; frame < step_frames; ++frame) {
        const float sample = mono_src[frame];
        out[2 * frame] += sample * left_gain;
        out[2 * frame + 1] += sample * right_gain;
    }
}

void MixStereoStep(size_t step_frames, const float* __restrict left_src,
                   const float* __restrict right_src, float left_gain, float right_gain,
                   float* __restrict out) {
    for (size_t frame = 0; frame < step_frames; ++frame) {
        out[2 * frame] += left_src[frame] * left_gain;
        out[2 * frame + 1] += right_src[frame] * right_gain;
    }
}

void MixMultiChannelStep(size_t step_frames, uint32_t dst_channels,
                         const std::array<const float*, kMaxAudioChannels>& src_planes,
                         const std::array<float, kMaxAudioChannels>& gains, float* __restrict out) {
    for (size_t frame = 0; frame < step_frames; ++frame) {
        for (uint32_t ch = 0; ch < dst_channels; ++ch) {
            *out++ += src_planes[ch][frame] * gains[ch];
        }
    }
}

// Accumulates `step_frames` of planar float audio from `src_planes` (already mapped to each
// destination channel) scaled by per-channel `gains` into the interleaved `out` buffer.
void MixPlanarStep(size_t step_frames, uint32_t dst_channels,
                   const std::array<const float*, kMaxAudioChannels>& src_planes,
                   const std::array<float, kMaxAudioChannels>& gains, float* __restrict out) {
    switch (dst_channels) {
    case 1U:
        MixMonoStep(step_frames, src_planes[0], gains[0], out);
        return;
    case 2U:
        if (src_planes[0] == src_planes[1]) {
            MixMonoToStereoStep(step_frames, src_planes[0], gains[0], gains[1], out);
        } else {
            MixStereoStep(step_frames, src_planes[0], src_planes[1], gains[0], gains[1], out);
        }
        return;
    default:
        MixMultiChannelStep(step_frames, dst_channels, src_planes, gains, out);
        return;
    }
}

}  // namespace

class PcmPullPipeline::ChannelResamplerState {
  public:
    ChannelResamplerState(PcmPullPipeline* owner, uint32_t channels, double io_ratio,
                          size_t request_frames)
            : owner_(owner)
            , request_frames_(request_frames)
            , staged_planar_(channels, std::vector<float>(request_frames, 0.0F)) {
        callbacks_.reserve(channels);
        resamplers_.reserve(channels);
        for (uint32_t ch = 0; ch < channels; ++ch) {
            callbacks_.push_back(std::make_unique<ChannelCallback>(this, ch));
            resamplers_.push_back(std::make_unique<webrtc::SincResampler>(io_ratio, request_frames_,
                                                                          callbacks_.back().get()));
        }
    }

    size_t MaxStepFrames() const { return std::max<size_t>(1, resamplers_[0]->ChunkSize() / 2); }

    void Flush() {
        staged_valid_ = false;
        for (auto& resampler : resamplers_) {
            resampler->Flush();
        }
    }

    void ResampleStep(size_t step_frames, const PullSourceFn& pull_source,
                      std::vector<std::vector<float>>& dst_planar) {
        active_pull_fn_ = &pull_source;
        staged_valid_ = false;
        for (size_t ch = 0; ch < resamplers_.size(); ++ch) {
            resamplers_[ch]->Resample(step_frames, dst_planar[ch].data());
        }
        active_pull_fn_ = nullptr;
        staged_valid_ = false;
    }

  private:
    class ChannelCallback final : public webrtc::SincResamplerCallback {
      public:
        ChannelCallback(ChannelResamplerState* state, uint32_t channel)
                : state_(state), channel_(channel) {}

        void Run(size_t frames, float* destination) override {
            state_->OnChannelRefill(channel_, frames, destination);
        }

      private:
        ChannelResamplerState* state_;
        uint32_t channel_;
    };

    void OnChannelRefill(uint32_t channel, size_t frames, float* destination) {
        DCHECK_LE(frames, request_frames_);
        DCHECK(active_pull_fn_ != nullptr);
        if (channel == 0) {
            DCHECK(!staged_valid_);
            owner_->PullSourceDecodedPlanar(frames, *active_pull_fn_, staged_planar_);
            staged_valid_ = true;
        } else {
            DCHECK(staged_valid_);
        }
        std::memcpy(destination, staged_planar_[channel].data(), frames * sizeof(float));
    }

    PcmPullPipeline* owner_;
    size_t request_frames_;
    std::vector<std::vector<float>> staged_planar_;
    std::vector<std::unique_ptr<ChannelCallback>> callbacks_;
    std::vector<std::unique_ptr<webrtc::SincResampler>> resamplers_;
    const PullSourceFn* active_pull_fn_ = nullptr;
    bool staged_valid_ = false;
};

PcmPullPipeline::PcmPullPipeline(AudioStreamConfig source_config, GuestAudioConfig target_config)
        : source_config_(source_config)
        , target_config_(target_config)
        , mid_channels_(std::min(source_config.channels, target_config.channels)) {
    DCHECK_GT(source_config_.sample_rate_hz, 0U);
    DCHECK_GT(target_config_.sample_rate_hz, 0U);
    DCHECK_GE(source_config_.channels, 1U);
    DCHECK_LE(source_config_.channels, kMaxAudioChannels);
    DCHECK_GE(target_config_.channels, 1U);
    DCHECK_LE(target_config_.channels, kMaxAudioChannels);

    volume_.channels = target_config_.channels;

    size_t max_source_pull_frames = kDefaultChunkFrames;
    if (source_config_.sample_rate_hz != target_config_.sample_rate_hz) {
        const double io_ratio = static_cast<double>(source_config_.sample_rate_hz) /
                                static_cast<double>(target_config_.sample_rate_hz);
        const size_t min_for_ratio =
                static_cast<size_t>(
                        std::ceil(io_ratio * static_cast<double>(kMinResamplerChunkFrames))) +
                webrtc::SincResampler::kKernelSize;
        const size_t request_frames = std::max(
                static_cast<size_t>(webrtc::SincResampler::kDefaultRequestSize), min_for_ratio);
        resampler_state_ = std::make_unique<ChannelResamplerState>(this, mid_channels_, io_ratio,
                                                                   request_frames);
        max_source_pull_frames = std::max(max_source_pull_frames, request_frames);
    }

    const size_t src_bpf =
            static_cast<size_t>(source_config_.channels) * BytesPerSample(source_config_.format);
    source_scratch_.resize(max_source_pull_frames * src_bpf, 0);
    source_float_interleaved_.resize(
            max_source_pull_frames * static_cast<size_t>(source_config_.channels), 0.0F);

    const size_t max_output_chunk =
            resampler_state_ ? std::min(kDefaultChunkFrames, resampler_state_->MaxStepFrames())
                             : kDefaultChunkFrames;
    mid_planar_scratch_.assign(mid_channels_, std::vector<float>(max_output_chunk, 0.0F));
    pull_mix_.resize(max_output_chunk * target_config_.channels, 0.0F);
}

PcmPullPipeline::~PcmPullPipeline() = default;

void PcmPullPipeline::SetVolume(const GuestChannelVolume& volume) {
    volume_ = volume;
}

void PcmPullPipeline::Reset() {
    if (resampler_state_) {
        resampler_state_->Flush();
    }
}

void PcmPullPipeline::Pull(size_t target_frames, void* dst_buffer, const PullSourceFn& pull_source,
                           bool input_muted, float input_gain) {
    auto* dst = static_cast<uint8_t*>(dst_buffer);
    const size_t channels = target_config_.channels;
    const size_t max_step = pull_mix_.size() / channels;
    for (size_t done = 0; done < target_frames;) {
        const size_t step = std::min(target_frames - done, max_step);
        std::fill_n(pull_mix_.begin(), step * channels, 0.0F);
        MixInto(step, pull_mix_.data(), pull_source, input_muted, input_gain);
        EncodeGuestSamples(target_config_, pull_mix_.data(), step * channels, dst);
        dst += step * target_bytes_per_frame();
        done += step;
    }
}

void PcmPullPipeline::MixInto(size_t target_frames, float* mix, const PullSourceFn& pull_source,
                              bool input_muted, float input_gain) {
    const uint32_t dst_channels = target_config_.channels;
    const bool silenced =
            volume_.mute || input_muted || !std::isfinite(input_gain) || input_gain <= 0.0F;
    std::array<float, kMaxAudioChannels> gains{};
    std::array<const float*, kMaxAudioChannels> src_planes{};
    if (!silenced) {
        for (uint32_t ch = 0; ch < dst_channels; ++ch) {
            gains[ch] = (static_cast<float>(volume_.gain[ch]) / 255.0F) * input_gain;
            src_planes[ch] = mid_planar_scratch_[ch % mid_channels_].data();
        }
    }

    const size_t max_step = mid_planar_scratch_[0].size();
    for (size_t done = 0; done < target_frames;) {
        const size_t step = std::min(target_frames - done, max_step);
        if (resampler_state_) {
            resampler_state_->ResampleStep(step, pull_source, mid_planar_scratch_);
        } else {
            PullSourceDecodedPlanar(step, pull_source, mid_planar_scratch_);
        }
        if (!silenced) {
            MixPlanarStep(step, dst_channels, src_planes, gains, mix + done * dst_channels);
        }
        done += step;
    }
}

void PcmPullPipeline::PullSourceDecodedPlanar(size_t frames, const PullSourceFn& pull_source,
                                              std::vector<std::vector<float>>& planar_mid) {
    const uint32_t src_channels = source_config_.channels;
    const size_t src_bpf =
            static_cast<size_t>(src_channels) * BytesPerSample(source_config_.format);
    DCHECK_LE(frames * src_bpf, source_scratch_.size());

    const size_t got = std::min(frames, pull_source(source_scratch_.data(), frames));
    if (got < frames) {
        FillSourceSilence(source_config_.format, source_scratch_.data() + got * src_bpf,
                          (frames - got) * src_bpf);
    }

    if (src_channels == 1U) {
        DCHECK_EQ(mid_channels_, 1U);
        DecodeInterleavedToFloat(source_config_.format, source_scratch_.data(), frames,
                                 planar_mid[0].data());
        return;
    }

    const size_t total_samples = frames * static_cast<size_t>(src_channels);
    DecodeInterleavedToFloat(source_config_.format, source_scratch_.data(), total_samples,
                             source_float_interleaved_.data());

    if (mid_channels_ == 1U) {
        DownmixToMonoPlane(frames, src_channels, source_float_interleaved_.data(),
                           planar_mid[0].data());
        return;
    }

    std::array<float*, kMaxAudioChannels> dst_planes{};
    for (uint32_t ch = 0; ch < mid_channels_; ++ch) {
        dst_planes[ch] = planar_mid[ch].data();
    }
    if (mid_channels_ == src_channels) {
        DeinterleaveToPlanes(frames, src_channels, source_float_interleaved_.data(), dst_planes);
        return;
    }
    DownmixModularToPlanes(frames, src_channels, mid_channels_, source_float_interleaved_.data(),
                           dst_planes);
}

}  // namespace goldfish::audio
