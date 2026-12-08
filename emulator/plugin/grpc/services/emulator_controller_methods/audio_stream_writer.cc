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

#include "audio_stream_writer.h"

#include <cstdint>
#include <limits>
#include <memory>
#include <string>
#include <utility>

#include "absl/log/log.h"
#include "absl/strings/str_format.h"
#include "absl/time/clock.h"
#include "absl/time/time.h"

#include "android/emulation/control/absl_status_translate.h"
#include "goldfish/audio/qemu_audio_capture.h"

namespace android::emulation::control {

void PopulateAudioPacket(uint64_t sample_rate_hz, AudioFormat::Channels channels,
                         AudioFormat::DeliveryMode mode, const int16_t* pcm_data,
                         size_t num_samples, uint64_t timestamp_us, AudioPacket* packet) {
    AudioFormat* packet_format = packet->mutable_format();
    packet_format->Clear();
    packet_format->set_samplingrate(sample_rate_hz);
    packet_format->set_channels(channels);
    packet_format->set_format(AudioFormat::AUD_FMT_S16);
    packet_format->set_mode(mode);
    packet->set_timestamp(timestamp_us);
    packet->set_audio(pcm_data, num_samples * sizeof(*pcm_data));
}

namespace detail {

::grpc::Status StartAudioStreamCapture(
        const AudioFormat& request, AudioBackend* audio_backend,
        ::goldfish::audio::QemuAudioCapture::AudioCallback callback,
        AudioFormat* normalized_format_out,
        std::unique_ptr<::goldfish::audio::QemuAudioCapture>* capture_out) {
    if (!AudioFormat::Channels_IsValid(request.channels())) {
        std::string error_msg = absl::StrFormat(
                "Invalid channels value %d in AudioFormat. Supported options are "
                "AudioFormat::Mono (0) or AudioFormat::Stereo (1).",
                request.channels());
        LOG(WARNING) << "streamAudio: " << error_msg;
        return ::grpc::Status(::grpc::StatusCode::INVALID_ARGUMENT, error_msg);
    }

    if (request.format() != AudioFormat::AUD_FMT_S16) {
        LOG(WARNING) << "streamAudio: Requested format "
                     << AudioFormat::SampleFormat_Name(request.format()) << " (" << request.format()
                     << ") is not supported. The emulator audio pipeline only "
                     << "produces AUD_FMT_S16 (16-bit signed PCM); streaming will proceed using "
                        "AUD_FMT_S16.";
    }

    if (request.samplingrate() == 0 ||
        request.samplingrate() > std::numeric_limits<uint32_t>::max()) {
        std::string error_msg = absl::StrFormat(
                "Invalid samplingRate value %u in AudioFormat. Must be between 1 and %u Hz.",
                request.samplingrate(), std::numeric_limits<uint32_t>::max());
        LOG(WARNING) << "streamAudio: " << error_msg;
        return ::grpc::Status(::grpc::StatusCode::INVALID_ARGUMENT, error_msg);
    }

    const auto sample_rate = static_cast<uint32_t>(request.samplingrate());
    const uint32_t channels = (request.channels() == AudioFormat::Mono) ? 1U : 2U;

    *normalized_format_out = request;
    normalized_format_out->set_samplingrate(sample_rate);
    normalized_format_out->set_channels(request.channels());
    normalized_format_out->set_format(AudioFormat::AUD_FMT_S16);

    auto capture = std::make_unique<::goldfish::audio::QemuAudioCapture>(
            std::move(callback), sample_rate, channels, audio_backend);

    if (absl::Status status = capture->Start(); !status.ok()) {
        std::string error_msg = absl::StrFormat(
                "Failed to start guest audio capture: %s. Ensure the emulator was started with "
                "audio enabled (e.g. without -no-audio).",
                status.message());
        LOG(WARNING) << "streamAudio: " << error_msg << " Closing stream.";
        return ::grpc::Status(AbslStatusToGrpcStatus(status).error_code(), error_msg);
    }

    *capture_out = std::move(capture);
    return ::grpc::Status::OK;
}

void LogAudioStreamQueueFull(size_t queue_size, size_t max_queued_packets) {
    LOG_EVERY_N_SEC(WARNING, 5)
            << "streamAudio: Audio packet queue is full (" << queue_size << "/"
            << max_queued_packets
            << " packets). Client is reading too slowly or stalled; dropping incoming audio "
               "packets to prevent latency accumulation.";
}

uint64_t CurrentAudioTimestampMicros() {
    return static_cast<uint64_t>(absl::ToUnixMicros(absl::Now()));
}

}  // namespace detail
}  // namespace android::emulation::control
