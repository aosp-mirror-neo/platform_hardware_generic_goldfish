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
 * @file audio_service_perf.cc
 * @brief Google Benchmark comparing AudioServiceImpl::SpeakerAudioWriter AudioChunk
 *        buffer recycling against per-chunk AudioChunk heap allocations.
 */

#include <benchmark/benchmark.h>
#include <grpcpp/grpcpp.h>

#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

#include "absl/time/time.h"

#include "android/emulation/control/simple_async_grpc.h"
#include "audio/audio_service_impl.h"
#include "audio_service.grpc.pb.h"
#include "emulator/plugin/audio/test_bql.h"
#include "emulator/plugin/audio/test_qemu_audio_stub.h"
#include "goldfish/audio/qemu_audio_capture.h"
#include "goldfish/system/testing/fake_clocks.h"

namespace goldfish::grpc::v2 {
namespace {

using ::android::emulation::v2::AudioChunk;
using ::android::emulation::v2::SampleFormat;

constexpr int64_t kPcm16FormatArg = 0;
constexpr int64_t kF32FormatArg = 1;
constexpr int64_t kSamples10Ms48KhzStereo = 960;
constexpr int64_t kSamples20Ms48KhzStereo = 1920;
constexpr int64_t kInitialClockNanos = 1'000'000'000LL;
constexpr int16_t kSampleAmplitude = 4096;

SampleFormat SampleFormatFromArg(int64_t arg) {
    return (arg == kF32FormatArg) ? SampleFormat::SAMPLE_FORMAT_F32_BIT
                                  : SampleFormat::SAMPLE_FORMAT_PCM16_BIT;
}

size_t BytesPerOutputSample(SampleFormat format) {
    return (format == SampleFormat::SAMPLE_FORMAT_F32_BIT) ? sizeof(float) : sizeof(int16_t);
}

/**
 * Minimal write reactor that records the in-flight message pointer without copying payloads,
 * isolating SpeakerAudioWriter's per-callback allocation and population cost.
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
 * Unpooled SpeakerAudioWriter baseline (recycle_size = 0): constructs and destroys a fresh
 * AudioChunk (and its pcm_data std::string buffer) on every QEMU audio callback.
 */
class UnpooledSpeakerWriter final
        : public ::WithSimpleQueueWriter<NoCopyWriteReactor<AudioChunk>,
                                         AudioServiceImpl::kMaxPendingSpeakerChunks, 0> {
  public:
    UnpooledSpeakerWriter(int32_t sample_rate_hz, int32_t channel_count, SampleFormat format,
                          const ::goldfish::system::SteadyClock& clock)
            : sample_rate_hz_(sample_rate_hz)
            , channel_count_(channel_count)
            , format_(format)
            , clock_(clock)
            , capture_(
                      [this](const int16_t* pcm_data, size_t num_samples) {
                          AudioChunk chunk;
                          AudioServiceImpl::PopulateSpeakerChunk(
                                  pcm_data, num_samples, sample_rate_hz_, channel_count_, format_,
                                  absl::ToInt64Nanoseconds(clock_.Now()), &chunk);
                          this->Write(std::move(chunk));
                      },
                      static_cast<uint32_t>(sample_rate_hz), static_cast<uint32_t>(channel_count),
                      nullptr) {
        (void)capture_.Start();
    }

    ~UnpooledSpeakerWriter() override { capture_.Stop(); }

  private:
    const int32_t sample_rate_hz_;
    const int32_t channel_count_;
    const SampleFormat format_;
    const ::goldfish::system::SteadyClock& clock_;
    ::goldfish::audio::QemuAudioCapture capture_;
};

void BmSpeakerAudioWriterNoRecycleBaseline(benchmark::State& state) {
    ::goldfish::audio::TestBql bql;
    test_reset_audio_stubs();
    ::goldfish::system::testing::FakeSteadyClock clock(absl::Nanoseconds(kInitialClockNanos));

    const SampleFormat format = SampleFormatFromArg(state.range(0));
    const auto num_samples = static_cast<size_t>(state.range(1));
    const std::vector<int16_t> samples(num_samples, kSampleAmplitude);
    const auto input_bytes = static_cast<int>(samples.size() * sizeof(int16_t));
    const size_t output_bytes = num_samples * BytesPerOutputSample(format);

    UnpooledSpeakerWriter writer(AudioServiceImpl::kDefaultSpeakerSampleRateHz,
                                 AudioServiceImpl::kDefaultSpeakerChannelCount, format, clock);
    uint64_t total_transient_alloc_bytes = 0U;

    for (auto _ : state) {
        test_simulate_qemu_audio_output(samples.data(), input_bytes);
        total_transient_alloc_bytes += writer.last_write_msg->pcm_data().capacity();
        writer.OnWriteDone(true);
        benchmark::ClobberMemory();
    }

    test_reset_audio_stubs();
    state.SetBytesProcessed(state.iterations() * static_cast<int64_t>(output_bytes));
    state.counters["per_chunk_alloc_bytes"] = static_cast<double>(total_transient_alloc_bytes) /
                                              static_cast<double>(state.iterations());
    state.counters["recycle_queue_size"] = static_cast<double>(writer.RecycleQueueSize());
}

void BmSpeakerAudioWriterRecycled(benchmark::State& state) {
    ::goldfish::audio::TestBql bql;
    test_reset_audio_stubs();
    ::goldfish::system::testing::FakeSteadyClock clock(absl::Nanoseconds(kInitialClockNanos));

    AudioServiceImpl::Options opts;
    opts.has_audio_output = true;
    opts.has_audio_input = false;
    opts.clock = clock;
    AudioServiceImpl service(std::move(opts));

    const SampleFormat format = SampleFormatFromArg(state.range(0));
    const auto num_samples = static_cast<size_t>(state.range(1));
    const std::vector<int16_t> samples(num_samples, kSampleAmplitude);
    const auto input_bytes = static_cast<int>(samples.size() * sizeof(int16_t));
    const size_t output_bytes = num_samples * BytesPerOutputSample(format);

    auto* writer = service.CreateSpeakerAudioWriter<NoCopyWriteReactor<AudioChunk>>(
            AudioServiceImpl::kDefaultSpeakerSampleRateHz,
            AudioServiceImpl::kDefaultSpeakerChannelCount, format);

    // Warm up chunk 0 outside the timed steady-state loop.
    test_simulate_qemu_audio_output(samples.data(), input_bytes);
    const char* prev_data = writer->last_write_msg->pcm_data().data();
    writer->OnWriteDone(true);

    size_t steady_state_reallocs = 0U;
    for (auto _ : state) {
        test_simulate_qemu_audio_output(samples.data(), input_bytes);
        const char* cur_data = writer->last_write_msg->pcm_data().data();
        if (cur_data != prev_data) {
            ++steady_state_reallocs;
            prev_data = cur_data;
        }
        writer->OnWriteDone(true);
        benchmark::ClobberMemory();
    }

    const size_t recycle_queue_size = writer->RecycleQueueSize();
    writer->OnDone();
    test_reset_audio_stubs();

    state.SetBytesProcessed(state.iterations() * static_cast<int64_t>(output_bytes));
    state.counters["per_chunk_alloc_bytes"] = 0.0;
    state.counters["steady_state_reallocs"] = static_cast<double>(steady_state_reallocs);
    state.counters["recycle_queue_size"] = static_cast<double>(recycle_queue_size);
}

BENCHMARK(BmSpeakerAudioWriterNoRecycleBaseline)
        ->Args({kPcm16FormatArg, kSamples10Ms48KhzStereo})
        ->Args({kPcm16FormatArg, kSamples20Ms48KhzStereo})
        ->Args({kF32FormatArg, kSamples10Ms48KhzStereo})
        ->Args({kF32FormatArg, kSamples20Ms48KhzStereo});

BENCHMARK(BmSpeakerAudioWriterRecycled)
        ->Args({kPcm16FormatArg, kSamples10Ms48KhzStereo})
        ->Args({kPcm16FormatArg, kSamples20Ms48KhzStereo})
        ->Args({kF32FormatArg, kSamples10Ms48KhzStereo})
        ->Args({kF32FormatArg, kSamples20Ms48KhzStereo});

}  // namespace
}  // namespace goldfish::grpc::v2

BENCHMARK_MAIN();
