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

/**
 * @file audio_stream_writer_perf.cc
 * @brief Google Benchmark comparing AudioStreamWriter AudioPacket recycling
 *        against per-callback AudioPacket + AudioFormat + std::string heap allocations.
 */

#include <benchmark/benchmark.h>
#include <grpcpp/grpcpp.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <utility>
#include <vector>

#include "android/emulation/control/simple_async_grpc.h"
#include "audio_stream_writer.h"
#include "emulator/plugin/audio/test_bql.h"
#include "emulator/plugin/audio/test_qemu_audio_stub.h"
#include "emulator_controller.grpc.pb.h"
#include "goldfish/audio/qemu_audio_capture.h"

namespace android::emulation::control {
namespace {

constexpr int64_t kMonoChannelsArg = 1;
constexpr int64_t kStereoChannelsArg = 2;
constexpr int64_t kFrames10Ms48Khz = 480;
constexpr int64_t kFrames20Ms48Khz = 960;
constexpr uint64_t kDefaultSampleRateHz = 48000U;
constexpr int16_t kSampleAmplitude = 4096;

AudioFormat MakeAudioFormatRequest(int64_t channels_arg) {
    AudioFormat request;
    request.set_samplingrate(kDefaultSampleRateHz);
    request.set_channels((channels_arg == kStereoChannelsArg) ? AudioFormat::Stereo
                                                              : AudioFormat::Mono);
    request.set_format(AudioFormat::AUD_FMT_S16);
    return request;
}

/**
 * Minimal write reactor that records the in-flight message pointer without copying payloads,
 * isolating AudioStreamWriter's per-callback allocation and population cost.
 */
template <typename W>
class NoCopyWriteReactor {
  public:
    virtual ~NoCopyWriteReactor() = default;
    virtual void OnWriteDone(bool /*ok*/) {}
    virtual void OnDone() {}
    virtual void OnCancel() {}

    void StartWrite(const W* msg) {
        last_write_msg = msg;
        benchmark::DoNotOptimize(msg);
    }

    void Finish(::grpc::Status status) { finish_status = std::move(status); }

    const W* last_write_msg = nullptr;
    ::grpc::Status finish_status = ::grpc::Status::OK;
};

/**
 * Unpooled AudioStreamWriter baseline (recycle_size = 0): constructs and destroys a fresh
 * AudioPacket (including its heap-allocated AudioFormat submessage and audio std::string buffer)
 * on every QEMU audio callback.
 */
class UnpooledAudioStreamWriter final
        : public ::WithSimpleQueueWriter<NoCopyWriteReactor<AudioPacket>, 0, 0> {
  public:
    explicit UnpooledAudioStreamWriter(const AudioFormat& request) {
        ::grpc::Status status = detail::StartAudioStreamCapture(
                request, /*audio_backend=*/nullptr,
                [this](const int16_t* pcm_data, size_t num_samples) {
                    if (this->QueueSize() >= AudioStreamWriter::kMaxQueuedPackets) {
                        return;
                    }
                    AudioPacket packet;
                    PopulateAudioPacket(format_.samplingrate(), format_.channels(), format_.mode(),
                                        pcm_data, num_samples,
                                        detail::CurrentAudioTimestampMicros(), &packet);
                    this->Write(std::move(packet));
                },
                &format_, &capture_);
        if (!status.ok()) {
            this->Finish(std::move(status));
        }
    }

    ~UnpooledAudioStreamWriter() override {
        if (capture_) {
            capture_->Stop();
        }
    }

  private:
    AudioFormat format_;
    std::unique_ptr<::goldfish::audio::QemuAudioCapture> capture_;
};

void BmAudioStreamWriterNoRecycleBaseline(benchmark::State& state) {
    ::goldfish::audio::TestBql bql;
    test_reset_audio_stubs();

    const int64_t channels = state.range(0);
    const int64_t frames = state.range(1);
    const auto num_samples = static_cast<size_t>(channels * frames);
    const std::vector<int16_t> samples(num_samples, kSampleAmplitude);
    const auto input_bytes = static_cast<int>(samples.size() * sizeof(int16_t));
    const AudioFormat request = MakeAudioFormatRequest(channels);

    UnpooledAudioStreamWriter writer(request);
    uint64_t total_transient_alloc_bytes = 0U;

    for (auto _ : state) {
        test_simulate_qemu_audio_output(samples.data(), input_bytes);
        total_transient_alloc_bytes +=
                sizeof(AudioFormat) + writer.last_write_msg->audio().capacity();
        writer.OnWriteDone(true);
        benchmark::ClobberMemory();
    }

    test_reset_audio_stubs();
    state.SetBytesProcessed(state.iterations() * static_cast<int64_t>(input_bytes));
    state.counters["per_packet_alloc_bytes"] = static_cast<double>(total_transient_alloc_bytes) /
                                               static_cast<double>(state.iterations());
    state.counters["recycle_queue_size"] = static_cast<double>(writer.RecycleQueueSize());
}

void BmAudioStreamWriterRecycled(benchmark::State& state) {
    ::goldfish::audio::TestBql bql;
    test_reset_audio_stubs();

    const int64_t channels = state.range(0);
    const int64_t frames = state.range(1);
    const auto num_samples = static_cast<size_t>(channels * frames);
    const std::vector<int16_t> samples(num_samples, kSampleAmplitude);
    const auto input_bytes = static_cast<int>(samples.size() * sizeof(int16_t));
    const AudioFormat request = MakeAudioFormatRequest(channels);

    auto* writer = new BasicAudioStreamWriter<NoCopyWriteReactor<AudioPacket>>(request);

    // Warm up packet 0 outside the timed steady-state loop.
    test_simulate_qemu_audio_output(samples.data(), input_bytes);
    const char* prev_audio_ptr = writer->last_write_msg->audio().data();
    const AudioFormat* prev_format_ptr = &writer->last_write_msg->format();
    writer->OnWriteDone(true);

    size_t steady_state_reallocs = 0U;
    for (auto _ : state) {
        test_simulate_qemu_audio_output(samples.data(), input_bytes);
        const char* cur_audio_ptr = writer->last_write_msg->audio().data();
        const AudioFormat* cur_format_ptr = &writer->last_write_msg->format();
        if (cur_audio_ptr != prev_audio_ptr || cur_format_ptr != prev_format_ptr) {
            ++steady_state_reallocs;
            prev_audio_ptr = cur_audio_ptr;
            prev_format_ptr = cur_format_ptr;
        }
        writer->OnWriteDone(true);
        benchmark::ClobberMemory();
    }

    const size_t recycle_queue_size = writer->RecycleQueueSize();
    writer->OnDone();
    test_reset_audio_stubs();

    state.SetBytesProcessed(state.iterations() * static_cast<int64_t>(input_bytes));
    state.counters["per_packet_alloc_bytes"] = 0.0;
    state.counters["steady_state_reallocs"] = static_cast<double>(steady_state_reallocs);
    state.counters["recycle_queue_size"] = static_cast<double>(recycle_queue_size);
}

BENCHMARK(BmAudioStreamWriterNoRecycleBaseline)
        ->Args({kMonoChannelsArg, kFrames10Ms48Khz})
        ->Args({kMonoChannelsArg, kFrames20Ms48Khz})
        ->Args({kStereoChannelsArg, kFrames10Ms48Khz})
        ->Args({kStereoChannelsArg, kFrames20Ms48Khz});

BENCHMARK(BmAudioStreamWriterRecycled)
        ->Args({kMonoChannelsArg, kFrames10Ms48Khz})
        ->Args({kMonoChannelsArg, kFrames20Ms48Khz})
        ->Args({kStereoChannelsArg, kFrames10Ms48Khz})
        ->Args({kStereoChannelsArg, kFrames20Ms48Khz});

}  // namespace
}  // namespace android::emulation::control

BENCHMARK_MAIN();
