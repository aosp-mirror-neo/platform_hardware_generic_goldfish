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

#include "status_service.h"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <memory>

#include "android/cpu/cpu_accelerator.h"
#include "android/goldfish/fake_hardware_config.h"
#include "emulator_controller.grpc.pb.h"
#include "goldfish/async/testing/test_event_loop.h"
#include "goldfish/avd/avd_info.h"
#include "goldfish/avd/fake_avd_universe.h"
#include "goldfish/devices/multidisplay/multidisplay_device.h"
#include "goldfish/tools/aemu_version.h"
#include "test/grpc_service_test.h"

namespace android::emulation::control {

using ::goldfish::avd_universe::guest_status::GuestStatus;
using ::google::protobuf::Empty;
using ::grpc::ServerContext;
using ::grpc::Status;

class StatusServiceWrapper : public EmulatorController::Service {
  public:
    StatusServiceWrapper(StatusServiceImpl& statusService) : mStatusService(statusService) {}

    Status getStatus(ServerContext* /*context*/, const Empty* /*request*/,
                     EmulatorStatus* reply) override {
        return mStatusService.getStatus(reply);
    }

  private:
    StatusServiceImpl& mStatusService;
};

class StatusServiceTest : public GrcpServiceTest {
  protected:
    void SetUp() override {
        // Mock a deterministic CPU accelerator to none by default
        android::SetCurrentCpuAcceleratorForTesting(
                android::CPU_ACCELERATOR_NONE, android::ANDROID_CPU_ACCELERATION_NO_CPU_SUPPORT,
                "No CPU acceleration");

        guest_status_.Reset(absl::UnixEpoch());
        avd_properties_.hw_config = android::goldfish::FakeHardwareConfig::GetHwConfig();
        avd_properties_.hw_config.avd_name = "fake-avd";
        avd_properties_.hw_config.avd_id = "fake-avd-id";
        avd_properties_.avd_api = 35;
        avd_properties_.avd_api_str = "15.0 (V) - API 35";
        avd_properties_.avd_display_name = "Fake AVD";
        avd_properties_.avd_id = "fake-avd-id";
        status_service_ =
                std::make_unique<StatusServiceImpl>(guest_status_, avd_properties_, nullptr);
        service_wrapper_ = std::make_unique<StatusServiceWrapper>(*status_service_);

        GrcpServiceTest::SetUp();
    }

    void TearDown() override {
        if (auto* avd = ::goldfish::avd::GetNullableAvd()) {
            avd->SetNetsimEndpoint("");
        }
        GrcpServiceTest::TearDown();
    }

    EmulatorController::Service* getService() override { return service_wrapper_.get(); }

  protected:
    ::goldfish::avd::FakeAvdUniverse fake_avd_;
    GuestStatus guest_status_;
    ::goldfish::avd::AvdProperties avd_properties_;
    std::unique_ptr<StatusServiceImpl> status_service_;
    std::unique_ptr<StatusServiceWrapper> service_wrapper_;
};

TEST_F(StatusServiceTest, GetStatusInitialState) {
    Empty request;
    EmulatorStatus reply;
    auto context = getContextWithTimeout();
    ASSERT_GRPC_STATUS(mStub->getStatus(context.get(), request, &reply));

    EXPECT_FALSE(reply.booted());
    EXPECT_EQ(reply.heartbeat(), 0);
    EXPECT_GT(reply.uptime(), 0);
    EXPECT_EQ(reply.version(), absl::StrCat(::goldfish::version::GetEmulatorVersion(), " (",
                                            ::goldfish::version::GetEmulatorFullVersion(), ")"));
    EXPECT_EQ(reply.variant(), EmulatorStatus::QEMU);

    // Check guestconfig
    auto guest_config = reply.guestconfig();
    EXPECT_EQ(guest_config["multidisplay"], "unavailable");
    EXPECT_EQ(guest_config["androidVersion"], "15.0 (V) - API 35");
    EXPECT_EQ(guest_config["hypervisorVersion"], "None");
    EXPECT_FALSE(guest_config["hostOsName"].empty());
    EXPECT_FALSE(guest_config["totalMem"].empty());
    EXPECT_EQ(guest_config["gpu"], "host");

    std::string expected_avd_details =
            "Name: fake-avd\n"
            "CPU/ABI: \n"
            "Path: \n"
            "Target: 15.0 (V) - API 35\n"
            "Build SDK: \n"
            "Build ID: \n"
            "Build Flavor: \n";
    EXPECT_EQ(guest_config["avdDetails"], expected_avd_details);

    // Check hardwareconfig
    EXPECT_GT(reply.hardwareconfig().entry_size(), 0);

    // Find specific entry, e.g. avd.api_level
    bool foundApiLevel = false;
    for (const auto& entry : reply.hardwareconfig().entry()) {
        if (entry.key() == "avd.api_level") {
            EXPECT_EQ(entry.value(), "35");
            foundApiLevel = true;
        }
    }
    EXPECT_TRUE(foundApiLevel);

    // Check platformconfig
    auto platform_config = reply.platformconfig();
    EXPECT_EQ(platform_config["avd.api_level"], "35");
    EXPECT_EQ(platform_config["hw.cpu.arch"], "arm64");
    EXPECT_EQ(platform_config["hw.ramSize"], "2048");
    EXPECT_EQ(platform_config["vm.heapSize"], "512");
}

TEST_F(StatusServiceTest, GetStatusBootedState) {
    guest_status_.SetBootComplete(absl::Now());
    for (unsigned n = 42; n; --n) {
        guest_status_.Heartbeat();
    }

    Empty request;
    EmulatorStatus reply;
    auto context = getContextWithTimeout();
    ASSERT_GRPC_STATUS(mStub->getStatus(context.get(), request, &reply));

    EXPECT_TRUE(reply.booted());
    EXPECT_EQ(reply.heartbeat(), 42);
}

TEST_F(StatusServiceTest, GetStatusWithCpuAcceleration) {
    android::SetCurrentCpuAcceleratorForTesting(android::CPU_ACCELERATOR_KVM,
                                                android::ANDROID_CPU_ACCELERATION_READY,
                                                "KVM is installed", "12");

    Empty request;
    EmulatorStatus reply;
    auto context = getContextWithTimeout();
    ASSERT_GRPC_STATUS(mStub->getStatus(context.get(), request, &reply));

    auto guestConfig = reply.guestconfig();
    EXPECT_EQ(guestConfig["hypervisorVersion"], "kvm 12.0.0");
}

TEST_F(StatusServiceTest, GetStatusWithAvdConfigIni) {
    // 1. Create a temporary config.ini file
    std::filesystem::path tempDir = std::filesystem::path(testing::TempDir()) / "fake_avd_content";
    std::filesystem::create_directories(tempDir);
    std::filesystem::path configIniPath = tempDir / "config.ini";

    std::ofstream out(configIniPath);
    ASSERT_TRUE(out.is_open());
    out << "hw.cpu.arch = x86_64\n";
    out << "disk.dataPartition.size = 2G\n";
    out << "AvdId = filter-me-out\n";
    out << "avd.id = filter-me-out-too\n";
    out << "avd.name = filter-me-out-three\n";
    out << "custom.key.example = dynamic_value\n";
    out.close();

    // 2. Assign temporary directory to avd content path
    avd_properties_.avd_content_path = tempDir;

    Empty request;
    EmulatorStatus reply;
    auto context = getContextWithTimeout();
    ASSERT_GRPC_STATUS(mStub->getStatus(context.get(), request, &reply));

    auto guestConfig = reply.guestconfig();
    std::string details = guestConfig["avdDetails"];

    // Static properties should still exist
    EXPECT_NE(details.find("Name: fake-avd\n"), std::string::npos);
    EXPECT_NE(details.find("Target: 15.0 (V) - API 35\n"), std::string::npos);

    // Dynamic config.ini properties should exist
    EXPECT_NE(details.find("hw.cpu.arch: x86_64\n"), std::string::npos);
    EXPECT_NE(details.find("disk.dataPartition.size: 2G\n"), std::string::npos);
    EXPECT_NE(details.find("custom.key.example: dynamic_value\n"), std::string::npos);

    // Filtered out properties should NOT exist
    EXPECT_EQ(details.find("AvdId"), std::string::npos);
    EXPECT_EQ(details.find("avd.id"), std::string::npos);
    EXPECT_EQ(details.find("avd.name"), std::string::npos);

    // Cleanup temp files
    std::filesystem::remove_all(tempDir);
}

TEST_F(StatusServiceTest, GetStatusWithCpuAccelerationUnknownVersion) {
    android::SetCurrentCpuAcceleratorForTesting(android::CPU_ACCELERATOR_KVM,
                                                android::ANDROID_CPU_ACCELERATION_READY,
                                                "KVM is installed");

    Empty request;
    EmulatorStatus reply;
    auto context = getContextWithTimeout();
    ASSERT_GRPC_STATUS(mStub->getStatus(context.get(), request, &reply));

    auto guestConfig = reply.guestconfig();
    EXPECT_EQ(guestConfig["hypervisorVersion"], "None");
}

TEST_F(StatusServiceTest, GetStatusWithNetsimEndpoint) {
    auto* avd = ::goldfish::avd::GetNullableAvd();
    ASSERT_NE(avd, nullptr);
    avd->SetNetsimEndpoint("localhost:12345");

    auto status_service = std::make_unique<StatusServiceImpl>(guest_status_, avd_properties_, avd);
    StatusServiceWrapper service_wrapper(*status_service);

    Empty request;
    EmulatorStatus reply;
    auto status = service_wrapper.getStatus(nullptr, &request, &reply);
    ASSERT_TRUE(status.ok());

    auto platform = reply.platformconfig();
    EXPECT_EQ(platform["netsim.endpoint"], "localhost:12345");
}

TEST_F(StatusServiceTest, GetStatusWithBuildFingerprint) {
    avd_properties_.build_fingerprint =
            "google/sdk_gphone64_x86_64/emu64x:15/AP3A/12345:userdebug/dev-keys";

    Empty request;
    EmulatorStatus reply;
    auto context = getContextWithTimeout();
    ASSERT_GRPC_STATUS(mStub->getStatus(context.get(), request, &reply));

    auto guest_config = reply.guestconfig();
    EXPECT_EQ(guest_config["buildFingerprint"],
              "google/sdk_gphone64_x86_64/emu64x:15/AP3A/12345:userdebug/dev-keys");
}

TEST_F(StatusServiceTest, GetStatusReportsAvdNameNotDisplayNameAndHonorsAvdId) {
    avd_properties_.hw_config.avd_name = "Medium_Phone_2";
    avd_properties_.hw_config.avd_id = "custom-session-id";
    avd_properties_.avd_display_name = "Medium Phone (2) 测试_🚀_é";
    avd_properties_.avd_id = "custom-session-id";

    Empty request;
    EmulatorStatus reply;
    auto context = getContextWithTimeout();
    ASSERT_GRPC_STATUS(mStub->getStatus(context.get(), request, &reply));

    const auto& platform = reply.platformconfig();
    EXPECT_EQ(platform.at("avd.name"), "Medium_Phone_2");
    EXPECT_EQ(platform.at("avd.id"), "custom-session-id");

    std::string hw_avd_name;
    std::string hw_avd_id;
    for (const auto& entry : reply.hardwareconfig().entry()) {
        if (entry.key() == "avd.name") {
            hw_avd_name = entry.value();
        } else if (entry.key() == "avd.id") {
            hw_avd_id = entry.value();
        }
    }
    EXPECT_EQ(hw_avd_name, "Medium_Phone_2");
    EXPECT_EQ(hw_avd_id, "custom-session-id");

    const std::string& details = reply.guestconfig().at("avdDetails");
    EXPECT_NE(details.find("Name: Medium_Phone_2\n"), std::string::npos);
    EXPECT_EQ(details.find("Medium Phone (2)"), std::string::npos);
}

TEST_F(StatusServiceTest, GetStatusReportsMultiDisplayAvailability) {
    auto* avd = ::goldfish::avd::GetNullableAvd();
    ASSERT_NE(avd, nullptr);

    auto client_loop = ::goldfish::async::testing::TestEventLoop::Create("client");
    auto md_device = std::make_shared<::goldfish::devices::multidisplay::MultiDisplayDevice>(
            client_loop.get(), nullptr);
    avd->SetActiveMultiDisplayDevice(md_device);

    StatusServiceImpl service_with_avd(guest_status_, avd_properties_, avd);
    Empty request;
    EmulatorStatus reply;

    ASSERT_TRUE(service_with_avd.getStatus(&reply).ok());
    EXPECT_EQ(reply.guestconfig().at("multidisplay"), "unavailable");

    md_device->OnConnect();
    reply.Clear();
    ASSERT_TRUE(service_with_avd.getStatus(&reply).ok());
    EXPECT_EQ(reply.guestconfig().at("multidisplay"), "available");

    md_device->OnClose();
    reply.Clear();
    ASSERT_TRUE(service_with_avd.getStatus(&reply).ok());
    EXPECT_EQ(reply.guestconfig().at("multidisplay"), "unavailable");

    md_device->OnRestore();
    reply.Clear();
    ASSERT_TRUE(service_with_avd.getStatus(&reply).ok());
    EXPECT_EQ(reply.guestconfig().at("multidisplay"), "available");

    avd->SetActiveMultiDisplayDevice(nullptr);
}

}  // namespace android::emulation::control
