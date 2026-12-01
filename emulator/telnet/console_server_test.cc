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

#include "console_server.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/synchronization/notification.h"
#include "absl/time/clock.h"
#include "absl/time/time.h"

#include "goldfish/async/async_socket.h"
#include "goldfish/async/libuv_event_loop.h"
#include "goldfish/async/libuv_socket_factory.h"
#include "goldfish/async/threaded_event_loop.h"
#include "goldfish/network/endpoint.h"
#include "goldfish/network/ip_address.h"
#include "line_command_handler.h"

namespace goldfish::telnet {

/**
 * @brief Test peer giving inspecting access to ConsoleServer private internals.
 *
 * Provides static inspect scopes verifying into active loop connection map dimensions
 * and references safely just for unit assertions securely.
 */
class ConsoleServerPeer {
  public:
    struct ConnectionTracker {
        std::weak_ptr<ConsoleServer::Connection> conn;
        bool expired() const { return conn.expired(); }
    };

    static size_t GetActiveSessionsCount(const ConsoleServer& server) {
        absl::MutexLock lock(const_cast<absl::Mutex&>(server.mutex_));
        return server.active_sessions_.size();
    }
    static ConnectionTracker GetTracker(const ConsoleServer& server) {
        absl::MutexLock lock(const_cast<absl::Mutex&>(server.mutex_));
        if (server.active_sessions_.empty()) return {};
        return {server.active_sessions_.begin()->second.connection};
    }
    static Endpoint GetEndpoint(const ConsoleServer& server) {
        absl::MutexLock lock(const_cast<absl::Mutex&>(server.mutex_));
        return server.server_->GetEndpoint();
    }
    static Endpoint MakeLoopbackEndpoint() {
        return goldfish::network::ToEndpoint(*goldfish::network::ToIpAddress("127.0.0.1"), 0);
    }

    struct WaitForSessionCountArgs {
        const ConsoleServer* server;
        size_t count;
    };

    static bool WaitForSessionCount(const ConsoleServer& server, size_t expected_count,
                                    absl::Duration timeout) {
        absl::Mutex& mutex = const_cast<absl::Mutex&>(server.mutex_);
        WaitForSessionCountArgs args{&server, expected_count};
        auto condition = +[](WaitForSessionCountArgs* arg) ABSL_NO_THREAD_SAFETY_ANALYSIS {
            return arg->server->active_sessions_.size() == arg->count;
        };
        absl::MutexLock lock(mutex);
        return mutex.AwaitWithTimeout(absl::Condition(condition, &args), timeout);
    }

    // Waits until Stop() has closed the listener and taken every pending session loop.
    static bool WaitForPendingLoopsReclaimed(const ConsoleServer& server, absl::Duration timeout) {
        absl::Mutex& mutex = const_cast<absl::Mutex&>(server.mutex_);
        auto condition = +[](const ConsoleServer* arg) ABSL_NO_THREAD_SAFETY_ANALYSIS {
            return arg->server_ == nullptr && arg->pending_loops_.empty();
        };
        absl::MutexLock lock(mutex);
        return mutex.AwaitWithTimeout(absl::Condition(condition, &server), timeout);
    }
};

namespace {

using ::goldfish::async::AsyncSocket;
using ::goldfish::async::LibuvAsyncSocketFactory;
using ::goldfish::async::LibuvEventLoop;
using ::goldfish::async::ThreadedEventLoop;
using ::goldfish::network::Endpoint;

/**
 * @brief Simulates LineCommandHandler translations triggers for testing.
 *
 * Custom instructs:
 * - "echo": Returns "ok_echo"
 * - "hang": Sleeps loop 10s blocking execution paths testing boundary timeouts
 * - "abort": Triggers AbortedError testing premature closures
 */
class MockLineCommandHandler : public LineCommandHandler {
  public:
    absl::StatusOr<std::string> operator()(std::string line, Context& ctx) override {
        if (line == "echo") {
            return "ok_echo";
        }
        if (line == "hang") {
            VLOG(1) << "Hanging for 2 seconds";
            absl::SleepFor(absl::Seconds(2));
            VLOG(1) << "Done hanging";
            return "hung_done";
        }
        if (line == "abort") {
            return absl::AbortedError("aborting");
        }
        return absl::NotFoundError("unknown");
    }

    std::string WelcomeMessage(const Context& ctx) const override { return "Welcome"; }
};

/**
 * @brief Holds a new session inside CreateContext() until the test releases it.
 *
 * CreateContext() runs on the session thread after the connection handoff has claimed its loop
 * and before the session is registered, so a test can stop the server at exactly that point.
 */
class BlockingContextHandler : public MockLineCommandHandler {
  public:
    std::unique_ptr<Context> CreateContext() const override {
        if (!entered_.HasBeenNotified()) entered_.Notify();
        release_.WaitForNotificationWithTimeout(kMaxHold);
        return LineCommandHandler::CreateContext();
    }

    bool WaitUntilEntered(absl::Duration timeout) const {
        return entered_.WaitForNotificationWithTimeout(timeout);
    }

    void Release() const {
        if (!release_.HasBeenNotified()) release_.Notify();
    }

  private:
    // Bounds the hold so a test that never calls Release() cannot hang the session thread.
    static constexpr absl::Duration kMaxHold = absl::Seconds(30);

    mutable absl::Notification entered_;
    mutable absl::Notification release_;
};

/**
 * @brief Google Test Fixture centralizing EventLoop and Server context duplication.
 *
 * Manages ThreadedEventLoop setup, factory buffers allocation, and securely frees remaining
 * socket handlers on TearDown pipeline triggers.
 */
class ConsoleServerTest : public ::testing::Test {
  protected:
    void SetUp() override {
        loop_ = ThreadedEventLoop::Create(LibuvEventLoop::Create());
        loop_->PostAndWait([&]() {
                 factory_ = std::make_unique<LibuvAsyncSocketFactory>();
                 auto handler = std::make_shared<MockLineCommandHandler>();
                 Endpoint endpoint = ConsoleServerPeer::MakeLoopbackEndpoint();
                 server_ =
                         std::make_shared<ConsoleServer>(*factory_, loop_.get(), endpoint, handler);
             }).IgnoreError();
    }

    void TearDown() override {
        if (loop_) {
            VLOG(1) << "Tearing down: closing client";
            loop_->PostAndWait([&]() {
                     if (client_) client_->Close();
                 }).IgnoreError();

            if (server_) {
                VLOG(1) << "Tearing down: stopping server";
                // TSAN can be slow, so give it ample time for connections to close.
                server_->Stop(absl::Seconds(5)).IgnoreError();
                server_.reset();
            }

            VLOG(1) << "Tearing down: flushing loop and resetting factory";
            loop_->PostAndWait([&]() {
                     if (client_) client_.reset();
                     factory_.reset();
                 }).IgnoreError();
            VLOG(1) << "TearDown complete";
        }
    }

    void CreateClient() {
        client_ = factory_->CreateSocket(loop_.get(), ConsoleServerPeer::GetEndpoint(*server_));
        ASSERT_NE(client_, nullptr);
    }

    void WaitForSessionCount(size_t expected_count) {
        if (!ConsoleServerPeer::WaitForSessionCount(*server_, expected_count, absl::Seconds(5))) {
            FAIL() << "Timed out waiting for expected active session count " << expected_count;
        }
    }

    std::unique_ptr<ThreadedEventLoop> loop_;
    std::unique_ptr<LibuvAsyncSocketFactory> factory_;
    std::shared_ptr<ConsoleServer> server_;
    std::shared_ptr<AsyncSocket> client_;
};

TEST_F(ConsoleServerTest, ConstructionAndDestruction) {
    loop_->PostAndWait([&]() {
             auto status = server_->Start();
             EXPECT_TRUE(status.ok()) << status;
         }).IgnoreError();
}

TEST_F(ConsoleServerTest, StartAndStop) {
    loop_->PostAndWait([&]() {
             absl::Status status = server_->Start();
             EXPECT_TRUE(status.ok());

             status = server_->Start();
             EXPECT_FALSE(status.ok());
             EXPECT_EQ(status.code(), absl::StatusCode::kAlreadyExists);

             EXPECT_TRUE(server_->Stop().ok());
         }).IgnoreError();
}

TEST_F(ConsoleServerTest, OrganicLifecycle) {
    auto welcome_promise = std::make_shared<std::promise<void>>();
    auto welcome_future = welcome_promise->get_future();

    loop_->PostAndWait([&]() {
             EXPECT_TRUE(server_->Start().ok());
             CreateClient();

             client_->SetOnConnectedCallback(
                     [welcome_promise](AsyncSocket& sock, absl::Status status) {
                         EXPECT_TRUE(status.ok());
                         sock.SetOnReadCallbackNoFlowControl(
                                 [welcome_promise](std::string_view data, absl::Status err) {
                                     if (data.find("Welcome") != std::string::npos) {
                                         welcome_promise->set_value();
                                     }
                                 });
                     });
             EXPECT_TRUE(client_->Connect().ok());
         }).IgnoreError();

    // Wait for the server to fully establish session and send welcome message.
    EXPECT_EQ(welcome_future.wait_for(std::chrono::seconds(3)), std::future_status::ready);

    // Now close the client socket
    loop_->PostAndWait([&]() { client_->Close(); }).IgnoreError();

    // Wait for server to process client close and remove connection.
    WaitForSessionCount(0);

    size_t final_count;
    loop_->PostAndWait([&]() {
             final_count = ConsoleServerPeer::GetActiveSessionsCount(*server_);
         }).IgnoreError();
    EXPECT_EQ(final_count, 0);
}

TEST_F(ConsoleServerTest, CycleBreakerVerification_NoLeaks) {
    ConsoleServerPeer::ConnectionTracker tracker;

    loop_->PostAndWait([&]() {
             EXPECT_TRUE(server_->Start().ok());
             CreateClient();
             client_->SetOnConnectedCallback([](AsyncSocket& sock, absl::Status status) {
                 EXPECT_TRUE(status.ok());
                 sock.SetOnReadCallbackNoFlowControl([](std::string_view, absl::Status) {});
             });
             EXPECT_TRUE(client_->Connect().ok());
         }).IgnoreError();

    WaitForSessionCount(1);

    loop_->PostAndWait([&]() { tracker = ConsoleServerPeer::GetTracker(*server_); }).IgnoreError();

    EXPECT_FALSE(tracker.expired());

    loop_->PostAndWait([&]() { client_->Close(); }).IgnoreError();

    WaitForSessionCount(0);

    EXPECT_TRUE(tracker.expired())
            << "Memory leak detected! Circular references kept Connection alive.";
}

TEST_F(ConsoleServerTest, GracefulBoundedStop) {
    loop_->PostAndWait([&]() {
             EXPECT_TRUE(server_->Start().ok());
             CreateClient();
             client_->SetOnConnectedCallback([](AsyncSocket& sock, absl::Status status) {
                 EXPECT_TRUE(status.ok());
                 sock.SetOnReadCallbackNoFlowControl([](std::string_view, absl::Status) {});
             });
             EXPECT_TRUE(client_->Connect().ok());
         }).IgnoreError();

    WaitForSessionCount(1);

    auto start = absl::Now();
    EXPECT_TRUE(server_->Stop(absl::Seconds(3)).ok());
    auto duration = absl::Now() - start;

    EXPECT_LT(duration, absl::Seconds(1)) << "Graceful stop took too long, deadlocked?";
}

TEST_F(ConsoleServerTest, HostileForcedStop) {
    loop_->PostAndWait([&]() {
             EXPECT_TRUE(server_->Start().ok());
             CreateClient();
             client_->SetOnConnectedCallback([](AsyncSocket& sock, absl::Status status) {
                 if (!status.ok()) return;
                 sock.SetOnReadCallbackNoFlowControl([](std::string_view, absl::Status) {});
                 std::string payload = "hang\r\n";
                 sock.Send(payload.data(), payload.size(), [](absl::Status) {}).IgnoreError();
             });
             EXPECT_TRUE(client_->Connect().ok());
         }).IgnoreError();

    WaitForSessionCount(1);

    absl::SleepFor(absl::Milliseconds(100));

    auto start = absl::Now();
    VLOG(1) << "Stopping server...";
    auto status = server_->Stop(absl::Milliseconds(250));
    auto duration = absl::Now() - start;
    VLOG(1) << "Stop duration: " << duration;

    EXPECT_FALSE(status.ok());
    EXPECT_EQ(status.code(), absl::StatusCode::kDeadlineExceeded);

    EXPECT_GE(duration, absl::Milliseconds(250)) << "Stop didn't hit deadline constraint";
    EXPECT_LT(duration, absl::Seconds(9)) << "Stop deadlocked on hung thread!";
}

TEST_F(ConsoleServerTest, VerifyClientResponse) {
    auto echo_promise = std::make_shared<std::promise<bool>>();
    auto echo_future = echo_promise->get_future();

    std::string received_buffer;
    bool welcome_found = false;

    loop_->PostAndWait([&]() {
             EXPECT_TRUE(server_->Start().ok());
             CreateClient();

             std::weak_ptr<AsyncSocket> weak_client = client_;

             client_->SetOnConnectedCallback([&received_buffer, &welcome_found, echo_promise,
                                              weak_client](AsyncSocket& sock, absl::Status status) {
                 EXPECT_TRUE(status.ok()) << status;
                 if (!status.ok()) return;

                 sock.SetOnReadCallbackNoFlowControl([&received_buffer, &welcome_found,
                                                      echo_promise,
                                                      weak_client](std::string_view data,
                                                                   absl::Status err) {
                     EXPECT_TRUE(err.ok()) << err;
                     received_buffer.append(data);

                     if (!welcome_found &&
                         received_buffer.find("Welcome\r\n") != std::string::npos) {
                         welcome_found = true;
                         received_buffer.clear();
                         auto payload = std::make_shared<std::string>("echo\r\n");
                         auto lock = weak_client.lock();
                         if (lock) {
                             lock->Send(payload->data(), payload->size(),
                                        [payload](absl::Status snd_err) {})
                                     .IgnoreError();
                         }
                     } else if (welcome_found &&
                                received_buffer.find("ok_echo\r\nOK\r\n") != std::string::npos) {
                         echo_promise->set_value(true);
                     }
                 });
             });

             EXPECT_TRUE(client_->Connect().ok());
         }).IgnoreError();

    std::future_status status = echo_future.wait_for(std::chrono::seconds(3));
    EXPECT_EQ(status, std::future_status::ready);
    if (status == std::future_status::ready) {
        EXPECT_TRUE(echo_future.get());
    }

    auto close_promise = std::make_shared<std::promise<void>>();
    auto close_future = close_promise->get_future();

    loop_->PostAndWait([&]() {
             if (client_) {
                 client_->SetOnCloseCallback([close_promise]() { close_promise->set_value(); });
                 client_->Close();
             } else {
                 close_promise->set_value();
             }
         }).IgnoreError();

    std::future_status close_status = close_future.wait_for(std::chrono::seconds(2));
    EXPECT_EQ(close_status, std::future_status::ready);

    WaitForSessionCount(0);
}

TEST_F(ConsoleServerTest, RejectsConnectionsExceedingMaxActiveSessions) {
    EXPECT_EQ(ConsoleServer::kDefaultMaxActiveSessions, 16u);

    constexpr size_t kMaxSessions = 2;
    std::shared_ptr<ConsoleServer> bounded_server;
    std::shared_ptr<AsyncSocket> client1;
    std::shared_ptr<AsyncSocket> client2;
    std::shared_ptr<AsyncSocket> overflow_client;
    std::shared_ptr<AsyncSocket> replacement_client;

    auto welcome1_promise = std::make_shared<std::promise<void>>();
    auto welcome2_promise = std::make_shared<std::promise<void>>();
    auto welcome1_future = welcome1_promise->get_future();
    auto welcome2_future = welcome2_promise->get_future();

    loop_->PostAndWait([&]() {
             auto handler = std::make_shared<MockLineCommandHandler>();
             Endpoint endpoint = ConsoleServerPeer::MakeLoopbackEndpoint();
             bounded_server = std::make_shared<ConsoleServer>(*factory_, loop_.get(), endpoint,
                                                              handler, kMaxSessions);
             ASSERT_TRUE(bounded_server->Start().ok());

             auto connect_expecting_welcome = [&](std::shared_ptr<AsyncSocket>& out_client,
                                                  std::shared_ptr<std::promise<void>> promise) {
                 out_client = factory_->CreateSocket(
                         loop_.get(), ConsoleServerPeer::GetEndpoint(*bounded_server));
                 ASSERT_NE(out_client, nullptr);
                 auto notified = std::make_shared<bool>(false);
                 out_client->SetOnConnectedCallback([promise, notified](AsyncSocket& sock,
                                                                        absl::Status status) {
                     EXPECT_TRUE(status.ok()) << status;
                     sock.SetOnReadCallbackNoFlowControl(
                             [promise, notified](std::string_view data, absl::Status) {
                                 if (!*notified && data.find("Welcome") != std::string::npos) {
                                     *notified = true;
                                     promise->set_value();
                                 }
                             });
                 });
                 EXPECT_TRUE(out_client->Connect().ok());
             };

             connect_expecting_welcome(client1, welcome1_promise);
             connect_expecting_welcome(client2, welcome2_promise);
         }).IgnoreError();

    EXPECT_EQ(welcome1_future.wait_for(std::chrono::seconds(3)), std::future_status::ready);
    EXPECT_EQ(welcome2_future.wait_for(std::chrono::seconds(3)), std::future_status::ready);
    ASSERT_TRUE(ConsoleServerPeer::WaitForSessionCount(*bounded_server, kMaxSessions,
                                                       absl::Seconds(5)));

    auto overflow_closed_promise = std::make_shared<std::promise<void>>();
    auto overflow_closed_future = overflow_closed_promise->get_future();

    loop_->PostAndWait([&]() {
             overflow_client = factory_->CreateSocket(
                     loop_.get(), ConsoleServerPeer::GetEndpoint(*bounded_server));
             ASSERT_NE(overflow_client, nullptr);
             auto notified = std::make_shared<bool>(false);
             overflow_client->SetOnCloseCallback([overflow_closed_promise, notified]() {
                 if (!*notified) {
                     *notified = true;
                     overflow_closed_promise->set_value();
                 }
             });
             overflow_client->SetOnConnectedCallback([](AsyncSocket& sock, absl::Status status) {
                 if (!status.ok()) return;
                 sock.SetOnReadCallbackNoFlowControl([](std::string_view, absl::Status) {});
             });
             EXPECT_TRUE(overflow_client->Connect().ok());
         }).IgnoreError();

    EXPECT_EQ(overflow_closed_future.wait_for(std::chrono::seconds(3)), std::future_status::ready);
    EXPECT_EQ(ConsoleServerPeer::GetActiveSessionsCount(*bounded_server), kMaxSessions);

    // Closing one active session frees capacity for a new session.
    loop_->PostAndWait([&]() { client1->Close(); }).IgnoreError();
    ASSERT_TRUE(ConsoleServerPeer::WaitForSessionCount(*bounded_server, kMaxSessions - 1,
                                                       absl::Seconds(5)));

    auto replacement_welcome_promise = std::make_shared<std::promise<void>>();
    auto replacement_welcome_future = replacement_welcome_promise->get_future();

    loop_->PostAndWait([&]() {
             replacement_client = factory_->CreateSocket(
                     loop_.get(), ConsoleServerPeer::GetEndpoint(*bounded_server));
             ASSERT_NE(replacement_client, nullptr);
             auto notified = std::make_shared<bool>(false);
             replacement_client->SetOnConnectedCallback([replacement_welcome_promise, notified](
                                                                AsyncSocket& sock,
                                                                absl::Status status) {
                 EXPECT_TRUE(status.ok()) << status;
                 sock.SetOnReadCallbackNoFlowControl([replacement_welcome_promise, notified](
                                                             std::string_view data, absl::Status) {
                     if (!*notified && data.find("Welcome") != std::string::npos) {
                         *notified = true;
                         replacement_welcome_promise->set_value();
                     }
                 });
             });
             EXPECT_TRUE(replacement_client->Connect().ok());
         }).IgnoreError();

    EXPECT_EQ(replacement_welcome_future.wait_for(std::chrono::seconds(3)),
              std::future_status::ready);
    ASSERT_TRUE(ConsoleServerPeer::WaitForSessionCount(*bounded_server, kMaxSessions,
                                                       absl::Seconds(5)));

    loop_->PostAndWait([&]() {
             if (client1) client1->Close();
             if (client2) client2->Close();
             if (overflow_client) overflow_client->Close();
             if (replacement_client) replacement_client->Close();
         }).IgnoreError();

    EXPECT_TRUE(bounded_server->Stop(absl::Seconds(5)).ok());
    bounded_server.reset();

    loop_->PostAndWait([&]() {
             client1.reset();
             client2.reset();
             overflow_client.reset();
             replacement_client.reset();
         }).IgnoreError();
}

TEST_F(ConsoleServerTest, ConcurrentClientDisconnectAndStopIsRaceFree) {
    constexpr int kIterations = 40;
    constexpr size_t kClientsPerIteration = 4;
    constexpr absl::Duration kTimeout = absl::Seconds(5);

    for (int iter = 0; iter < kIterations; ++iter) {
        std::shared_ptr<ConsoleServer> iter_server;
        // Scoped sockets close on loop_ even when an assertion below returns early.
        std::vector<goldfish::async::ScopedAsyncSocket> clients;
        clients.reserve(kClientsPerIteration);

        loop_->PostAndWait([&]() {
                 auto handler = std::make_shared<MockLineCommandHandler>();
                 Endpoint endpoint = ConsoleServerPeer::MakeLoopbackEndpoint();
                 iter_server = std::make_shared<ConsoleServer>(*factory_, loop_.get(), endpoint,
                                                               handler, kClientsPerIteration);
                 ASSERT_TRUE(iter_server->Start().ok());

                 const Endpoint bound = ConsoleServerPeer::GetEndpoint(*iter_server);
                 for (size_t i = 0; i < kClientsPerIteration; ++i) {
                     auto& client =
                             clients.emplace_back(factory_->CreateSocket(loop_.get(), bound));
                     ASSERT_NE(client.get(), nullptr);
                     client->SetOnConnectedCallback([](AsyncSocket& sock, absl::Status status) {
                         if (!status.ok()) return;
                         sock.SetOnReadCallbackNoFlowControl([](std::string_view, absl::Status) {});
                     });
                     EXPECT_TRUE(client->Connect().ok());
                 }
             }).IgnoreError();

        ASSERT_TRUE(ConsoleServerPeer::WaitForSessionCount(*iter_server, kClientsPerIteration,
                                                           kTimeout));

        // Close all clients on the loop so peer disconnects queue RequestTeardown ->
        // RemoveConnection on main_loop_ concurrently with StopActiveConnections().
        loop_->PostAndWait([&]() {
                 for (auto& c : clients) {
                     c->Close();
                 }
             }).IgnoreError();

        EXPECT_TRUE(iter_server->Stop(kTimeout).ok());
        iter_server.reset();

        loop_->PostAndWait([&]() { clients.clear(); }).IgnoreError();
    }
}

TEST_F(ConsoleServerTest, StopDuringConnectionHandoffLeavesNoSession) {
    constexpr absl::Duration kTimeout = absl::Seconds(5);
    auto handler = std::make_shared<BlockingContextHandler>();
    std::shared_ptr<ConsoleServer> server;
    goldfish::async::ScopedAsyncSocket client;
    // Client callbacks run on loop_, so these flags are only touched there.
    auto welcomed = std::make_shared<bool>(false);
    auto settled = std::make_shared<bool>(false);
    auto client_settled = std::make_shared<absl::Notification>();
    auto settle = [settled, client_settled]() {
        if (!*settled) {
            *settled = true;
            client_settled->Notify();
        }
    };

    loop_->PostAndWait([&]() {
             server = std::make_shared<ConsoleServer>(
                     *factory_, loop_.get(), ConsoleServerPeer::MakeLoopbackEndpoint(), handler);
             ASSERT_TRUE(server->Start().ok());
             client = goldfish::async::ScopedAsyncSocket(
                     factory_->CreateSocket(loop_.get(), ConsoleServerPeer::GetEndpoint(*server)));
             ASSERT_NE(client.get(), nullptr);
             client->SetOnCloseCallback(settle);
             client->SetOnConnectedCallback([welcomed, settle](AsyncSocket& sock,
                                                               absl::Status status) {
                 if (!status.ok()) {
                     settle();
                     return;
                 }
                 sock.SetOnReadCallbackNoFlowControl(
                         [welcomed, settle](std::string_view data, absl::Status err) {
                             if (err.ok() && data.find("Welcome") != std::string_view::npos) {
                                 *welcomed = true;
                                 settle();
                             }
                         });
             });
             EXPECT_TRUE(client->Connect().ok());
         }).IgnoreError();

    // The session thread has claimed its loop but has not registered the session yet.
    EXPECT_TRUE(handler->WaitUntilEntered(kTimeout));

    absl::Status stop_status;
    std::thread stopper([&]() { stop_status = server->Stop(kTimeout); });
    // Resume the handoff only once Stop() has closed the listener and reclaimed pending loops.
    EXPECT_TRUE(ConsoleServerPeer::WaitForPendingLoopsReclaimed(*server, kTimeout));
    handler->Release();
    stopper.join();
    EXPECT_TRUE(stop_status.ok()) << stop_status;

    // The client either sees its connection closed (handoff rejected) or a welcome message (the
    // connection became a session despite Stop()).
    EXPECT_TRUE(client_settled->WaitForNotificationWithTimeout(kTimeout));
    bool session_welcomed = false;
    loop_->PostAndWait([&]() { session_welcomed = *welcomed; }).IgnoreError();
    EXPECT_FALSE(session_welcomed) << "A connection that was mid-handoff when Stop() ran became a "
                                      "session.";
    EXPECT_EQ(ConsoleServerPeer::GetActiveSessionsCount(*server), 0u);

    server.reset();
    loop_->PostAndWait([&]() { client = goldfish::async::ScopedAsyncSocket(); }).IgnoreError();
}

}  // namespace
}  // namespace goldfish::telnet
