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

#include "launch_netsimd.h"

#if !defined(_WIN32)
#include <unistd.h>
#endif

#include <grpcpp/grpcpp.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/base/thread_annotations.h"
#include "absl/status/status.h"
#include "absl/status/status_matchers.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "absl/synchronization/mutex.h"
#include "absl/time/clock.h"
#include "absl/time/time.h"
#include "gmock/gmock.h"
#include "google/protobuf/empty.pb.h"
#include "gtest/gtest.h"

#include "android/base/testing/test_system.h"
#include "android/emulation/control/emulator_grpc_client.h"
#include "android/goldfish/ini_file.h"
#include "android/status/status_matcher_macros.h"
#include "goldfish/file/file.h"
#include "netsim/cell.grpc.pb.h"
#include "netsim/frontend.grpc.pb.h"

namespace android::goldfish::netsim {
namespace {

NetsimConnection_ptr CreateDummyConnection(const std::string& endpoint_target) {
    android::emulation::control::Endpoint endpoint;
    endpoint.set_target(endpoint_target);
    auto client = android::emulation::control::EmulatorGrpcClientBuilder()
                          .WithEndpoint(endpoint)
                          .BuildBlocking();
    return std::move(*client);
}

class NetsimConnectorTest : public testing::Test {
  protected:
    std::atomic<bool> shutting_down_{false};
};

TEST_F(NetsimConnectorTest, ExplicitEndpointSuccess) {
    std::string connected_endpoint;
    absl::Duration connected_connect_deadline;
    absl::Duration connected_probe_deadline;
    bool launch_called = false;

    NetsimConnector connector(
            /*launch_netsimd_on_loop=*/
            [&]() {
                launch_called = true;
                return absl::OkStatus();
            },
            shutting_down_,
            /*force_existing_netsimd_endpoint=*/"localhost:1234",
            /*connect_fn=*/
            [&](const std::string& endpoint, absl::Duration connect_deadline,
                absl::Duration probe_deadline) -> absl::StatusOr<NetsimConnection_ptr> {
                connected_endpoint = endpoint;
                connected_connect_deadline = connect_deadline;
                connected_probe_deadline = probe_deadline;
                return CreateDummyConnection(endpoint);
            },
            /*ini_reader_fn=*/
            []() { return NetsimIniEndpoints{.ws_endpoint = "localhost:9999"}; });

    auto result = connector.Run();
    ASSERT_TRUE(result.ok());
    EXPECT_FALSE(launch_called);
    EXPECT_EQ(connected_endpoint, "localhost:1234");
    EXPECT_EQ(connected_connect_deadline, absl::Seconds(5));
    EXPECT_EQ(connected_probe_deadline, absl::Seconds(5));
    EXPECT_TRUE(result->ws_endpoint.empty());
}

TEST_F(NetsimConnectorTest, ExplicitEndpointFailure) {
    bool launch_called = false;

    NetsimConnector connector(
            /*launch_netsimd_on_loop=*/
            [&]() {
                launch_called = true;
                return absl::OkStatus();
            },
            shutting_down_,
            /*force_existing_netsimd_endpoint=*/"localhost:1234",
            /*connect_fn=*/
            [](const std::string&, absl::Duration,
               absl::Duration) -> absl::StatusOr<NetsimConnection_ptr> {
                return absl::UnavailableError("connection failed");
            },
            /*ini_reader_fn=*/[]() { return NetsimIniEndpoints{}; });

    auto result = connector.Run();
    EXPECT_FALSE(result.ok());
    EXPECT_FALSE(launch_called);
    EXPECT_EQ(result.status().code(), absl::StatusCode::kUnavailable);
}

TEST_F(NetsimConnectorTest, ExistingPortConnectSuccess) {
    std::string connected_endpoint;
    absl::Duration connected_connect_deadline;
    absl::Duration connected_probe_deadline;
    bool launch_called = false;

    NetsimConnector connector(
            /*launch_netsimd_on_loop=*/
            [&]() {
                launch_called = true;
                return absl::OkStatus();
            },
            shutting_down_,
            /*force_existing_netsimd_endpoint=*/std::nullopt,
            /*connect_fn=*/
            [&](const std::string& endpoint, absl::Duration connect_deadline,
                absl::Duration probe_deadline) -> absl::StatusOr<NetsimConnection_ptr> {
                connected_endpoint = endpoint;
                connected_connect_deadline = connect_deadline;
                connected_probe_deadline = probe_deadline;
                return CreateDummyConnection(endpoint);
            },
            /*ini_reader_fn=*/
            []() {
                return NetsimIniEndpoints{
                    .grpc_endpoint = "localhost:8554",
                    .ws_endpoint = "localhost:8888",
                };
            });

    auto result = connector.Run();
    ASSERT_TRUE(result.ok());
    EXPECT_FALSE(launch_called);
    EXPECT_EQ(connected_endpoint, "localhost:8554");
    EXPECT_EQ(connected_connect_deadline, absl::Seconds(5));
    EXPECT_EQ(connected_probe_deadline, absl::Seconds(5));
    EXPECT_EQ(result->ws_endpoint, "localhost:8888");
}

TEST_F(NetsimConnectorTest, ExistingPortDeadRetryAndLaunchNewInstance) {
    int read_count = 0;
    auto ini_reader = [&]() -> NetsimIniEndpoints {
        ++read_count;
        if (read_count == 1) {
            return {.grpc_endpoint = "localhost:8554", .ws_endpoint = "localhost:8881"};
        }
        return {.grpc_endpoint = "localhost:8556", .ws_endpoint = "localhost:8882"};
    };

    int launch_count = 0;
    std::vector<std::string> connection_attempts;

    NetsimConnector connector(
            /*launch_netsimd_on_loop=*/
            [&]() {
                ++launch_count;
                return absl::OkStatus();
            },
            shutting_down_,
            /*force_existing_netsimd_endpoint=*/std::nullopt,
            /*connect_fn=*/
            [&](const std::string& endpoint, absl::Duration,
                absl::Duration) -> absl::StatusOr<NetsimConnection_ptr> {
                connection_attempts.push_back(endpoint);
                if (endpoint == "localhost:8554") {
                    return absl::UnavailableError("Existing netsimd died");
                }
                return CreateDummyConnection(endpoint);
            },
            ini_reader);

    auto result = connector.Run();
    ASSERT_TRUE(result.ok());
    EXPECT_EQ(launch_count, 1);
    ASSERT_EQ(connection_attempts.size(), 2);
    EXPECT_EQ(connection_attempts[0], "localhost:8554");
    EXPECT_EQ(connection_attempts[1], "localhost:8556");
    EXPECT_EQ(result->ws_endpoint, "localhost:8882");
}

TEST_F(NetsimConnectorTest, FreshLaunchSuccessWhenNoExistingPort) {
    int read_count = 0;
    auto ini_reader = [&]() -> NetsimIniEndpoints {
        ++read_count;
        if (read_count <= 2) {
            return {};  // Port not yet written
        }
        return {.grpc_endpoint = "localhost:8554", .ws_endpoint = "localhost:8888"};
    };

    int launch_count = 0;
    std::string connected_endpoint;
    NetsimConnector connector(
            /*launch_netsimd_on_loop=*/
            [&]() {
                ++launch_count;
                return absl::OkStatus();
            },
            shutting_down_,
            /*force_existing_netsimd_endpoint=*/std::nullopt,
            /*connect_fn=*/
            [&](const std::string& endpoint, absl::Duration connect_deadline,
                absl::Duration probe_deadline) -> absl::StatusOr<NetsimConnection_ptr> {
                connected_endpoint = endpoint;
                EXPECT_EQ(connect_deadline, absl::Seconds(5));
                EXPECT_EQ(probe_deadline, absl::Seconds(5));
                return CreateDummyConnection(endpoint);
            },
            ini_reader);

    auto result = connector.Run();
    ASSERT_TRUE(result.ok());
    EXPECT_EQ(launch_count, 1);
    EXPECT_EQ(connected_endpoint, "localhost:8554");
    EXPECT_EQ(result->ws_endpoint, "localhost:8888");
}

TEST_F(NetsimConnectorTest, ProcessLaunchFailureReturnsError) {
    int launch_count = 0;
    NetsimConnector connector(
            /*launch_netsimd_on_loop=*/
            [&]() {
                ++launch_count;
                return absl::InternalError("Failed to spawn netsimd");
            },
            shutting_down_,
            /*force_existing_netsimd_endpoint=*/std::nullopt,
            /*connect_fn=*/
            [](const std::string&, absl::Duration,
               absl::Duration) -> absl::StatusOr<NetsimConnection_ptr> {
                return absl::InternalError("Should not be called");
            },
            /*ini_reader_fn=*/[]() { return NetsimIniEndpoints{}; });

    auto result = connector.Run();
    EXPECT_FALSE(result.ok());
    EXPECT_EQ(launch_count, 1);
    EXPECT_EQ(result.status().code(), absl::StatusCode::kInternal);
}

TEST_F(NetsimConnectorTest, NewlyLaunchedConnectionFailureReturnsError) {
    int launch_count = 0;
    int read_count = 0;
    auto ini_reader = [&]() -> NetsimIniEndpoints {
        ++read_count;
        if (read_count == 1) {
            return {.grpc_endpoint = "localhost:8554"};
        }
        return {.grpc_endpoint = "localhost:8556"};
    };

    NetsimConnector connector(
            /*launch_netsimd_on_loop=*/
            [&]() {
                ++launch_count;
                return absl::OkStatus();
            },
            shutting_down_,
            /*force_existing_netsimd_endpoint=*/std::nullopt,
            /*connect_fn=*/
            [](const std::string& endpoint, absl::Duration,
               absl::Duration) -> absl::StatusOr<NetsimConnection_ptr> {
                return absl::UnavailableError("Failed to connect to instance");
            },
            ini_reader);

    // When existing port connection fails, it launches a new instance, but new connection fails too
    auto result = connector.Run();
    EXPECT_FALSE(result.ok());
    EXPECT_EQ(launch_count, 1);
    EXPECT_EQ(result.status().code(), absl::StatusCode::kUnavailable);
}

TEST_F(NetsimConnectorTest, WaitForNewPortSkipsStalePortStillInIniAfterRelaunch) {
    int read_count = 0;
    // Read 1 is the existing port. Reads 2 and 3 come after the launch, before
    // the new netsimd has rewritten netsim.ini.
    auto ini_reader = [&]() -> NetsimIniEndpoints {
        return {.grpc_endpoint = (++read_count <= 3 ? "localhost:8554" : "localhost:8556")};
    };

    int launch_count = 0;
    std::vector<std::string> connection_attempts;
    NetsimConnector connector(
            /*launch_netsimd_on_loop=*/
            [&]() {
                ++launch_count;
                return absl::OkStatus();
            },
            shutting_down_,
            /*force_existing_netsimd_endpoint=*/std::nullopt,
            /*connect_fn=*/
            [&](const std::string& endpoint, absl::Duration,
                absl::Duration) -> absl::StatusOr<NetsimConnection_ptr> {
                connection_attempts.push_back(endpoint);
                if (endpoint == "localhost:8554") {
                    return absl::UnimplementedError("Not a netsimd server");
                }
                return CreateDummyConnection(endpoint);
            },
            ini_reader);

    auto result = connector.Run();
    ASSERT_OK(result);
    EXPECT_EQ(launch_count, 1);
    EXPECT_EQ(read_count, 4);
    EXPECT_THAT(connection_attempts, testing::ElementsAre("localhost:8554", "localhost:8556"));
}

TEST_F(NetsimConnectorTest, ShuttingDownAbortsCleanly) {
    shutting_down_ = true;

    NetsimConnector connector(
            /*launch_netsimd_on_loop=*/[]() { return absl::InternalError("Should not be called"); },
            shutting_down_,
            /*force_existing_netsimd_endpoint=*/std::nullopt,
            /*connect_fn=*/
            [](const std::string&, absl::Duration,
               absl::Duration) -> absl::StatusOr<NetsimConnection_ptr> {
                return absl::InternalError("Should not be called");
            },
            /*ini_reader_fn=*/[]() { return NetsimIniEndpoints{}; });

    auto result = connector.Run();
    EXPECT_FALSE(result.ok());
    EXPECT_EQ(result.status().code(), absl::StatusCode::kCancelled);
}

TEST(NetsimdLaunchConfigTest, DefaultDoesNotIncludeStartupTimeout) {
    AndroidOptions opts{};
    FeatureFlags flags;
    auto config = netsimd_launch_config("/path/to/netsimd", opts, flags);
    ASSERT_TRUE(config.ok()) << config.status();
    EXPECT_THAT(config->args,
                testing::Not(testing::Contains(testing::StartsWith("--startup-timeout"))));
}

TEST(NetsimdLaunchConfigTest, CliAndWebUiFeatureFlags) {
    using S = android_studio::EmulatorFeatureFlagState;
    AndroidOptions opts{};

    // Both disabled in default-constructed FeatureFlags -> both --no-* flags emitted.
    {
        FeatureFlags flags;
        auto config = netsimd_launch_config("/path/to/netsimd", opts, flags);
        ASSERT_TRUE(config.ok()) << config.status();
        EXPECT_THAT(config->args, testing::Contains("--no-cli-ui"));
        EXPECT_THAT(config->args, testing::Contains("--no-web-ui"));
    }

    // Both enabled -> neither --no-* flag emitted.
    {
        auto flags = FeatureFlags::CreateForTesting({S::NETSIMCLIUI, S::NETSIMWEBUI});
        auto config = netsimd_launch_config("/path/to/netsimd", opts, flags);
        ASSERT_TRUE(config.ok()) << config.status();
        EXPECT_THAT(config->args, testing::Not(testing::Contains("--no-cli-ui")));
        EXPECT_THAT(config->args, testing::Not(testing::Contains("--no-web-ui")));
    }

    // Only CLI UI enabled -> only --no-web-ui emitted.
    {
        auto flags = FeatureFlags::CreateForTesting({S::NETSIMCLIUI});
        auto config = netsimd_launch_config("/path/to/netsimd", opts, flags);
        ASSERT_TRUE(config.ok()) << config.status();
        EXPECT_THAT(config->args, testing::Not(testing::Contains("--no-cli-ui")));
        EXPECT_THAT(config->args, testing::Contains("--no-web-ui"));
    }
}

TEST(NetsimdLaunchConfigTest, StartupTimeoutDurationString) {
    AndroidOptions opts{};
    FeatureFlags flags;
    char timeout_str[] = "30s";
    opts.netsim_startup_timeout = timeout_str;
    auto config = netsimd_launch_config("/path/to/netsimd", opts, flags);
    ASSERT_TRUE(config.ok()) << config.status();
    EXPECT_THAT(config->args, testing::Contains("--startup-timeout=30000"));
}

TEST(NetsimdLaunchConfigTest, StartupTimeoutMillisecondsString) {
    AndroidOptions opts{};
    FeatureFlags flags;
    char timeout_str[] = "45000ms";
    opts.netsim_startup_timeout = timeout_str;
    auto config = netsimd_launch_config("/path/to/netsimd", opts, flags);
    ASSERT_TRUE(config.ok()) << config.status();
    EXPECT_THAT(config->args, testing::Contains("--startup-timeout=45000"));
}

TEST(NetsimdLaunchConfigTest, StartupTimeoutPlainSeconds) {
    AndroidOptions opts{};
    FeatureFlags flags;
    char timeout_str[] = "30";
    opts.netsim_startup_timeout = timeout_str;
    auto config = netsimd_launch_config("/path/to/netsimd", opts, flags);
    ASSERT_TRUE(config.ok()) << config.status();
    EXPECT_THAT(config->args, testing::Contains("--startup-timeout=30000"));
}

TEST(NetsimdLaunchConfigTest, StartupTimeoutInvalidReturnsError) {
    AndroidOptions opts{};
    FeatureFlags flags;
    char invalid_str[] = "not_a_duration";
    opts.netsim_startup_timeout = invalid_str;
    auto config = netsimd_launch_config("/path/to/netsimd", opts, flags);
    EXPECT_FALSE(config.ok());
    EXPECT_EQ(config.status().code(), absl::StatusCode::kInvalidArgument);

    char zero_str[] = "0s";
    opts.netsim_startup_timeout = zero_str;
    config = netsimd_launch_config("/path/to/netsimd", opts, flags);
    EXPECT_FALSE(config.ok());
    EXPECT_EQ(config.status().code(), absl::StatusCode::kInvalidArgument);
}

class TestFrontendService final : public ::netsim::frontend::FrontendService::Service {
  public:
    grpc::Status GetVersion(grpc::ServerContext* /*context*/,
                            const ::google::protobuf::Empty* /*request*/,
                            ::netsim::frontend::VersionResponse* /*response*/) override {
        ++get_version_calls_;
        return grpc::Status::OK;
    }

    int GetVersionCalls() const { return get_version_calls_.load(); }

  private:
    std::atomic<int> get_version_calls_{0};
};

class TestCellService final : public ::netsim::cell::CellService::Service {
  public:
    explicit TestCellService(grpc::Status status = grpc::Status::OK) : status_(std::move(status)) {}

    grpc::Status List(grpc::ServerContext* /*context*/,
                      const ::netsim::cell::ListCellsRequest* /*request*/,
                      ::netsim::cell::ListCellsResponse* /*response*/) override {
        ++list_calls_;
        return status_;
    }

    int ListCalls() const { return list_calls_.load(); }

  private:
    grpc::Status status_;
    std::atomic<int> list_calls_{0};
};

class SlowUnimplementedCellService final : public ::netsim::cell::CellService::Service {
  public:
    grpc::Status List(grpc::ServerContext* /*context*/,
                      const ::netsim::cell::ListCellsRequest* /*request*/,
                      ::netsim::cell::ListCellsResponse* /*response*/) override {
        absl::SleepFor(absl::Milliseconds(500));  // Deliberately spends part of the shared budget.
        return grpc::Status(grpc::StatusCode::UNIMPLEMENTED, "");
    }
};

class DeadlineRecordingFrontendService final : public ::netsim::frontend::FrontendService::Service {
  public:
    grpc::Status GetVersion(grpc::ServerContext* context,
                            const ::google::protobuf::Empty* /*request*/,
                            ::netsim::frontend::VersionResponse* /*response*/) override {
        remaining_ms_ = std::chrono::duration_cast<std::chrono::milliseconds>(
                                context->deadline() - std::chrono::system_clock::now())
                                .count();
        return grpc::Status::OK;
    }

    int64_t RemainingMs() const { return remaining_ms_.load(); }

  private:
    std::atomic<int64_t> remaining_ms_{-1};
};

// Generous connect budget for end-to-end tests that expect connection + probe
// handshakes to complete on contended sanitizer builds.
constexpr absl::Duration kTestConnectBudget = absl::Seconds(30);

// Budget for the shared probe RPC deadline after Connect() succeeds; enough
// headroom above the 500 ms sleep in SlowUnimplementedCellService while staying
// strictly smaller than an unshared per-RPC budget.
constexpr absl::Duration kSharedProbeBudget = absl::Seconds(10);

// Probe RPC deadline used by the stalled-RPC tests, which pass
// `kTestConnectBudget` for `Connect()` and this tight deadline for the probe
// RPCs. Each stalled-RPC test runs for about this long, and RpcStallGate's cap
// is derived from this value.
constexpr absl::Duration kStalledProbeDeadline = absl::Seconds(2);

absl::StatusOr<NetsimConnection_ptr> ConnectWithTestBudget(const std::string& endpoint,
                                                           absl::Duration /*connect_deadline*/,
                                                           absl::Duration /*probe_deadline*/) {
    return NetsimConnector::ConnectToNetsim(endpoint, kTestConnectBudget, kTestConnectBudget);
}

// Parks a probe RPC so that only the client's deadline can end it. Returns
// CANCELLED once the test releases the gate or gRPC cancels the call. If
// neither happens before the cap it answers OK, so a probe sent without a
// deadline fails the test's DEADLINE_EXCEEDED expectation instead of hanging
// the shard.
class RpcStallGate {
  public:
    grpc::Status WaitUntilCancelledOrReleased(grpc::ServerContext* context)
            ABSL_LOCKS_EXCLUDED(mu_) {
        const absl::Time max_wait = absl::Now() + 3 * kStalledProbeDeadline;
        absl::MutexLock lock(mu_);
        while (!released_ && !context->IsCancelled() && absl::Now() < max_wait) {
            mu_.AwaitWithTimeout(absl::Condition(&released_), absl::Milliseconds(10));
        }
        if (!released_ && !context->IsCancelled()) {
            return grpc::Status::OK;
        }
        return grpc::Status(grpc::StatusCode::CANCELLED, "Stalled RPC released or cancelled");
    }

    void Release() ABSL_LOCKS_EXCLUDED(mu_) {
        absl::MutexLock lock(mu_);
        released_ = true;
    }

  private:
    absl::Mutex mu_;
    bool released_ ABSL_GUARDED_BY(mu_) = false;
};

class StalledCellService final : public ::netsim::cell::CellService::Service {
  public:
    grpc::Status List(grpc::ServerContext* context,
                      const ::netsim::cell::ListCellsRequest* /*request*/,
                      ::netsim::cell::ListCellsResponse* /*response*/) override {
        ++list_calls_;
        return gate_.WaitUntilCancelledOrReleased(context);
    }

    void Release() { gate_.Release(); }
    int ListCalls() const { return list_calls_.load(); }

  private:
    RpcStallGate gate_;
    std::atomic<int> list_calls_{0};
};

class StalledFrontendService final : public ::netsim::frontend::FrontendService::Service {
  public:
    grpc::Status GetVersion(grpc::ServerContext* context,
                            const ::google::protobuf::Empty* /*request*/,
                            ::netsim::frontend::VersionResponse* /*response*/) override {
        ++get_version_calls_;
        return gate_.WaitUntilCancelledOrReleased(context);
    }

    void Release() { gate_.Release(); }
    int GetVersionCalls() const { return get_version_calls_.load(); }

  private:
    RpcStallGate gate_;
    std::atomic<int> get_version_calls_{0};
};

// Simulates an unrelated gRPC listener (such as Android Studio) bound to a
// recycled port: accepts HTTP/2 connections (`WaitForConnected()` succeeds)
// while returning `UNIMPLEMENTED` for all `netsim.*` RPCs.
class UnrelatedGrpcService final : public grpc::CallbackGenericService {
  public:
    explicit UnrelatedGrpcService(std::string message = "Method not found")
            : message_(std::move(message)) {}

    grpc::ServerGenericBidiReactor* CreateReactor(
            grpc::GenericCallbackServerContext* /*ctx*/) override {
        class UnimplementedReactor final : public grpc::ServerGenericBidiReactor {
          public:
            explicit UnimplementedReactor(std::string msg) {
                Finish(grpc::Status(grpc::StatusCode::UNIMPLEMENTED, std::move(msg)));
            }
            void OnDone() override { delete this; }
        };
        ++calls_;
        return new UnimplementedReactor(message_);
    }

    int Calls() const { return calls_.load(); }

  private:
    std::string message_;
    std::atomic<int> calls_{0};
};

class ScopedTestGrpcServer {
  public:
    explicit ScopedTestGrpcServer(std::vector<grpc::Service*> services,
                                  grpc::CallbackGenericService* generic_service = nullptr) {
        grpc::ServerBuilder builder;
        builder.AddListeningPort("localhost:0", grpc::InsecureServerCredentials(), &port_);
        for (grpc::Service* service : services) {
            builder.RegisterService(service);
        }
        if (generic_service != nullptr) {
            builder.RegisterCallbackGenericService(generic_service);
        }
        server_ = builder.BuildAndStart();
    }

    ~ScopedTestGrpcServer() { Shutdown(); }

    void Shutdown() {
        if (server_ != nullptr) {
            server_->Shutdown(std::chrono::system_clock::now());
            server_->Wait();
            server_.reset();
        }
    }

    int Port() const { return port_; }
    std::string Endpoint() const { return absl::StrCat("localhost:", port_); }

  private:
    int port_ = 0;
    std::unique_ptr<grpc::Server> server_;
};

// Matches the status ConnectToNetsim returns when `endpoint` connects over
// HTTP/2 but fails the netsimd gRPC probe.
auto IsProbeFailure(absl::StatusCode code, std::string_view endpoint,
                    std::string_view detail = "") {
    return absl_testing::StatusIs(code,
                                  testing::AllOf(testing::HasSubstr(endpoint),
                                                 testing::HasSubstr("failed the netsimd probe"),
                                                 testing::HasSubstr(detail)));
}

TEST(ConnectToNetsimTest, SucceedsWhenCellServiceListIsImplemented) {
    // `CellService` is registered by `netsimd` whether or not `--no-cli-ui` is
    // passed, so `ConnectToNetsim` succeeds on the primary `CellService::List`
    // probe in 1 RPC without calling `FrontendService`.
    TestFrontendService frontend_service;
    TestCellService cell_service;
    ScopedTestGrpcServer server({&frontend_service, &cell_service});
    ASSERT_GT(server.Port(), 0);

    auto conn = NetsimConnector::ConnectToNetsim(server.Endpoint(), kTestConnectBudget,
                                                 kTestConnectBudget);
    ASSERT_OK(conn);
    EXPECT_NE(*conn, nullptr);
    EXPECT_EQ(cell_service.ListCalls(), 1);
    EXPECT_EQ(frontend_service.GetVersionCalls(), 0);
}

TEST(ConnectToNetsimTest, FallsBackToFrontendServiceGetVersionWhenCellServiceIsUnimplemented) {
    // When `CellService` is not registered (e.g. an older `netsimd` build that
    // predates `CellService`), `ConnectToNetsim` allocates a fresh
    // `ClientContext` and succeeds via `FrontendService::GetVersion`.
    TestFrontendService frontend_service;
    ScopedTestGrpcServer server({&frontend_service});
    ASSERT_GT(server.Port(), 0);

    auto conn = NetsimConnector::ConnectToNetsim(server.Endpoint(), kTestConnectBudget,
                                                 kTestConnectBudget);
    ASSERT_OK(conn);
    EXPECT_NE(*conn, nullptr);
    EXPECT_EQ(frontend_service.GetVersionCalls(), 1);
}

TEST(ConnectToNetsimTest, FallbackRpcGetsOnlyTheRemainderOfTheSharedDeadline) {
    SlowUnimplementedCellService cell_service;
    DeadlineRecordingFrontendService frontend_service;
    ScopedTestGrpcServer server({&cell_service, &frontend_service});
    ASSERT_GT(server.Port(), 0);

    ASSERT_OK(NetsimConnector::ConnectToNetsim(server.Endpoint(), kTestConnectBudget,
                                               kSharedProbeBudget));
    // kSharedProbeBudget minus the 500 ms spent in CellService::List; a per-RPC
    // deadline would leave nearly the full budget.
    EXPECT_GT(frontend_service.RemainingMs(), 0);
    EXPECT_LE(frontend_service.RemainingMs(),
              absl::ToInt64Milliseconds(kSharedProbeBudget - absl::Milliseconds(250)));
}

TEST(ConnectToNetsimTest, RejectsUnrelatedGrpcServerListeningOnRecycledPort) {
    // Reproduces b/583831637: an unrelated gRPC server (e.g. Android Studio) on
    // a recycled port completes the HTTP/2 handshake but returns UNIMPLEMENTED
    // for both CellService::List and FrontendService::GetVersion, so
    // ConnectToNetsim rejects it with an error naming the endpoint and probed
    // RPCs.
    UnrelatedGrpcService unrelated_service("Method not found");
    ScopedTestGrpcServer server({}, &unrelated_service);
    ASSERT_GT(server.Port(), 0);

    auto conn = NetsimConnector::ConnectToNetsim(server.Endpoint(), kTestConnectBudget,
                                                 kTestConnectBudget);
    EXPECT_THAT(conn, absl_testing::StatusIs(
                              absl::StatusCode::kUnimplemented,
                              testing::AllOf(testing::HasSubstr(server.Endpoint()),
                                             testing::HasSubstr(
                                                     "failed the netsimd probe (CellService::List, "
                                                     "FrontendService::GetVersion): "),
                                             testing::HasSubstr("Method not found"))));
    // One CellService::List plus one FrontendService::GetVersion.
    EXPECT_EQ(unrelated_service.Calls(), 2);
}

TEST(ConnectToNetsimTest, ProbeFailureNamesStatusCodeWhenPeerMessageIsEmpty) {
    UnrelatedGrpcService unrelated_service("");
    ScopedTestGrpcServer server({}, &unrelated_service);
    ASSERT_GT(server.Port(), 0);

    auto conn = NetsimConnector::ConnectToNetsim(server.Endpoint(), kTestConnectBudget,
                                                 kTestConnectBudget);
    EXPECT_THAT(conn, IsProbeFailure(absl::StatusCode::kUnimplemented, server.Endpoint(),
                                     "UNIMPLEMENTED"));
    EXPECT_EQ(unrelated_service.Calls(), 2);
}

TEST_F(NetsimConnectorTest, ExplicitEndpointRejectsUnrelatedGrpcServerWithoutLaunching) {
    UnrelatedGrpcService unrelated_service;
    ScopedTestGrpcServer unrelated_server({}, &unrelated_service);
    ASSERT_GT(unrelated_server.Port(), 0);

    bool launch_called = false;
    NetsimConnector connector(
            /*launch_netsimd_on_loop=*/
            [&]() {
                launch_called = true;
                return absl::InternalError("Should not launch for explicit endpoint");
            },
            shutting_down_,
            /*force_existing_netsimd_endpoint=*/unrelated_server.Endpoint(), ConnectWithTestBudget);
    auto conn = connector.Run();
    EXPECT_FALSE(launch_called);
    EXPECT_THAT(conn, IsProbeFailure(absl::StatusCode::kUnimplemented, unrelated_server.Endpoint(),
                                     "Method not found"));
    EXPECT_EQ(unrelated_service.Calls(), 2);
}

TEST_F(NetsimConnectorTest, ExplicitEndpointVerifiesResponsiveNetsimdWithoutLaunching) {
    TestFrontendService frontend_service;
    TestCellService cell_service;
    ScopedTestGrpcServer netsim_server({&frontend_service, &cell_service});
    ASSERT_GT(netsim_server.Port(), 0);

    bool launch_called = false;
    NetsimConnector connector(
            /*launch_netsimd_on_loop=*/
            [&]() {
                launch_called = true;
                return absl::InternalError("Should not launch for explicit endpoint");
            },
            shutting_down_,
            /*force_existing_netsimd_endpoint=*/netsim_server.Endpoint(), ConnectWithTestBudget);
    auto conn = connector.Run();
    ASSERT_OK(conn);
    EXPECT_NE(conn->grpc_client, nullptr);
    EXPECT_FALSE(launch_called);
    EXPECT_EQ(cell_service.ListCalls(), 1);
    EXPECT_EQ(frontend_service.GetVersionCalls(), 0);
}

TEST(ConnectToNetsimTest, PropagatesNonUnimplementedCellErrorWithoutFrontendFallback) {
    // Non-UNIMPLEMENTED RPC errors from `CellService::List` must be returned
    // directly without issuing a `FrontendService::GetVersion` fallback RPC.
    struct ErrorCase {
        grpc::StatusCode grpc_code;
        absl::StatusCode expected_absl_code;
    };
    const std::vector<ErrorCase> cases = {
        {grpc::StatusCode::INTERNAL, absl::StatusCode::kInternal},
        {grpc::StatusCode::UNAVAILABLE, absl::StatusCode::kUnavailable},
        {grpc::StatusCode::DEADLINE_EXCEEDED, absl::StatusCode::kDeadlineExceeded},
    };

    for (const ErrorCase& error_case : cases) {
        SCOPED_TRACE(absl::StrCat("grpc_code=", static_cast<int>(error_case.grpc_code)));
        TestFrontendService frontend_service;
        TestCellService cell_service(grpc::Status(error_case.grpc_code, "cell service failure"));
        ScopedTestGrpcServer server({&frontend_service, &cell_service});
        ASSERT_GT(server.Port(), 0);

        auto conn = NetsimConnector::ConnectToNetsim(server.Endpoint(), kTestConnectBudget,
                                                     kTestConnectBudget);
        EXPECT_THAT(conn, IsProbeFailure(error_case.expected_absl_code, server.Endpoint(),
                                         "cell service failure"));
        EXPECT_EQ(cell_service.ListCalls(), 1);
        EXPECT_EQ(frontend_service.GetVersionCalls(), 0);
    }
}

TEST(ConnectToNetsimTest, ClosedPortFailsWithDeadlineExceeded) {
    // Relies on Bazel's isolated network namespace (--nosandbox_default_allow_network)
    // so no external process rebinds closed_endpoint during the 200 ms retry window.
    TestCellService cell_service;
    ScopedTestGrpcServer server({&cell_service});
    const std::string closed_endpoint = server.Endpoint();
    server.Shutdown();

    auto conn = NetsimConnector::ConnectToNetsim(closed_endpoint,
                                                 /*connect_deadline=*/absl::Milliseconds(200),
                                                 /*probe_deadline=*/absl::Milliseconds(200));
    EXPECT_THAT(conn, absl_testing::StatusIs(absl::StatusCode::kDeadlineExceeded,
                                             testing::HasSubstr(closed_endpoint)));
}

TEST(ConnectToNetsimTest, StalledCellServiceListFailsWithinConnectDeadline) {
    StalledCellService stalled_cell_service;
    ScopedTestGrpcServer server({&stalled_cell_service});
    ASSERT_GT(server.Port(), 0);

    auto conn = NetsimConnector::ConnectToNetsim(server.Endpoint(), kTestConnectBudget,
                                                 kStalledProbeDeadline);
    stalled_cell_service.Release();
    EXPECT_THAT(conn, IsProbeFailure(absl::StatusCode::kDeadlineExceeded, server.Endpoint()));
    EXPECT_EQ(stalled_cell_service.ListCalls(), 1);
}

TEST(ConnectToNetsimTest, StalledFrontendServiceGetVersionFailsWithinConnectDeadline) {
    StalledFrontendService stalled_frontend_service;
    ScopedTestGrpcServer server({&stalled_frontend_service});
    ASSERT_GT(server.Port(), 0);

    auto conn = NetsimConnector::ConnectToNetsim(server.Endpoint(), kTestConnectBudget,
                                                 kStalledProbeDeadline);
    stalled_frontend_service.Release();
    EXPECT_THAT(conn, IsProbeFailure(absl::StatusCode::kDeadlineExceeded, server.Endpoint()));
    EXPECT_EQ(stalled_frontend_service.GetVersionCalls(), 1);
}

bool WriteNetsimIni(const std::filesystem::path& ini_path, std::string_view port) {
    IniFile ini(ini_path);
    ini.SetString("grpc.port", std::string(port));
    return ini.Write();
}

struct ConnectorRunResult {
    absl::Status status;
    int launch_count = 0;
    int connect_calls_before_launch = 0;
    std::vector<std::string> connected_endpoints;
};

class NetsimIniDiscoveryTest : public ::testing::Test {
  protected:
    void SetUp() override {
        discovery_dir_ = test_system_.GetTempRoot()->Path() / "discovery";
        ASSERT_OK(android::base::file::mkdir_recursive(discovery_dir_, 0755));
        test_system_.EnvSet("TMPDIR", discovery_dir_.string());
        ini_path_ = discovery_dir_ / "netsim.ini";
    }

    ConnectorRunResult RunConnector(NetsimConnector::LaunchNetsimdFn launch_fn) {
        std::atomic<bool> shutting_down{false};
        ConnectorRunResult result;
        NetsimConnector connector(
                /*launch_netsimd_on_loop=*/
                [&]() {
                    ++result.launch_count;
                    result.connect_calls_before_launch =
                            static_cast<int>(result.connected_endpoints.size());
                    return launch_fn();
                },
                shutting_down,
                /*force_existing_netsimd_endpoint=*/std::nullopt,
                /*connect_fn=*/
                [&](const std::string& endpoint, absl::Duration,
                    absl::Duration) -> absl::StatusOr<NetsimConnection_ptr> {
                    result.connected_endpoints.push_back(endpoint);
                    return CreateDummyConnection(endpoint);
                });
        result.status = connector.Run().status();
        return result;
    }

    ConnectorRunResult RunReplacingLaunch(std::string_view replacement_port) {
        return RunConnector([this, replacement_port]() -> absl::Status {
            if (!WriteNetsimIni(ini_path_, replacement_port)) {
                return absl::InternalError("Failed to write replacement netsim.ini");
            }
            return absl::OkStatus();
        });
    }

    ConnectorRunResult RunExpectingNoLaunch() {
        return RunConnector([]() -> absl::Status {
            return absl::InternalError("Should not launch when netsim.ini is valid");
        });
    }

    android::base::TestSystem test_system_{""};
    std::filesystem::path discovery_dir_;
    std::filesystem::path ini_path_;
};

TEST_F(NetsimIniDiscoveryTest, MissingNetsimIniLaunchesFreshInstance) {
    ASSERT_FALSE(android::base::file::exists(ini_path_));

    const ConnectorRunResult result = RunReplacingLaunch("8554");
    ASSERT_OK(result.status);
    EXPECT_EQ(result.connect_calls_before_launch, 0);
    EXPECT_EQ(result.launch_count, 1);
    EXPECT_THAT(result.connected_endpoints, testing::ElementsAre("localhost:8554"));
}

TEST_F(NetsimIniDiscoveryTest, UnreadableNetsimIniLaunchesFreshInstance) {
    {
        // IniFile::Read() rejects files exceeding 655,360 bytes across all platforms and UIDs.
        IniFile oversized_ini(ini_path_);
        oversized_ini.SetString("padding", std::string(700000, 'x'));
        ASSERT_TRUE(oversized_ini.Write());
    }
    ASSERT_FALSE(IniFile(ini_path_).Read());

    const ConnectorRunResult result = RunReplacingLaunch("8554");
    ASSERT_OK(result.status);
    EXPECT_EQ(result.connect_calls_before_launch, 0);
    EXPECT_EQ(result.launch_count, 1);
    EXPECT_THAT(result.connected_endpoints, testing::ElementsAre("localhost:8554"));
}

TEST_F(NetsimIniDiscoveryTest, MissingGrpcPortKeyInIniLaunchesFreshInstance) {
    IniFile ini(ini_path_);
    ini.SetString("version", "1");
    ASSERT_TRUE(ini.Write());

    const ConnectorRunResult result = RunReplacingLaunch("8556");
    ASSERT_OK(result.status);
    EXPECT_EQ(result.connect_calls_before_launch, 0);
    EXPECT_EQ(result.launch_count, 1);
    EXPECT_THAT(result.connected_endpoints, testing::ElementsAre("localhost:8556"));
}

TEST_F(NetsimIniDiscoveryTest, IgnoresMalformedAndZeroGrpcPorts) {
    for (std::string_view invalid_port : {"", "not_a_port", "99999999999999999999", "0"}) {
        SCOPED_TRACE(absl::StrCat("port=", invalid_port));
        ASSERT_TRUE(WriteNetsimIni(ini_path_, invalid_port));

        const ConnectorRunResult result = RunReplacingLaunch("8556");
        ASSERT_OK(result.status);
        EXPECT_EQ(result.connect_calls_before_launch, 0);
        EXPECT_EQ(result.launch_count, 1);
        EXPECT_THAT(result.connected_endpoints, testing::ElementsAre("localhost:8556"));
    }
}

TEST_F(NetsimIniDiscoveryTest,
       IgnoresOutOfRangeAndNonLoopbackIniEndpointsAndLaunchesFreshInstance) {
    for (std::string_view invalid_endpoint : {
             "-1",
             "65536",
             "70000",
             "localhost.attacker.example:8554",
             "192.168.1.1:8554",
             "[::2]:8554",
             "[::1]:0",
             "localhost:65536",
         }) {
        SCOPED_TRACE(absl::StrCat("endpoint=", invalid_endpoint));
        ASSERT_TRUE(WriteNetsimIni(ini_path_, invalid_endpoint));

        const ConnectorRunResult result = RunReplacingLaunch("8556");
        ASSERT_OK(result.status);
        EXPECT_EQ(result.connect_calls_before_launch, 0);
        EXPECT_EQ(result.launch_count, 1);
        EXPECT_THAT(result.connected_endpoints, testing::ElementsAre("localhost:8556"));
    }
}

TEST_F(NetsimIniDiscoveryTest,
       UnrelatedGrpcServerOnStaleIniPortTriggersRelaunchWithoutUnlinkingIni) {
    // End-to-end verification with production ConnectToNetsim and
    // ReadNetsimIni: when a dead netsimd's port in netsim.ini has been
    // recycled to an unrelated gRPC server (e.g. Android Studio),
    // NetsimConnector::Run() rejects the existing port via gRPC service
    // probing, leaves netsim.ini intact on disk for netsimd's lock protocol to
    // replace, spawns a fresh netsimd, and verifies the replacement port.
    UnrelatedGrpcService unrelated_service;
    ScopedTestGrpcServer unrelated_server({}, &unrelated_service);
    ASSERT_GT(unrelated_server.Port(), 0);

    TestCellService replacement_cell_service;
    ScopedTestGrpcServer replacement_netsim_server({&replacement_cell_service});
    ASSERT_GT(replacement_netsim_server.Port(), 0);
    ASSERT_NE(unrelated_server.Port(), replacement_netsim_server.Port());

    ASSERT_TRUE(WriteNetsimIni(ini_path_, std::to_string(unrelated_server.Port())));

    std::atomic<bool> shutting_down{false};
    int launch_count = 0;
    NetsimConnector connector(
            /*launch_netsimd_on_loop=*/
            [&]() -> absl::Status {
                ++launch_count;
                // Launcher must never unlink netsim.ini directly.
                EXPECT_TRUE(android::base::file::exists(ini_path_));
                IniFile stale_ini(ini_path_);
                EXPECT_TRUE(stale_ini.Read());
                EXPECT_EQ(stale_ini.GetInt("grpc.port", 0), unrelated_server.Port());
                if (!WriteNetsimIni(ini_path_, std::to_string(replacement_netsim_server.Port()))) {
                    return absl::InternalError("Failed to write replacement netsim.ini");
                }
                return absl::OkStatus();
            },
            shutting_down, std::nullopt, ConnectWithTestBudget, ReadNetsimIni);

    auto conn = connector.Run();
    ASSERT_OK(conn);
    EXPECT_NE(conn->grpc_client, nullptr);
    EXPECT_EQ(launch_count, 1);
    EXPECT_EQ(unrelated_service.Calls(), 2);
    EXPECT_EQ(replacement_cell_service.ListCalls(), 1);
}

TEST_F(NetsimIniDiscoveryTest, PostLaunchUnrelatedGrpcServerFailsWithoutSecondLaunch) {
    UnrelatedGrpcService unrelated_service;
    ScopedTestGrpcServer unrelated_server({}, &unrelated_service);
    ASSERT_GT(unrelated_server.Port(), 0);
    ASSERT_FALSE(android::base::file::exists(ini_path_));

    std::atomic<bool> shutting_down{false};
    int launch_count = 0;
    NetsimConnector connector(
            /*launch_netsimd_on_loop=*/
            [&]() -> absl::Status {
                ++launch_count;
                if (!WriteNetsimIni(ini_path_, std::to_string(unrelated_server.Port()))) {
                    return absl::InternalError("Failed to write replacement netsim.ini");
                }
                return absl::OkStatus();
            },
            shutting_down, std::nullopt, ConnectWithTestBudget, ReadNetsimIni);

    auto conn = connector.Run();
    EXPECT_THAT(conn,
                IsProbeFailure(absl::StatusCode::kUnimplemented, unrelated_server.Endpoint()));
    EXPECT_EQ(launch_count, 1);
    EXPECT_EQ(unrelated_service.Calls(), 2);
}

TEST_F(NetsimIniDiscoveryTest, ReusesResponsiveNetsimdOnIniPortWithoutRelaunching) {
    TestCellService cell_service;
    TestFrontendService frontend_service;
    ScopedTestGrpcServer netsim_server({&cell_service, &frontend_service});
    ASSERT_GT(netsim_server.Port(), 0);
    ASSERT_TRUE(WriteNetsimIni(ini_path_, std::to_string(netsim_server.Port())));

    std::atomic<bool> shutting_down{false};
    int launch_count = 0;
    NetsimConnector connector(
            /*launch_netsimd_on_loop=*/
            [&]() -> absl::Status {
                ++launch_count;
                return absl::InternalError("Should not launch when netsimd is alive");
            },
            shutting_down, std::nullopt, ConnectWithTestBudget, ReadNetsimIni);

    auto conn = connector.Run();
    ASSERT_OK(conn);
    EXPECT_NE(conn->grpc_client, nullptr);
    EXPECT_EQ(launch_count, 0);
    EXPECT_EQ(cell_service.ListCalls(), 1);
    EXPECT_EQ(frontend_service.GetVersionCalls(), 0);
}

TEST_F(NetsimIniDiscoveryTest, HandlesNonAsciiDiscoveryPath) {
    if (!android::base::System::IsUtf8CodePage()) {
        GTEST_SKIP() << "Requires active UTF-8 code page for non-ASCII paths";
    }

    const std::filesystem::path non_ascii_dir =
            test_system_.GetTempRoot()->Path() / std::u8string_view(u8"测试_🚀_é");
    ASSERT_OK(android::base::file::mkdir_recursive(non_ascii_dir, 0755));
    test_system_.EnvSet("TMPDIR", non_ascii_dir.string());
    ini_path_ = non_ascii_dir / "netsim.ini";
    ASSERT_TRUE(WriteNetsimIni(ini_path_, "8554"));

    const ConnectorRunResult result = RunExpectingNoLaunch();
    ASSERT_OK(result.status);
    EXPECT_EQ(result.launch_count, 0);
    EXPECT_THAT(result.connected_endpoints, testing::ElementsAre("localhost:8554"));
}

TEST_F(NetsimIniDiscoveryTest,
       ResolvesDiscoveryDirMatchingNetsimdWithoutAndroidEmulatorDiscoveryDir) {
    // 1. TMPDIR overrides OS discovery root without appending an OS subdir.
    test_system_.EnvSet("TMPDIR", "/custom/tmpdir");
    test_system_.EnvSet("ANDROID_EMULATOR_DISCOVERY_DIR", "/ignored/discovery_dir");
    EXPECT_EQ(GetNetsimDiscoveryDir(), std::filesystem::path("/custom/tmpdir"));

    // 2. When TMPDIR is unset, matches netsimd (src/common/src/util/os_utils.rs)
    // and ignores ANDROID_EMULATOR_DISCOVERY_DIR.
    test_system_.EnvSet("TMPDIR", "");
#if defined(_WIN32)
    test_system_.EnvSet("LOCALAPPDATA", "C:/Users/Test/AppData/Local");
    EXPECT_EQ(GetNetsimDiscoveryDir(),
              std::filesystem::path("C:/Users/Test/AppData/Local") / "Temp");
    test_system_.EnvSet("LOCALAPPDATA", "");
    EXPECT_EQ(GetNetsimDiscoveryDir(), std::filesystem::path("/tmp") / "Temp");
#elif defined(__APPLE__)
    test_system_.EnvSet("HOME", "/Users/tester");
    EXPECT_EQ(GetNetsimDiscoveryDir(),
              std::filesystem::path("/Users/tester/Library/Caches/TemporaryItems"));
    test_system_.EnvSet("HOME", "");
    EXPECT_EQ(GetNetsimDiscoveryDir(), std::filesystem::path("/tmp/Library/Caches/TemporaryItems"));
#elif defined(__linux__)
    test_system_.EnvSet("XDG_RUNTIME_DIR", "/run/user/1000");
    EXPECT_EQ(GetNetsimDiscoveryDir(), std::filesystem::path("/run/user/1000"));
    test_system_.EnvSet("XDG_RUNTIME_DIR", "");
    EXPECT_EQ(GetNetsimDiscoveryDir(), std::filesystem::path("/tmp"));
#endif
}

TEST_F(NetsimIniDiscoveryTest, ReadsGrpcAndWebSocketEndpointsFromIni) {
    {
        // http.port serves only REST routes and must not populate ws_endpoint.
        IniFile ini(ini_path_);
        ini.SetString("grpc.port", "8554");
        ini.SetString("http.port", "5678");
        ASSERT_TRUE(ini.Write());
        const NetsimIniEndpoints endpoints = ReadNetsimIni();
        EXPECT_EQ(endpoints.grpc_endpoint, "localhost:8554");
        EXPECT_TRUE(endpoints.ws_endpoint.empty());
    }
    {
        IniFile ini(ini_path_);
        ini.SetString("grpc.port", "127.0.0.1:8554");
        ini.SetString("ws.port", "[::1]:9012");
        ASSERT_TRUE(ini.Write());
        const NetsimIniEndpoints endpoints = ReadNetsimIni();
        EXPECT_EQ(endpoints.grpc_endpoint, "127.0.0.1:8554");
        EXPECT_EQ(endpoints.ws_endpoint, "[::1]:9012");
    }
    {
        IniFile ini(ini_path_);
        ini.SetString("grpc.port", "8554");
        ini.SetString("ws.port", "localhost.attacker.example:9012");
        ASSERT_TRUE(ini.Write());
        const NetsimIniEndpoints endpoints = ReadNetsimIni();
        EXPECT_EQ(endpoints.grpc_endpoint, "localhost:8554");
        EXPECT_TRUE(endpoints.ws_endpoint.empty());
    }
}

#if !defined(_WIN32)
TEST_F(NetsimIniDiscoveryTest, RejectsSymlinkNetsimIni) {
    const std::filesystem::path target_ini = discovery_dir_ / "target.ini";
    ASSERT_TRUE(WriteNetsimIni(target_ini, "8554"));
    ASSERT_EQ(::symlink(target_ini.c_str(), ini_path_.c_str()), 0);

    const NetsimIniEndpoints endpoints = ReadNetsimIni();
    EXPECT_TRUE(endpoints.grpc_endpoint.empty());
    EXPECT_TRUE(endpoints.ws_endpoint.empty());
}
#endif

}  // namespace
}  // namespace android::goldfish::netsim
