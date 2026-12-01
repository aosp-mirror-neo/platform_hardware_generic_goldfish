// Copyright 2026 The Android Open Source Project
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

#include "goldfish/legacy/logcat_pipe_plug.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <ios>
#include <memory>
#include <ostream>
#include <streambuf>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "absl/base/log_severity.h"
#include "absl/log/scoped_mock_log.h"
#include "absl/status/status_matchers.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_format.h"
#include "absl/strings/str_split.h"

#include "android/base/testing/test_temp_dir.h"
#include "android/status/status_matcher_macros.h"
#include "emulator/plugin/legacy/goldfish_pipe/goldfish_pipe.h"
#include "goldfish/archive/deque_archive.h"
#include "goldfish/async/event_loop.h"
#include "goldfish/async/libuv_event_loop.h"
#include "goldfish/async/threaded_event_loop.h"
#include "goldfish/devices/connector_registry_impl.h"
#include "goldfish/file/file.h"
#include "goldfish/file/file_atomic.h"
#include "goldfish/legacy/common/fake_guest_memory.h"
#include "goldfish/legacy/goldfish_gpu/fake_goldfish_gpu.h"

namespace goldfish::legacy {
namespace {

using ::absl_testing::IsOk;
using ::absl_testing::IsOkAndHolds;
using ::testing::AllOf;
using ::testing::HasSubstr;

// Streambuf that accepts up to `limit_` bytes and fails all subsequent writes.
class FailingAfterLimitStreambuf final : public std::streambuf {
  public:
    explicit FailingAfterLimitStreambuf(size_t limit) : limit_(limit) {}

    const std::string& Written() const { return buffer_; }

  protected:
    int_type overflow(int_type ch) override {
        if (traits_type::eq_int_type(ch, traits_type::eof())) {
            return traits_type::not_eof(ch);
        }
        if (buffer_.size() >= limit_) {
            return traits_type::eof();
        }
        buffer_.push_back(traits_type::to_char_type(ch));
        return ch;
    }

    std::streamsize xsputn(const char* s, std::streamsize n) override {
        if (n <= 0 || buffer_.size() >= limit_) {
            return 0;
        }
        const size_t avail = limit_ - buffer_.size();
        const size_t to_copy = std::min(avail, static_cast<size_t>(n));
        buffer_.append(s, to_copy);
        return static_cast<std::streamsize>(to_copy);
    }

  private:
    const size_t limit_;
    std::string buffer_;
};

class OwningFailingStream final : public std::ostream {
  public:
    explicit OwningFailingStream(size_t limit) : std::ostream(nullptr), buf_(limit) {
        rdbuf(&buf_);
    }

    const std::string& Written() const { return buf_.Written(); }

  private:
    FailingAfterLimitStreambuf buf_;
};

TEST(LogcatPipeSinkTest, DiscardSinkDropsBytesWithoutCreatingFiles) {
    LogcatPipeSink default_sink;
    EXPECT_TRUE(default_sink.OutputPath().empty());
    default_sink.Write("");
    default_sink.Write("I/Test: dropped\n");
    default_sink.Flush();
    EXPECT_EQ(default_sink.BytesReceived(), 16U);
    EXPECT_EQ(default_sink.BytesWritten(), 0U);

    LogcatPipeSink empty_path_sink(std::filesystem::path{});
    empty_path_sink.Write("D/Test: also dropped\n");
    empty_path_sink.Flush();
    EXPECT_EQ(empty_path_sink.BytesReceived(), 21U);
    EXPECT_EQ(empty_path_sink.BytesWritten(), 0U);

    LogcatPipeSink null_stream_sink(std::unique_ptr<std::ostream>{nullptr});
    null_stream_sink.Write("W/Test: null stream\n");
    null_stream_sink.Flush();
    EXPECT_EQ(null_stream_sink.BytesReceived(), 20U);
    EXPECT_EQ(null_stream_sink.BytesWritten(), 0U);
}

TEST(LogcatPipeSinkTest, FileSinkAppendsAcrossChunksAndReconnections) {
    const android::base::TestTempDir tmpdir("LogcatAppend");
    const std::filesystem::path log_path = tmpdir.Path() / "logcat.txt";
    ASSERT_THAT(android::base::file::CreatePrivateFileExclusive(log_path, "existing header\n"),
                IsOk());

    {
        LogcatPipeSink sink(log_path);
        EXPECT_EQ(sink.OutputPath(), log_path);
        sink.Write("");
        EXPECT_EQ(sink.BytesReceived(), 0U);
        EXPECT_EQ(sink.BytesWritten(), 0U);

        sink.Write("line 1\n");
        sink.Write("line 2\r\n");
        EXPECT_EQ(sink.BytesReceived(), 15U);
        EXPECT_EQ(sink.BytesWritten(), 15U);
        // Output is flushed immediately after each Write().
        EXPECT_THAT(android::base::file::read_whole_file(log_path, /*binary=*/true),
                    IsOkAndHolds("existing header\nline 1\nline 2\r\n"));
    }

    // Reopening the same path preserves earlier content and appends new lines.
    {
        LogcatPipeSink sink2(log_path);
        sink2.Write("line 3\n");
        EXPECT_EQ(sink2.BytesReceived(), 7U);
        EXPECT_EQ(sink2.BytesWritten(), 7U);
    }

    EXPECT_THAT(android::base::file::read_whole_file(log_path, /*binary=*/true),
                IsOkAndHolds("existing header\nline 1\nline 2\r\nline 3\n"));
}

TEST(LogcatPipeSinkTest, FileSinkSupportsNonAsciiUtf8Path) {
    const android::base::TestTempDir tmpdir("LogcatUnicode");
    const std::filesystem::path unicode_dir = tmpdir.Path() / "测试_🚀_é";
    ASSERT_THAT(android::base::file::mkdir_recursive(unicode_dir, 0755), IsOk());
    const std::filesystem::path log_path = unicode_dir / "logcat_测试_🚀_é.log";

    constexpr std::string_view kPayload = "I/Unicode: 日志_🚀_é\n";
    auto sink = std::make_shared<LogcatPipeSink>(log_path);
    sink->Write(kPayload);
    EXPECT_EQ(sink->BytesReceived(), kPayload.size());
    EXPECT_EQ(sink->BytesWritten(), kPayload.size());

    LogcatPipePlug plug(sink);
    EXPECT_THAT(absl::StrFormat("%v", plug), HasSubstr("logcat_测试_🚀_é.log"));

    EXPECT_THAT(android::base::file::read_whole_file(log_path, /*binary=*/true),
                IsOkAndHolds(std::string(kPayload)));

    // Open error on a non-ASCII Unicode path must log cleanly without throwing.
    LogcatPipeSink missing_unicode_sink(unicode_dir / "missing_dir" / "logcat.txt");
    absl::ScopedMockLog log(absl::MockLogDefault::kIgnoreUnexpected);
    EXPECT_CALL(log,
                Log(absl::LogSeverity::kWarning, testing::_,
                    AllOf(HasSubstr("Failed to open file for appending"), HasSubstr("测试_🚀_é"))))
            .Times(1);
    log.StartCapturingLogs();
    missing_unicode_sink.Write("I/Unicode: dropped\n");
    log.StopCapturingLogs();
    EXPECT_EQ(missing_unicode_sink.BytesWritten(), 0U);
}

TEST(LogcatPipeSinkTest, FileSinkLogsWarningOnceAndDiscardsWhenOpenFails) {
    const android::base::TestTempDir tmpdir("LogcatOpenFail");
    const std::filesystem::path missing_parent = tmpdir.Path() / "nonexistent_dir" / "logcat.txt";

    LogcatPipeSink sink(missing_parent);
    absl::ScopedMockLog log(absl::MockLogDefault::kIgnoreUnexpected);
    EXPECT_CALL(log, Log(absl::LogSeverity::kWarning, testing::_,
                         AllOf(HasSubstr("Failed to open file for appending"),
                               HasSubstr("nonexistent_dir"),
                               HasSubstr("discarding subsequent logcat output"))))
            .Times(1);
    log.StartCapturingLogs();

    sink.Write("first chunk\n");
    sink.Write("second chunk\n");
    sink.Flush();
    log.StopCapturingLogs();

    EXPECT_EQ(sink.BytesReceived(), 25U);
    EXPECT_EQ(sink.BytesWritten(), 0U);
    EXPECT_FALSE(android::base::file::exists(missing_parent));

    // Attempting to open a directory path also fails once and discards.
    LogcatPipeSink dir_sink(tmpdir.Path());
    absl::ScopedMockLog dir_log(absl::MockLogDefault::kIgnoreUnexpected);
    EXPECT_CALL(dir_log, Log(absl::LogSeverity::kWarning, testing::_,
                             HasSubstr("Failed to open file for appending")))
            .Times(1);
    dir_log.StartCapturingLogs();
    dir_sink.Write("dir chunk 1\n");
    dir_sink.Write("dir chunk 2\n");
    dir_log.StopCapturingLogs();
    EXPECT_EQ(dir_sink.BytesWritten(), 0U);
}

TEST(LogcatPipeSinkTest, StreamSinkLogsWarningOnceAndDiscardsOnWriteFailure) {
    auto failing_stream = std::make_unique<OwningFailingStream>(/*limit=*/5U);
    const OwningFailingStream* raw_stream = failing_stream.get();
    LogcatPipeSink sink(std::move(failing_stream));

    absl::ScopedMockLog log(absl::MockLogDefault::kIgnoreUnexpected);
    EXPECT_CALL(log, Log(absl::LogSeverity::kWarning, testing::_,
                         AllOf(HasSubstr("failed to write"),
                               HasSubstr("discarding subsequent logcat output"))))
            .Times(1);
    log.StartCapturingLogs();

    sink.Write("12345");
    EXPECT_EQ(sink.BytesWritten(), 5U);
    EXPECT_EQ(raw_stream->Written(), "12345");

    // This write exceeds the streambuf limit and triggers write failure once.
    sink.Write("67890");
    // Subsequent writes are silently discarded without extra warnings.
    sink.Write("after failure");
    sink.Flush();
    log.StopCapturingLogs();

    EXPECT_EQ(sink.BytesReceived(), 23U);
    EXPECT_EQ(sink.BytesWritten(), 5U);
}

TEST(LogcatPipeSinkTest, ConcurrentWritesAndFlushesAreThreadSafe) {
    const android::base::TestTempDir tmpdir("LogcatConcurrent");
    const std::filesystem::path log_path = tmpdir.Path() / "concurrent.log";
    auto sink = std::make_shared<LogcatPipeSink>(log_path);

    constexpr int kNumWriters = 4;
    constexpr int kLinesPerWriter = 100;
    std::atomic<bool> start{false};
    std::atomic<int> ready{0};
    std::vector<std::thread> threads;
    threads.reserve(kNumWriters + 1);

    for (int t = 0; t < kNumWriters; ++t) {
        threads.emplace_back([sink, t, &start, &ready]() {
            ready.fetch_add(1, std::memory_order_release);
            while (!start.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            for (int i = 0; i < kLinesPerWriter; ++i) {
                sink->Write(absl::StrFormat("T%d:%03d\n", t, i));
            }
        });
    }
    threads.emplace_back([sink, &start, &ready]() {
        ready.fetch_add(1, std::memory_order_release);
        while (!start.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
        for (int i = 0; i < 50; ++i) {
            sink->Flush();
        }
    });

    while (ready.load(std::memory_order_acquire) < kNumWriters + 1) {
        std::this_thread::yield();
    }
    start.store(true, std::memory_order_release);

    for (std::thread& thread : threads) {
        thread.join();
    }

    constexpr size_t kLineLen = 7U;  // "T0:000\n"
    constexpr uint64_t kExpectedBytes =
            static_cast<uint64_t>(kNumWriters) * kLinesPerWriter * kLineLen;
    EXPECT_EQ(sink->BytesReceived(), kExpectedBytes);
    EXPECT_EQ(sink->BytesWritten(), kExpectedBytes);

    ASSERT_OK_AND_ASSIGN(const std::string content,
                         android::base::file::read_whole_file(log_path, /*binary=*/true));
    EXPECT_EQ(content.size(), kExpectedBytes);
    const std::vector<std::string_view> lines = absl::StrSplit(content, '\n', absl::SkipEmpty());
    EXPECT_EQ(lines.size(), static_cast<size_t>(kNumWriters * kLinesPerWriter));
    for (std::string_view line : lines) {
        EXPECT_EQ(line.size(), 6U);
        EXPECT_EQ(line[0], 'T');
        EXPECT_EQ(line[2], ':');
    }
}

TEST(LogcatPipePlugTest, ForwardsBeforeOnConnectAndHandlesNullSink) {
    const android::base::TestTempDir tmpdir("LogcatPlugDirect");
    const std::filesystem::path log_path = tmpdir.Path() / "direct.log";
    auto sink = std::make_shared<LogcatPipeSink>(log_path);

    LogcatPipePlug plug(sink);
    EXPECT_THAT(absl::StrFormat("%v", plug), HasSubstr("direct.log"));
    // HalPlug contract allows OnReceive() before OnConnect().
    plug.OnReceive("early-before-connect\n");
    plug.OnConnect();
    plug.OnReceive("");
    plug.OnReceive("after-connect\n");
    plug.OnClose();

    EXPECT_THAT(android::base::file::read_whole_file(log_path, /*binary=*/true),
                IsOkAndHolds("early-before-connect\nafter-connect\n"));

    LogcatPipePlug null_plug(nullptr);
    EXPECT_EQ(absl::StrFormat("%v", null_plug), "[LogcatPipePlug discard]");
    null_plug.OnConnect();
    null_plug.OnReceive("ignored");
    null_plug.OnClose();
}

TEST(LogcatPipePlugTest, SnapshotRoundTripAndInvalidVersionRejection) {
    auto sink = std::make_shared<LogcatPipeSink>();
    LogcatPipePlug saver(sink);
    ASSERT_TRUE(saver.SupportsSnapshot());

    archive::DequeArchive snap;
    ASSERT_TRUE(saver.SaveToSnapshot(snap));

    LogcatPipePlug loader(sink);
    EXPECT_TRUE(loader.LoadFromSnapshot(snap));
    loader.OnRestore();

    // Empty / truncated snapshot stream fails cleanly with warning.
    {
        archive::DequeArchive empty_snap;
        absl::ScopedMockLog log(absl::MockLogDefault::kIgnoreUnexpected);
        EXPECT_CALL(log, Log(absl::LogSeverity::kWarning, testing::_,
                             HasSubstr("failed to read snapshot version")))
                .Times(1);
        log.StartCapturingLogs();
        EXPECT_FALSE(loader.LoadFromSnapshot(empty_snap));
        log.StopCapturingLogs();
    }

    // Unsupported snapshot version fails cleanly with warning.
    {
        archive::DequeArchive bad_ver;
        bad_ver << uint32_t{2U};
        absl::ScopedMockLog log(absl::MockLogDefault::kIgnoreUnexpected);
        EXPECT_CALL(log, Log(absl::LogSeverity::kWarning, testing::_,
                             AllOf(HasSubstr("unsupported snapshot version 2"),
                                   HasSubstr("expected 1"))))
                .Times(1);
        log.StartCapturingLogs();
        EXPECT_FALSE(loader.LoadFromSnapshot(bad_ver));
        log.StopCapturingLogs();
    }
}

class LogcatPipeIntegrationTest : public ::testing::Test {
  protected:
    static constexpr uint64_t kOpenBufGpa = 0x1000;
    static constexpr uint64_t kSignalBufGpa = 0x1800;
    static constexpr uint64_t kCmdBufBaseGpa = 0x2000;
    static constexpr uint64_t kDataBaseGpa = 0x4000;
    static constexpr uint32_t kMaxBufs = 4;

    void SetUp() override {
        client_loop_ =
                async::ThreadedEventLoop::Create(async::LibuvEventLoop::Create("logcat_client"));
        qemu_loop_ = async::ThreadedEventLoop::Create(async::LibuvEventLoop::Create("logcat_qemu"));
    }

    void TearDown() override {
        dev_.reset();
        FlushBothLoops();
        registry_.reset();
        FlushBothLoops();
        qemu_loop_.reset();
        client_loop_.reset();
        sink_.reset();
    }

    void StartService(std::shared_ptr<LogcatPipeSink> sink) {
        sink_ = std::move(sink);
        registry_ = std::make_unique<devices::ConnectorRegistry>();
        RegisterLogcatPipeService(*registry_, sink_, client_loop_.get(), qemu_loop_.get());
        ASSERT_TRUE(registry_->Listen(5000));
        InitDevice(dev_, mem_ptr_);
    }

    void InitDevice(std::unique_ptr<GoldfishPipeDevice>& dev_out, FakeGuestMemory*& mem_ptr_out) {
        auto mem = std::make_unique<FakeGuestMemory>(0x100000);
        mem_ptr_out = mem.get();
        dev_out = std::make_unique<GoldfishPipeDevice>(
                std::move(mem), [this](bool high) { irq_ = high; }, gpu_);
        dev_out->Write(0x24, 4);
        dev_out->Write(kPipeRegOpenBufferHigh, 0);
        dev_out->Write(kPipeRegOpenBuffer, static_cast<uint32_t>(kOpenBufGpa));
        dev_out->Write(kPipeRegSignalBufferHigh, 0);
        dev_out->Write(kPipeRegSignalBuffer, static_cast<uint32_t>(kSignalBufGpa));
        dev_out->Write(kPipeRegSignalBufferCount, 16);
    }

    void FlushBothLoops() {
        for (int i = 0; i < 4; ++i) {
            client_loop_->Flush();
            qemu_loop_->Flush();
        }
    }

    static uint64_t CmdGpaForPipe(int32_t pipe_id) {
        return kCmdBufBaseGpa + static_cast<uint64_t>(pipe_id) * 0x100;
    }

    static uint64_t DataGpaForPipe(int32_t pipe_id) {
        return kDataBaseGpa + static_cast<uint64_t>(pipe_id) * 0x1000;
    }

    static void SetupBuffers(FakeGuestMemory* mem, uint64_t cmd_gpa,
                             const std::vector<GuestIoBuffer>& bufs) {
        const uint64_t ptrs_gpa = cmd_gpa + sizeof(PipeCommandHeader);
        const uint64_t sizes_gpa = ptrs_gpa + static_cast<uint64_t>(kMaxBufs) * sizeof(uint64_t);
        const uint64_t read_index_gpa =
                sizes_gpa + static_cast<uint64_t>(kMaxBufs) * sizeof(uint32_t);
        for (size_t i = 0; i < bufs.size(); ++i) {
            mem->Put<uint64_t>(ptrs_gpa + i * sizeof(uint64_t), bufs[i].gpa);
            mem->Put<uint32_t>(sizes_gpa + i * sizeof(uint32_t), bufs[i].size);
        }
        mem->Put<uint32_t>(read_index_gpa, 0);
    }

    void OpenGuestLogcatPipe(int32_t pipe_id, std::string_view initial_payload) {
        const uint64_t cmd_gpa = CmdGpaForPipe(pipe_id);
        const uint64_t data_gpa = DataGpaForPipe(pipe_id);

        mem_ptr_->Put(kOpenBufGpa, OpenCommandBuffer{.command_buffer_ptr = cmd_gpa,
                                                     .rw_params_max_count = kMaxBufs});
        mem_ptr_->Put(cmd_gpa, PipeCommandHeader{.cmd = kPipeCmdOpen, .id = pipe_id});
        dev_->Write(kPipeRegCmd, pipe_id);
        ASSERT_EQ(mem_ptr_->Get<PipeCommandHeader>(cmd_gpa).status, kPipeStatusOk);

        std::string write_bytes = "pipe:logcat";
        write_bytes.push_back('\0');
        write_bytes.append(initial_payload.data(), initial_payload.size());
        mem_ptr_->Write(data_gpa, write_bytes.data(), write_bytes.size());

        mem_ptr_->Put(cmd_gpa,
                      PipeCommandHeader{.cmd = kPipeCmdWrite, .id = pipe_id, .buffers_count = 1});
        SetupBuffers(mem_ptr_, cmd_gpa, {{data_gpa, static_cast<uint32_t>(write_bytes.size())}});
        dev_->Write(kPipeRegCmd, pipe_id);
        ASSERT_EQ(mem_ptr_->Get<PipeCommandHeader>(cmd_gpa).status,
                  static_cast<int32_t>(write_bytes.size()));
        FlushBothLoops();
    }

    int32_t GuestWrite(int32_t pipe_id, std::string_view data) {
        const uint64_t cmd_gpa = CmdGpaForPipe(pipe_id);
        const uint64_t data_gpa = DataGpaForPipe(pipe_id);
        mem_ptr_->Write(data_gpa, data.data(), data.size());
        mem_ptr_->Put(cmd_gpa,
                      PipeCommandHeader{.cmd = kPipeCmdWrite, .id = pipe_id, .buffers_count = 1});
        SetupBuffers(mem_ptr_, cmd_gpa, {{data_gpa, static_cast<uint32_t>(data.size())}});
        dev_->Write(kPipeRegCmd, pipe_id);
        FlushBothLoops();
        const auto hdr = mem_ptr_->Get<PipeCommandHeader>(cmd_gpa);
        return (hdr.status == static_cast<int32_t>(data.size())) ? kPipeStatusOk : hdr.status;
    }

    uint32_t GuestPoll(int32_t pipe_id) {
        FlushBothLoops();
        const uint64_t cmd_gpa = CmdGpaForPipe(pipe_id);
        mem_ptr_->Put(cmd_gpa, PipeCommandHeader{.cmd = kPipeCmdPoll, .id = pipe_id});
        dev_->Write(kPipeRegCmd, pipe_id);
        return static_cast<uint32_t>(mem_ptr_->Get<PipeCommandHeader>(cmd_gpa).status);
    }

    void GuestClose(int32_t pipe_id) {
        const uint64_t cmd_gpa = CmdGpaForPipe(pipe_id);
        mem_ptr_->Put(cmd_gpa, PipeCommandHeader{.cmd = kPipeCmdClose, .id = pipe_id});
        dev_->Write(kPipeRegCmd, pipe_id);
        FlushBothLoops();
    }

    android::base::TestTempDir tmpdir_{"LogcatPipeE2E"};
    std::unique_ptr<async::ThreadedEventLoop> client_loop_;
    std::unique_ptr<async::ThreadedEventLoop> qemu_loop_;
    std::unique_ptr<devices::ConnectorRegistry> registry_;
    std::shared_ptr<LogcatPipeSink> sink_;
    FakeGoldfishGpu gpu_;
    FakeGuestMemory* mem_ptr_ = nullptr;
    std::unique_ptr<GoldfishPipeDevice> dev_;
    std::atomic<bool> irq_{false};
};

TEST_F(LogcatPipeIntegrationTest, StreamsReconnectsAndSurvivesSnapshotRestore) {
    const std::filesystem::path log_path = tmpdir_.Path() / "guest_logcat.txt";
    StartService(std::make_shared<LogcatPipeSink>(log_path));

    // Guest opens pipe:logcat with coalesced initial logcat line.
    OpenGuestLogcatPipe(/*pipe_id=*/1, "I/Boot: line 1\n");
    EXPECT_EQ(GuestWrite(/*pipe_id=*/1, "D/Boot: line 2\n"), kPipeStatusOk);
    EXPECT_EQ(GuestPoll(/*pipe_id=*/1) & (kPipePollOut | kPipePollHup), kPipePollOut);

    // Save and restore GoldfishPipeDevice snapshot: LogcatPipePlug supports
    // snapshots so the guest's oneshot logcat -Q connection stays open.
    archive::DequeArchive snap;
    ASSERT_OK(dev_->Save("snap", snap));
    ASSERT_OK(dev_->PreLoad("snap"));
    ASSERT_OK(dev_->Load("snap", snap));
    ASSERT_OK(dev_->PostLoad("snap"));
    FlushBothLoops();

    EXPECT_EQ(GuestPoll(/*pipe_id=*/1) & (kPipePollOut | kPipePollHup), kPipePollOut);
    EXPECT_EQ(GuestWrite(/*pipe_id=*/1, "I/AfterRestore: line 3\n"), kPipeStatusOk);

    // Close and open a fresh session: output appends rather than truncating.
    GuestClose(/*pipe_id=*/1);
    OpenGuestLogcatPipe(/*pipe_id=*/2, "");
    EXPECT_EQ(GuestWrite(/*pipe_id=*/2, "W/Reconnect: line 4\n"), kPipeStatusOk);
    GuestClose(/*pipe_id=*/2);

    EXPECT_THAT(android::base::file::read_whole_file(log_path, /*binary=*/true),
                IsOkAndHolds("I/Boot: line 1\nD/Boot: line 2\nI/AfterRestore: line 3\n"
                             "W/Reconnect: line 4\n"));
}

TEST_F(LogcatPipeIntegrationTest, DiscardModeAcceptsPipeAndDropsOutputSilently) {
    auto sink = std::make_shared<LogcatPipeSink>();
    StartService(sink);

    OpenGuestLogcatPipe(/*pipe_id=*/1, "I/Discard: early\n");
    EXPECT_EQ(GuestWrite(/*pipe_id=*/1, "D/Discard: body\n"), kPipeStatusOk);
    GuestClose(/*pipe_id=*/1);

    EXPECT_EQ(sink->BytesReceived(), 33U);
    EXPECT_EQ(sink->BytesWritten(), 0U);
}

}  // namespace
}  // namespace goldfish::legacy
