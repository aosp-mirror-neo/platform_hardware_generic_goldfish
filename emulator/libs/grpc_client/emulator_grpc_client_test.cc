// Copyright (C) 2025 The Android Open Source Project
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

#include "android/emulation/control/emulator_grpc_client.h"

#include <gmock/gmock.h>
#include <grpcpp/grpcpp.h>
#include <gtest/gtest.h>
#include <unistd.h>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <future>
#include <string>
#include <thread>
#include <vector>

#include "absl/log/log.h"
#include "absl/random/random.h"
#include "absl/status/status_matchers.h"
#include "absl/strings/str_cat.h"
#include "absl/synchronization/mutex.h"
#include "absl/time/simulated_clock.h"
#include "absl/time/time.h"

#include "android/emulation/control/allow_list.h"
#include "android/emulation/control/jwt_signer.h"
#include "android/emulation/control/jwt_token_auth.h"
#include "android/sockets/scoped_socket.h"
#include "android/sockets/socket_utils.h"
#include "emulator_controller.grpc.pb.h"
#include "goldfish/file/file.h"
#include "goldfish/file/file_atomic.h"

using absl_testing::IsOk;
using absl_testing::StatusIs;
using android::emulation::control::AllowList;
using android::emulation::control::BlockingEmulatorGrpcClient;
using android::emulation::control::CallbackEmulatorGrpcClient;
using android::emulation::control::ConnectionState;
using android::emulation::control::EmulatorController;
using android::emulation::control::EmulatorGrpcClientBuilder;
using android::emulation::control::EmulatorStatus;
using android::emulation::control::Endpoint;
using android::emulation::control::JwtSigner;
using android::emulation::control::JwtTokenAuth;
using ::google::protobuf::Empty;
using ::testing::AllOf;
using ::testing::HasSubstr;

namespace {

namespace fs = std::filesystem;

// A mock implementation of the EmulatorController service for testing.
class MockEmulatorController final : public EmulatorController::Service {
  public:
    grpc::Status getStatus(grpc::ServerContext* context, const Empty* request,
                           EmulatorStatus* response) override {
        response->set_version("test-version");
        return grpc::Status::OK;
    }
};

// A test fixture for managing the gRPC server and client instances.
class EmulatorGrpcClientTest : public ::testing::Test {
  protected:
    void TearDown() override {
        if (server) {
            server->Shutdown();
        }
    }

    void StartServer() {
        server_address = "localhost:0";
        grpc::ServerBuilder builder;
        int selected_port = 0;
        builder.AddListeningPort(server_address, grpc::InsecureServerCredentials(), &selected_port);
        builder.RegisterService(&service);
        server = builder.BuildAndStart();
        ASSERT_NE(server, nullptr);
        server_address = "localhost:" + std::to_string(selected_port);
    }

    // RAII helper for creating and cleaning up a temporary discovery file.
    class TmpDiscoveryFile {
      public:
        explicit TmpDiscoveryFile(const std::string& content) {
            std::string file_name = absl::StrCat(
                    "grpc_test_",
                    absl::Hex(absl::Uniform<uint64_t>(absl::BitGen()), absl::kSpacePad16));
            mPath = fs::temp_directory_path() / file_name;
            std::ofstream out(mPath);
            out << content;
        }

        TmpDiscoveryFile() {
            std::string dir_name = absl::StrCat(
                    "grpc_test_dir_",
                    absl::Hex(absl::Uniform<uint64_t>(absl::BitGen()), absl::kSpacePad16));
            mPath = fs::temp_directory_path() / dir_name;
            fs::create_directories(mPath);
            mIsDirectory = true;
        }

        ~TmpDiscoveryFile() {
            std::error_code ec;
            if (mIsDirectory) {
                fs::remove_all(mPath, ec);
            } else {
                fs::remove(mPath, ec);
            }
        }
        const fs::path& path() const { return mPath; }

      private:
        fs::path mPath;
        bool mIsDirectory = false;
    };

    MockEmulatorController service;
    std::unique_ptr<grpc::Server> server;
    std::string server_address;
};

// --- Builder Tests ---

TEST_F(EmulatorGrpcClientTest, Builder_CanBuildBlockingClient) {
    auto clientOrStatus = EmulatorGrpcClientBuilder().WithEndpoint(Endpoint()).BuildBlocking();
    ASSERT_TRUE(clientOrStatus.ok());
    ASSERT_NE(*clientOrStatus, nullptr);
}

TEST_F(EmulatorGrpcClientTest, Builder_CanBuildCallbackClient) {
    auto clientOrStatus = EmulatorGrpcClientBuilder().WithEndpoint(Endpoint()).BuildCallback();
    ASSERT_TRUE(clientOrStatus.ok());
    ASSERT_NE(*clientOrStatus, nullptr);
}

TEST_F(EmulatorGrpcClientTest, Builder_ValidDiscoveryFile_Succeeds) {
    TmpDiscoveryFile tmpFile("grpc.port = 8554");
    auto clientOrStatus =
            EmulatorGrpcClientBuilder().WithDiscoveryFile(tmpFile.path()).BuildBlocking();
    ASSERT_TRUE(clientOrStatus.ok());
    auto client = std::move(*clientOrStatus);
    ASSERT_NE(client, nullptr);
    EXPECT_EQ(client->GetEndpoint().target(), "localhost:8554");
}

TEST_F(EmulatorGrpcClientTest, Builder_WithTargetOrDiscovery_UsesTargetAndToken) {
    auto clientOrStatus = EmulatorGrpcClientBuilder()
                                  .WithTargetOrDiscovery("localhost:9999", "secret-token", "")
                                  .BuildBlocking();
    ASSERT_THAT(clientOrStatus, IsOk());
    const auto& endpoint = (*clientOrStatus)->GetEndpoint();
    EXPECT_EQ(endpoint.target(), "localhost:9999");
    ASSERT_EQ(endpoint.required_headers_size(), 1);
    EXPECT_EQ(endpoint.required_headers(0).key(), "authorization");
    EXPECT_EQ(endpoint.required_headers(0).value(), "Bearer secret-token");
}

TEST_F(EmulatorGrpcClientTest, Builder_WithTargetOrDiscovery_FallsBackToDiscoveryFile) {
    TmpDiscoveryFile tmpFile("grpc.port = 8556");
    auto clientOrStatus = EmulatorGrpcClientBuilder()
                                  .WithTargetOrDiscovery("", "", tmpFile.path())
                                  .BuildBlocking();
    ASSERT_THAT(clientOrStatus, IsOk());
    EXPECT_EQ((*clientOrStatus)->GetEndpoint().target(), "localhost:8556");
}

TEST_F(EmulatorGrpcClientTest, Builder_BuildTargetAndChannel_ReturnsTargetAndChannel) {
    auto target_and_channel = EmulatorGrpcClientBuilder()
                                      .WithTargetOrDiscovery("localhost:9999", "secret-token", "")
                                      .BuildTargetAndChannel();
    ASSERT_THAT(target_and_channel, IsOk());
    EXPECT_EQ(target_and_channel->first, "localhost:9999");
    EXPECT_NE(target_and_channel->second, nullptr);
}

TEST_F(EmulatorGrpcClientTest, Builder_BuildTargetAndChannel_PropagatesError) {
    auto target_and_channel = EmulatorGrpcClientBuilder()
                                      .WithDiscoveryFile("/no/such/file.ini")
                                      .BuildTargetAndChannel();
    EXPECT_THAT(target_and_channel,
                StatusIs(absl::StatusCode::kNotFound, HasSubstr("/no/such/file.ini")));
}

TEST_F(EmulatorGrpcClientTest,
       Builder_BuildTargetAndChannel_NonLocalWithoutTls_FailsWithInvalidArgument) {
    auto target_and_channel = EmulatorGrpcClientBuilder()
                                      .WithTargetOrDiscovery("8.8.8.8:12345", "", {})
                                      .BuildTargetAndChannel();
    EXPECT_THAT(target_and_channel,
                StatusIs(absl::StatusCode::kInvalidArgument,
                         AllOf(HasSubstr("8.8.8.8:12345"), HasSubstr("TLS credentials"))));
}

TEST_F(EmulatorGrpcClientTest, Builder_NonExistentDiscoveryFile_Fails) {
    auto client =
            EmulatorGrpcClientBuilder().WithDiscoveryFile("/no/such/file.ini").BuildBlocking();
    EXPECT_THAT(client, StatusIs(absl::StatusCode::kNotFound,
                                 AllOf(HasSubstr("/no/such/file.ini"), HasSubstr("not found"))));
}

TEST_F(EmulatorGrpcClientTest, Builder_DiscoveryFileMissingGrpcPort_FailsWithInvalidArgument) {
    TmpDiscoveryFile tmp_file("port.serial = 5554\n");
    auto client = EmulatorGrpcClientBuilder().WithDiscoveryFile(tmp_file.path()).BuildBlocking();
    EXPECT_THAT(client,
                StatusIs(absl::StatusCode::kInvalidArgument,
                         AllOf(HasSubstr(tmp_file.path().string()), HasSubstr("grpc.port"))));
}

TEST_F(EmulatorGrpcClientTest, Builder_ForDiscoveredEmulator_Succeeds) {
    TmpDiscoveryFile tmpDir;

    auto checker = [](fs::path my_file, fs::path discovery_file) { return true; };

    goldfish::discovery::EmulatorAdvertisement ad(tmpDir.path(), checker);

    // Write fake advertisement manually with random PID to avoid self-filtering
    fs::path fake_ad_file = tmpDir.path() / absl::StrFormat("pid_%d.ini", std::rand());
    ASSERT_THAT(android::base::file::CreatePrivateFileExclusive(fake_ad_file,
                                                                "name=test-emu\ngrpc.port=8554\n"),
                IsOk());

    auto clientOrStatus = EmulatorGrpcClientBuilder()
                                  .ForDiscoveredEmulator({{"name", "test-emu"}}, ad)
                                  .BuildBlocking();
    ASSERT_THAT(clientOrStatus, IsOk());
    auto client = std::move(*clientOrStatus);
    ASSERT_NE(client, nullptr);
    EXPECT_EQ(client->GetEndpoint().target(), "localhost:8554");
}

TEST_F(EmulatorGrpcClientTest, Builder_ForDiscoveredEmulator_NoMatch_Fails) {
    TmpDiscoveryFile tmpDir;

    auto checker = [](fs::path my_file, fs::path discovery_file) { return true; };

    goldfish::discovery::EmulatorAdvertisement ad(tmpDir.path(), checker);

    // Write fake advertisement manually with random PID to avoid self-filtering
    fs::path fake_ad_file = tmpDir.path() / absl::StrFormat("pid_%d.ini", std::rand());
    ASSERT_THAT(android::base::file::CreatePrivateFileExclusive(fake_ad_file,
                                                                "name=test-emu\ngrpc.port=8554\n"),
                IsOk());

    auto clientOrStatus = EmulatorGrpcClientBuilder()
                                  .ForDiscoveredEmulator({{"name", "other-emu"}}, ad)
                                  .BuildBlocking();

    EXPECT_FALSE(clientOrStatus.ok());
}

// --- Blocking Client Tests ---

class BlockingClientTest : public EmulatorGrpcClientTest {
  protected:
    std::unique_ptr<BlockingEmulatorGrpcClient> CreateClient(const std::string& target) {
        Endpoint endpoint;
        endpoint.set_target(target);
        return EmulatorGrpcClientBuilder().WithEndpoint(endpoint).BuildBlocking().value();
    }
};

TEST_F(BlockingClientTest, InitialState_IsDisconnected) {
    auto client = CreateClient("localhost:12345");
    EXPECT_EQ(client->GetConnectionState(), ConnectionState::kDisconnected);
}

TEST_F(BlockingClientTest, Connect_WithLiveServer_Succeeds) {
    StartServer();
    auto client = CreateClient(server_address);
    absl::Status status = client->Connect(absl::Seconds(5));
    ASSERT_TRUE(status.ok());
    EXPECT_EQ(client->GetConnectionState(), ConnectionState::kConnected);
}

TEST_F(BlockingClientTest, Connect_WithNoServer_Fails) {
    auto client = CreateClient("localhost:12345");
    absl::Status status = client->Connect(absl::Milliseconds(100));
    EXPECT_THAT(status, StatusIs(absl::StatusCode::kDeadlineExceeded,
                                 AllOf(HasSubstr("localhost:12345"), HasSubstr("100ms"))));
    EXPECT_EQ(client->GetConnectionState(), ConnectionState::kDisconnected);
}

TEST_F(BlockingClientTest, StubAndNewContext_WhenDisconnected_IncludeTargetInError) {
    auto client = CreateClient("localhost:12345");
    EXPECT_THAT(client->Stub<EmulatorController>(),
                StatusIs(absl::StatusCode::kFailedPrecondition,
                         AllOf(HasSubstr("localhost:12345"), HasSubstr("Connect()"))));
    EXPECT_THAT(client->NewContext(),
                StatusIs(absl::StatusCode::kFailedPrecondition,
                         AllOf(HasSubstr("localhost:12345"), HasSubstr("Connect()"))));
}

TEST_F(BlockingClientTest, Rpc_WithValidStub_Succeeds) {
    StartServer();
    auto client = CreateClient(server_address);
    ASSERT_TRUE(client->Connect(absl::Seconds(5)).ok());
    auto stubOrStatus = client->Stub<EmulatorController>();
    ASSERT_TRUE(stubOrStatus.ok());
    auto stub = std::move(*stubOrStatus);
    Empty request;
    EmulatorStatus response;
    absl::StatusOr<std::unique_ptr<grpc::ClientContext>> contextOrStatus = client->NewContext();
    ASSERT_TRUE(contextOrStatus.ok());
    auto context = std::move(*contextOrStatus);
    grpc::Status status = stub->getStatus(context.get(), request, &response);
    ASSERT_TRUE(status.ok());
    EXPECT_EQ(response.version(), "test-version");
}

TEST_F(BlockingClientTest, Rpc_WithJwtSignerAndJwtProtectedServer_Succeeds) {
    TmpDiscoveryFile jwk_dir;
    auto signer = JwtSigner::Create();
    ASSERT_THAT(signer, IsOk());

    ASSERT_THAT(android::base::file::CreatePrivateFileExclusive(
                        jwk_dir.path() / "custom_key_0.jwk", (*signer)->PublicJwkSet()),
                IsOk());

    auto allow_list = AllowList::FromJson(R"#({
        "allowlist": [
            {
                "iss": "android-console",
                "allowed": [
                    "/android.emulation.control.EmulatorController/.*"
                ]
            }
        ]
    })#");

    auto server_creds = ::grpc::experimental::LocalServerCredentials(LOCAL_TCP);
    server_creds->SetAuthMetadataProcessor(std::make_shared<JwtTokenAuth>(
            jwk_dir.path(), jwk_dir.path() / "active.jwk", allow_list.get()));

    grpc::ServerBuilder builder;
    int selected_port = 0;
    builder.AddListeningPort("localhost:0", server_creds, &selected_port);
    builder.RegisterService(&service);
    server = builder.BuildAndStart();
    ASSERT_NE(server, nullptr);
    server_address = absl::StrCat("localhost:", selected_port);

    Endpoint endpoint;
    endpoint.set_target(server_address);
    // Verify that WithJwtSigner overrides any stale static token header.
    auto* stale_header = endpoint.add_required_headers();
    stale_header->set_key("authorization");
    stale_header->set_value("Bearer stale-static-token");

    auto client = EmulatorGrpcClientBuilder()
                          .WithEndpoint(endpoint)
                          .WithJwtSigner(*signer)
                          .BuildBlocking();
    ASSERT_THAT(client, IsOk());
    ASSERT_THAT((*client)->Connect(absl::Seconds(5)), IsOk());

    auto stub = (*client)->Stub<EmulatorController>();
    ASSERT_THAT(stub, IsOk());

    Empty request;
    EmulatorStatus response;
    auto context = (*client)->NewContext();
    ASSERT_THAT(context, IsOk());
    grpc::Status rpc_status = (*stub)->getStatus(context->get(), request, &response);
    ASSERT_TRUE(rpc_status.ok()) << rpc_status.error_message();
    EXPECT_EQ(response.version(), "test-version");
}

TEST_F(BlockingClientTest, Rpc_WithFailingJwtSigner_LogsWarningAndLetsServerDecide) {
    StartServer();

    // A simulated clock set before the Unix epoch causes Tink's RawJwtBuilder::SetIssuedAt
    // to fail when GetBearerToken() is called in HeaderInjector::GetMetadata.
    absl::SimulatedClock invalid_clock(absl::FromUnixSeconds(-10));
    auto signer = JwtSigner::Create("android-console", JwtSigner::DefaultConsoleRoles(),
                                    JwtSigner::kDefaultTokenTtl, invalid_clock);
    ASSERT_THAT(signer, IsOk());
    EXPECT_FALSE((*signer)->GetBearerToken().ok());

    Endpoint endpoint;
    endpoint.set_target(server_address);
    auto client = EmulatorGrpcClientBuilder()
                          .WithEndpoint(endpoint)
                          .WithJwtSigner(*signer)
                          .BuildBlocking();
    ASSERT_THAT(client, IsOk());
    ASSERT_THAT((*client)->Connect(absl::Seconds(5)), IsOk());

    auto stub = (*client)->Stub<EmulatorController>();
    ASSERT_THAT(stub, IsOk());

    Empty request;
    EmulatorStatus response;
    auto context = (*client)->NewContext();
    ASSERT_THAT(context, IsOk());
    grpc::Status rpc_status = (*stub)->getStatus(context->get(), request, &response);
    ASSERT_TRUE(rpc_status.ok()) << rpc_status.error_message();
    EXPECT_EQ(response.version(), "test-version");
}

TEST_F(BlockingClientTest, Connect_WithNonLocalAndNoTls_FailsWithInvalidArgument) {
    auto client = CreateClient("8.8.8.8:12345");
    absl::Status status = client->Connect(absl::Milliseconds(100));
    EXPECT_THAT(status, StatusIs(absl::StatusCode::kInvalidArgument,
                                 AllOf(HasSubstr("8.8.8.8:12345"), HasSubstr("TLS credentials"))));
}

TEST_F(BlockingClientTest, Connect_WithFullTlsContent_Succeeds) {
    Endpoint endpoint;
    endpoint.set_target("8.8.8.8:12345");
    endpoint.mutable_tls_credentials()->set_pem_root_certs(
            "-----BEGIN CERTIFICATE-----\nFAKE\n-----END CERTIFICATE-----");
    endpoint.mutable_tls_credentials()->set_pem_private_key(
            "-----BEGIN PRIVATE KEY-----\nFAKE\n-----END PRIVATE KEY-----");
    endpoint.mutable_tls_credentials()->set_pem_cert_chain(
            "-----BEGIN CERTIFICATE-----\nFAKE\n-----END CERTIFICATE-----");

    auto clientOrStatus = EmulatorGrpcClientBuilder().WithEndpoint(endpoint).BuildBlocking();
    ASSERT_TRUE(clientOrStatus.ok());
    auto client = std::move(*clientOrStatus);

    absl::Status status = client->Connect(absl::Milliseconds(100));
    EXPECT_EQ(status.code(), absl::StatusCode::kDeadlineExceeded)
            << "Expected DeadlineExceeded (channel created), got " << status;
}

// --- Callback Client Tests ---

class CallbackClientTest : public EmulatorGrpcClientTest {
  protected:
    std::unique_ptr<CallbackEmulatorGrpcClient> CreateClient(const std::string& target) {
        Endpoint endpoint;
        endpoint.set_target(target);
        return EmulatorGrpcClientBuilder().WithEndpoint(endpoint).BuildCallback().value();
    }
};

TEST_F(CallbackClientTest, ConnectAsync_WithLiveServer_Succeeds) {
    StartServer();
    auto client = CreateClient(server_address);
    auto future = client->ConnectAsync(absl::Seconds(5));
    EXPECT_EQ(client->GetConnectionState(), ConnectionState::kConnecting);

    ASSERT_EQ(future.wait_for(std::chrono::seconds(5)), std::future_status::ready);
    absl::Status status = future.get();
    ASSERT_TRUE(status.ok()) << "Expected ok, not " << status;
    EXPECT_EQ(client->GetConnectionState(), ConnectionState::kConnected);
}

// flaky
TEST_F(CallbackClientTest, ConnectAsync_WithNoServer_Fails) {
    auto client = CreateClient("localhost:12345");
    auto future = client->ConnectAsync(absl::Seconds(1));
    EXPECT_EQ(client->GetConnectionState(), ConnectionState::kConnecting);

    ASSERT_EQ(future.wait_for(std::chrono::seconds(2)), std::future_status::ready);
    absl::Status status = future.get();
    EXPECT_TRUE(status.code() == absl::StatusCode::kDeadlineExceeded ||
                status.code() == absl::StatusCode::kUnavailable)
            << "Expected DeadlineExceeded or Unavailable, got " << status;
    EXPECT_EQ(client->GetConnectionState(), ConnectionState::kDisconnected);
    VLOG(1) << "Test: Finished. Client will be destroyed now.";
}

// TODO FIX this test is flakey due to a race in the ConnectAsync callback handling - the fix will
// require changing how the grpc connection monitor works.
TEST_F(CallbackClientTest, Disconnect_DuringAsyncConnection_Cancels) {
    StartServer();
    VLOG(1) << "Test: Creating client.";
    auto client = CreateClient(server_address);
    VLOG(1) << "Test: Calling ConnectAsync.";
    auto future = client->ConnectAsync(absl::Seconds(10));
    VLOG(1) << "Test: Calling Disconnect.";
    client->Disconnect();

    VLOG(1) << "Test: Waiting for future.";
    ASSERT_EQ(future.wait_for(std::chrono::seconds(1)), std::future_status::ready);
    VLOG(1) << "Test: Future is ready. Getting status.";
    absl::Status status = future.get();
    EXPECT_EQ(status.code(), absl::StatusCode::kCancelled);
    EXPECT_EQ(client->GetConnectionState(), ConnectionState::kDisconnected);
    VLOG(1) << "Test: Finished. Client will be destroyed now.";
}

TEST_F(CallbackClientTest, ConnectAsync_WithLiveServer_CanReconnect) {
    StartServer();
    VLOG(1) << "Test: Creating client.";
    auto client = CreateClient(server_address);
    VLOG(1) << "Test: Calling ConnectAsync.";
    auto future = client->ConnectAsync(absl::Seconds(10));
    ASSERT_EQ(future.wait_for(std::chrono::seconds(5)), std::future_status::ready);

    VLOG(1) << "Test: Calling Disconnect.";
    client->Disconnect();
    auto snd = client->ConnectAsync(absl::Seconds(10));
    ASSERT_EQ(snd.wait_for(std::chrono::seconds(5)), std::future_status::ready);
    EXPECT_EQ(snd.get(), absl::OkStatus());
}

TEST_F(CallbackClientTest, Destructor_DuringAsyncConnection_Cancels) {
    // StartServer();
    android::base::ScopedSocket s0;
    // Find a free TCP IPv4 port and bind to it.
    int port;
    for (port = 1024; port < 65536; ++port) {
        s0.reset(android::base::socketTcp4LoopbackServer(port));
        if (s0.valid()) {
            break;
        }
    }
    auto future = std::async(std::launch::async, [this, port] {
                      auto client = CreateClient("localhost:" + std::to_string(port));
                      return client->ConnectAsync(absl::Seconds(10));
                  }).get();

    ASSERT_EQ(future.wait_for(std::chrono::seconds(1)), std::future_status::ready);
    absl::Status status = future.get();
    EXPECT_EQ(status.code(), absl::StatusCode::kCancelled);
}

TEST_F(CallbackClientTest, EventSource_FiresCorrectStates) {
    StartServer();
    std::vector<ConnectionState> received_states;
    auto client = CreateClient(server_address);
    auto handle = android::base::eventing::MakeScopedCallback(
            client->ConnectionStateChanges(),
            [&](ConnectionState s) { received_states.push_back(s); });

    auto future = client->ConnectAsync(absl::Seconds(1));
    ASSERT_EQ(future.wait_for(std::chrono::seconds(2)), std::future_status::ready);
    EXPECT_TRUE(future.get().ok());

    ASSERT_EQ(received_states.size(), 2);
    EXPECT_EQ(received_states[0], ConnectionState::kConnecting);
    EXPECT_EQ(received_states[1], ConnectionState::kConnected);

    client->Disconnect();
    ASSERT_EQ(received_states.size(), 3);
    EXPECT_EQ(received_states[2], ConnectionState::kDisconnected);
    VLOG(1) << "Test: Finished. Client will be destroyed now.";
}

TEST_F(CallbackClientTest, LivenessMonitor_DetectsServerShutdown) {
    StartServer();

    absl::Mutex m;
    absl::CondVar cv;
    std::vector<ConnectionState> received_states;
    auto client = CreateClient(server_address);
    auto handle = android::base::eventing::MakeScopedCallback(client->ConnectionStateChanges(),
                                                              [&](ConnectionState s) {
                                                                  absl::MutexLock lock(&m);
                                                                  received_states.push_back(s);
                                                                  cv.Signal();
                                                              });

    auto future = client->ConnectAsync(absl::Seconds(5));
    ASSERT_EQ(future.wait_for(std::chrono::seconds(5)), std::future_status::ready);
    ASSERT_TRUE(future.get().ok());
    ASSERT_EQ(client->GetConnectionState(), ConnectionState::kConnected);

    server->Shutdown();

    absl::MutexLock lock(&m);
    while (received_states.size() < 3) {
        if (cv.WaitWithTimeout(&m, absl::Seconds(5))) {
            break;
        }
    }

    EXPECT_EQ(client->GetConnectionState(), ConnectionState::kDisconnected);
    ASSERT_EQ(received_states.size(), 3);
    EXPECT_EQ(received_states[0], ConnectionState::kConnecting);
    EXPECT_EQ(received_states[1], ConnectionState::kConnected);
    EXPECT_EQ(received_states[2], ConnectionState::kDisconnected);
}

TEST_F(CallbackClientTest, Disconnect_FromCallback_DoesNotDeadlock) {
    StartServer();

    absl::Mutex m;
    absl::CondVar cv;
    bool disconnected_event_fired = false;
    auto client = CreateClient(server_address);

    auto handle = android::base::eventing::MakeScopedCallback(
            client->ConnectionStateChanges(), [&](ConnectionState s) {
                if (s == ConnectionState::kConnected) {
                    client->Disconnect();
                }
                if (s == ConnectionState::kDisconnected) {
                    absl::MutexLock lock(&m);
                    disconnected_event_fired = true;
                    cv.Signal();
                }
            });

    auto future = client->ConnectAsync(absl::Seconds(5));
    ASSERT_EQ(future.wait_for(std::chrono::seconds(5)), std::future_status::ready);

    // The future should be OK because the connection succeeded before disconnect.
    EXPECT_TRUE(future.get().ok());

    // Wait for the disconnect to complete.
    absl::MutexLock lock(&m);
    while (!disconnected_event_fired) {
        if (cv.WaitWithTimeout(&m, absl::Seconds(1))) {
            break;
        }
    }
    EXPECT_TRUE(disconnected_event_fired) << "Timed out waiting for disconnect event.";

    EXPECT_EQ(client->GetConnectionState(), ConnectionState::kDisconnected);
}

}  // namespace
