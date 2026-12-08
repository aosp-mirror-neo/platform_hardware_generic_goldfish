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

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <functional>
#include <limits>
#include <memory>
#include <thread>
#include <utility>
#include <vector>

#include "absl/base/thread_annotations.h"
#include "absl/synchronization/mutex.h"
#include "absl/synchronization/notification.h"
#include "absl/time/time.h"

#include "emulator/plugin/audio/test_bql.h"
#include "emulator/plugin/audio/test_qemu_audio_stub.h"
#include "emulator/plugin/grpc/services/v2/test/grpc_v2_service_test.h"
#include "emulator_controller.grpc.pb.h"
#include "test/grpc_service_test.h"

namespace android::emulation::control {
namespace {

class MockAudioService
        : public EmulatorController::WithCallbackMethod_streamAudio<EmulatorController::Service> {
  public:
    ::grpc::ServerWriteReactor<AudioPacket>* streamAudio(::grpc::CallbackServerContext* /*context*/,
                                                         const AudioFormat* request) override {
        auto* writer = new AudioStreamWriter(*request);
        if (on_stream_started_) {
            on_stream_started_();
        }
        return writer;
    }

    void set_on_stream_started(std::function<void()> cb) { on_stream_started_ = std::move(cb); }

  private:
    std::function<void()> on_stream_started_;
};

class AudioStreamWriterTest : public GrcpServiceTest {
  protected:
    void SetUp() override {
        test_reset_audio_stubs();
        mService = std::make_unique<MockAudioService>();
        GrcpServiceTest::SetUp();
    }

    void TearDown() override {
        if (mService) {
            mService->set_on_stream_started(nullptr);
        }
        GrcpServiceTest::TearDown();
        test_reset_audio_stubs();
    }

    EmulatorController::Service* getService() override { return mService.get(); }

    std::unique_ptr<MockAudioService> mService;
};

TEST_F(AudioStreamWriterTest, StreamsAudioPacketsToClient) {
    AudioFormat request;
    request.set_samplingrate(44100);
    request.set_channels(AudioFormat::Stereo);

    absl::Notification stream_started;
    mService->set_on_stream_started([&stream_started]() { stream_started.Notify(); });

    auto context = getContextWithTimeout(std::chrono::seconds(30));
    auto reader = mStub->streamAudio(context.get(), request);
    ASSERT_NE(reader, nullptr);
    ASSERT_TRUE(stream_started.WaitForNotificationWithTimeout(absl::Seconds(30)));

    // Simulate QEMU audio output
    int16_t sample_data[4] = {1000, -1000, 2000, -2000};
    test_simulate_qemu_audio_output(sample_data, sizeof(sample_data));

    AudioPacket packet;
    ASSERT_TRUE(reader->Read(&packet));
    EXPECT_EQ(packet.format().samplingrate(), 44100);
    EXPECT_EQ(packet.format().channels(), AudioFormat::Stereo);
    EXPECT_EQ(packet.format().format(), AudioFormat::AUD_FMT_S16);
    EXPECT_GT(packet.timestamp(), 0);
    EXPECT_EQ(packet.audio().size(), sizeof(sample_data));
    EXPECT_EQ(std::memcmp(packet.audio().data(), sample_data, sizeof(sample_data)), 0);

    context->TryCancel();
    AudioPacket ignored;
    while (reader->Read(&ignored)) {
    }
    grpc::Status status = reader->Finish();
    EXPECT_EQ(status.error_code(), grpc::StatusCode::CANCELLED);
}

TEST_F(AudioStreamWriterTest, DefaultFormatWhenUnspecified) {
    AudioFormat request;
    request.set_samplingrate(48000);

    absl::Notification stream_started;
    mService->set_on_stream_started([&stream_started]() { stream_started.Notify(); });

    auto context = getContextWithTimeout(std::chrono::seconds(30));
    auto reader = mStub->streamAudio(context.get(), request);
    ASSERT_NE(reader, nullptr);
    ASSERT_TRUE(stream_started.WaitForNotificationWithTimeout(absl::Seconds(30)));

    int16_t sample_data[2] = {500, -500};
    test_simulate_qemu_audio_output(sample_data, sizeof(sample_data));

    AudioPacket packet;
    ASSERT_TRUE(reader->Read(&packet));
    EXPECT_EQ(packet.format().samplingrate(), 48000);
    EXPECT_EQ(packet.format().channels(), AudioFormat::Mono);
    EXPECT_EQ(packet.format().format(), AudioFormat::AUD_FMT_S16);

    context->TryCancel();
    AudioPacket ignored;
    while (reader->Read(&ignored)) {
    }
    reader->Finish();
}

TEST_F(AudioStreamWriterTest, ReturnsErrorIfCaptureStartFails) {
    test_set_fail_add_capture(1);

    AudioFormat request;
    request.set_samplingrate(48000);
    auto context = getContextWithTimeout(std::chrono::seconds(5));
    auto reader = mStub->streamAudio(context.get(), request);
    ASSERT_NE(reader, nullptr);

    AudioPacket packet;
    EXPECT_FALSE(reader->Read(&packet));

    grpc::Status status = reader->Finish();
    EXPECT_EQ(status.error_code(), grpc::StatusCode::INTERNAL);
    EXPECT_NE(status.error_message().find("Failed to start guest audio capture"),
              std::string::npos);
}

TEST_F(AudioStreamWriterTest, ReturnsErrorForInvalidSamplingRate) {
    for (uint64_t invalid_rate :
         {uint64_t{0}, static_cast<uint64_t>(std::numeric_limits<uint32_t>::max()) + 1}) {
        AudioFormat request;
        request.set_samplingrate(invalid_rate);

        auto context = getContextWithTimeout(std::chrono::seconds(5));
        auto reader = mStub->streamAudio(context.get(), request);
        ASSERT_NE(reader, nullptr);

        AudioPacket packet;
        EXPECT_FALSE(reader->Read(&packet));

        grpc::Status status = reader->Finish();
        EXPECT_EQ(status.error_code(), grpc::StatusCode::INVALID_ARGUMENT);
        EXPECT_NE(status.error_message().find("Invalid samplingRate value"), std::string::npos);
    }
}

TEST_F(AudioStreamWriterTest, ReturnsErrorForInvalidChannels) {
    AudioFormat request;
    request.set_channels(static_cast<AudioFormat::Channels>(99));

    auto context = getContextWithTimeout(std::chrono::seconds(5));
    auto reader = mStub->streamAudio(context.get(), request);
    ASSERT_NE(reader, nullptr);

    AudioPacket packet;
    EXPECT_FALSE(reader->Read(&packet));

    grpc::Status status = reader->Finish();
    EXPECT_EQ(status.error_code(), grpc::StatusCode::INVALID_ARGUMENT);
    EXPECT_NE(status.error_message().find(
                      "Supported options are AudioFormat::Mono (0) or AudioFormat::Stereo (1)"),
              std::string::npos);
}

TEST_F(AudioStreamWriterTest, DropsIncomingPacketsWhenQueueIsFull) {
    AudioFormat request;
    request.set_samplingrate(48000);

    absl::Notification stream_started;
    mService->set_on_stream_started([&stream_started]() { stream_started.Notify(); });

    auto context = getContextWithTimeout(std::chrono::seconds(30));
    auto reader = mStub->streamAudio(context.get(), request);
    ASSERT_NE(reader, nullptr);
    ASSERT_TRUE(stream_started.WaitForNotificationWithTimeout(absl::Seconds(30)));

    int16_t sample_data[2] = {123, -123};
    // Fill the queue to capacity plus an extra 10 packets
    for (size_t i = 0; i < AudioStreamWriter::kMaxQueuedPackets + 10; ++i) {
        test_simulate_qemu_audio_output(sample_data, sizeof(sample_data));
    }

    // Client reads all queued packets
    size_t read_count = 0;
    AudioPacket packet;
    while (read_count < AudioStreamWriter::kMaxQueuedPackets && reader->Read(&packet)) {
        read_count++;
    }
    EXPECT_EQ(read_count, AudioStreamWriter::kMaxQueuedPackets);

    // Cancel and finish
    context->TryCancel();
    while (reader->Read(&packet)) {
    }
    reader->Finish();
}

TEST_F(AudioStreamWriterTest, DropsPacketsContinuouslyWithoutDisconnecting) {
    AudioFormat request;
    request.set_samplingrate(48000);

    absl::Notification stream_started;
    mService->set_on_stream_started([&stream_started]() { stream_started.Notify(); });

    auto context = getContextWithTimeout(std::chrono::seconds(30));
    auto reader = mStub->streamAudio(context.get(), request);
    ASSERT_NE(reader, nullptr);
    ASSERT_TRUE(stream_started.WaitForNotificationWithTimeout(absl::Seconds(30)));

    // Send hundreds of packets without the client reading to cause sustained packet drops
    std::vector<int16_t> sample_data(512, 123);
    for (size_t i = 0; i < 600; ++i) {
        test_simulate_qemu_audio_output(sample_data.data(), sample_data.size() * sizeof(int16_t));
    }

    // Capture remains active
    EXPECT_TRUE(test_has_active_capture());

    // Client can still read queued packets
    AudioPacket packet;
    size_t read_count = 0;
    while (read_count < AudioStreamWriter::kMaxQueuedPackets && reader->Read(&packet)) {
        read_count++;
    }
    EXPECT_EQ(read_count, AudioStreamWriter::kMaxQueuedPackets);

    // Cancel and finish cleanly
    context->TryCancel();
    while (reader->Read(&packet)) {
    }
    grpc::Status status = reader->Finish();
    EXPECT_EQ(status.error_code(), grpc::StatusCode::CANCELLED);
}

template <typename W>
class ThreadSafeFakeWriteReactor : public ::goldfish::grpc::v2::test::FakeWriteReactor<W> {
  public:
    void StartWrite(const W* msg) {
        absl::MutexLock lock(&mutex_);
        ::goldfish::grpc::v2::test::FakeWriteReactor<W>::StartWrite(msg);
    }

    void Finish(::grpc::Status status) {
        absl::MutexLock lock(&mutex_);
        ::goldfish::grpc::v2::test::FakeWriteReactor<W>::Finish(std::move(status));
    }

    bool IsFinishedThreadSafe() const {
        absl::MutexLock lock(&mutex_);
        return this->finish_called;
    }

    ::grpc::Status FinishStatusThreadSafe() const {
        absl::MutexLock lock(&mutex_);
        return this->finish_status;
    }

  private:
    mutable absl::Mutex mutex_;
};

TEST_F(AudioStreamWriterTest, RecyclesAudioPacketAndFormatBuffersAcrossAlternatingWrites) {
    ::goldfish::audio::TestBql bql;
    test_reset_audio_stubs();

    constexpr size_t kLargeSamples = 960U;  // 10 ms at 48 kHz stereo (exceeds std::string SSO).
    constexpr size_t kSmallSamples = 480U;  // 5 ms at 48 kHz stereo.
    constexpr int kIterations = 32;

    AudioFormat request;
    request.set_samplingrate(48000U);
    request.set_channels(AudioFormat::Stereo);
    request.set_format(AudioFormat::AUD_FMT_S16);

    auto* writer =
            new BasicAudioStreamWriter<::goldfish::grpc::v2::test::FakeWriteReactor<AudioPacket>>(
                    request);
    ASSERT_FALSE(writer->finish_called);

    // Seed a recycled packet carrying stale format fields and a pre-allocated audio buffer to
    // verify both submessage/string capacity reuse and complete format field overwrite.
    AudioPacket seeded;
    seeded.mutable_format()->set_samplingrate(8000U);
    seeded.mutable_format()->set_channels(AudioFormat::Mono);
    seeded.mutable_format()->set_format(AudioFormat::AUD_FMT_U8);
    seeded.mutable_format()->set_mode(AudioFormat::MODE_REAL_TIME);
    seeded.mutable_audio()->assign(kLargeSamples * sizeof(int16_t), 'x');
    const AudioFormat* expected_format_ptr = &seeded.format();
    const char* expected_audio_ptr = seeded.audio().data();
    const size_t expected_audio_capacity = seeded.audio().capacity();
    writer->RecycleMessage(std::move(seeded));
    ASSERT_EQ(writer->RecycleQueueSize(), 1U);

    std::vector<int16_t> samples(kLargeSamples);
    for (int iter = 0; iter < kIterations; ++iter) {
        const size_t count = ((iter % 2) == 0) ? kLargeSamples : kSmallSamples;
        const auto marker = static_cast<int16_t>(200 + iter);
        std::fill_n(samples.begin(), count, marker);

        test_simulate_qemu_audio_output(samples.data(), static_cast<int>(count * sizeof(int16_t)));

        ASSERT_NE(writer->last_write_msg, nullptr) << "at iter " << iter;
        EXPECT_EQ(&writer->last_write_msg->format(), expected_format_ptr) << "at iter " << iter;
        EXPECT_EQ(writer->last_write_msg->format().samplingrate(), 48000U) << "at iter " << iter;
        EXPECT_EQ(writer->last_write_msg->format().channels(), AudioFormat::Stereo)
                << "at iter " << iter;
        EXPECT_EQ(writer->last_write_msg->format().format(), AudioFormat::AUD_FMT_S16)
                << "at iter " << iter;
        EXPECT_EQ(writer->last_write_msg->format().mode(), AudioFormat::MODE_UNSPECIFIED)
                << "at iter " << iter;
        EXPECT_GT(writer->last_write_msg->timestamp(), 0U) << "at iter " << iter;
        EXPECT_EQ(writer->last_write_msg->audio().size(), count * sizeof(int16_t))
                << "at iter " << iter;
        EXPECT_EQ(writer->last_write_msg->audio().data(), expected_audio_ptr) << "at iter " << iter;
        EXPECT_EQ(writer->last_write_msg->audio().capacity(), expected_audio_capacity)
                << "at iter " << iter;

        int16_t first_sample = 0;
        std::memcpy(&first_sample, writer->last_write_msg->audio().data(), sizeof(first_sample));
        EXPECT_EQ(first_sample, marker) << "at iter " << iter;

        writer->OnWriteDone(true);
        EXPECT_EQ(writer->RecycleQueueSize(), 1U) << "at iter " << iter;
    }

    writer->OnDone();
}

TEST_F(AudioStreamWriterTest, BoundsRecyclePoolAndSkipsAllocationWhenQueueIsFull) {
    ::goldfish::audio::TestBql bql;
    test_reset_audio_stubs();

    constexpr size_t kSamplesPerPacket = 960U;
    constexpr size_t kTotalBursts = AudioStreamWriter::kMaxQueuedPackets + 16U;

    AudioFormat request;
    request.set_samplingrate(48000U);
    request.set_channels(AudioFormat::Stereo);

    auto* writer =
            new BasicAudioStreamWriter<::goldfish::grpc::v2::test::FakeWriteReactor<AudioPacket>>(
                    request);
    ASSERT_FALSE(writer->finish_called);

    std::vector<int16_t> samples(kSamplesPerPacket);
    for (size_t i = 0U; i < kTotalBursts; ++i) {
        std::fill(samples.begin(), samples.end(), static_cast<int16_t>(i));
        test_simulate_qemu_audio_output(samples.data(),
                                        static_cast<int>(samples.size() * sizeof(int16_t)));
        EXPECT_LE(writer->QueueSize(), AudioStreamWriter::kMaxQueuedPackets);
        EXPECT_EQ(writer->RecycleQueueSize(), 0U);
    }

    EXPECT_EQ(writer->QueueSize(), AudioStreamWriter::kMaxQueuedPackets);

    while (writer->QueueSize() > 0U) {
        writer->OnWriteDone(true);
        EXPECT_LE(writer->RecycleQueueSize(), AudioStreamWriter::kMaxRecycledPackets);
    }
    EXPECT_EQ(writer->RecycleQueueSize(), AudioStreamWriter::kMaxRecycledPackets);
    ASSERT_EQ(writer->written_messages.size(), AudioStreamWriter::kMaxQueuedPackets);

    int16_t last_queued_sample = 0;
    std::memcpy(&last_queued_sample, writer->written_messages.back().audio().data(),
                sizeof(last_queued_sample));
    EXPECT_EQ(last_queued_sample, static_cast<int16_t>(AudioStreamWriter::kMaxQueuedPackets - 1U));

    writer->OnDone();
}

TEST_F(AudioStreamWriterTest, ConcurrentAudioCallbacksAndCancellationAreRaceFree) {
    ::goldfish::audio::TestBql bql;
    test_reset_audio_stubs();

    AudioFormat request;
    request.set_samplingrate(48000U);
    request.set_channels(AudioFormat::Stereo);

    auto* writer = new BasicAudioStreamWriter<ThreadSafeFakeWriteReactor<AudioPacket>>(request);
    std::atomic<bool> start{false};

    std::vector<std::thread> producers;
    producers.reserve(4U);
    for (int t = 0; t < 4; ++t) {
        producers.emplace_back([&start]() {
            while (!start.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            const std::array<int16_t, 4> frame = {10, -10, 20, -20};
            for (int i = 0; i < 100; ++i) {
                test_simulate_qemu_audio_output(frame.data(), static_cast<int>(sizeof(frame)));
            }
        });
    }

    std::thread canceller([&start, writer]() {
        while (!start.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
        writer->OnCancel();
    });

    start.store(true, std::memory_order_release);
    for (auto& producer : producers) {
        producer.join();
    }
    canceller.join();

    EXPECT_TRUE(writer->IsFinishedThreadSafe());
    EXPECT_EQ(writer->FinishStatusThreadSafe().error_code(), grpc::StatusCode::CANCELLED);
    EXPECT_EQ(test_has_active_capture(), 0);

    writer->OnDone();
}

}  // namespace
}  // namespace android::emulation::control
