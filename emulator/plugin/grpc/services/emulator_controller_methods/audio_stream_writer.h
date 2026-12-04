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

#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <utility>

#include "android/emulation/control/simple_async_grpc.h"
#include "emulator_controller.grpc.pb.h"
#include "goldfish/audio/qemu_audio_capture.h"

extern "C" {
typedef struct AudioBackend AudioBackend;
}

namespace android::emulation::control {

inline constexpr size_t kMaxQueuedAudioPackets = 50;
inline constexpr size_t kMaxRecycledAudioPackets = 4;

/**
 * Populates `packet` from captured 16-bit signed PCM (`AUD_FMT_S16`) samples, reusing any
 * existing heap-allocated `AudioFormat` submessage and `audio` `std::string` buffer capacity on
 * `packet`.
 */
void PopulateAudioPacket(uint64_t sample_rate_hz, AudioFormat::Channels channels,
                         AudioFormat::DeliveryMode mode, const int16_t* pcm_data,
                         size_t num_samples, uint64_t timestamp_us, AudioPacket* packet);

namespace detail {

::grpc::Status StartAudioStreamCapture(
        const AudioFormat& request, AudioBackend* audio_backend,
        ::goldfish::audio::QemuAudioCapture::AudioCallback callback,
        AudioFormat* normalized_format_out,
        std::unique_ptr<::goldfish::audio::QemuAudioCapture>* capture_out);

void LogAudioStreamQueueFull(size_t queue_size, size_t max_queued_packets);

uint64_t CurrentAudioTimestampMicros();

}  // namespace detail

template <typename Reactor = ::grpc::ServerWriteReactor<AudioPacket>>
class BasicAudioStreamWriter
        : public ::WithSimpleQueueWriter<Reactor, 0, kMaxRecycledAudioPackets> {
  public:
    // Maximum pending packets buffered before dropping incoming audio (tail-drop).
    // With QEMU's 10-20ms audio mixing period, 50 packets provide a ~500ms to 1.0s jitter
    // buffer to absorb transient network latency while capping memory usage and drift.
    static constexpr size_t kMaxQueuedPackets = kMaxQueuedAudioPackets;

    // Maximum completed AudioPacket instances retained for buffer reuse across callbacks.
    static constexpr size_t kMaxRecycledPackets = kMaxRecycledAudioPackets;

    explicit BasicAudioStreamWriter(const AudioFormat& request)
            : BasicAudioStreamWriter(request, /*audio_backend=*/nullptr) {}

    BasicAudioStreamWriter(const AudioFormat& request, AudioBackend* audio_backend) {
        ::grpc::Status status = detail::StartAudioStreamCapture(
                request, audio_backend,
                [this](const int16_t* pcm_data, size_t num_samples) {
                    OnAudioData(pcm_data, num_samples);
                },
                &format_, &capture_);
        if (!status.ok()) {
            this->Finish(std::move(status));
        }
    }

    ~BasicAudioStreamWriter() override { StopCapture(); }

    void OnDone() override {
        StopCapture();
        // The ServerWriteReactor owns the memory of this object, so we can delete it.
        delete this;
    }

    void OnCancel() override {
        StopCapture();
        if (this->SetCancelled()) {
            this->Finish(::grpc::Status::CANCELLED);
        }
    }

  private:
    void StopCapture() {
        if (capture_) {
            capture_->Stop();
        }
    }

    // Invoked synchronously on QEMU's audio/vCPU thread from QemuAudioCapture.
    // Acquires a recycled AudioPacket and enqueues it via WithSimpleQueueWriter::Write()
    // without performing blocking I/O or steady-state heap allocations on the vCPU thread.
    void OnAudioData(const int16_t* pcm_data, size_t num_samples) {
        if (pcm_data == nullptr || num_samples == 0 || this->IsFinished() || this->IsCancelled()) {
            return;
        }

        if (this->QueueSize() >= kMaxQueuedPackets) {
            detail::LogAudioStreamQueueFull(this->QueueSize(), kMaxQueuedPackets);
            return;
        }

        // Acquire an AudioPacket returned to the recycle pool by OnWriteDone() after prior
        // writes complete so its AudioFormat submessage and audio std::string capacity are reused.
        AudioPacket packet = this->AcquireMessage();
        PopulateAudioPacket(format_.samplingrate(), format_.channels(), format_.mode(), pcm_data,
                            num_samples, detail::CurrentAudioTimestampMicros(), &packet);
        this->Write(std::move(packet));
    }

    AudioFormat format_;
    std::unique_ptr<::goldfish::audio::QemuAudioCapture> capture_;
};

using AudioStreamWriter = BasicAudioStreamWriter<::grpc::ServerWriteReactor<AudioPacket>>;

}  // namespace android::emulation::control
