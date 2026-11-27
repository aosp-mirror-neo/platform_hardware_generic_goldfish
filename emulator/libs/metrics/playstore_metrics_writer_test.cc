/* Copyright 2026 The Android Open Source Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 * http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include "goldfish/metrics/playstore_metrics_writer.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>
#include <zlib.h>

#include <cstring>

#include "absl/base/log_severity.h"
#include "absl/base/thread_annotations.h"
#include "absl/log/globals.h"
#include "absl/log/scoped_mock_log.h"
#include "absl/strings/str_cat.h"
#include "absl/synchronization/mutex.h"
#include "absl/time/clock.h"
#include "absl/time/time.h"

#include "android/base/testing/test_system.h"
#include "goldfish/async/testing/test_event_loop.h"
#include "goldfish/http/web_server.h"
#include "goldfish/metrics/configure_metrics_writer.h"
#include "goldfish/metrics/metrics_reporter.h"
#include "goldfish/tools/aemu_version.h"
#include "google_logs_publishing.pb.h"
#include "google_logs_response.pb.h"

namespace goldfish::metrics {

namespace {

using namespace std::chrono_literals;

class TestHttpServer {
  public:
    enum class Mode { kRespondOk, kRespondError, kNeverRespond };

    void Start() { Start("", Mode::kRespondOk); }

    void Start(std::string response_body) { Start(std::move(response_body), Mode::kRespondOk); }

    void Start(std::string response_body, Mode mode) {
        {
            absl::MutexLock lock(mutex_);
            response_body_ = std::move(response_body);
            mode_ = mode;
        }
        if (mode == Mode::kNeverRespond) {
            server_.OnStream(
                    goldfish::http::HttpMethod::kPost, "/*",
                    [this](const goldfish::http::HttpRequest& req,
                           std::shared_ptr<goldfish::http::HttpResponseWriter> /*writer*/) {
                        absl::MutexLock lock(mutex_);
                        ++request_count_;
                        last_request_body_ = std::string(req.Body());
                        // Intentionally leave stream open without responding.
                    });
        } else {
            server_.OnPost("/*", [this](const goldfish::http::HttpRequest& req) {
                absl::MutexLock lock(mutex_);
                ++request_count_;
                last_request_body_ = std::string(req.Body());
                const auto status = (mode_ == Mode::kRespondError)
                                            ? goldfish::http::HttpStatus::kInternalServerError
                                            : goldfish::http::HttpStatus::kOk;
                return goldfish::http::HttpResponse::String(response_body_, status);
            });
        }
        ASSERT_TRUE(server_.Start(/*blocking=*/false).ok());
    }

    void SetMode(Mode mode) {
        absl::MutexLock lock(mutex_);
        mode_ = mode;
    }

    void Stop() { server_.Stop(); }

    std::string GetUrl() const {
        return absl::StrCat("http://127.0.0.1:",
                            goldfish::network::GetPortFromEndpoint(server_.GetEndpoint()));
    }

    std::string GetHttpsUrl() const {
        return absl::StrCat("https://127.0.0.1:",
                            goldfish::network::GetPortFromEndpoint(server_.GetEndpoint()));
    }

    int GetRequestCount() {
        absl::MutexLock lock(mutex_);
        return request_count_;
    }

    // Waits until the server has received `count` requests.
    bool WaitForRequests(int count, absl::Duration timeout) {
        auto has_enough_requests = [this, count]() ABSL_EXCLUSIVE_LOCKS_REQUIRED(mutex_) {
            return request_count_ >= count;
        };
        absl::MutexLock lock(mutex_);
        return mutex_.AwaitWithTimeout(absl::Condition(&has_enough_requests), timeout);
    }

    std::string GetLastRequestBody() {
        absl::MutexLock lock(mutex_);
        return last_request_body_;
    }

  private:
    goldfish::http::WebServer server_{goldfish::http::CreateWebServer(0).BindAddress("127.0.0.1")};
    absl::Mutex mutex_;
    int request_count_ ABSL_GUARDED_BY(mutex_) = 0;
    std::string last_request_body_ ABSL_GUARDED_BY(mutex_);
    std::string response_body_ ABSL_GUARDED_BY(mutex_);
    Mode mode_ ABSL_GUARDED_BY(mutex_) = Mode::kRespondOk;
};

std::string Decompress(const std::string& compressed) {
    z_stream zs;
    memset(&zs, 0, sizeof(zs));

    if (inflateInit2(&zs, 15 + 16) != Z_OK) return "";

    zs.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(compressed.data()));
    zs.avail_in = compressed.size();

    int ret;
    char outbuffer[32768];
    std::string outstring;

    do {
        zs.next_out = reinterpret_cast<Bytef*>(outbuffer);
        zs.avail_out = sizeof(outbuffer);
        ret = inflate(&zs, 0);
        if (outstring.size() < zs.total_out) {
            outstring.append(outbuffer, zs.total_out - outstring.size());
        }
    } while (ret == Z_OK);

    inflateEnd(&zs);
    return (ret == Z_STREAM_END) ? outstring : "";
}

MetricsEvent CreateEvent(uint64_t time_ms) {
    MetricsEvent event;
    event.time_ms = time_ms;
    event.as_event.set_kind(android_studio::AndroidStudioEvent::EMULATOR_PING);
    return event;
}

// What the launcher and QEMU pass to ConfigureMetricsWriter() for a direct upload.
MetricsWriterConfig PlaystoreConfig(const std::string& url) {
    return {.type = MetricsWriterType::kPlaystore, .playstore_url = url, .user_id = "test-user"};
}

void ReportPing(MetricsReporter& reporter) {
    reporter.Report([](android_studio::AndroidStudioEvent& /*event*/) {});
}

}  // namespace

class PlaystoreMetricsWriterTest : public ::testing::Test {
  protected:
    void SetUp() override {
        test_system_ = std::make_unique<android::base::TestSystem>("/tmp", "/home", "/appdata");
        test_system_->SetUnixTime(1000000);
        event_loop_ = goldfish::async::testing::TestEventLoop::Create();
    }

    void VerifyRequest(const std::string& body, const std::string& expected_user,
                       int expected_events) {
        ASSERT_FALSE(body.empty());
        std::string decompressed = Decompress(body);
        ASSERT_FALSE(decompressed.empty());

        wireless_android_play_playlog::LogRequest request;
        ASSERT_TRUE(request.ParseFromString(decompressed));

        EXPECT_EQ(request.log_source(), wireless_android_play_playlog::LogRequest::ANDROID_STUDIO);
        ASSERT_TRUE(request.has_client_info());
        auto& desktop = request.client_info().desktop_client_info();
        EXPECT_EQ(desktop.logging_id(), expected_user);
        EXPECT_EQ(desktop.application_build(), goldfish::version::GetEmulatorVersion());
        EXPECT_EQ(request.log_event_size(), expected_events);
    }

    std::unique_ptr<android::base::TestSystem> test_system_;
    std::unique_ptr<goldfish::async::testing::TestEventLoop> event_loop_;
};

TEST_F(PlaystoreMetricsWriterTest, SendDataToServer) {
    TestHttpServer server;
    server.Start();
    {
        PlaystoreMetricsWriter writer(server.GetUrl(), "test-user");
        writer.Write(CreateEvent(12345));

        // No request yet
        EXPECT_EQ(server.GetRequestCount(), 0);

        // MetricsReporter calls Flush() periodically; call it directly here.
        writer.Flush();
    }
    server.Stop();
    EXPECT_GE(server.GetRequestCount(), 1);
    VerifyRequest(server.GetLastRequestBody(), "test-user", 1);
}

TEST_F(PlaystoreMetricsWriterTest, RespectsBackoff) {
    TestHttpServer server;
    wireless_android_play_playlog::LogResponse log_response;
    log_response.set_next_request_wait_millis(5000);
    server.Start(log_response.SerializeAsString());

    PlaystoreMetricsWriter writer(server.GetUrl(), "test-user");

    // First write and flush
    writer.Write(CreateEvent(test_system_->GetUnixTimeUs() / 1000));
    writer.Flush();
    EXPECT_EQ(server.GetRequestCount(), 1);

    // Second write and flush immediately after should be skipped (in-memory backoff)
    writer.Write(CreateEvent(test_system_->GetUnixTimeUs() / 1000));
    writer.Flush();
    EXPECT_EQ(server.GetRequestCount(), 1);

    // Advance system time to bypass backoff
    test_system_->SetUnixTime(test_system_->GetUnixTime() + 6);

    // Third flush should now proceed
    writer.Flush();
    EXPECT_EQ(server.GetRequestCount(), 2);
    server.Stop();
}

TEST_F(PlaystoreMetricsWriterTest, StorageLimitDropsOldEvents) {
    TestHttpServer server;
    server.Start();
    {
        PlaystoreMetricsWriter writer(server.GetUrl(), "test-user");
        for (int i = 0; i < 2000; ++i) {
            writer.Write(CreateEvent(i));
        }
        writer.Flush();
    }
    EXPECT_EQ(server.GetRequestCount(), 1);
    server.Stop();
}

TEST_F(PlaystoreMetricsWriterTest, MetadataIsCorrect) {
    TestHttpServer server;
    server.Start();
    std::string test_user = "metadata-test-user";
    {
        PlaystoreMetricsWriter writer(server.GetUrl(), test_user);
        writer.Write(CreateEvent(100));
        writer.Flush();
    }
    server.Stop();

    EXPECT_EQ(server.GetRequestCount(), 1);
    VerifyRequest(server.GetLastRequestBody(), test_user, 1);
}

TEST_F(PlaystoreMetricsWriterTest, HttpsImportsNativeCaStore) {
    int old_vlog = absl::SetGlobalVLogLevel(1);
    TestHttpServer server;
    server.Start();
    testing::internal::CaptureStderr();
    {
        PlaystoreMetricsWriter writer(server.GetHttpsUrl(), "test-user");
        writer.Write(CreateEvent(12345));
        writer.Flush();
    }
    server.Stop();
    std::string stderr_output = testing::internal::GetCapturedStderr();
    absl::SetGlobalVLogLevel(old_vlog);

    EXPECT_THAT(stderr_output, ::testing::HasSubstr("ALPN: curl offers http/1.1"));
    EXPECT_THAT(stderr_output, ::testing::HasSubstr("TLS connect error"));
#ifdef _WIN32
    EXPECT_THAT(stderr_output, ::testing::HasSubstr("successfully imported Windows ROOT store"));
    EXPECT_THAT(stderr_output, ::testing::HasSubstr("successfully imported Windows CA store"));
#endif
}

TEST_F(PlaystoreMetricsWriterTest, RequeuesFailedUploadWhileRunning) {
    TestHttpServer server;
    server.Start("", TestHttpServer::Mode::kRespondError);
    {
        PlaystoreMetricsWriter writer(server.GetUrl(), "test-user");
        writer.Write(CreateEvent(12345));

        // First flush fails with HTTP 500; the event should be re-queued.
        writer.Flush();
        EXPECT_EQ(server.GetRequestCount(), 1);

        // Next flush succeeds and delivers the re-queued event.
        server.SetMode(TestHttpServer::Mode::kRespondOk);
        writer.Flush();
        EXPECT_EQ(server.GetRequestCount(), 2);
    }
    server.Stop();
    VerifyRequest(server.GetLastRequestBody(), "test-user", 1);
}

TEST_F(PlaystoreMetricsWriterTest, DestructorCancelsStalledUploadWithinShutdownBudget) {
    TestHttpServer server;
    server.Start("", TestHttpServer::Mode::kNeverRespond);
    const absl::Time start = absl::Now();
    {
        PlaystoreMetricsWriter writer(server.GetUrl(), "test-user");
        writer.Write(CreateEvent(12345));
    }
    const absl::Duration elapsed = absl::Now() - start;
    server.Stop();

    EXPECT_EQ(server.GetRequestCount(), 1);
    // Destructor enforces the 2s shutdown budget rather than waiting for the 15s upload timeout.
    EXPECT_LT(elapsed, absl::Seconds(6));
}

// Only the first BeginShutdown() counts: the destructor's own budget doesn't extend the one that
// MetricsReporter::Shutdown() started. No upload starts once the budget is used up.
TEST_F(PlaystoreMetricsWriterTest, OnlyFirstBeginShutdownCounts) {
    TestHttpServer server;
    server.Start();
    {
        PlaystoreMetricsWriter writer(server.GetUrl(), "test-user");
        writer.BeginShutdown(absl::ZeroDuration());
        writer.BeginShutdown(absl::Seconds(30));
        writer.Write(CreateEvent(12345));
        writer.Flush();
    }
    server.Stop();
    EXPECT_EQ(server.GetRequestCount(), 0);
}

// A small remaining shutdown budget caps the HTTP request timeout directly instead of relying only
// on libcurl's ~1s progress callback tick.
TEST_F(PlaystoreMetricsWriterTest, ShutdownBoundsRemainingUploadTimeout) {
    TestHttpServer server;
    server.Start("", TestHttpServer::Mode::kNeverRespond);
    const absl::Time start = absl::Now();
    {
        PlaystoreMetricsWriter writer(server.GetUrl(), "test-user");
        writer.Write(CreateEvent(12345));
        writer.BeginShutdown(absl::Milliseconds(500));
        writer.Flush();
    }
    const absl::Duration elapsed = absl::Now() - start;
    server.Stop();

    EXPECT_EQ(server.GetRequestCount(), 1);
    EXPECT_LT(elapsed, absl::Seconds(3));
}

// Offline, every periodic upload fails: only the first failure is a warning, with the URL and the
// reason. The later ones are only logged with VLOG(1), also after an upload succeeded.
TEST_F(PlaystoreMetricsWriterTest, FirstUploadFailureWarnsOnce) {
    TestHttpServer server;
    server.Start("", TestHttpServer::Mode::kRespondError);
    const int old_vlog = absl::SetVLogLevel("playstore_metrics_writer", 1);
    {
        PlaystoreMetricsWriter writer(server.GetUrl(), "test-user");
        const auto source_file = ::testing::EndsWith("playstore_metrics_writer.cc");
        const auto failure = ::testing::AllOf(
                ::testing::StartsWith("Failed to upload metrics to Playstore: "),
                ::testing::HasSubstr(server.GetUrl()), ::testing::HasSubstr("status code: 500"));
        const auto first_failure = ::testing::AllOf(
                failure, ::testing::EndsWith(". Will retry; further failures are not logged."));
        absl::ScopedMockLog log(absl::MockLogDefault::kIgnoreUnexpected);
        EXPECT_CALL(log, Log(absl::LogSeverity::kError, source_file, ::testing::_)).Times(0);
        EXPECT_CALL(log, Log(absl::LogSeverity::kWarning, source_file, ::testing::_)).Times(0);
        EXPECT_CALL(log, Log(absl::LogSeverity::kWarning, source_file, first_failure));
        EXPECT_CALL(log, Log(absl::LogSeverity::kInfo, source_file, failure)).Times(2);
        log.StartCapturingLogs();

        writer.Write(CreateEvent(1));
        writer.Flush();  // Fails: the warning.
        writer.Flush();  // The event was queued again and fails again: VLOG(1).
        server.SetMode(TestHttpServer::Mode::kRespondOk);
        writer.Flush();  // Succeeds.
        server.SetMode(TestHttpServer::Mode::kRespondError);
        writer.Write(CreateEvent(2));
        writer.Flush();  // Fails: still VLOG(1).

        log.StopCapturingLogs();
        EXPECT_EQ(server.GetRequestCount(), 4);
    }
    absl::SetVLogLevel("playstore_metrics_writer", old_vlog);
    server.Stop();
}

// MetricsReporter flushes the writer on its worker thread: events are uploaded while the emulator
// runs, not only when it exits.
TEST_F(PlaystoreMetricsWriterTest, ReporterUploadsEveryFlushInterval) {
    TestHttpServer server;
    server.Start();
    {
        MetricsReporter reporter(Uuid::Generate(), absl::Milliseconds(20));
        ConfigureMetricsWriter(reporter, PlaystoreConfig(server.GetUrl()), *event_loop_);
        ReportPing(reporter);
        EXPECT_TRUE(server.WaitForRequests(1, absl::Seconds(5)));
    }
    server.Stop();
    // Nothing was left for the writer's destructor.
    EXPECT_EQ(server.GetRequestCount(), 1);
    VerifyRequest(server.GetLastRequestBody(), "test-user", 1);
}

// The writer has no timer on the event loop any more: the launcher's loop also runs the console,
// and QEMU's loop must answer within 15 s. Time passing on the loop uploads nothing.
TEST_F(PlaystoreMetricsWriterTest, NoUploadFromTheEventLoop) {
    TestHttpServer server;
    server.Start();
    {
        MetricsReporter reporter;  // Flushes every 20 minutes of real time: not during this test.
        ConfigureMetricsWriter(reporter, PlaystoreConfig(server.GetUrl()), *event_loop_);
        ReportPing(reporter);
        reporter.Flush();
        event_loop_->AdvanceClock(absl::Minutes(60));
        EXPECT_EQ(server.GetRequestCount(), 0);
    }  // The writer's destructor sends the event.
    server.Stop();
    EXPECT_EQ(server.GetRequestCount(), 1);
}

// A periodic upload that stalls (the server never answers) when the emulator exits is cancelled
// once the 2 s exit budget runs out, instead of holding up the exit until its 15 s timeout. It
// isn't retried.
TEST_F(PlaystoreMetricsWriterTest, ShutdownCancelsStalledPeriodicUploadWithinBudget) {
    TestHttpServer server;
    server.Start("", TestHttpServer::Mode::kNeverRespond);
    MetricsReporter reporter(Uuid::Generate(), absl::Milliseconds(20));
    ConfigureMetricsWriter(reporter, PlaystoreConfig(server.GetUrl()), *event_loop_);
    ReportPing(reporter);
    // The worker thread is now waiting for the server's answer.
    ASSERT_TRUE(server.WaitForRequests(1, absl::Seconds(5)));

    const absl::Time start = absl::Now();
    reporter.Shutdown();
    const absl::Duration elapsed = absl::Now() - start;
    server.Stop();

    EXPECT_LT(elapsed, absl::Seconds(6));
    EXPECT_EQ(server.GetRequestCount(), 1);
}

// The events still queued when the emulator exits reach the writer, which sends them in one
// upload.
TEST_F(PlaystoreMetricsWriterTest, ShutdownSendsQueuedEventsOnce) {
    TestHttpServer server;
    server.Start();
    {
        MetricsReporter reporter;
        ConfigureMetricsWriter(reporter, PlaystoreConfig(server.GetUrl()), *event_loop_);
        for (int i = 0; i < 3; ++i) {
            ReportPing(reporter);
        }
        EXPECT_EQ(server.GetRequestCount(), 0);
    }
    server.Stop();
    EXPECT_EQ(server.GetRequestCount(), 1);
    VerifyRequest(server.GetLastRequestBody(), "test-user", 3);
}

}  // namespace goldfish::metrics
