// Copyright (C) 2024 The Android Open Source Project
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

#include "launcher.h"

#include <algorithm>
#include <atomic>
#include <csignal>
#include <fstream>
#include <functional>
#include <future>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <variant>
#include <vector>

#include "absl/base/log_severity.h"
#include "absl/cleanup/cleanup.h"
#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "absl/log/scoped_mock_log.h"
#include "absl/status/status.h"
#include "absl/status/status_matchers.h"
#include "absl/status/statusor.h"
#include "absl/strings/match.h"
#include "absl/synchronization/mutex.h"
#include "absl/synchronization/notification.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

#include "android/base/system.h"
#include "android/base/testing/test_system.h"
#include "android/cpu/cpu_accelerator.h"
#include "android/crashreport/crash_annotations.h"
#include "android/crashreport/crash_reporter.h"
#include "android/crashreport/crash_system.h"
#include "android/goldfish/avd.h"
#include "android/goldfish/constants.h"
#include "android/goldfish/input_paths.h"
#include "android/process/terminate_self.h"
#include "android/status/status_matcher_macros.h"
#include "avd_session_lock.h"
#include "goldfish/async/async_socket_server.h"
#include "goldfish/async/libuv_event_loop.h"
#include "goldfish/async/libuv_socket_factory.h"
#include "goldfish/async/process_launcher.h"
#include "goldfish/async/signal_handlers.h"
#include "goldfish/async/testing/fake_async_socket.h"
#include "goldfish/file/file.h"
#include "goldfish/file/file_atomic.h"
#include "goldfish/file/file_lock.h"
#include "goldfish/fsimage/qcow2.h"
#include "goldfish/metrics/metrics_reporter.h"
#include "goldfish/metrics/metrics_writer.h"
#include "goldfish/metrics/studio_file_metrics_writer.h"
#include "goldfish/network/endpoint.h"
#include "goldfish/storage/storage_capacity.h"
#include "host-common/constants.h"
#include "launch_qemu/cpu_device.h"
#include "launch_qemu/launch_qemu.h"
#include "mock_avd.h"
#include "uv.h"

namespace android::goldfish {
namespace {

using testing::_;
using testing::Return;

MATCHER_P(IsPort, port, "") {
    return ExplainMatchResult(port, ::goldfish::network::GetPortFromEndpoint(arg), result_listener);
}

MATCHER(IsIpv4Endpoint, "") {
    return std::holds_alternative<::goldfish::network::Ipv4Endpoint>(arg);
}

class MockAsyncSocketServer : public ::goldfish::async::AsyncSocketServer {
  public:
    MOCK_METHOD(void, Close, (), (override));
    MOCK_METHOD(::goldfish::network::Endpoint, GetEndpoint, (), (const, override));
    MOCK_METHOD(::goldfish::async::EventLoop*, GetLoop, (), (const, override));
};

class MockAsyncSocketFactory : public ::goldfish::async::AsyncSocketFactory {
  public:
    MOCK_METHOD(std::shared_ptr<::goldfish::async::AsyncSocket>, CreateSocket,
                (::goldfish::async::EventLoop * loop,
                 const ::goldfish::network::Endpoint& endpoint),
                (override));
    MOCK_METHOD(std::shared_ptr<::goldfish::async::AsyncSocketServer>, CreateServer,
                (::goldfish::async::EventLoop * loop, const ::goldfish::network::Endpoint& endpoint,
                 ::goldfish::async::AsyncSocketServer::ConnectCallback connect_callback,
                 ::goldfish::async::AsyncSocketServer::LoopProvider loop_provider),
                (override));
};

class MockManagedProcess : public ::goldfish::async::ManagedProcess {
  public:
    MOCK_METHOD(int, GetPid, (), (const, override));
    MOCK_METHOD(void, Kill, (int signum), (override));
};

class MockProcessLauncher : public ::goldfish::async::ProcessLauncher {
  public:
    MOCK_METHOD(absl::StatusOr<std::unique_ptr<::goldfish::async::ManagedProcess>>, Launch,
                (const ::goldfish::async::LaunchConfig& config, ExitCallback exit_cb), (override));
    MOCK_METHOD(void, ForgetProcess, (const ::goldfish::async::ManagedProcess& process),
                (override));
};

class MockSignalHandlers : public ::goldfish::async::SignalHandlers {
  public:
    MOCK_METHOD(void, SetCallback, (Callback signal_cb), (override));
    MOCK_METHOD(void, close, (), (override));
};

class MockMetricsWriter : public ::goldfish::metrics::MetricsWriter {
  public:
    explicit MockMetricsWriter(std::atomic<bool>* destroyed_flag = nullptr)
            : destroyed_flag_(destroyed_flag) {}
    ~MockMetricsWriter() override {
        if (destroyed_flag_) {
            destroyed_flag_->store(true, std::memory_order_release);
        }
    }
    MOCK_METHOD(void, Write, (::goldfish::metrics::MetricsEvent event), (override));

  private:
    std::atomic<bool>* destroyed_flag_;
};

class MockCrashSystem : public android::crashreport::CrashSystem {
  public:
    MOCK_METHOD(bool, Active, (), (const, override));
    MOCK_METHOD(absl::Status, Initialize, (const Config& config), (override));
    MOCK_METHOD((absl::flat_hash_map<std::string, android::crashreport::CrashReportInfo>),
                GetReportsBySession, (), (override));
    MOCK_METHOD(void, SetUploadConsent, (android::crashreport::Consent consent), (override));
    MOCK_METHOD(void, UploadEntries,
                (android::crashreport::Consent consent,
                 const absl::flat_hash_set<std::string>& retain_session_ids),
                (override));
};

class LauncherTest : public testing::Test {
  protected:
    void SetUp() override {
        temp_dir = fs::path(testing::TempDir()) / "launcher_test";
        fs::remove_all(temp_dir);
        fs::create_directories(temp_dir / "bin");
        fs::create_directories(temp_dir / "lib");
        fs::create_directories(temp_dir / "lib64");
        fs::create_directories(temp_dir / "share" / "qemu");
        fs::create_directories(temp_dir / "discovery");

        emulator_paths.launcher_binary = temp_dir / "emulator";
        emulator_paths.launcher_directory = temp_dir;
        emulator_paths.binary_directory = temp_dir / "bin";
        emulator_paths.library_directory = temp_dir / "lib";
        emulator_paths.lib64_directory = temp_dir / "lib64";
        emulator_paths.bios_directory = temp_dir / "share" / "qemu";
        // No need to have .exe for Windows on these binaries as they aren't executed.
        emulator_paths.qemu_system_x86_binary = temp_dir / "bin" / "qemu-system-x86_64";
        emulator_paths.qemu_system_arm_binary = temp_dir / "bin" / "qemu-system-aarch64";
        emulator_paths.netsim_binary = temp_dir / "bin" / "netsimd";
        emulator_paths.crashpad_handler_binary = temp_dir / "bin" / "crashpad_handler";
        emulator_paths.android_device_hub_binary =
                temp_dir / "android-device-hub" / "android-device-hub";
        emulator_paths.advanced_features = temp_dir / "lib" / "advancedFeatures.ini";

        user_paths.user_directory = temp_dir / "user";
        user_paths.avd_directory = temp_dir / "avd";
        user_paths.sdk_directory = temp_dir / "sdk";
        user_paths.discovery_directory = temp_dir / "discovery";
        user_paths.netsim_discovery_directory = temp_dir / "netsim_discovery";
        user_paths.tmp_directory = temp_dir / "tmp";
        fs::create_directories(user_paths.discovery_directory);
        fs::create_directories(user_paths.netsim_discovery_directory);
        fs::create_directories(user_paths.tmp_directory);

        std::memset(&opts, 0, sizeof(opts));
        opts.no_window = true;
        opts.no_netsim = true;
        opts.avd = "test_avd";

        using S = android_studio::EmulatorFeatureFlagState;
        feature_flags = FeatureFlags::CreateForTesting({
            S::MINIGBM,
            S::GUEST_ANGLE,
            S::DYNAMIC_PARTITION,
            S::MAC80211HWSIM_USERSPACE_MANAGED,
            S::VIRTIO_WIFI,
            S::VULKAN_SNAPSHOTS,
            S::VULKAN_VIRTUAL_QUEUE,
            S::VULKAN_USE_DEDICATED_AHB_MEMORY_TYPE,
            S::NETSIMCLIUI,
            S::NETSIMWEBUI,
        });
#ifdef _WIN32
        // Windows VMs don't support nested virt, mock WHPX availability.
        SetCurrentCpuAcceleratorForTesting(CpuAccelerator::CPU_ACCELERATOR_WHPX,
                                           AndroidCpuAcceleration::ANDROID_CPU_ACCELERATION_READY,
                                           "");
#endif

        owned_launcher = std::make_unique<MockProcessLauncher>();
        mock_launcher = owned_launcher.get();
        owned_signal_handlers = std::make_unique<MockSignalHandlers>();
        mock_signal_handlers = owned_signal_handlers.get();
        owned_socket_factory = std::make_unique<MockAsyncSocketFactory>();
        mock_socket_factory = owned_socket_factory.get();

        EXPECT_CALL(*mock_socket_factory, CreateServer(_, _, _, _))
                .WillRepeatedly([](::goldfish::async::EventLoop* loop,
                                   const ::goldfish::network::Endpoint& endpoint,
                                   ::goldfish::async::AsyncSocketServer::ConnectCallback,
                                   ::goldfish::async::AsyncSocketServer::LoopProvider) {
                    auto server = std::make_shared<MockAsyncSocketServer>();
                    ON_CALL(*server, GetEndpoint()).WillByDefault(Return(endpoint));
                    return server;
                });

        event_loop = ::goldfish::async::LibuvEventLoop::Create("MainLoop");

        ON_CALL(*mock_launcher, Launch(_, _))
                .WillByDefault([&](const ::goldfish::async::LaunchConfig&,
                                   ::goldfish::async::ProcessLauncher::ExitCallback exit_cb) {
                    auto process = std::make_unique<MockManagedProcess>();
                    ON_CALL(*process, GetPid()).WillByDefault(Return(1234));
                    return absl::StatusOr<std::unique_ptr<::goldfish::async::ManagedProcess>>(
                            std::move(process));
                });
    }

    void TearDown() override { fs::remove_all(temp_dir); }

    absl::StatusOr<int> RunLauncherStatus(
            std::unique_ptr<MockAvd> avd,
            std::unique_ptr<::goldfish::metrics::MetricsReporter> reporter = nullptr,
            android::crashreport::CrashSystem* crash_system = nullptr,
            std::optional<AvdSessionLock> avd_session_lock = std::nullopt) {
        if (!reporter) {
            reporter = std::make_unique<::goldfish::metrics::MetricsReporter>();
        }
        if (!avd_session_lock.has_value()) {
            absl::StatusOr<AvdSessionLock> acquired = AvdSessionLock::Acquire(
                    avd->GetContentPath(), avd->Name(), {.read_only = opts.read_only != 0});
            if (!acquired.ok()) {
                return acquired.status();
            }
            avd_session_lock.emplace(*std::move(acquired));
        }
        return android::goldfish::RunLauncher({
            .event_loop = *event_loop,
            .process_launcher = std::move(owned_launcher),
            .signal_handlers = std::move(owned_signal_handlers),
            .metrics_reporter = std::move(reporter),
            .crash_system = crash_system != nullptr ? crash_system : &default_crash_system,
            .socket_factory = std::move(owned_socket_factory),
            .user_paths = std::move(user_paths),
            .emulator_paths = std::move(emulator_paths),
            .avd_session_lock = *std::move(avd_session_lock),
            .avd = std::move(avd),
            .opts = std::move(opts),
            .feature_flags = std::move(feature_flags),
            .gpu_selection = std::move(gpu_selection),
            .crash_annotations = std::move(crash_annotations),
            .metrics_writer_config = metrics_writer_config,
            .qemu_shutdown_timeout = qemu_shutdown_timeout,
            .device_hub_discovery_timeout = device_hub_discovery_timeout,
        });
    }

    int RunLauncher(std::unique_ptr<MockAvd> avd,
                    std::unique_ptr<::goldfish::metrics::MetricsReporter> reporter = nullptr,
                    android::crashreport::CrashSystem* crash_system = nullptr,
                    std::optional<AvdSessionLock> avd_session_lock = std::nullopt) {
        auto status = RunLauncherStatus(std::move(avd), std::move(reporter), crash_system,
                                        std::move(avd_session_lock));
        EXPECT_TRUE(status.ok()) << status.status();
        return status.value_or(1);
    }

    std::thread TriggerEmulatorScript(absl::Notification& launched, std::function<void()> script,
                                      absl::Notification* wait_for_extra = nullptr) {
        return std::thread([&, script = std::move(script), wait_for_extra]() {
            launched.WaitForNotification();
            if (wait_for_extra) {
                wait_for_extra->WaitForNotification();
            }
            // Small sleep to ensure launcher has actually finished setup.
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            script();
        });
    }

    std::thread TriggerEmulatorExit(absl::Notification& launched,
                                    ::goldfish::async::ProcessLauncher::ExitCallback& exit_cb,
                                    int exit_code = 0,
                                    absl::Notification* wait_for_extra = nullptr) {
        return TriggerEmulatorScript(
                launched,
                [this, &exit_cb, exit_code]() {
                    event_loop
                            ->Post([exit_cb, exit_code]() {
                                if (exit_cb) exit_cb(exit_code, 0);
                            })
                            .IgnoreError();
                },
                wait_for_extra);
    }

    std::unique_ptr<MockAvd> CreateMockAvd() {
        auto avd = std::make_unique<testing::NiceMock<MockAvd>>();
        fs::path avd_dir = temp_dir / "avd_content";
        fs::create_directories(avd_dir);
        EXPECT_CALL(*avd, Name()).WillRepeatedly(Return("test_avd"));
        EXPECT_CALL(*avd, GetContentPath()).WillRepeatedly(Return(avd_dir));
        EXPECT_CALL(*avd, Details(_)).WillRepeatedly(Return("test_details"));
#if defined(__aarch64__) || defined(_M_ARM64) || defined(__arm64__)
        EXPECT_CALL(*avd, Arch()).WillRepeatedly(Return(Avd::CpuArchitecture::kArm));
        EXPECT_CALL(*avd, Abi()).WillRepeatedly(Return("arm64-v8a"));
#else
        EXPECT_CALL(*avd, Arch()).WillRepeatedly(Return(Avd::CpuArchitecture::kX86));
        EXPECT_CALL(*avd, Abi()).WillRepeatedly(Return("x86_64"));
#endif
        EXPECT_CALL(*avd, DeviceType()).WillRepeatedly(Return(DeviceType::kPhone));
        EXPECT_CALL(*avd, Hw()).WillRepeatedly(testing::ReturnRef(hw));
        EXPECT_CALL(*avd, ApiLevel()).WillRepeatedly(testing::Return(kVirtioReadyApiLevel));
        EXPECT_CALL(*avd, BuildType()).WillRepeatedly(testing::Return("userdebug"));

        system_image_paths.system_image = temp_dir / "system.img";
        system_image_paths.vendor_image = temp_dir / "vendor.img";
        system_image_paths.ramdisk_image = temp_dir / "ramdisk.img";
        system_image_paths.data_dir = temp_dir / "data";
        system_image_paths.kernel_image = temp_dir / "kernel-ranchu";
        system_image_paths.kernel_cmdline = temp_dir / "kernel_cmdline.txt";
        system_image_paths.build_properties = temp_dir / "build.prop";
        system_image_paths.advanced_features = temp_dir / "advancedFeatures.ini";
        system_image_paths.verified_boot_params = temp_dir / "VerifiedBootParams.textproto";
        system_image_paths.encryption_key_image = temp_dir / "encryptionkey.img";

        // Create dummy images
        std::ofstream(system_image_paths.build_properties).close();
        std::ofstream(system_image_paths.advanced_features).close();
        std::ofstream(system_image_paths.verified_boot_params).close();
        std::ofstream(system_image_paths.kernel_cmdline).close();
        std::ofstream(system_image_paths.kernel_image).close();
        std::ofstream(system_image_paths.ramdisk_image).close();
        std::ofstream(system_image_paths.encryption_key_image).close();
        std::ofstream(system_image_paths.system_image).close();
        std::ofstream(system_image_paths.vendor_image).close();
        fs::create_directories(system_image_paths.data_dir);
        std::ofstream(system_image_paths.data_dir / "empty_data_disk").close();

        EXPECT_CALL(*avd, GetSystemImagePaths())
                .WillRepeatedly(testing::ReturnRef(system_image_paths));
        return avd;
    }

    fs::path ExpectedQemuBinary() {
#if defined(__aarch64__) || defined(_M_ARM64) || defined(__arm64__)
        return emulator_paths.qemu_system_arm_binary;
#else
        return emulator_paths.qemu_system_x86_binary;
#endif
    }

    void WriteDiscoveryFile(int pid) {
        const fs::path discovery_dir = temp_dir / "discovery";
        fs::create_directories(discovery_dir);
        const fs::path discovery_path = discovery_dir / absl::StrCat("pid_", pid, ".ini");
        android::base::file::rm(discovery_path).IgnoreError();
        EXPECT_OK(android::base::file::CreatePrivateFileExclusive(discovery_path,
                                                                  absl::StrCat("pid=", pid, "\n")));
    }

    void ExpectEmulatorLaunch(
            absl::Notification& launched,
            ::goldfish::async::ProcessLauncher::ExitCallback& exit_cb_out,
            MockManagedProcess** process_out = nullptr,
            std::optional<testing::Matcher<const ::goldfish::async::LaunchConfig&>> config_matcher =
                    std::nullopt) {
        auto matcher = config_matcher.has_value()
                               ? *config_matcher
                               : testing::Field(&::goldfish::async::LaunchConfig::exe_path,
                                                ExpectedQemuBinary());
        EXPECT_CALL(*mock_launcher, Launch(matcher, _))
                .WillOnce([&, process_out](
                                  const ::goldfish::async::LaunchConfig&,
                                  ::goldfish::async::ProcessLauncher::ExitCallback exit_cb) {
                    exit_cb_out = std::move(exit_cb);
                    auto process = std::make_unique<MockManagedProcess>();
                    EXPECT_CALL(*process, GetPid()).WillRepeatedly(Return(1234));
                    if (process_out) {
                        *process_out = process.get();
                    }
                    if (create_discovery_on_launch) {
                        WriteDiscoveryFile(1234);
                    }
                    launched.Notify();
                    return absl::StatusOr<std::unique_ptr<::goldfish::async::ManagedProcess>>(
                            std::move(process));
                });
    }

    struct DeviceHubLaunchExpectation {
        absl::Notification* launched = nullptr;
        ::goldfish::async::ProcessLauncher::ExitCallback* exit_cb_out = nullptr;
        ::goldfish::async::LaunchConfig::OutputCallback* stdout_cb_out = nullptr;
        int expected_sigterm_kills = 0;
        std::optional<testing::Matcher<const ::goldfish::async::LaunchConfig&>> config_matcher;
        std::function<void(const ::goldfish::async::LaunchConfig&)> on_launch;
    };

    void ExpectDeviceHubLaunch(DeviceHubLaunchExpectation opts_in) {
        auto matcher = opts_in.config_matcher.has_value()
                               ? *opts_in.config_matcher
                               : testing::Field(&::goldfish::async::LaunchConfig::exe_path,
                                                emulator_paths.android_device_hub_binary);
        EXPECT_CALL(*mock_launcher, Launch(matcher, _))
                .WillOnce([opts_in = std::move(opts_in)](
                                  const ::goldfish::async::LaunchConfig& config,
                                  ::goldfish::async::ProcessLauncher::ExitCallback exit_cb) {
                    if (opts_in.on_launch) {
                        opts_in.on_launch(config);
                    }
                    if (opts_in.stdout_cb_out) {
                        *opts_in.stdout_cb_out = config.pipe_stdout_callback;
                    }
                    if (opts_in.exit_cb_out) {
                        *opts_in.exit_cb_out = std::move(exit_cb);
                    }
                    auto process = std::make_unique<MockManagedProcess>();
                    EXPECT_CALL(*process, GetPid()).WillRepeatedly(Return(5678));
                    if (opts_in.expected_sigterm_kills > 0) {
                        EXPECT_CALL(*process, Kill(SIGTERM)).Times(opts_in.expected_sigterm_kills);
                    } else {
                        EXPECT_CALL(*process, Kill(_)).Times(0);
                    }
                    if (opts_in.launched) {
                        opts_in.launched->Notify();
                    }
                    return absl::StatusOr<std::unique_ptr<::goldfish::async::ManagedProcess>>(
                            std::move(process));
                });
    }

    void ExpectSdk372UwbDeviceWithoutVendorProperty(std::string_view build_id,
                                                    std::string_view expected_uwb_device) {
        auto avd = CreateMockAvd();
        EXPECT_CALL(*avd, VendorProperty(_, _)).WillRepeatedly(Return(""));
        EXPECT_CALL(*avd, BuildSdkFull()).WillRepeatedly(Return("37.2"));
        EXPECT_CALL(*avd, BuildId()).WillRepeatedly(Return(std::string(build_id)));
        opts.no_netsim = false;
        EmulatorPorts ports{.serial_number = 5554, .adb_port = 5555};
        ChardevEndpoints chardev_endpoints{.netsim_grpc = "localhost:1234"};
        LaunchQemu emulator{EmulatorConfig{ports,
                                           chardev_endpoints,
                                           {},
                                           user_paths,
                                           emulator_paths,
                                           *avd,
                                           opts,
                                           feature_flags,
                                           gpu_selection,
                                           std::nullopt,
                                           {}}};

        auto launch_config = emulator.launch_config();
        ASSERT_TRUE(launch_config.ok()) << launch_config.status();
        EXPECT_THAT(launch_config->args, testing::Contains(std::string(expected_uwb_device)));
    }

    fs::path temp_dir;
    UserPaths user_paths;
    EmulatorPaths emulator_paths;
    SystemImagePaths system_image_paths;
    AndroidOptions opts;
    FeatureFlags feature_flags;
    ::goldfish::gpu::GpuSelection gpu_selection{
        .requested_gpu_mode = "auto",
        .emu_renderer = "lavapipe",
        .vulkan_icd = "lavapipe",
    };
    HardwareConfig hw;
    android::crashreport::SessionCrashAnnotations crash_annotations;
    ::goldfish::metrics::MetricsWriterConfig metrics_writer_config;
    absl::Duration qemu_shutdown_timeout = absl::Seconds(60);
    absl::Duration device_hub_discovery_timeout = absl::Seconds(60);
    bool create_discovery_on_launch = true;
    testing::NiceMock<MockCrashSystem> default_crash_system;
    std::unique_ptr<::goldfish::async::LibuvEventLoop> event_loop;
    std::unique_ptr<MockProcessLauncher> owned_launcher;
    MockProcessLauncher* mock_launcher;
    std::unique_ptr<MockSignalHandlers> owned_signal_handlers;
    MockSignalHandlers* mock_signal_handlers;
    std::unique_ptr<MockAsyncSocketFactory> owned_socket_factory;
    MockAsyncSocketFactory* mock_socket_factory;
};

TEST_F(LauncherTest, CanLaunchEmulator) {
    auto avd = CreateMockAvd();
    feature_flags.SetEnabledOverride(android_studio::EmulatorFeatureFlagState::FORCE_GPU_SOFTWARE,
                                     true);

    ::goldfish::async::ProcessLauncher::ExitCallback emulator_exit_cb;
    absl::Notification launched;

    ExpectEmulatorLaunch(
            launched, emulator_exit_cb, nullptr,
            testing::AllOf(
                    testing::Field(&::goldfish::async::LaunchConfig::exe_path,
                                   ExpectedQemuBinary()),
                    testing::Field(
                            &::goldfish::async::LaunchConfig::environment,
                            testing::AllOf(testing::Contains(testing::Pair("AEMU_LOG_LEVEL", "1")),
                                           testing::Not(testing::Contains(
                                                   testing::Key("AEMU_VLOG_LEVEL")))))));

    EXPECT_CALL(*mock_signal_handlers, SetCallback(_)).Times(1);

    std::thread trigger = TriggerEmulatorExit(launched, emulator_exit_cb);

    auto reporter = std::make_unique<::goldfish::metrics::MetricsReporter>();
    auto mock_writer = std::make_unique<MockMetricsWriter>();
    bool saw_vulkan_icd_metric = false;
    bool saw_clean_exit_crashes_metric = false;
    bool saw_feature_flag_metric = false;
    EXPECT_CALL(*mock_writer, Write(_))
            .Times(testing::AtLeast(1))
            .WillRepeatedly([&](::goldfish::metrics::MetricsEvent event) {
                if (event.as_event.emulator_details().vulkan_icd() ==
                    android_studio::EmulatorDetails::LAVAPIPE_VK) {
                    saw_vulkan_icd_metric = true;
                }
                if (event.as_event.emulator_details().has_crashes() &&
                    event.as_event.emulator_details().crashes() == kMetricsCrashesNone) {
                    saw_clean_exit_crashes_metric = true;
                }
                const auto& ff_state = event.as_event.emulator_details().feature_flag_state();
                if (ff_state.user_overridden_enabled_features_size() == 1 &&
                    ff_state.user_overridden_enabled_features(0) ==
                            android_studio::EmulatorFeatureFlagState::FORCE_GPU_SOFTWARE) {
                    saw_feature_flag_metric = true;
                }
            });
    reporter->SetWriter(std::move(mock_writer));

    int status = RunLauncher(std::move(avd), std::move(reporter));

    trigger.join();
    EXPECT_EQ(status, 0);
    EXPECT_TRUE(saw_vulkan_icd_metric);
    EXPECT_TRUE(saw_clean_exit_crashes_metric);
    EXPECT_TRUE(saw_feature_flag_metric);
}

TEST_F(LauncherTest, ForwardsSignalToEmulator) {
    auto avd = CreateMockAvd();

    ::goldfish::async::ProcessLauncher::ExitCallback emulator_exit_cb;
    ::goldfish::async::SignalHandlers::Callback launcher_signal_cb;
    absl::Notification launched;
    absl::Notification callback_set;

    // We need to capture the process object to verify Kill()
    MockManagedProcess* mock_process_ptr = nullptr;
    ExpectEmulatorLaunch(launched, emulator_exit_cb, &mock_process_ptr);

    EXPECT_CALL(*mock_signal_handlers, SetCallback(_))
            .WillOnce([&](::goldfish::async::SignalHandlers::Callback signal_cb) {
                launcher_signal_cb = std::move(signal_cb);
                callback_set.Notify();
            });

    std::thread trigger = TriggerEmulatorScript(
            launched,
            [&]() {
                // Verify Kill is called on the process
                EXPECT_CALL(*mock_process_ptr, Kill(SIGINT)).Times(1);
                event_loop->Post([&]() { launcher_signal_cb(SIGINT); }).IgnoreError();
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
                event_loop->Post([&]() { emulator_exit_cb(0, 0); }).IgnoreError();
            },
            &callback_set);

    auto reporter = std::make_unique<::goldfish::metrics::MetricsReporter>();
    auto mock_writer = std::make_unique<MockMetricsWriter>();
    EXPECT_CALL(*mock_writer, Write(_)).Times(testing::AtLeast(1));
    reporter->SetWriter(std::move(mock_writer));

    RunLauncher(std::move(avd), std::move(reporter));

    trigger.join();
}

TEST_F(LauncherTest, LaunchesDeviceHubWhenWindowIsEnabledAndStopsEmulatorOnWindowClose) {
    auto avd = CreateMockAvd();
    opts.no_window = false;

    absl::Notification device_hub_launched;
    ::goldfish::async::ProcessLauncher::ExitCallback device_hub_exit_cb;
    absl::Notification emulator_launched;
    ::goldfish::async::ProcessLauncher::ExitCallback emulator_exit_cb;
    MockManagedProcess* mock_emulator_ptr = nullptr;

    ExpectDeviceHubLaunch({
        .launched = &device_hub_launched,
        .exit_cb_out = &device_hub_exit_cb,
        .config_matcher = testing::AllOf(
                testing::Field(&::goldfish::async::LaunchConfig::exe_path,
                               emulator_paths.android_device_hub_binary),
                testing::Field(&::goldfish::async::LaunchConfig::args,
                               testing::ElementsAre("--emulator", "--protocol", "v1",
                                                    "--emulator-serial-port", "5554")),
                testing::Field(&::goldfish::async::LaunchConfig::inherit_environment, true),
                testing::Field(&::goldfish::async::LaunchConfig::stdio_mode,
                               ::goldfish::async::LaunchConfig::StdioMode::kPipe),
                testing::Field(&::goldfish::async::LaunchConfig::environment,
                               testing::AllOf(testing::Contains(
                                                      testing::Pair("AEMU_EXTENDED_CONTROLS", "1")),
                                              testing::Contains(testing::Pair(
                                                      "ANDROID_EMULATOR_DISCOVERY_DIR",
                                                      user_paths.discovery_directory.string()))))),
    });

    ExpectEmulatorLaunch(emulator_launched, emulator_exit_cb, &mock_emulator_ptr);

    std::thread trigger = TriggerEmulatorScript(
            emulator_launched,
            [&]() {
                EXPECT_CALL(*mock_emulator_ptr, Kill(SIGTERM)).WillOnce([&](int) {
                    event_loop->Post([&]() { emulator_exit_cb(0, 0); }).IgnoreError();
                });
                event_loop
                        ->Post([&]() {
                            if (device_hub_exit_cb) device_hub_exit_cb(0, 0);
                        })
                        .IgnoreError();
            },
            &device_hub_launched);

    EXPECT_EQ(RunLauncher(std::move(avd)), 0);

    trigger.join();
}

TEST_F(LauncherTest, WaitsForDiscoveryFileBeforeLaunchingDeviceHub) {
    auto avd = CreateMockAvd();
    opts.no_window = false;
    create_discovery_on_launch = false;

    absl::Notification device_hub_launched;
    absl::Notification emulator_launched;
    ::goldfish::async::ProcessLauncher::ExitCallback emulator_exit_cb;

    ExpectDeviceHubLaunch({
        .launched = &device_hub_launched,
        .expected_sigterm_kills = 1,
    });

    ExpectEmulatorLaunch(emulator_launched, emulator_exit_cb);

    std::thread trigger = TriggerEmulatorScript(emulator_launched, [&]() {
        EXPECT_FALSE(device_hub_launched.HasBeenNotified());
        WriteDiscoveryFile(1234);
        ASSERT_TRUE(device_hub_launched.WaitForNotificationWithTimeout(absl::Seconds(5)));
        event_loop->Post([&]() { emulator_exit_cb(0, 0); }).IgnoreError();
    });

    EXPECT_EQ(RunLauncher(std::move(avd)), 0);
    trigger.join();
}

TEST_F(LauncherTest, DoesNotLaunchDeviceHubWhenWindowIsDisabled) {
    auto avd = CreateMockAvd();
    opts.no_window = true;

    EXPECT_CALL(*mock_launcher, Launch(testing::Field(&::goldfish::async::LaunchConfig::exe_path,
                                                      emulator_paths.android_device_hub_binary),
                                       _))
            .Times(0);

    ::goldfish::async::ProcessLauncher::ExitCallback emulator_exit_cb;
    absl::Notification launched;
    ExpectEmulatorLaunch(launched, emulator_exit_cb);

    std::thread trigger = TriggerEmulatorExit(launched, emulator_exit_cb);

    RunLauncher(std::move(avd));
    trigger.join();
}

TEST_F(LauncherTest,
       LaunchesEmbeddedDeviceHubWhenQtHideWindowIsSetAndKeepsEmulatorRunningOnHelperExit) {
    auto avd = CreateMockAvd();
    opts.no_window = false;
    opts.qt_hide_window = true;

    absl::Notification device_hub_launched;
    absl::Notification emulator_launched;
    ::goldfish::async::ProcessLauncher::ExitCallback device_hub_exit_cb;
    ::goldfish::async::ProcessLauncher::ExitCallback emulator_exit_cb;
    MockManagedProcess* mock_emulator_ptr = nullptr;

    ExpectDeviceHubLaunch({
        .launched = &device_hub_launched,
        .exit_cb_out = &device_hub_exit_cb,
        .config_matcher = testing::AllOf(
                testing::Field(&::goldfish::async::LaunchConfig::exe_path,
                               emulator_paths.android_device_hub_binary),
                testing::Field(&::goldfish::async::LaunchConfig::args,
                               testing::ElementsAre("--emulator-serial-port", "5554", "--config",
                                                    "android-studio-embedded", "--protocol", "v1")),
                testing::Field(&::goldfish::async::LaunchConfig::inherit_environment, true),
                testing::Field(&::goldfish::async::LaunchConfig::stdio_mode,
                               ::goldfish::async::LaunchConfig::StdioMode::kPipe),
                testing::Field(&::goldfish::async::LaunchConfig::environment,
                               testing::AllOf(testing::Contains(
                                                      testing::Pair("AEMU_EXTENDED_CONTROLS", "1")),
                                              testing::Contains(testing::Pair(
                                                      "ANDROID_EMULATOR_DISCOVERY_DIR",
                                                      user_paths.discovery_directory.string()))))),
        .on_launch =
                [](const ::goldfish::async::LaunchConfig& config) {
                    if (config.pipe_stdout_callback) {
                        config.pipe_stdout_callback("helper error in /tmp/测试_🚀_é\r\n");
                    }
                },
    });

    ExpectEmulatorLaunch(emulator_launched, emulator_exit_cb, &mock_emulator_ptr);

    absl::ScopedMockLog log(absl::MockLogDefault::kIgnoreUnexpected);
    EXPECT_CALL(log, Log(absl::LogSeverity::kWarning, _,
                         testing::HasSubstr(
                                 "Embedded Android Device Hub helper exited unexpectedly with "
                                 "status 42")))
            .Times(1);
    EXPECT_CALL(log, Log(absl::LogSeverity::kWarning, _,
                         testing::HasSubstr("[android-device-hub] helper error in /tmp/测试_🚀_é")))
            .Times(1);
    log.StartCapturingLogs();

    std::thread trigger = TriggerEmulatorScript(
            emulator_launched,
            [&]() {
                EXPECT_CALL(*mock_emulator_ptr, Kill(_)).Times(0);
                event_loop
                        ->Post([&]() {
                            if (device_hub_exit_cb) device_hub_exit_cb(42, 0);
                        })
                        .IgnoreError();
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
                event_loop->Post([&]() { emulator_exit_cb(0, 0); }).IgnoreError();
            },
            &device_hub_launched);

    EXPECT_EQ(RunLauncher(std::move(avd)), 0);
    trigger.join();
    log.StopCapturingLogs();
}

TEST_F(LauncherTest, VerboseWindowedDeviceHubInheritsStdioAndStripsEmulatorLibraryDirs) {
    const fs::path fake_home = temp_dir / "home";
    fs::create_directories(fake_home);
    android::base::TestSystem sys("", fake_home, fake_home);
#if defined(_WIN32)
    sys.SetOsType(android::base::OsType::kWindows);
    constexpr char kPathSep[] = ";";
#elif defined(__APPLE__)
    sys.SetOsType(android::base::OsType::kMac);
    constexpr char kPathSep[] = ":";
#else
    sys.SetOsType(android::base::OsType::kLinux);
    constexpr char kPathSep[] = ":";
#endif
    const std::string lib_var = android::base::System::k_library_search_list_env_var_name;
    const std::string caller_lib_dir = "/custom/caller/libs";
    sys.EnvSet(lib_var,
               absl::StrCat(emulator_paths.lib64_directory.string(), kPathSep,
                            emulator_paths.library_directory.string(), kPathSep, caller_lib_dir));

    auto avd = CreateMockAvd();
    opts.no_window = false;
    opts.verbose = true;

    absl::Notification device_hub_launched;
    absl::Notification emulator_launched;
    ::goldfish::async::ProcessLauncher::ExitCallback emulator_exit_cb;

    ExpectDeviceHubLaunch({
        .launched = &device_hub_launched,
        .expected_sigterm_kills = 1,
        .config_matcher = testing::AllOf(
                testing::Field(&::goldfish::async::LaunchConfig::exe_path,
                               emulator_paths.android_device_hub_binary),
                testing::Field(&::goldfish::async::LaunchConfig::stdio_mode,
                               ::goldfish::async::LaunchConfig::StdioMode::kInherit),
                testing::Field(&::goldfish::async::LaunchConfig::environment,
                               testing::Contains(testing::Pair(lib_var, caller_lib_dir)))),
        .on_launch =
                [](const ::goldfish::async::LaunchConfig& config) {
                    EXPECT_EQ(config.pipe_stdout_callback, nullptr);
                    EXPECT_EQ(config.pipe_stderr_callback, nullptr);
                },
    });

    ExpectEmulatorLaunch(emulator_launched, emulator_exit_cb);

    std::thread trigger = TriggerEmulatorExit(emulator_launched, emulator_exit_cb,
                                              /*exit_code=*/0, &device_hub_launched);
    EXPECT_EQ(RunLauncher(std::move(avd)), 0);
    trigger.join();
}

TEST_F(LauncherTest, VerboseEmbeddedDeviceHubInheritsStdio) {
    auto avd = CreateMockAvd();
    opts.no_window = false;
    opts.qt_hide_window = true;
    opts.verbose = true;

    absl::Notification device_hub_launched;
    absl::Notification emulator_launched;
    ::goldfish::async::ProcessLauncher::ExitCallback emulator_exit_cb;

    ExpectDeviceHubLaunch({
        .launched = &device_hub_launched,
        .expected_sigterm_kills = 1,
        .config_matcher = testing::AllOf(
                testing::Field(&::goldfish::async::LaunchConfig::exe_path,
                               emulator_paths.android_device_hub_binary),
                testing::Field(&::goldfish::async::LaunchConfig::stdio_mode,
                               ::goldfish::async::LaunchConfig::StdioMode::kInherit)),
        .on_launch =
                [](const ::goldfish::async::LaunchConfig& config) {
                    EXPECT_EQ(config.pipe_stdout_callback, nullptr);
                    EXPECT_EQ(config.pipe_stderr_callback, nullptr);
                },
    });

    ExpectEmulatorLaunch(emulator_launched, emulator_exit_cb);

    std::thread trigger = TriggerEmulatorExit(emulator_launched, emulator_exit_cb,
                                              /*exit_code=*/0, &device_hub_launched);
    EXPECT_EQ(RunLauncher(std::move(avd)), 0);
    trigger.join();
}

TEST_F(LauncherTest, EmbeddedDeviceHubLaunchFailureLeavesEmulatorRunning) {
    auto avd = CreateMockAvd();
    opts.no_window = false;
    opts.qt_hide_window = true;

    absl::Notification emulator_launched;
    absl::Notification device_hub_failed;
    ::goldfish::async::ProcessLauncher::ExitCallback emulator_exit_cb;
    MockManagedProcess* mock_emulator_ptr = nullptr;

    ExpectEmulatorLaunch(emulator_launched, emulator_exit_cb, &mock_emulator_ptr);

    EXPECT_CALL(*mock_launcher, Launch(testing::Field(&::goldfish::async::LaunchConfig::exe_path,
                                                      emulator_paths.android_device_hub_binary),
                                       _))
            .WillOnce([&](const ::goldfish::async::LaunchConfig&,
                          ::goldfish::async::ProcessLauncher::ExitCallback) {
                EXPECT_CALL(*mock_emulator_ptr, Kill(_)).Times(0);
                device_hub_failed.Notify();
                return absl::PermissionDeniedError("permission denied");
            });

    std::thread trigger = TriggerEmulatorExit(emulator_launched, emulator_exit_cb,
                                              /*exit_code=*/0, &device_hub_failed);
    EXPECT_EQ(RunLauncher(std::move(avd)), 0);
    trigger.join();
}

TEST_F(LauncherTest, EmbeddedDeviceHubDiscoveryTimeoutLeavesEmulatorRunning) {
    auto avd = CreateMockAvd();
    opts.no_window = false;
    opts.qt_hide_window = true;
    create_discovery_on_launch = false;
    device_hub_discovery_timeout = absl::Milliseconds(40);

    absl::Notification emulator_launched;
    absl::Notification timeout_logged;
    ::goldfish::async::ProcessLauncher::ExitCallback emulator_exit_cb;

    EXPECT_CALL(*mock_launcher, Launch(testing::Field(&::goldfish::async::LaunchConfig::exe_path,
                                                      emulator_paths.android_device_hub_binary),
                                       _))
            .Times(0);

    ExpectEmulatorLaunch(emulator_launched, emulator_exit_cb);

    absl::ScopedMockLog log(absl::MockLogDefault::kIgnoreUnexpected);
    EXPECT_CALL(log,
                Log(absl::LogSeverity::kWarning, _,
                    testing::HasSubstr("before launching embedded Android Device Hub helper")))
            .WillOnce([&](absl::LogSeverity, const std::string&, const std::string&) {
                timeout_logged.Notify();
            });
    log.StartCapturingLogs();

    std::thread trigger =
            TriggerEmulatorExit(emulator_launched, emulator_exit_cb, /*exit_code=*/0,
                                &timeout_logged);
    EXPECT_EQ(RunLauncher(std::move(avd)), 0);
    trigger.join();
    log.StopCapturingLogs();
}

TEST_F(LauncherTest, UpdatesCrashAnnotationsAcrossLifecycleAndShutdown) {
    auto avd = CreateMockAvd();
    auto& crash_reporter = android::crashreport::CrashReporter::Get();

    // Seed stale values to ensure Launcher initializes and transitions them cleanly.
    crash_reporter.SetAnnotation(android::crashreport::kAnnotationSessionPhase, "STALE_PHASE");
    crash_reporter.SetAnnotation(android::crashreport::kAnnotationExitStarted, "true");

    std::optional<std::string> phase_before_qemu_spawn;
    std::optional<std::string> exit_started_before_qemu_spawn;
    std::optional<std::string> phase_while_running;
    std::optional<std::string> exit_started_while_running;
    std::optional<std::string> phase_during_shutdown;
    std::optional<std::string> exit_started_during_shutdown;

    ::goldfish::async::ProcessLauncher::ExitCallback emulator_exit_cb;
    absl::Notification launched;
    EXPECT_CALL(*mock_launcher, Launch(testing::Field(&::goldfish::async::LaunchConfig::exe_path,
                                                      ExpectedQemuBinary()),
                                       _))
            .WillOnce([&](const ::goldfish::async::LaunchConfig&,
                          ::goldfish::async::ProcessLauncher::ExitCallback exit_cb) {
                phase_before_qemu_spawn = crash_reporter.GetAttachedData(
                        android::crashreport::kAnnotationSessionPhase);
                exit_started_before_qemu_spawn = crash_reporter.GetAttachedData(
                        android::crashreport::kAnnotationExitStarted);
                emulator_exit_cb = std::move(exit_cb);
                auto process = std::make_unique<MockManagedProcess>();
                EXPECT_CALL(*process, GetPid()).WillRepeatedly(Return(1234));
                launched.Notify();
                return absl::StatusOr<std::unique_ptr<::goldfish::async::ManagedProcess>>(
                        std::move(process));
            });

    EXPECT_CALL(*mock_signal_handlers, close()).WillOnce([&]() {
        phase_during_shutdown =
                crash_reporter.GetAttachedData(android::crashreport::kAnnotationSessionPhase);
        exit_started_during_shutdown =
                crash_reporter.GetAttachedData(android::crashreport::kAnnotationExitStarted);
    });

    std::thread trigger = TriggerEmulatorScript(launched, [&]() {
        event_loop
                ->Post([&]() {
                    phase_while_running = crash_reporter.GetAttachedData(
                            android::crashreport::kAnnotationSessionPhase);
                    exit_started_while_running = crash_reporter.GetAttachedData(
                            android::crashreport::kAnnotationExitStarted);
                    emulator_exit_cb(1, 0);
                })
                .IgnoreError();
    });

    int status = RunLauncher(std::move(avd));
    trigger.join();

    EXPECT_EQ(status, 1);
    EXPECT_EQ(phase_before_qemu_spawn, "LAUNCHER");
    EXPECT_EQ(exit_started_before_qemu_spawn, "false");
    EXPECT_EQ(phase_while_running, "INIT_GENERAL");
    EXPECT_EQ(exit_started_while_running, "false");
    EXPECT_EQ(phase_during_shutdown, "EXIT_GENERAL");
    EXPECT_EQ(exit_started_during_shutdown, "true");
    EXPECT_EQ(crash_reporter.GetAttachedData(android::crashreport::kAnnotationSessionPhase),
              "EXIT_GENERAL");
    EXPECT_EQ(crash_reporter.GetAttachedData(android::crashreport::kAnnotationExitStarted), "true");
}

TEST_F(LauncherTest, CompletesCrashAnnotationsForwardsEnvAndAttachesSnapshots) {
    auto avd = CreateMockAvd();
    hw.hw_device_name = "pixel_9";
    hw.hw_cpu_arch = "arm64";
    hw.hw_gpu_enabled = true;
    EXPECT_CALL(*avd, BuildSdk()).WillRepeatedly(Return("37"));
    EXPECT_CALL(*avd, BuildId()).WillRepeatedly(Return("CE2A"));
    EXPECT_CALL(*avd, BuildFlavor()).WillRepeatedly(Return("sdk_gphone64-userdebug"));
    EXPECT_CALL(*avd, BuildFingerprint()).WillRepeatedly(Return("google/sdk_gphone64:17/CE2A"));

    ::goldfish::gpu::VulkanGpuDeviceInfo gpu{};
    gpu.properties.vendorID = 0x10005U;
    gpu.properties.deviceID = 0x0000U;
    gpu.properties.deviceType = VK_PHYSICAL_DEVICE_TYPE_CPU;
    gpu.properties.apiVersion = VK_MAKE_API_VERSION(0, 1, 3, 0);
    std::snprintf(gpu.properties.deviceName, sizeof(gpu.properties.deviceName), "llvmpipe");
    gpu_selection.active_vulkan_gpu = gpu;
    gpu_selection.host_gpus = {gpu};

    // Pre-populate core_version and avd_summary while leaving sibling fields empty to verify
    // CompleteCrashAnnotations fills missing individual fields without overwriting set ones.
    crash_annotations.core_version = "custom-core-99.0";
    crash_annotations.avd_summary = "api=37 custom_prepopulated=true";

    auto& crash_reporter = android::crashreport::CrashReporter::Get();
    crash_reporter.SetAnnotation(android::crashreport::kAnnotationSnapshots, "");

    absl::flat_hash_map<std::string, std::string> captured_env;
    std::optional<std::string> snapshots_at_launch;
    ::goldfish::async::ProcessLauncher::ExitCallback emulator_exit_cb;
    absl::Notification launched;
    EXPECT_CALL(*mock_launcher, Launch(testing::Field(&::goldfish::async::LaunchConfig::exe_path,
                                                      ExpectedQemuBinary()),
                                       _))
            .WillOnce([&](const ::goldfish::async::LaunchConfig& cfg,
                          ::goldfish::async::ProcessLauncher::ExitCallback exit_cb) {
                captured_env = cfg.environment;
                snapshots_at_launch =
                        crash_reporter.GetAttachedData(android::crashreport::kAnnotationSnapshots);
                emulator_exit_cb = std::move(exit_cb);
                auto process = std::make_unique<MockManagedProcess>();
                EXPECT_CALL(*process, GetPid()).WillRepeatedly(Return(1234));
                launched.Notify();
                return absl::StatusOr<std::unique_ptr<::goldfish::async::ManagedProcess>>(
                        std::move(process));
            });

    std::thread trigger = TriggerEmulatorExit(launched, emulator_exit_cb, 0);
    EXPECT_EQ(RunLauncher(std::move(avd)), 0);
    trigger.join();

    EXPECT_EQ(crash_reporter.GetAttachedData(android::crashreport::kAnnotationCoreVersion),
              "custom-core-99.0");
    EXPECT_EQ(crash_reporter.GetAttachedData(android::crashreport::kAnnotationAvdSummary),
              "api=37 custom_prepopulated=true");
    EXPECT_THAT(crash_reporter.GetAttachedData(android::crashreport::kAnnotationHostArch),
                testing::Optional(testing::Not(testing::IsEmpty())));
    EXPECT_THAT(crash_reporter.GetAttachedData(android::crashreport::kAnnotationHostEnv),
                testing::Optional(testing::HasSubstr("virt=")));
    EXPECT_EQ(crash_reporter.GetAttachedData(android::crashreport::kAnnotationGpuMode),
              "auto (renderer=lavapipe enabled=true)");
    EXPECT_EQ(crash_reporter.GetAttachedData(android::crashreport::kAnnotationVulkanIcd),
              "lavapipe");
    EXPECT_THAT(crash_reporter.GetAttachedData(android::crashreport::kAnnotationActiveVulkanGpu),
                testing::Optional(testing::HasSubstr("llvmpipe")));
    EXPECT_THAT(crash_reporter.GetAttachedData(android::crashreport::kAnnotationHostGpus),
                testing::Optional(testing::HasSubstr("llvmpipe")));

    EXPECT_EQ(captured_env[android::crashreport::kCrashCoreVersionEnvVar], "custom-core-99.0");
    EXPECT_EQ(captured_env[android::crashreport::kCrashAvdSummaryEnvVar],
              "api=37 custom_prepopulated=true");
    EXPECT_EQ(captured_env[android::crashreport::kCrashGpuModeEnvVar],
              "auto (renderer=lavapipe enabled=true)");
    EXPECT_EQ(captured_env[android::crashreport::kCrashVulkanIcdEnvVar], "lavapipe");
    EXPECT_THAT(captured_env[android::crashreport::kCrashSystemImageBuildEnvVar],
                testing::HasSubstr("sdk=37 build_id=CE2A"));
    EXPECT_THAT(captured_env[android::crashreport::kCrashActiveGpuEnvVar],
                testing::HasSubstr("llvmpipe"));
    EXPECT_THAT(captured_env[android::crashreport::kCrashHostGpusEnvVar],
                testing::HasSubstr("llvmpipe"));

    ASSERT_TRUE(snapshots_at_launch.has_value());
    EXPECT_THAT(*snapshots_at_launch, testing::HasSubstr("enabled="));
    EXPECT_THAT(*snapshots_at_launch, testing::HasSubstr("version="));
    EXPECT_THAT(*snapshots_at_launch, testing::HasSubstr("quickboot="));
}

TEST_F(LauncherTest, UpdatesCrashAnnotationsOnSignalBeforeEmulatorExit) {
    auto avd = CreateMockAvd();
    auto& crash_reporter = android::crashreport::CrashReporter::Get();

    ::goldfish::async::ProcessLauncher::ExitCallback emulator_exit_cb;
    ::goldfish::async::SignalHandlers::Callback launcher_signal_cb;
    absl::Notification launched;
    absl::Notification callback_set;
    MockManagedProcess* mock_process_ptr = nullptr;
    ExpectEmulatorLaunch(launched, emulator_exit_cb, &mock_process_ptr);

    EXPECT_CALL(*mock_signal_handlers, SetCallback(_))
            .WillOnce([&](::goldfish::async::SignalHandlers::Callback signal_cb) {
                launcher_signal_cb = std::move(signal_cb);
                callback_set.Notify();
            });

    std::optional<std::string> phase_after_signal;
    std::optional<std::string> exit_started_after_signal;
    std::thread trigger = TriggerEmulatorScript(
            launched,
            [&]() {
                EXPECT_CALL(*mock_process_ptr, Kill(SIGINT)).Times(1);
                event_loop
                        ->Post([&]() {
                            launcher_signal_cb(SIGINT);
                            phase_after_signal = crash_reporter.GetAttachedData(
                                    android::crashreport::kAnnotationSessionPhase);
                            exit_started_after_signal = crash_reporter.GetAttachedData(
                                    android::crashreport::kAnnotationExitStarted);
                            emulator_exit_cb(0, 0);
                        })
                        .IgnoreError();
            },
            &callback_set);

    EXPECT_EQ(RunLauncher(std::move(avd)), 0);
    trigger.join();

    EXPECT_EQ(phase_after_signal, "EXIT_GENERAL");
    EXPECT_EQ(exit_started_after_signal, "true");
}

TEST_F(LauncherTest, SetsExitCrashAnnotationsOnWindowCloseBeforeEmulatorExits) {
    auto avd = CreateMockAvd();
    opts.no_window = false;
    auto& crash_reporter = android::crashreport::CrashReporter::Get();

    absl::Notification device_hub_launched;
    absl::Notification emulator_launched;
    ::goldfish::async::ProcessLauncher::ExitCallback device_hub_exit_cb;
    ::goldfish::async::ProcessLauncher::ExitCallback emulator_exit_cb;
    MockManagedProcess* mock_emulator_ptr = nullptr;

    EXPECT_CALL(*mock_launcher, Launch(testing::Field(&::goldfish::async::LaunchConfig::exe_path,
                                                      emulator_paths.android_device_hub_binary),
                                       _))
            .WillOnce([&](const ::goldfish::async::LaunchConfig&,
                          ::goldfish::async::ProcessLauncher::ExitCallback exit_cb) {
                device_hub_exit_cb = std::move(exit_cb);
                auto process = std::make_unique<MockManagedProcess>();
                EXPECT_CALL(*process, GetPid()).WillRepeatedly(Return(5678));
                EXPECT_CALL(*process, Kill(_)).Times(0);
                device_hub_launched.Notify();
                return absl::StatusOr<std::unique_ptr<::goldfish::async::ManagedProcess>>(
                        std::move(process));
            });

    ExpectEmulatorLaunch(emulator_launched, emulator_exit_cb, &mock_emulator_ptr);

    std::optional<std::string> phase_during_window_close;
    std::optional<std::string> exit_started_during_window_close;
    std::thread trigger = TriggerEmulatorScript(
            emulator_launched,
            [&]() {
                EXPECT_CALL(*mock_emulator_ptr, Kill(SIGTERM)).WillOnce([&](int) {
                    phase_during_window_close = crash_reporter.GetAttachedData(
                            android::crashreport::kAnnotationSessionPhase);
                    exit_started_during_window_close = crash_reporter.GetAttachedData(
                            android::crashreport::kAnnotationExitStarted);
                    event_loop->Post([&]() { emulator_exit_cb(0, 0); }).IgnoreError();
                });
                event_loop
                        ->Post([&]() {
                            if (device_hub_exit_cb) device_hub_exit_cb(0, 0);
                        })
                        .IgnoreError();
            },
            &device_hub_launched);

    EXPECT_EQ(RunLauncher(std::move(avd)), 0);
    trigger.join();

    EXPECT_EQ(phase_during_window_close, "EXIT_GENERAL");
    EXPECT_EQ(exit_started_during_window_close, "true");
}

TEST_F(LauncherTest, SetsExitCrashAnnotationsOnDeviceHubFailureBeforeEmulatorExits) {
    auto avd = CreateMockAvd();
    opts.no_window = false;
    auto& crash_reporter = android::crashreport::CrashReporter::Get();

    absl::Notification device_hub_launched;
    absl::Notification emulator_launched;
    ::goldfish::async::ProcessLauncher::ExitCallback device_hub_exit_cb;
    ::goldfish::async::ProcessLauncher::ExitCallback emulator_exit_cb;
    MockManagedProcess* mock_emulator_ptr = nullptr;

    EXPECT_CALL(*mock_launcher, Launch(testing::Field(&::goldfish::async::LaunchConfig::exe_path,
                                                      emulator_paths.android_device_hub_binary),
                                       _))
            .WillOnce([&](const ::goldfish::async::LaunchConfig&,
                          ::goldfish::async::ProcessLauncher::ExitCallback exit_cb) {
                device_hub_exit_cb = std::move(exit_cb);
                auto process = std::make_unique<MockManagedProcess>();
                EXPECT_CALL(*process, GetPid()).WillRepeatedly(Return(5678));
                EXPECT_CALL(*process, Kill(_)).Times(0);
                device_hub_launched.Notify();
                return absl::StatusOr<std::unique_ptr<::goldfish::async::ManagedProcess>>(
                        std::move(process));
            });

    ExpectEmulatorLaunch(emulator_launched, emulator_exit_cb, &mock_emulator_ptr);

    std::optional<std::string> phase_during_failure_shutdown;
    std::optional<std::string> exit_started_during_failure_shutdown;
    std::thread trigger = TriggerEmulatorScript(
            emulator_launched,
            [&]() {
                EXPECT_CALL(*mock_emulator_ptr, Kill(SIGTERM)).WillOnce([&](int) {
                    phase_during_failure_shutdown = crash_reporter.GetAttachedData(
                            android::crashreport::kAnnotationSessionPhase);
                    exit_started_during_failure_shutdown = crash_reporter.GetAttachedData(
                            android::crashreport::kAnnotationExitStarted);
                    event_loop->Post([&]() { emulator_exit_cb(0, 0); }).IgnoreError();
                });
                event_loop
                        ->Post([&]() {
                            if (device_hub_exit_cb) device_hub_exit_cb(1, 0);
                        })
                        .IgnoreError();
            },
            &device_hub_launched);

    absl::StatusOr<int> status = RunLauncherStatus(std::move(avd));
    trigger.join();

    EXPECT_FALSE(status.ok());
    EXPECT_EQ(phase_during_failure_shutdown, "EXIT_GENERAL");
    EXPECT_EQ(exit_started_during_failure_shutdown, "true");
}

TEST_F(LauncherTest, HandlesEmulatorExitFailure) {
    auto avd = CreateMockAvd();

    ::goldfish::async::ProcessLauncher::ExitCallback emulator_exit_cb;
    absl::Notification launched;
    ExpectEmulatorLaunch(launched, emulator_exit_cb);

    std::thread trigger = TriggerEmulatorExit(launched, emulator_exit_cb, 1);

    auto reporter = std::make_unique<::goldfish::metrics::MetricsReporter>();
    auto mock_writer = std::make_unique<MockMetricsWriter>();
    int64_t final_crashes = -1;
    EXPECT_CALL(*mock_writer, Write(_))
            .Times(testing::AtLeast(1))
            .WillRepeatedly([&](::goldfish::metrics::MetricsEvent event) {
                if (event.as_event.emulator_details().has_crashes()) {
                    final_crashes = event.as_event.emulator_details().crashes();
                }
            });
    reporter->SetWriter(std::move(mock_writer));

    int status = RunLauncher(std::move(avd), std::move(reporter));

    trigger.join();
    EXPECT_EQ(status, 1);
    EXPECT_EQ(final_crashes, kMetricsCrashesNone);
}

TEST_F(LauncherTest, ForwardsMultipleSignalsToEmulator) {
    auto avd = CreateMockAvd();

    ::goldfish::async::ProcessLauncher::ExitCallback emulator_exit_cb;
    ::goldfish::async::SignalHandlers::Callback launcher_signal_cb;
    absl::Notification launched;
    absl::Notification callback_set;
    MockManagedProcess* mock_process_ptr = nullptr;

    ExpectEmulatorLaunch(launched, emulator_exit_cb, &mock_process_ptr);

    EXPECT_CALL(*mock_signal_handlers, SetCallback(_))
            .WillOnce([&](::goldfish::async::SignalHandlers::Callback signal_cb) {
                launcher_signal_cb = std::move(signal_cb);
                callback_set.Notify();
            });

    std::thread trigger = TriggerEmulatorScript(
            launched,
            [&]() {
                testing::InSequence seq;
                EXPECT_CALL(*mock_process_ptr, Kill(SIGINT)).Times(1);
                EXPECT_CALL(*mock_process_ptr, Kill(SIGKILL)).Times(2);

                event_loop->Post([&]() { launcher_signal_cb(SIGINT); }).IgnoreError();
                event_loop->Post([&]() { launcher_signal_cb(SIGTERM); }).IgnoreError();
                event_loop->Post([&]() { launcher_signal_cb(SIGHUP); }).IgnoreError();
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
                event_loop->Post([&]() { emulator_exit_cb(0, 0); }).IgnoreError();
            },
            &callback_set);

    RunLauncher(std::move(avd));

    trigger.join();
}

TEST_F(LauncherTest, EscalatesToSigkillAfterTimeout) {
    auto avd = CreateMockAvd();
    qemu_shutdown_timeout = absl::Milliseconds(50);

    ::goldfish::async::ProcessLauncher::ExitCallback emulator_exit_cb;
    ::goldfish::async::SignalHandlers::Callback launcher_signal_cb;
    absl::Notification launched;
    absl::Notification callback_set;
    absl::Notification sigkill_sent;
    MockManagedProcess* mock_process_ptr = nullptr;

    ExpectEmulatorLaunch(launched, emulator_exit_cb, &mock_process_ptr);

    EXPECT_CALL(*mock_signal_handlers, SetCallback(_))
            .WillOnce([&](::goldfish::async::SignalHandlers::Callback signal_cb) {
                launcher_signal_cb = std::move(signal_cb);
                callback_set.Notify();
            });

    std::thread trigger = TriggerEmulatorScript(
            launched,
            [&]() {
                testing::InSequence seq;
                EXPECT_CALL(*mock_process_ptr, Kill(SIGTERM)).Times(1);
                EXPECT_CALL(*mock_process_ptr, Kill(SIGKILL)).WillOnce([&]() {
                    sigkill_sent.Notify();
                });

                event_loop->Post([&]() { launcher_signal_cb(SIGTERM); }).IgnoreError();
                sigkill_sent.WaitForNotification();
                event_loop->Post([&]() { emulator_exit_cb(0, SIGKILL); }).IgnoreError();
            },
            &callback_set);

    RunLauncher(std::move(avd));

    trigger.join();
}

TEST_F(LauncherTest, HandlesPortOption) {
    auto avd = CreateMockAvd();
    opts.port = "5562";

    EXPECT_CALL(*mock_socket_factory, CreateServer(_, IsPort(5562), _, _))
            .Times(2)
            .WillRepeatedly(Return(std::make_shared<MockAsyncSocketServer>()));

    absl::Notification launched;
    ::goldfish::async::ProcessLauncher::ExitCallback emulator_exit_cb;
    ExpectEmulatorLaunch(launched, emulator_exit_cb);

    std::thread trigger = TriggerEmulatorExit(launched, emulator_exit_cb);

    RunLauncher(std::move(avd));
    trigger.join();
}

TEST_F(LauncherTest, PortOptionStartsWithOnlyIpv6Loopback) {
    auto avd = CreateMockAvd();
    opts.port = "5562";

    // An IPv6-only host: the IPv4 console fails, IPv6 binds, and the emulator
    // still launches because -port skips the free port search.
    EXPECT_CALL(*mock_socket_factory,
                CreateServer(_, testing::AllOf(IsPort(5562), IsIpv4Endpoint()), _, _))
            .WillOnce(Return(nullptr));
    EXPECT_CALL(*mock_socket_factory,
                CreateServer(_, testing::AllOf(IsPort(5562), testing::Not(IsIpv4Endpoint())), _, _))
            .WillOnce(Return(std::make_shared<MockAsyncSocketServer>()));

    absl::Notification launched;
    ::goldfish::async::ProcessLauncher::ExitCallback emulator_exit_cb;
    ExpectEmulatorLaunch(launched, emulator_exit_cb);

    std::thread trigger = TriggerEmulatorExit(launched, emulator_exit_cb);

    RunLauncher(std::move(avd));
    trigger.join();
}

TEST_F(LauncherTest, HandlesValidPortsOption) {
    auto avd = CreateMockAvd();
    opts.ports = "5560,5561";

    EXPECT_CALL(*mock_socket_factory, CreateServer(_, IsPort(5560), _, _))
            .Times(2)
            .WillRepeatedly(Return(std::make_shared<MockAsyncSocketServer>()));

    absl::Notification launched;
    ::goldfish::async::ProcessLauncher::ExitCallback emulator_exit_cb;

    auto config_matcher = testing::AllOf(
            testing::Field(&::goldfish::async::LaunchConfig::exe_path, ExpectedQemuBinary()),
            testing::Field(
                    &::goldfish::async::LaunchConfig::args,
                    testing::AllOf(testing::Contains(testing::HasSubstr("avdstart")),
                                   testing::Contains(testing::HasSubstr("serial_number=5560")),
                                   testing::Contains(testing::HasSubstr("adb_port=5561")))));

    ExpectEmulatorLaunch(launched, emulator_exit_cb, nullptr, config_matcher);

    std::thread trigger = TriggerEmulatorExit(launched, emulator_exit_cb);

    RunLauncher(std::move(avd));

    trigger.join();
}

TEST_F(LauncherTest, HuntsForFreePort) {
    auto avd = CreateMockAvd();

    // Mock port 5554 and 5556 as busy, 5558 as free.
    EXPECT_CALL(*mock_socket_factory, CreateServer(_, IsPort(5554), _, _))
            .WillOnce(Return(nullptr));
    EXPECT_CALL(*mock_socket_factory, CreateServer(_, IsPort(5556), _, _))
            .WillOnce(Return(nullptr));
    EXPECT_CALL(*mock_socket_factory, CreateServer(_, IsPort(5558), _, _))
            .Times(2)
            .WillRepeatedly(Return(std::make_shared<MockAsyncSocketServer>()));

    absl::Notification launched;
    ::goldfish::async::ProcessLauncher::ExitCallback emulator_exit_cb;

    auto config_matcher = testing::AllOf(
            testing::Field(&::goldfish::async::LaunchConfig::exe_path, ExpectedQemuBinary()),
            testing::Field(
                    &::goldfish::async::LaunchConfig::args,
                    testing::AllOf(testing::Contains(testing::HasSubstr("avdstart")),
                                   testing::Contains(testing::HasSubstr("serial_number=5558")))));

    ExpectEmulatorLaunch(launched, emulator_exit_cb, nullptr, config_matcher);

    std::thread trigger = TriggerEmulatorExit(launched, emulator_exit_cb);

    RunLauncher(std::move(avd));

    trigger.join();
}

TEST_F(LauncherTest, HuntsForFreePortWithCustomPortsSearchRange) {
    auto avd = CreateMockAvd();
    opts.ports_search_range = const_cast<char*>("5558,5585");

    // Ports below range start (e.g. 5554, 5556) must not be probed.
    EXPECT_CALL(*mock_socket_factory, CreateServer(_, IsPort(5554), _, _)).Times(0);
    EXPECT_CALL(*mock_socket_factory, CreateServer(_, IsPort(5556), _, _)).Times(0);
    EXPECT_CALL(*mock_socket_factory, CreateServer(_, IsPort(5558), _, _))
            .Times(2)
            .WillRepeatedly(Return(std::make_shared<MockAsyncSocketServer>()));

    absl::Notification launched;
    ::goldfish::async::ProcessLauncher::ExitCallback emulator_exit_cb;

    auto config_matcher = testing::AllOf(
            testing::Field(&::goldfish::async::LaunchConfig::exe_path, ExpectedQemuBinary()),
            testing::Field(
                    &::goldfish::async::LaunchConfig::args,
                    testing::AllOf(testing::Contains(testing::HasSubstr("avdstart")),
                                   testing::Contains(testing::HasSubstr("serial_number=5558")),
                                   testing::Contains(testing::HasSubstr("adb_port=5559")))));

    ExpectEmulatorLaunch(launched, emulator_exit_cb, nullptr, config_matcher);

    std::thread trigger = TriggerEmulatorExit(launched, emulator_exit_cb);

    RunLauncher(std::move(avd));
    trigger.join();
}

TEST_F(LauncherTest, HuntsForFreePortSkipsBusyPortsInCustomRange) {
    auto avd = CreateMockAvd();
    opts.ports_search_range = const_cast<char*>("5600,5605");

    EXPECT_CALL(*mock_socket_factory, CreateServer(_, IsPort(5554), _, _)).Times(0);
    EXPECT_CALL(*mock_socket_factory, CreateServer(_, IsPort(5600), _, _))
            .WillOnce(Return(nullptr));
    EXPECT_CALL(*mock_socket_factory, CreateServer(_, IsPort(5602), _, _))
            .WillOnce(Return(nullptr));
    EXPECT_CALL(*mock_socket_factory, CreateServer(_, IsPort(5604), _, _))
            .Times(2)
            .WillRepeatedly(Return(std::make_shared<MockAsyncSocketServer>()));

    absl::Notification launched;
    ::goldfish::async::ProcessLauncher::ExitCallback emulator_exit_cb;

    auto config_matcher = testing::AllOf(
            testing::Field(&::goldfish::async::LaunchConfig::exe_path, ExpectedQemuBinary()),
            testing::Field(
                    &::goldfish::async::LaunchConfig::args,
                    testing::AllOf(testing::Contains(testing::HasSubstr("avdstart")),
                                   testing::Contains(testing::HasSubstr("serial_number=5604")),
                                   testing::Contains(testing::HasSubstr("adb_port=5605")))));

    ExpectEmulatorLaunch(launched, emulator_exit_cb, nullptr, config_matcher);

    std::thread trigger = TriggerEmulatorExit(launched, emulator_exit_cb);

    RunLauncher(std::move(avd));
    trigger.join();
}

TEST_F(LauncherTest, ReturnsUnavailableWhenDefaultPortsSearchRangeIsExhausted) {
    auto avd = CreateMockAvd();

    // Default range is [5554, 5585): probes even ports 5554..5584, never 5586.
    for (int port = 5554; port < 5585; port += 2) {
        EXPECT_CALL(*mock_socket_factory, CreateServer(_, IsPort(port), _, _))
                .WillOnce(Return(nullptr));
    }
    EXPECT_CALL(*mock_socket_factory, CreateServer(_, IsPort(5586), _, _)).Times(0);
    EXPECT_CALL(*mock_launcher, Launch(_, _)).Times(0);

    absl::StatusOr<int> status = RunLauncherStatus(std::move(avd));
    EXPECT_THAT(status, absl_testing::StatusIs(absl::StatusCode::kUnavailable,
                                               testing::AllOf(testing::HasSubstr("(5554-5584)"),
                                                              testing::HasSubstr("[5554, 5585)"))));
}

TEST_F(LauncherTest, ReturnsUnavailableWhenCustomPortsSearchRangeIsExhausted) {
    auto avd = CreateMockAvd();
    opts.ports_search_range = const_cast<char*>("5558,5562");

    // Loop checks port < ports_range.end (5558 and 5560); 5562 must not be probed.
    EXPECT_CALL(*mock_socket_factory, CreateServer(_, IsPort(5558), _, _))
            .WillOnce(Return(nullptr));
    EXPECT_CALL(*mock_socket_factory, CreateServer(_, IsPort(5560), _, _))
            .WillOnce(Return(nullptr));
    EXPECT_CALL(*mock_socket_factory, CreateServer(_, IsPort(5562), _, _)).Times(0);
    EXPECT_CALL(*mock_launcher, Launch(_, _)).Times(0);

    absl::StatusOr<int> status = RunLauncherStatus(std::move(avd));
    EXPECT_THAT(status, absl_testing::StatusIs(absl::StatusCode::kUnavailable,
                                               testing::AllOf(testing::HasSubstr("(5558-5560)"),
                                                              testing::HasSubstr("[5558, 5562)"))));
}

TEST_F(LauncherTest, ReturnsUnavailableAtUpperTcpPortBoundary) {
    auto avd = CreateMockAvd();
    opts.ports_search_range = const_cast<char*>("65534,65535");

    EXPECT_CALL(*mock_socket_factory, CreateServer(_, IsPort(65534), _, _))
            .WillOnce(Return(nullptr));
    EXPECT_CALL(*mock_launcher, Launch(_, _)).Times(0);

    absl::StatusOr<int> status = RunLauncherStatus(std::move(avd));
    EXPECT_THAT(status,
                absl_testing::StatusIs(absl::StatusCode::kUnavailable,
                                       testing::AllOf(testing::HasSubstr("(65534)"),
                                                      testing::HasSubstr("[65534, 65535)"))));
}

TEST_F(LauncherTest, ReturnsUnavailableAtLowerTcpPortBoundary) {
    auto avd = CreateMockAvd();
    opts.ports_search_range = const_cast<char*>("1,2");

    EXPECT_CALL(*mock_socket_factory, CreateServer(_, IsPort(1), _, _)).WillOnce(Return(nullptr));
    EXPECT_CALL(*mock_socket_factory, CreateServer(_, IsPort(3), _, _)).Times(0);
    EXPECT_CALL(*mock_launcher, Launch(_, _)).Times(0);

    absl::StatusOr<int> status = RunLauncherStatus(std::move(avd));
    EXPECT_THAT(status, absl_testing::StatusIs(absl::StatusCode::kUnavailable,
                                               testing::AllOf(testing::HasSubstr("(1)"),
                                                              testing::HasSubstr("[1, 2)"))));
}

TEST_F(LauncherTest, HuntsForFreePortWithOddStartStepsByTwo) {
    auto avd = CreateMockAvd();
    opts.ports_search_range = const_cast<char*>("5555,5558");

    EXPECT_CALL(*mock_socket_factory, CreateServer(_, IsPort(5555), _, _))
            .WillOnce(Return(nullptr));
    EXPECT_CALL(*mock_socket_factory, CreateServer(_, IsPort(5557), _, _))
            .WillOnce(Return(nullptr));
    EXPECT_CALL(*mock_socket_factory, CreateServer(_, IsPort(5559), _, _)).Times(0);
    EXPECT_CALL(*mock_launcher, Launch(_, _)).Times(0);

    absl::StatusOr<int> status = RunLauncherStatus(std::move(avd));
    EXPECT_THAT(status, absl_testing::StatusIs(absl::StatusCode::kUnavailable,
                                               testing::AllOf(testing::HasSubstr("(5555-5557)"),
                                                              testing::HasSubstr("[5555, 5558)"))));
}

TEST_F(LauncherTest, HuntsForFreePortAtUpperTcpPortBoundary) {
    auto avd = CreateMockAvd();
    opts.ports_search_range = const_cast<char*>("65534,65535");
    // Avoid default gRPC port derivation (serial_number + 3000 = 68534 > 65535).
    opts.no_grpc = 1;

    EXPECT_CALL(*mock_socket_factory, CreateServer(_, IsPort(65534), _, _))
            .Times(2)
            .WillRepeatedly(Return(std::make_shared<MockAsyncSocketServer>()));

    absl::Notification launched;
    ::goldfish::async::ProcessLauncher::ExitCallback emulator_exit_cb;

    auto config_matcher = testing::AllOf(
            testing::Field(&::goldfish::async::LaunchConfig::exe_path, ExpectedQemuBinary()),
            testing::Field(
                    &::goldfish::async::LaunchConfig::args,
                    testing::AllOf(testing::Contains(testing::HasSubstr("avdstart")),
                                   testing::Contains(testing::HasSubstr("serial_number=65534")),
                                   testing::Contains(testing::HasSubstr("adb_port=65535")))));

    ExpectEmulatorLaunch(launched, emulator_exit_cb, nullptr, config_matcher);

    std::thread trigger = TriggerEmulatorExit(launched, emulator_exit_cb);

    RunLauncher(std::move(avd));
    trigger.join();
}

TEST_F(LauncherTest, ExplicitPortOptionTakesPrecedenceOverPortsSearchRange) {
    auto avd = CreateMockAvd();
    opts.port = const_cast<char*>("5562");
    opts.ports_search_range = const_cast<char*>("5600,5610");

    EXPECT_CALL(*mock_socket_factory, CreateServer(_, IsPort(5600), _, _)).Times(0);
    EXPECT_CALL(*mock_socket_factory, CreateServer(_, IsPort(5562), _, _))
            .Times(2)
            .WillRepeatedly(Return(std::make_shared<MockAsyncSocketServer>()));

    absl::Notification launched;
    ::goldfish::async::ProcessLauncher::ExitCallback emulator_exit_cb;

    auto config_matcher = testing::AllOf(
            testing::Field(&::goldfish::async::LaunchConfig::exe_path, ExpectedQemuBinary()),
            testing::Field(
                    &::goldfish::async::LaunchConfig::args,
                    testing::AllOf(testing::Contains(testing::HasSubstr("avdstart")),
                                   testing::Contains(testing::HasSubstr("serial_number=5562")),
                                   testing::Contains(testing::HasSubstr("adb_port=5563")))));

    ExpectEmulatorLaunch(launched, emulator_exit_cb, nullptr, config_matcher);

    std::thread trigger = TriggerEmulatorExit(launched, emulator_exit_cb);

    RunLauncher(std::move(avd));
    trigger.join();
}

struct InvalidPortsSearchRangeCase {
    std::string name;
    const char* ports_search_range;
    std::string expected_message_substr;
};

class InvalidPortsSearchRangeTest
        : public LauncherTest,
          public testing::WithParamInterface<InvalidPortsSearchRangeCase> {};

TEST_P(InvalidPortsSearchRangeTest, ReturnsInvalidArgumentWithoutProbingPorts) {
    const auto& tc = GetParam();
    auto avd = CreateMockAvd();
    opts.ports_search_range = const_cast<char*>(tc.ports_search_range);

    EXPECT_CALL(*mock_socket_factory, CreateServer(_, _, _, _)).Times(0);
    EXPECT_CALL(*mock_launcher, Launch(_, _)).Times(0);

    absl::StatusOr<int> status = RunLauncherStatus(std::move(avd));
    EXPECT_THAT(status, absl_testing::StatusIs(absl::StatusCode::kInvalidArgument,
                                               testing::HasSubstr(tc.expected_message_substr)));
}

INSTANTIATE_TEST_SUITE_P(
        PortsSearchRangeValidation, InvalidPortsSearchRangeTest,
        testing::Values(
                InvalidPortsSearchRangeCase{"Empty", "", "<start>,<end>"},
                InvalidPortsSearchRangeCase{"MissingEnd", "5558", "<start>,<end>"},
                InvalidPortsSearchRangeCase{"TooManyValues", "5558,5585,5590", "<start>,<end>"},
                InvalidPortsSearchRangeCase{"EmptyStart", ",5585", "start port"},
                InvalidPortsSearchRangeCase{"EmptyEnd", "5558,", "end port"},
                InvalidPortsSearchRangeCase{"NonNumericStart", "not-a-port,5585", "start port"},
                InvalidPortsSearchRangeCase{"StartOverflow", "99999999999,5585", "start port"},
                InvalidPortsSearchRangeCase{"NonNumericEnd", "5554,not-a-port", "end port"},
                InvalidPortsSearchRangeCase{"BracketSyntax", "[5558, 5585)", "start port"},
                InvalidPortsSearchRangeCase{"StartZero", "0,5585", "start value"},
                InvalidPortsSearchRangeCase{"StartNegative", "-5,5585", "start value"},
                InvalidPortsSearchRangeCase{"StartAtMaxTcpPort", "65535,65535", "start value"},
                InvalidPortsSearchRangeCase{"StartAboveMax", "65536,65535", "start value"},
                InvalidPortsSearchRangeCase{"EndZero", "5554,0", "end value"},
                InvalidPortsSearchRangeCase{"EndAtMinTcpPort", "1,1", "end value"},
                InvalidPortsSearchRangeCase{"EndAboveMax", "5554,65536", "end value"},
                InvalidPortsSearchRangeCase{"StartEqualsEnd", "5560,5560", "must be less than"},
                InvalidPortsSearchRangeCase{"StartGreaterThanEnd", "5585,5554",
                                            "must be less than"}),
        [](const testing::TestParamInfo<InvalidPortsSearchRangeCase>& info) {
            return info.param.name;
        });

TEST_F(LauncherTest, RespectsNoSnapshotUpdateTimeFlag) {
    opts.no_snapshot_update_time = true;
    auto avd = CreateMockAvd();

    EXPECT_CALL(*mock_socket_factory, CreateServer(_, IsPort(5554), _, _))
            .Times(2)
            .WillRepeatedly(Return(std::make_shared<MockAsyncSocketServer>()));

    absl::Notification launched;
    ::goldfish::async::ProcessLauncher::ExitCallback emulator_exit_cb;

    auto config_matcher = testing::AllOf(
            testing::Field(&::goldfish::async::LaunchConfig::exe_path, ExpectedQemuBinary()),
            testing::Field(&::goldfish::async::LaunchConfig::args,
                           testing::AllOf(testing::Contains(testing::HasSubstr("avdstart")),
                                          testing::Contains(testing::HasSubstr(
                                                  "snapshot_update_time=false")))));

    ExpectEmulatorLaunch(launched, emulator_exit_cb, nullptr, config_matcher);

    std::thread trigger = TriggerEmulatorExit(launched, emulator_exit_cb);

    RunLauncher(std::move(avd));

    trigger.join();
}

TEST_F(LauncherTest, EscapesCommasInLogcatOutputAndAvdName) {
    char logcat_output[] = "/tmp/log,cat.txt";
    opts.logcat_output = logcat_output;
    auto avd = CreateMockAvd();
    EXPECT_CALL(*avd, Name()).WillRepeatedly(Return("test,avd"));

    EXPECT_CALL(*mock_socket_factory, CreateServer(_, IsPort(5554), _, _))
            .Times(2)
            .WillRepeatedly(Return(std::make_shared<MockAsyncSocketServer>()));

    absl::Notification launched;
    ::goldfish::async::ProcessLauncher::ExitCallback emulator_exit_cb;

    auto config_matcher = testing::AllOf(
            testing::Field(&::goldfish::async::LaunchConfig::exe_path, ExpectedQemuBinary()),
            testing::Field(
                    &::goldfish::async::LaunchConfig::args,
                    testing::AllOf(testing::Contains("test,,avd,debug-threads=on"),
                                   testing::Contains("file,id=forhvc1,path=/tmp/log,,cat.txt"))));

    ExpectEmulatorLaunch(launched, emulator_exit_cb, nullptr, config_matcher);

    std::thread trigger = TriggerEmulatorExit(launched, emulator_exit_cb);

    RunLauncher(std::move(avd));

    trigger.join();
}

TEST_F(LauncherTest, LogcatOutputAllowedOnEngBuild) {
    char logcat_output[] = "/tmp/eng_logcat.txt";
    opts.logcat_output = logcat_output;
    auto avd = CreateMockAvd();
    EXPECT_CALL(*avd, BuildType()).WillRepeatedly(Return("eng"));

    EmulatorPorts ports{.serial_number = 5554, .adb_port = 5555};
    ChardevEndpoints chardev_endpoints;
    LaunchQemu emulator{EmulatorConfig{ports,
                                       chardev_endpoints,
                                       {},
                                       user_paths,
                                       emulator_paths,
                                       *avd,
                                       opts,
                                       feature_flags,
                                       gpu_selection,
                                       std::nullopt,
                                       {}}};

    absl::ScopedMockLog mock_log(absl::MockLogDefault::kIgnoreUnexpected);
    EXPECT_CALL(mock_log, Log(absl::LogSeverity::kError, _, testing::HasSubstr("-logcat-output")))
            .Times(0);
    mock_log.StartCapturingLogs();

    auto launch_config = emulator.launch_config();
    mock_log.StopCapturingLogs();

    ASSERT_TRUE(launch_config.ok()) << launch_config.status();
    EXPECT_THAT(launch_config->args, testing::Contains("file,id=forhvc1,path=/tmp/eng_logcat.txt"));
    EXPECT_THAT(launch_config->args, testing::Not(testing::Contains("null,id=forhvc1")));
}

TEST_F(LauncherTest, LogcatOutputLogsErrorAndSkipsFileChardevOnUserBuild) {
    char logcat_output[] = "/tmp/user_logcat.txt";
    opts.logcat_output = logcat_output;
    auto avd = CreateMockAvd();
    EXPECT_CALL(*avd, BuildType()).WillRepeatedly(Return("user"));

    EmulatorPorts ports{.serial_number = 5554, .adb_port = 5555};
    ChardevEndpoints chardev_endpoints;
    LaunchQemu emulator{EmulatorConfig{ports,
                                       chardev_endpoints,
                                       {},
                                       user_paths,
                                       emulator_paths,
                                       *avd,
                                       opts,
                                       feature_flags,
                                       gpu_selection,
                                       std::nullopt,
                                       {}}};

    absl::ScopedMockLog mock_log(absl::MockLogDefault::kIgnoreUnexpected);
    EXPECT_CALL(mock_log, Log(absl::LogSeverity::kError, _,
                              testing::AllOf(testing::HasSubstr("-logcat-output"),
                                             testing::HasSubstr("'user' system image"),
                                             testing::HasSubstr("'userdebug' and 'eng'"),
                                             testing::HasSubstr("adb logcat"))))
            .Times(1);
    mock_log.StartCapturingLogs();

    auto launch_config = emulator.launch_config();
    mock_log.StopCapturingLogs();

    ASSERT_TRUE(launch_config.ok()) << launch_config.status();
    EXPECT_THAT(launch_config->args, testing::Contains("null,id=forhvc1"));
    EXPECT_THAT(launch_config->args,
                testing::Not(testing::Contains(testing::HasSubstr("file,id=forhvc1"))));
}

TEST_F(LauncherTest, LegacyApiRoutesLogcatOutputThroughAvdstartInsteadOfVirtconsole) {
    const CpuAccelerator prev_accel = GetCurrentCpuAccelerator();
    const AndroidCpuAcceleration prev_code = GetCurrentCpuAcceleratorStatusCode();
    const std::string prev_status = GetCurrentCpuAcceleratorStatus();
    const absl::Cleanup restore_accel = [prev_accel, prev_code, prev_status]() {
        if (prev_accel == CPU_ACCELERATOR_NONE) {
            SetCurrentCpuAcceleratorForTesting(prev_accel, prev_code, prev_status.c_str());
        }
    };
    if (prev_accel == CPU_ACCELERATOR_NONE) {
        SetCurrentCpuAcceleratorForTesting(CPU_ACCELERATOR_KVM, ANDROID_CPU_ACCELERATION_READY, "");
    }

    char logcat_output[] = "/tmp/legacy,logcat.txt";
    opts.logcat_output = logcat_output;
    auto avd = CreateMockAvd();
    EXPECT_CALL(*avd, ApiLevel()).WillRepeatedly(Return(30));
    EXPECT_CALL(*avd, BuildType()).WillRepeatedly(Return("userdebug"));

    EmulatorPorts ports{.serial_number = 5554, .adb_port = 5555};
    ChardevEndpoints chardev_endpoints;
    LaunchQemu emulator{EmulatorConfig{ports,
                                       chardev_endpoints,
                                       {},
                                       user_paths,
                                       emulator_paths,
                                       *avd,
                                       opts,
                                       feature_flags,
                                       gpu_selection,
                                       std::nullopt,
                                       {}}};

    auto launch_config = emulator.launch_config();
    ASSERT_TRUE(launch_config.ok()) << launch_config.status();
    EXPECT_THAT(launch_config->args, testing::Contains("null,id=forhvc1"));
    EXPECT_THAT(launch_config->args,
                testing::Not(testing::Contains(testing::HasSubstr("file,id=forhvc1"))));
    EXPECT_THAT(launch_config->args,
                testing::Contains(testing::AllOf(
                        testing::StartsWith("avdstart,"),
                        testing::HasSubstr(",logcat_output=/tmp/legacy,,logcat.txt,"))));
}

TEST_F(LauncherTest, LegacyApiUserBuildLogsErrorAndOmitsAvdstartLogcatOutput) {
    const CpuAccelerator prev_accel = GetCurrentCpuAccelerator();
    const AndroidCpuAcceleration prev_code = GetCurrentCpuAcceleratorStatusCode();
    const std::string prev_status = GetCurrentCpuAcceleratorStatus();
    const absl::Cleanup restore_accel = [prev_accel, prev_code, prev_status]() {
        if (prev_accel == CPU_ACCELERATOR_NONE) {
            SetCurrentCpuAcceleratorForTesting(prev_accel, prev_code, prev_status.c_str());
        }
    };
    if (prev_accel == CPU_ACCELERATOR_NONE) {
        SetCurrentCpuAcceleratorForTesting(CPU_ACCELERATOR_KVM, ANDROID_CPU_ACCELERATION_READY, "");
    }

    char logcat_output[] = "/tmp/legacy_user_logcat.txt";
    opts.logcat_output = logcat_output;
    auto avd = CreateMockAvd();
    EXPECT_CALL(*avd, ApiLevel()).WillRepeatedly(Return(29));
    EXPECT_CALL(*avd, BuildType()).WillRepeatedly(Return("user"));

    EmulatorPorts ports{.serial_number = 5554, .adb_port = 5555};
    ChardevEndpoints chardev_endpoints;
    LaunchQemu emulator{EmulatorConfig{ports,
                                       chardev_endpoints,
                                       {},
                                       user_paths,
                                       emulator_paths,
                                       *avd,
                                       opts,
                                       feature_flags,
                                       gpu_selection,
                                       std::nullopt,
                                       {}}};

    absl::ScopedMockLog mock_log(absl::MockLogDefault::kIgnoreUnexpected);
    EXPECT_CALL(mock_log, Log(absl::LogSeverity::kError, _,
                              testing::AllOf(testing::HasSubstr("-logcat-output"),
                                             testing::HasSubstr("'user' system image"),
                                             testing::HasSubstr("'userdebug' and 'eng'"),
                                             testing::HasSubstr("adb logcat"))))
            .Times(1);
    mock_log.StartCapturingLogs();

    auto launch_config = emulator.launch_config();
    mock_log.StopCapturingLogs();

    ASSERT_TRUE(launch_config.ok()) << launch_config.status();
    EXPECT_THAT(launch_config->args, testing::Contains("null,id=forhvc1"));
    EXPECT_THAT(launch_config->args,
                testing::Not(testing::Contains(testing::HasSubstr("file,id=forhvc1"))));
    EXPECT_THAT(launch_config->args,
                testing::Not(testing::Contains(testing::HasSubstr("logcat_output="))));
}

TEST_F(LauncherTest, ShutsDownDirectlyWhenNoEmulatorProcess) {
    auto avd = CreateMockAvd();

    ::goldfish::async::SignalHandlers::Callback launcher_signal_cb;
    absl::Notification callback_set;
    EXPECT_CALL(*mock_signal_handlers, SetCallback(_))
            .WillOnce([&](::goldfish::async::SignalHandlers::Callback signal_cb) {
                launcher_signal_cb = std::move(signal_cb);
                callback_set.Notify();
            });

    EXPECT_CALL(*mock_signal_handlers, close()).Times(1);

    // Ensure emulator is NEVER launched.
    EXPECT_CALL(*mock_launcher, Launch(_, _)).Times(0);

    absl::Notification port_hunt_blocked;
    absl::Notification port_hunt_can_continue;
    EXPECT_CALL(*mock_socket_factory, CreateServer(_, IsPort(5554), _, _))
            .WillOnce([&](auto, auto, auto, auto) {
                port_hunt_blocked.Notify();
                port_hunt_can_continue.WaitForNotification();
                return std::make_shared<MockAsyncSocketServer>();
            })
            .WillOnce(Return(std::make_shared<MockAsyncSocketServer>()));

    std::thread trigger = TriggerEmulatorScript(callback_set, [&]() {
        port_hunt_blocked.WaitForNotification();
        // Signal tasks are posted while port hunt is blocked.
        // They will be queued on the event loop and run after the current init task.
        event_loop->Post([&]() { launcher_signal_cb(SIGINT); }).IgnoreError();
        event_loop->Post([&]() { launcher_signal_cb(SIGTERM); }).IgnoreError();
        // Now let port hunt continue.
        port_hunt_can_continue.Notify();
    });

    int status = RunLauncher(std::move(avd));
    trigger.join();
    EXPECT_EQ(status, 0);
}

TEST_F(LauncherTest, NonSignalledEmulatorExitKillsDeviceHubAndIgnoresSubsequentSignals) {
    auto avd = CreateMockAvd();
    opts.no_window = false;

    absl::Notification device_hub_launched;
    absl::Notification emulator_launched;
    absl::Notification callback_set;
    ::goldfish::async::ProcessLauncher::ExitCallback emulator_exit_cb;
    ::goldfish::async::SignalHandlers::Callback launcher_signal_cb;
    MockManagedProcess* mock_emulator_ptr = nullptr;

    EXPECT_CALL(*mock_signal_handlers, SetCallback(_))
            .WillOnce([&](::goldfish::async::SignalHandlers::Callback signal_cb) {
                launcher_signal_cb = std::move(signal_cb);
                callback_set.Notify();
            });
    EXPECT_CALL(*mock_signal_handlers, close()).Times(1);

    EXPECT_CALL(*mock_launcher, Launch(testing::Field(&::goldfish::async::LaunchConfig::exe_path,
                                                      emulator_paths.android_device_hub_binary),
                                       _))
            .WillOnce([&](const ::goldfish::async::LaunchConfig&,
                          ::goldfish::async::ProcessLauncher::ExitCallback) {
                auto process = std::make_unique<MockManagedProcess>();
                MockManagedProcess* process_ptr = process.get();
                EXPECT_CALL(*process_ptr, GetPid()).WillRepeatedly(Return(5678));
                EXPECT_CALL(*process_ptr, Kill(SIGTERM)).Times(1);
                device_hub_launched.Notify();
                return absl::StatusOr<std::unique_ptr<::goldfish::async::ManagedProcess>>(
                        std::move(process));
            });

    ExpectEmulatorLaunch(emulator_launched, emulator_exit_cb, &mock_emulator_ptr);

    std::thread trigger = TriggerEmulatorScript(
            emulator_launched,
            [&]() {
                callback_set.WaitForNotification();
                EXPECT_CALL(*mock_emulator_ptr, Kill(_)).Times(0);

                // Simulate QEMU exiting on its own without any prior signal, followed by signals
                // arriving while the launcher is shutting down.
                event_loop
                        ->Post([&]() {
                            emulator_exit_cb(0, 0);
                            launcher_signal_cb(SIGINT);
                            launcher_signal_cb(SIGTERM);
                        })
                        .IgnoreError();
            },
            &device_hub_launched);

    int status = RunLauncher(std::move(avd));
    trigger.join();
    EXPECT_EQ(status, 0);
}

TEST_F(LauncherTest, CancelsShutdownTimeoutWhenEmulatorExitsPromptly) {
    auto avd = CreateMockAvd();
    qemu_shutdown_timeout = absl::Milliseconds(50);

    ::goldfish::async::ProcessLauncher::ExitCallback emulator_exit_cb;
    ::goldfish::async::SignalHandlers::Callback launcher_signal_cb;
    absl::Notification launched;
    absl::Notification callback_set;
    MockManagedProcess* mock_process_ptr = nullptr;

    ExpectEmulatorLaunch(launched, emulator_exit_cb, &mock_process_ptr);

    EXPECT_CALL(*mock_signal_handlers, SetCallback(_))
            .WillOnce([&](::goldfish::async::SignalHandlers::Callback signal_cb) {
                launcher_signal_cb = std::move(signal_cb);
                callback_set.Notify();
            });

    std::thread trigger = TriggerEmulatorScript(
            launched,
            [&]() {
                EXPECT_CALL(*mock_process_ptr, Kill(SIGINT)).Times(1);
                EXPECT_CALL(*mock_process_ptr, Kill(SIGKILL)).Times(0);

                event_loop
                        ->Post([&]() {
                            launcher_signal_cb(SIGINT);
                            emulator_exit_cb(0, 0);
                        })
                        .IgnoreError();
            },
            &callback_set);

    int status = RunLauncher(std::move(avd));
    trigger.join();
    EXPECT_EQ(status, 0);
}

TEST_F(LauncherTest, ReturnsErrorStatusWhenPortIsBusy) {
    auto avd = CreateMockAvd();
    opts.port = "5562";

    // -port tries both loopback families before giving up.
    EXPECT_CALL(*mock_socket_factory, CreateServer(_, IsPort(5562), _, _))
            .Times(2)
            .WillRepeatedly(Return(nullptr));
    EXPECT_CALL(*mock_launcher, Launch(_, _)).Times(0);

    absl::StatusOr<int> status = RunLauncherStatus(std::move(avd));
    EXPECT_FALSE(status.ok());
}

TEST_F(LauncherTest, ReturnsErrorStatusWhenEmulatorLaunchFails) {
    auto avd = CreateMockAvd();

    EXPECT_CALL(*mock_launcher, Launch(testing::Field(&::goldfish::async::LaunchConfig::exe_path,
                                                      ExpectedQemuBinary()),
                                       _))
            .WillOnce(Return(absl::InternalError("failed to launch qemu")));

    absl::StatusOr<int> status = RunLauncherStatus(std::move(avd));
    EXPECT_FALSE(status.ok());
    EXPECT_EQ(status.status().code(), absl::StatusCode::kInternal);
}

TEST_F(LauncherTest, DefaultConfigUsesNetsimModem) {
    auto avd = CreateMockAvd();
    opts.no_netsim = false;
    opts.no_netsim_modem = false;
    EmulatorPorts ports{.serial_number = 5554, .adb_port = 5555};
    ChardevEndpoints chardev_endpoints{.netsim_grpc = "localhost:1234"};
    LaunchQemu emulator{EmulatorConfig{ports,
                                       chardev_endpoints,
                                       {},
                                       user_paths,
                                       emulator_paths,
                                       *avd,
                                       opts,
                                       feature_flags,
                                       gpu_selection,
                                       std::nullopt,
                                       {}}};

    auto launch_config = emulator.launch_config();
    ASSERT_TRUE(launch_config.ok()) << launch_config.status();
    EXPECT_THAT(launch_config->args, testing::Contains("netsim-cellular,id=modem"));
    EXPECT_THAT(launch_config->args, testing::Contains("netsim-netdev,id=eth0,mode=cellular"));
    EXPECT_THAT(launch_config->args,
                testing::Contains(testing::AllOf(testing::StartsWith("grpc,"),
                                                 testing::HasSubstr("netsim_modem=true"))));
    EXPECT_THAT(launch_config->args,
                testing::Not(testing::Contains(testing::HasSubstr("socket,id=modem"))));
}

TEST_F(LauncherTest, WifiDeviceAttachedOnlyWhenVirtioWifiEnabled) {
    using S = android_studio::EmulatorFeatureFlagState;
    const auto build_args = [&](int api_level, bool virtio_wifi, bool wifi, bool no_wifi) {
        auto avd = CreateMockAvd();
        EXPECT_CALL(*avd, ApiLevel()).WillRepeatedly(Return(api_level));
        opts.no_netsim = false;
        opts.no_wifi = no_wifi;
        FeatureFlags flags = feature_flags;
        flags.SetEnabledOverride(S::VIRTIO_WIFI, virtio_wifi);
        flags.SetEnabledOverride(S::WIFI, wifi);
        EmulatorPorts ports{.serial_number = 5554, .adb_port = 5555};
        ChardevEndpoints chardev_endpoints{.netsim_grpc = "localhost:1234"};
        LaunchQemu emulator{EmulatorConfig{ports,
                                           chardev_endpoints,
                                           {},
                                           user_paths,
                                           emulator_paths,
                                           *avd,
                                           opts,
                                           flags,
                                           gpu_selection,
                                           std::nullopt,
                                           {}}};
        auto launch_config = emulator.launch_config();
        EXPECT_TRUE(launch_config.ok()) << launch_config.status();
        return launch_config.ok() ? launch_config->args : std::vector<std::string>{};
    };

    // API 30 with VirtioWifi=on attaches virtio-wifi-pci.
    EXPECT_THAT(build_args(/*api_level=*/30, /*virtio_wifi=*/true, /*wifi=*/true,
                           /*no_wifi=*/false),
                testing::Contains(testing::HasSubstr("virtio-wifi-pci")));

    // API 30 without VirtioWifi (Play Store / default) omits virtio-wifi-pci.
    EXPECT_THAT(build_args(/*api_level=*/30, /*virtio_wifi=*/false, /*wifi=*/true,
                           /*no_wifi=*/false),
                testing::Not(testing::Contains(testing::HasSubstr("virtio-wifi-pci"))));

    // -no-wifi omits virtio-wifi-pci even when VirtioWifi=on.
    EXPECT_THAT(build_args(/*api_level=*/31, /*virtio_wifi=*/true, /*wifi=*/false,
                           /*no_wifi=*/true),
                testing::Not(testing::Contains(testing::HasSubstr("virtio-wifi-pci"))));
}

TEST_F(LauncherTest, AllowSnapshotMigrationPinsQemuPassthroughCpu) {
    struct Case {
        const char* qemu;
        const char* expected_cpu;
        std::vector<std::string> expected_passthrough;
    };
    const std::vector<Case> cases = {
        {"-L /custom/share/qemu -cpu Haswell-noTSX,-pcid -smp cores=2",
         "Haswell-noTSX,-pcid",
         {"-L", "/custom/share/qemu", "-smp", "cores=2"}},
        {"-cpu Haswell -smp 2 -cpu android64-xts", "Haswell", {"-smp", "2"}},
    };
    for (const auto& c : cases) {
        SCOPED_TRACE(c.qemu);
        auto avd = CreateMockAvd();
        opts.qemu = const_cast<char*>(c.qemu);
        feature_flags.SetEnabledOverride(
                android_studio::EmulatorFeatureFlagState::ALLOW_SNAPSHOT_MIGRATION, true);
        EmulatorPorts ports{.serial_number = 5554, .adb_port = 5555};
        ChardevEndpoints chardev_endpoints;
        LaunchQemu emulator{EmulatorConfig{ports,
                                           chardev_endpoints,
                                           {},
                                           user_paths,
                                           emulator_paths,
                                           *avd,
                                           opts,
                                           feature_flags,
                                           gpu_selection,
                                           std::nullopt,
                                           {}}};

        auto launch_config = emulator.launch_config();
        opts.qemu = nullptr;
        ASSERT_TRUE(launch_config.ok()) << launch_config.status();
        const auto& args = launch_config->args;
        EXPECT_EQ(std::count(args.begin(), args.end(), "-cpu"), 1);
        auto cpu = std::find(args.begin(), args.end(), "-cpu");
        ASSERT_NE(cpu, args.end());
        ASSERT_NE(std::next(cpu), args.end());
        EXPECT_EQ(*std::next(cpu), c.expected_cpu);
        EXPECT_THAT(args, testing::Not(testing::Contains("android64-xts")));
        // The rest of the -qemu passthrough follows the launcher's own arguments.
        ASSERT_GE(args.size(), c.expected_passthrough.size());
        EXPECT_THAT(
                std::vector<std::string>(args.end() - c.expected_passthrough.size(), args.end()),
                testing::ElementsAreArray(c.expected_passthrough));
    }
}

TEST_F(LauncherTest, Sdk372UsesVirtserialportUwbWithoutVendorProperty) {
    ExpectSdk372UwbDeviceWithoutVendorProperty("CP41.260831.015",
                                               "virtserialport,chardev=uwb,name=uwb");
}

TEST_F(LauncherTest, Sdk372PreCutoverUsesVirtconsoleUwbWithoutVendorProperty) {
    ExpectSdk372UwbDeviceWithoutVendorProperty("CP41.260814.003.B1",
                                               "virtconsole,chardev=uwb,name=uwb");
}

// API < kNetsimModemMinApiLevel images ship a radio HAL that aborts on
// netsimd's modem (empty operator strings while unregistered), so they use the
// in-process modem simulator even when netsim is on; netsim still carries
// Wi-Fi/Bluetooth.
TEST_F(LauncherTest, Api36UsesModemSimulatorEvenWithNetsim) {
    auto avd = CreateMockAvd();
    EXPECT_CALL(*avd, ApiLevel()).WillRepeatedly(testing::Return(kNetsimModemMinApiLevel - 1));
    opts.no_netsim = false;
    opts.no_netsim_modem = false;
    EmulatorPorts ports{.serial_number = 5554, .adb_port = 5555};
    ChardevEndpoints chardev_endpoints{.netsim_grpc = "localhost:1234",
                                       .modem_simulator = "localhost:5678"};
    LaunchQemu emulator{EmulatorConfig{ports,
                                       chardev_endpoints,
                                       {},
                                       user_paths,
                                       emulator_paths,
                                       *avd,
                                       opts,
                                       feature_flags,
                                       gpu_selection,
                                       std::nullopt,
                                       {}}};

    auto launch_config = emulator.launch_config();
    ASSERT_TRUE(launch_config.ok()) << launch_config.status();
    EXPECT_THAT(
            launch_config->args,
            testing::Contains(testing::HasSubstr("socket,id=modem,nodelay=on,reconnect-ms=100,")));
    EXPECT_THAT(launch_config->args, testing::Not(testing::Contains("netsim-cellular,id=modem")));
    EXPECT_THAT(launch_config->args,
                testing::Not(testing::Contains(testing::HasSubstr("netsim_modem=true"))));
    EXPECT_THAT(launch_config->args, testing::Contains(testing::HasSubstr("user,id=eth0")));
    EXPECT_THAT(launch_config->args, testing::Contains("netsim-bt,id=bluetooth"));
}

TEST(UseNetsimModemTest, OnlyFromMinApiLevelAndWhenNotDisabled) {
    EXPECT_TRUE(UseNetsimModem(/*no_netsim_modem_opt=*/false, kNetsimModemMinApiLevel));
    EXPECT_TRUE(UseNetsimModem(false, kNetsimModemMinApiLevel + 1));
    EXPECT_FALSE(UseNetsimModem(false, kNetsimModemMinApiLevel - 1));
    EXPECT_FALSE(UseNetsimModem(true, kNetsimModemMinApiLevel));
}

TEST(UseUwbVirtserialportTest, HonorsVendorPropertyAndSdkFullFallback) {
    EXPECT_TRUE(UseUwbVirtserialport("/dev/uwb0", "36.1", "CP41.260814.003.B1"));
    EXPECT_FALSE(UseUwbVirtserialport("/dev/hvc2", "37.2", "CP41.260831.015"));

    EXPECT_FALSE(UseUwbVirtserialport("", "37.2", "CP4A.260804.001"));
    EXPECT_FALSE(UseUwbVirtserialport("", "37.2", "CP41.260814.003.B1"));
    EXPECT_FALSE(UseUwbVirtserialport("", "37.2", "CP41.260814"));
    EXPECT_FALSE(UseUwbVirtserialport("", "37.2", "CP4A.260820.002"));

    EXPECT_TRUE(UseUwbVirtserialport("", "37.2", "CP4A.260803.001"));
    EXPECT_TRUE(UseUwbVirtserialport("", "37.2", "CP4A.260821.001"));
    EXPECT_TRUE(UseUwbVirtserialport("", "37.2", "CP41.260831.015"));
    EXPECT_TRUE(UseUwbVirtserialport("", "37.2", "MAIN"));
    EXPECT_TRUE(UseUwbVirtserialport("", "37.2", "CP41.26081a.001"));
    EXPECT_TRUE(UseUwbVirtserialport("", "37.2", "CP41.2608140.001"));

    EXPECT_FALSE(UseUwbVirtserialport("", "37.1", "CP41.260831.015"));
    EXPECT_FALSE(UseUwbVirtserialport("", "", "CP41.260831.015"));
    EXPECT_FALSE(UseUwbVirtserialport("", "37.10", "CP41.260831.015"));
}

TEST_F(LauncherTest, FallbackConfigUsesModemSimulatorWhenNoNetsimModem) {
    auto avd = CreateMockAvd();
    opts.no_netsim = false;
    opts.no_netsim_modem = true;
    EmulatorPorts ports{.serial_number = 5554, .adb_port = 5555};
    ChardevEndpoints chardev_endpoints{.netsim_grpc = "localhost:1234",
                                       .modem_simulator = "localhost:5678"};
    LaunchQemu emulator{EmulatorConfig{ports,
                                       chardev_endpoints,
                                       {},
                                       user_paths,
                                       emulator_paths,
                                       *avd,
                                       opts,
                                       feature_flags,
                                       gpu_selection,
                                       std::nullopt,
                                       {}}};

    auto launch_config = emulator.launch_config();
    ASSERT_TRUE(launch_config.ok()) << launch_config.status();
    EXPECT_THAT(
            launch_config->args,
            testing::Contains(testing::HasSubstr("socket,id=modem,nodelay=on,reconnect-ms=100,")));
    EXPECT_THAT(launch_config->args, testing::Contains(testing::HasSubstr("user,id=eth0")));
    EXPECT_THAT(launch_config->args, testing::Not(testing::Contains("netsim-cellular,id=modem")));
    EXPECT_THAT(launch_config->args,
                testing::Contains("netsim-connection,id=netsim,grpc_endpoint=localhost:1234"));
}

TEST_F(LauncherTest, NetsimConnectionPassesExplicitGrpcAndWebSocketEndpoints) {
    auto avd = CreateMockAvd();
    opts.no_netsim = false;
    opts.no_netsim_modem = true;
    EmulatorPorts ports{.serial_number = 5554, .adb_port = 5555};
    ChardevEndpoints chardev_endpoints{
        .netsim_grpc = "localhost:1234",
        .netsim_websocket = "localhost:5678",
        .modem_simulator = "localhost:9012",
    };
    LaunchQemu emulator{EmulatorConfig{ports,
                                       chardev_endpoints,
                                       {},
                                       user_paths,
                                       emulator_paths,
                                       *avd,
                                       opts,
                                       feature_flags,
                                       gpu_selection,
                                       std::nullopt,
                                       {}}};

    auto launch_config = emulator.launch_config();
    ASSERT_TRUE(launch_config.ok()) << launch_config.status();
    EXPECT_THAT(launch_config->args,
                testing::Contains("netsim-connection,id=netsim,grpc_endpoint=localhost:1234,"
                                  "ws_endpoint=localhost:5678"));

    ChardevEndpoints comma_endpoints{
        .netsim_grpc = "unix:/tmp/net,sim.sock",
        .netsim_websocket = "unix:/tmp/ws,sim.sock",
        .modem_simulator = "localhost:9012",
    };
    LaunchQemu comma_emulator{EmulatorConfig{ports,
                                             comma_endpoints,
                                             {},
                                             user_paths,
                                             emulator_paths,
                                             *avd,
                                             opts,
                                             feature_flags,
                                             gpu_selection,
                                             std::nullopt,
                                             {}}};
    auto comma_config = comma_emulator.launch_config();
    ASSERT_TRUE(comma_config.ok()) << comma_config.status();
    EXPECT_THAT(comma_config->args,
                testing::Contains("netsim-connection,id=netsim,grpc_endpoint=unix:/tmp/net,,sim."
                                  "sock,ws_endpoint=unix:/tmp/ws,,sim.sock"));
}

TEST_F(LauncherTest, EmptyNetsimEndpointLogsWarningAndSkipsNetsimDevices) {
    auto avd = CreateMockAvd();
    opts.no_netsim = false;
    opts.no_netsim_modem = false;
    EmulatorPorts ports{.serial_number = 5554, .adb_port = 5555};
    ChardevEndpoints chardev_endpoints{.modem_simulator = "localhost:5678"};
    LaunchQemu emulator{EmulatorConfig{ports,
                                       chardev_endpoints,
                                       {},
                                       user_paths,
                                       emulator_paths,
                                       *avd,
                                       opts,
                                       feature_flags,
                                       gpu_selection,
                                       std::nullopt,
                                       {}}};

    absl::ScopedMockLog mock_log(absl::MockLogDefault::kIgnoreUnexpected);
    EXPECT_CALL(
            mock_log,
            Log(absl::LogSeverity::kWarning, _,
                testing::AllOf(testing::HasSubstr("netsim is requested, but the endpoint is empty"),
                               testing::HasSubstr("-no-netsim"))))
            .Times(1);
    mock_log.StartCapturingLogs();

    auto launch_config = emulator.launch_config();
    mock_log.StopCapturingLogs();

    ASSERT_TRUE(launch_config.ok()) << launch_config.status();
    EXPECT_THAT(launch_config->args,
                testing::Not(testing::Contains(testing::HasSubstr("netsim-connection"))));
    EXPECT_THAT(launch_config->args, testing::Not(testing::Contains("netsim-cellular,id=modem")));
    EXPECT_THAT(launch_config->args, testing::Contains(testing::HasSubstr("user,id=eth0")));
    EXPECT_THAT(
            launch_config->args,
            testing::Contains(testing::HasSubstr("socket,id=modem,nodelay=on,reconnect-ms=100,")));
}

TEST_F(LauncherTest, EndToEndNoNetsimFallsBackToModemSimulator) {
    auto avd = CreateMockAvd();
    opts.no_netsim = true;

    absl::Notification launched;
    ::goldfish::async::ProcessLauncher::ExitCallback emulator_exit_cb;

    auto config_matcher = testing::AllOf(
            testing::Field(&::goldfish::async::LaunchConfig::exe_path, ExpectedQemuBinary()),
            testing::Field(
                    &::goldfish::async::LaunchConfig::args,
                    testing::AllOf(testing::Contains(testing::HasSubstr(
                                           "socket,id=modem,nodelay=on,reconnect-ms=100,")),
                                   testing::Contains(testing::HasSubstr("user,id=eth0")),
                                   testing::Not(testing::Contains("netsim-cellular,id=modem")))));

    ExpectEmulatorLaunch(launched, emulator_exit_cb, nullptr, config_matcher);

    absl::ScopedMockLog mock_log(absl::MockLogDefault::kIgnoreUnexpected);
    EXPECT_CALL(mock_log,
                Log(absl::LogSeverity::kWarning, _, testing::HasSubstr("netsimd binary not found")))
            .Times(0);
    mock_log.StartCapturingLogs();

    std::thread trigger = TriggerEmulatorExit(launched, emulator_exit_cb);

    int status = RunLauncher(std::move(avd));
    trigger.join();
    mock_log.StopCapturingLogs();
    EXPECT_EQ(status, 0);
}

TEST_F(LauncherTest, EndToEndMissingNetsimBinaryFallsBackToModemSimulator) {
    auto avd = CreateMockAvd();
    opts.no_netsim = false;
    emulator_paths.netsim_binary.clear();

    absl::Notification launched;
    ::goldfish::async::ProcessLauncher::ExitCallback emulator_exit_cb;

    auto config_matcher = testing::AllOf(
            testing::Field(&::goldfish::async::LaunchConfig::exe_path, ExpectedQemuBinary()),
            testing::Field(
                    &::goldfish::async::LaunchConfig::args,
                    testing::AllOf(testing::Contains(testing::HasSubstr(
                                           "socket,id=modem,nodelay=on,reconnect-ms=100,")),
                                   testing::Contains(testing::HasSubstr("user,id=eth0")),
                                   testing::Not(testing::Contains(
                                           testing::HasSubstr("netsim-connection"))),
                                   testing::Not(testing::Contains("netsim-cellular,id=modem")))));

    ExpectEmulatorLaunch(launched, emulator_exit_cb, nullptr, config_matcher);

    absl::ScopedMockLog mock_log(absl::MockLogDefault::kIgnoreUnexpected);
    EXPECT_CALL(mock_log, Log(absl::LogSeverity::kWarning, _,
                              testing::HasSubstr("netsim is requested, but the endpoint is empty")))
            .Times(0);
    EXPECT_CALL(mock_log, Log(absl::LogSeverity::kWarning, _,
                              testing::AllOf(testing::HasSubstr("netsimd binary not found"),
                                             testing::HasSubstr("Wi-Fi, Bluetooth, UWB, and NFC"),
                                             testing::HasSubstr("SLIRP (eth0)"),
                                             testing::HasSubstr("-packet-streamer-endpoint"),
                                             testing::HasSubstr("-no-netsim"))))
            .Times(1);
    mock_log.StartCapturingLogs();

    std::thread trigger = TriggerEmulatorExit(launched, emulator_exit_cb);

    int status = RunLauncher(std::move(avd));
    trigger.join();
    mock_log.StopCapturingLogs();
    EXPECT_EQ(status, 0);
}

TEST_F(LauncherTest, ShutsDownMetricsAndFinalizesFilesBeforeClosingSignalHandlers) {
    auto avd = CreateMockAvd();
    opts.no_window = false;

    const fs::path unicode_dir = temp_dir / "测试_🚀_é";
    const fs::path spool_dir = unicode_dir / "spool";
    fs::create_directories(spool_dir);

    const auto session_uuid = ::goldfish::metrics::Uuid::Generate();
    const std::string session_id = session_uuid.ToString();
    metrics_writer_config.type = ::goldfish::metrics::MetricsWriterType::kStudio;
    metrics_writer_config.studio_spool_dir = spool_dir;

    // Simulate a QEMU child .open spool file left open when QEMU exits (pid = 1234).
    const fs::path qemu_open_file =
            spool_dir / absl::StrCat("emulator-metrics2-", session_id, "-1234-0.open");
    std::ofstream(qemu_open_file).close();
    fs::path qemu_trk_file = qemu_open_file;
    qemu_trk_file.replace_extension("trk");

    auto reporter = std::make_unique<::goldfish::metrics::MetricsReporter>(session_uuid);
    std::atomic<bool> writer_destroyed{false};
    auto mock_writer = std::make_unique<MockMetricsWriter>(&writer_destroyed);

    absl::Mutex events_mu;
    std::vector<android_studio::AndroidStudioEvent> events;
    EXPECT_CALL(*mock_writer, Write(_))
            .WillRepeatedly([&](::goldfish::metrics::MetricsEvent event) {
                absl::MutexLock lock(events_mu);
                events.push_back(std::move(event.as_event));
            });
    reporter->SetWriter(std::move(mock_writer));

    ::goldfish::async::AsyncSocketServer::ConnectCallback console_connect_cb;
    ::goldfish::async::AsyncSocketServer::LoopProvider console_loop_provider;
    EXPECT_CALL(*mock_socket_factory, CreateServer(_, IsPort(5554), _, _))
            .Times(2)
            .WillRepeatedly([&](::goldfish::async::EventLoop*,
                                const ::goldfish::network::Endpoint& endpoint,
                                ::goldfish::async::AsyncSocketServer::ConnectCallback connect_cb,
                                ::goldfish::async::AsyncSocketServer::LoopProvider loop_provider) {
                if (!console_connect_cb) {
                    console_connect_cb = std::move(connect_cb);
                    console_loop_provider = std::move(loop_provider);
                }
                auto server = std::make_shared<MockAsyncSocketServer>();
                ON_CALL(*server, GetEndpoint()).WillByDefault(Return(endpoint));
                return server;
            });

    absl::Notification device_hub_launched;
    bool device_hub_killed_before_metrics_shutdown = false;
    EXPECT_CALL(*mock_launcher, Launch(testing::Field(&::goldfish::async::LaunchConfig::exe_path,
                                                      emulator_paths.android_device_hub_binary),
                                       _))
            .WillOnce([&](const ::goldfish::async::LaunchConfig&,
                          ::goldfish::async::ProcessLauncher::ExitCallback) {
                auto process = std::make_unique<MockManagedProcess>();
                MockManagedProcess* process_ptr = process.get();
                EXPECT_CALL(*process_ptr, GetPid()).WillRepeatedly(Return(5678));
                EXPECT_CALL(*process_ptr, Kill(SIGTERM)).WillOnce([&](int) {
                    device_hub_killed_before_metrics_shutdown =
                            !writer_destroyed.load(std::memory_order_acquire);
                });
                device_hub_launched.Notify();
                return absl::StatusOr<std::unique_ptr<::goldfish::async::ManagedProcess>>(
                        std::move(process));
            });

    bool writer_destroyed_before_signal_close = false;
    bool qemu_open_finalized_before_signal_close = false;
    EXPECT_CALL(*mock_signal_handlers, close()).WillOnce([&]() {
        writer_destroyed_before_signal_close = writer_destroyed.load(std::memory_order_acquire);
        qemu_open_finalized_before_signal_close = !android::base::file::exists(qemu_open_file) &&
                                                  android::base::file::exists(qemu_trk_file);
    });

    ::goldfish::async::ProcessLauncher::ExitCallback emulator_exit_cb;
    absl::Notification launched;
    ExpectEmulatorLaunch(launched, emulator_exit_cb);

    absl::Notification help_handled;
    auto console_socket =
            std::make_shared<testing::NiceMock<::goldfish::async::testing::FakeAsyncSocket>>();
    ON_CALL(*console_socket, Send(_, _, _))
            .WillByDefault([&](const char* buf, size_t len,
                               ::goldfish::async::AsyncSocket::OnSendCallback) {
                if (absl::StrContains(std::string_view(buf, len), "Try 'help-verbose'") &&
                    !help_handled.HasBeenNotified()) {
                    help_handled.Notify();
                }
                return absl::OkStatus();
            });
    ON_CALL(*console_socket, Close()).WillByDefault([&]() { console_socket->SimulateClose(); });

    std::thread trigger = TriggerEmulatorScript(
            launched,
            [&]() {
                event_loop
                        ->Post([&]() {
                            ASSERT_TRUE(console_connect_cb);
                            ASSERT_TRUE(console_loop_provider);
                            auto* conn_loop = console_loop_provider(::goldfish::network::ToEndpoint(
                                    ::goldfish::network::kIPv4LoopbackAddress, 12345));
                            console_socket->setEventLoop(conn_loop);
                            ASSERT_TRUE(console_connect_cb(console_socket));
                            console_socket->SimulateRead("help\r\n");
                        })
                        .IgnoreError();
                help_handled.WaitForNotification();
                event_loop->Post([&]() { emulator_exit_cb(0, 0); }).IgnoreError();
            },
            &device_hub_launched);

    int status = RunLauncher(std::move(avd), std::move(reporter));
    trigger.join();

    EXPECT_EQ(status, 0);
    EXPECT_TRUE(device_hub_killed_before_metrics_shutdown);
    EXPECT_TRUE(writer_destroyed_before_signal_close);
    EXPECT_TRUE(qemu_open_finalized_before_signal_close);

    bool saw_final_ping = false;
    bool saw_console_events = false;
    absl::MutexLock lock(events_mu);
    for (const auto& ev : events) {
        if (ev.emulator_details().has_crashes()) {
            saw_final_ping = true;
            EXPECT_EQ(ev.emulator_details().crashes(), kMetricsCrashesNone);
        }
        if (ev.kind() == android_studio::AndroidStudioEvent::EMULATOR_CONSOLE_EVENTS) {
            saw_console_events = true;
            ASSERT_EQ(ev.emulator_console_events_size(), 1);
            EXPECT_EQ(ev.emulator_console_events(0).command(), "help");
            EXPECT_EQ(ev.emulator_console_events(0).value(), 1);
        }
    }
    EXPECT_TRUE(saw_final_ping);
    EXPECT_TRUE(saw_console_events);
}

TEST_F(LauncherTest, FinalizesQemuSpoolFilesOnConfirmedCrash) {
    auto avd = CreateMockAvd();
    const fs::path spool_dir = temp_dir / "crash_spool";
    fs::create_directories(spool_dir);

    const auto session_uuid = ::goldfish::metrics::Uuid::Generate();
    const std::string session_id = session_uuid.ToString();
    metrics_writer_config.type = ::goldfish::metrics::MetricsWriterType::kStudio;
    metrics_writer_config.studio_spool_dir = spool_dir;

    const fs::path qemu_open_file =
            spool_dir / absl::StrCat("emulator-metrics2-", session_id, "-1234-0.open");
    std::ofstream(qemu_open_file).close();
    fs::path qemu_trk_file = qemu_open_file;
    qemu_trk_file.replace_extension("trk");

    auto reporter = std::make_unique<::goldfish::metrics::MetricsReporter>(session_uuid);
    auto mock_writer = std::make_unique<MockMetricsWriter>();
    int64_t final_crashes = -1;
    EXPECT_CALL(*mock_writer, Write(_))
            .WillRepeatedly([&](::goldfish::metrics::MetricsEvent event) {
                if (event.as_event.emulator_details().has_crashes()) {
                    final_crashes = event.as_event.emulator_details().crashes();
                }
            });
    reporter->SetWriter(std::move(mock_writer));

    ::goldfish::async::ProcessLauncher::ExitCallback emulator_exit_cb;
    absl::Notification launched;
    ExpectEmulatorLaunch(launched, emulator_exit_cb);

#ifdef _WIN32
    const int exit_code = static_cast<int>(0xC0000005U);
    const int term_signal = 0;
#else
    const int exit_code = 0;
    const int term_signal = SIGSEGV;
#endif
    std::thread trigger = TriggerEmulatorScript(launched, [&]() {
        event_loop->Post([&]() { emulator_exit_cb(exit_code, term_signal); }).IgnoreError();
    });

    RunLauncher(std::move(avd), std::move(reporter));
    trigger.join();

    EXPECT_EQ(final_crashes, kMetricsCrashesConfirmed);
    EXPECT_FALSE(android::base::file::exists(qemu_open_file));
    EXPECT_TRUE(android::base::file::exists(qemu_trk_file));
}

TEST_F(LauncherTest, StartupFailureShutsDownMetricsBeforeClosingSignalHandlers) {
    auto avd = CreateMockAvd();
    opts.port = "5562";

    // -port tries both loopback families before giving up.
    EXPECT_CALL(*mock_socket_factory, CreateServer(_, IsPort(5562), _, _))
            .Times(2)
            .WillRepeatedly(Return(nullptr));
    EXPECT_CALL(*mock_launcher, Launch(_, _)).Times(0);

    auto reporter = std::make_unique<::goldfish::metrics::MetricsReporter>();
    std::atomic<bool> writer_destroyed{false};
    reporter->SetWriter(std::make_unique<MockMetricsWriter>(&writer_destroyed));

    bool writer_destroyed_before_signal_close = false;
    EXPECT_CALL(*mock_signal_handlers, close()).WillOnce([&]() {
        writer_destroyed_before_signal_close = writer_destroyed.load(std::memory_order_acquire);
    });

    absl::StatusOr<int> status = RunLauncherStatus(std::move(avd), std::move(reporter));
    EXPECT_FALSE(status.ok());
    EXPECT_TRUE(writer_destroyed_before_signal_close);
}

TEST_F(LauncherTest, AcquiresShutdownSnapshotLockOnGracefulQuickbootShutdown) {
    auto avd = CreateMockAvd();
    const fs::path avd_dir = avd->GetContentPath();
    const fs::path snapshot_lock_dir =
            android::base::file::ScopedFileLock::LockPathForTarget(avd_dir / SNAPSHOT_LOCK);
    feature_flags.SetEnabledOverride(android_studio::EmulatorFeatureFlagState::FORCE_GPU_SOFTWARE,
                                     true);

    ::goldfish::async::ProcessLauncher::ExitCallback emulator_exit_cb;
    ::goldfish::async::SignalHandlers::Callback launcher_signal_cb;
    absl::Notification launched;
    absl::Notification callback_set;
    MockManagedProcess* mock_process_ptr = nullptr;

    ExpectEmulatorLaunch(launched, emulator_exit_cb, &mock_process_ptr);
    EXPECT_CALL(*mock_signal_handlers, SetCallback(_))
            .WillOnce([&](::goldfish::async::SignalHandlers::Callback signal_cb) {
                launcher_signal_cb = std::move(signal_cb);
                callback_set.Notify();
            });

    ASSERT_OK_AND_ASSIGN(auto session_lock, AvdSessionLock::Acquire(avd_dir, "test_avd"));
    EXPECT_FALSE(android::base::file::exists(snapshot_lock_dir));

    absl::Notification signal_handled;
    std::thread trigger = TriggerEmulatorScript(
            launched,
            [&]() {
                EXPECT_CALL(*mock_process_ptr, Kill(SIGTERM)).Times(1);
                event_loop
                        ->Post([&]() {
                            launcher_signal_cb(SIGTERM);
                            signal_handled.Notify();
                        })
                        .IgnoreError();
                signal_handled.WaitForNotification();
                // Held while QEMU is saving its Quickboot snapshot on shutdown.
                EXPECT_TRUE(android::base::file::exists(snapshot_lock_dir));
                event_loop->Post([&]() { emulator_exit_cb(0, 0); }).IgnoreError();
            },
            &callback_set);

    EXPECT_EQ(RunLauncher(std::move(avd), /*reporter=*/nullptr, /*crash_system=*/nullptr,
                          std::move(session_lock)),
              0);
    trigger.join();

    // Released once RunLauncher finishes tearing down the session.
    EXPECT_FALSE(android::base::file::exists(snapshot_lock_dir));
}

TEST_F(LauncherTest, DoesNotAcquireShutdownSnapshotLockWhenNoSnapshotSaveSet) {
    opts.no_snapshot_save = true;
    auto avd = CreateMockAvd();
    const fs::path avd_dir = avd->GetContentPath();
    const fs::path snapshot_lock_dir =
            android::base::file::ScopedFileLock::LockPathForTarget(avd_dir / SNAPSHOT_LOCK);
    feature_flags.SetEnabledOverride(android_studio::EmulatorFeatureFlagState::FORCE_GPU_SOFTWARE,
                                     true);

    ::goldfish::async::ProcessLauncher::ExitCallback emulator_exit_cb;
    ::goldfish::async::SignalHandlers::Callback launcher_signal_cb;
    absl::Notification launched;
    absl::Notification callback_set;
    MockManagedProcess* mock_process_ptr = nullptr;

    ExpectEmulatorLaunch(launched, emulator_exit_cb, &mock_process_ptr);
    EXPECT_CALL(*mock_signal_handlers, SetCallback(_))
            .WillOnce([&](::goldfish::async::SignalHandlers::Callback signal_cb) {
                launcher_signal_cb = std::move(signal_cb);
                callback_set.Notify();
            });

    ASSERT_OK_AND_ASSIGN(auto session_lock, AvdSessionLock::Acquire(avd_dir, "test_avd"));

    absl::Notification signal_handled;
    std::thread trigger = TriggerEmulatorScript(
            launched,
            [&]() {
                EXPECT_CALL(*mock_process_ptr, Kill(SIGTERM)).Times(1);
                event_loop
                        ->Post([&]() {
                            launcher_signal_cb(SIGTERM);
                            signal_handled.Notify();
                        })
                        .IgnoreError();
                signal_handled.WaitForNotification();
                EXPECT_FALSE(android::base::file::exists(snapshot_lock_dir));
                event_loop->Post([&]() { emulator_exit_cb(0, 0); }).IgnoreError();
            },
            &callback_set);

    EXPECT_EQ(RunLauncher(std::move(avd), /*reporter=*/nullptr, /*crash_system=*/nullptr,
                          std::move(session_lock)),
              0);
    trigger.join();
    EXPECT_FALSE(android::base::file::exists(snapshot_lock_dir));
}

TEST_F(LauncherTest, OmitsVirtioVsockDeviceOnApi30AndIncludesItOnApi31) {
    for (const int api_level : {30, 31}) {
        auto avd = CreateMockAvd();
        EXPECT_CALL(*avd, ApiLevel()).WillRepeatedly(testing::Return(api_level));
        EmulatorPorts ports{.serial_number = 5554, .adb_port = 5555};
        ChardevEndpoints chardev_endpoints{.modem_simulator = "localhost:5678"};
        LaunchQemu emulator{EmulatorConfig{ports,
                                           chardev_endpoints,
                                           {},
                                           user_paths,
                                           emulator_paths,
                                           *avd,
                                           opts,
                                           feature_flags,
                                           gpu_selection,
                                           std::nullopt,
                                           {}}};

        auto launch_config = emulator.launch_config();
        ASSERT_TRUE(launch_config.ok()) << launch_config.status();
        if (api_level < kVirtioVsockMinApiLevel) {
            EXPECT_THAT(launch_config->args,
                        testing::Not(testing::Contains("virtio-goldfish-vsock-pci,guest-cid=3")));
            EXPECT_THAT(launch_config->args,
                        testing::Not(testing::Contains(testing::HasSubstr("virtio-goldfish-adb"))));
        } else {
            EXPECT_THAT(launch_config->args,
                        testing::Contains("virtio-goldfish-vsock-pci,guest-cid=3"));
            EXPECT_THAT(launch_config->args,
                        testing::Contains("virtio-goldfish-adb,host_port=5555"));
        }
    }
}

TEST_F(LauncherTest, DisablesVirtioIoeventfdOnNonKvmAccelerators) {
    const auto initial_accel = GetCurrentCpuAccelerator();
    absl::Cleanup cleanup = [initial_accel] {
        CpuDevice::forceHostArch_TestOnly(Avd::CpuArchitecture::kUnknown);
        ResetCurrentCpuAccelerator(initial_accel);
    };

    auto avd = CreateMockAvd();
    EXPECT_CALL(*avd, Arch()).WillRepeatedly(Return(Avd::CpuArchitecture::kX86));
    EXPECT_CALL(*avd, Abi()).WillRepeatedly(Return("x86_64"));
    CpuDevice::forceHostArch_TestOnly(Avd::CpuArchitecture::kX86);
    SetCurrentCpuAcceleratorForTesting(CpuAccelerator::CPU_ACCELERATOR_WHPX,
                                       AndroidCpuAcceleration::ANDROID_CPU_ACCELERATION_READY, "");

    EmulatorPorts ports{.serial_number = 5554, .adb_port = 5555};
    ChardevEndpoints chardev_endpoints;
    LaunchQemu emulator{EmulatorConfig{ports,
                                       chardev_endpoints,
                                       {},
                                       user_paths,
                                       emulator_paths,
                                       *avd,
                                       opts,
                                       feature_flags,
                                       gpu_selection,
                                       std::nullopt,
                                       {}}};

    auto launch_config = emulator.launch_config();
    ASSERT_TRUE(launch_config.ok()) << launch_config.status();
    EXPECT_THAT(launch_config->args, testing::Contains("virtio-serial-pci,max_ports=8"));
    EXPECT_THAT(launch_config->args, testing::Contains("virtio-serial-pci.ioeventfd=off"));
    EXPECT_THAT(launch_config->args, testing::Contains("virtio-blk-pci.ioeventfd=off"));
    EXPECT_THAT(launch_config->args, testing::Contains("virtio-net-pci.ioeventfd=off"));
    EXPECT_THAT(launch_config->args, testing::Not(testing::Contains("virtio-mmio.ioeventfd=off")));
    EXPECT_THAT(launch_config->args,
                testing::Not(testing::Contains(testing::HasSubstr("disk-iothread"))));

    EXPECT_CALL(*avd, Arch()).WillRepeatedly(Return(Avd::CpuArchitecture::kArm));
    EXPECT_CALL(*avd, Abi()).WillRepeatedly(Return("arm64-v8a"));
    CpuDevice::forceHostArch_TestOnly(Avd::CpuArchitecture::kArm);
    SetCurrentCpuAcceleratorForTesting(CpuAccelerator::CPU_ACCELERATOR_HVF,
                                       AndroidCpuAcceleration::ANDROID_CPU_ACCELERATION_READY, "");
    LaunchQemu arm_emulator{EmulatorConfig{ports,
                                           chardev_endpoints,
                                           {},
                                           user_paths,
                                           emulator_paths,
                                           *avd,
                                           opts,
                                           feature_flags,
                                           gpu_selection,
                                           std::nullopt,
                                           {}}};
    auto arm_launch_config = arm_emulator.launch_config();
    ASSERT_TRUE(arm_launch_config.ok()) << arm_launch_config.status();
    EXPECT_THAT(arm_launch_config->args, testing::Contains("virtio-serial-pci,max_ports=8"));
    EXPECT_THAT(arm_launch_config->args, testing::Contains("virtio-serial-pci.ioeventfd=off"));
    EXPECT_THAT(arm_launch_config->args, testing::Contains("virtio-blk-pci.ioeventfd=off"));
    EXPECT_THAT(arm_launch_config->args, testing::Contains("virtio-net-pci.ioeventfd=off"));
    EXPECT_THAT(arm_launch_config->args, testing::Contains("virtio-mmio.ioeventfd=off"));
    EXPECT_THAT(arm_launch_config->args,
                testing::Not(testing::Contains(testing::HasSubstr("disk-iothread"))));
}

TEST_F(LauncherTest, KeepsVirtioIoeventfdOnKvm) {
    const auto initial_accel = GetCurrentCpuAccelerator();
    absl::Cleanup cleanup = [initial_accel] {
        CpuDevice::forceHostArch_TestOnly(Avd::CpuArchitecture::kUnknown);
        ResetCurrentCpuAccelerator(initial_accel);
    };

    auto avd = CreateMockAvd();
    EXPECT_CALL(*avd, Arch()).WillRepeatedly(Return(Avd::CpuArchitecture::kX86));
    EXPECT_CALL(*avd, Abi()).WillRepeatedly(Return("x86_64"));
    CpuDevice::forceHostArch_TestOnly(Avd::CpuArchitecture::kX86);
    SetCurrentCpuAcceleratorForTesting(CpuAccelerator::CPU_ACCELERATOR_KVM,
                                       AndroidCpuAcceleration::ANDROID_CPU_ACCELERATION_READY, "");

    EmulatorPorts ports{.serial_number = 5554, .adb_port = 5555};
    ChardevEndpoints chardev_endpoints;
    LaunchQemu emulator{EmulatorConfig{ports,
                                       chardev_endpoints,
                                       {},
                                       user_paths,
                                       emulator_paths,
                                       *avd,
                                       opts,
                                       feature_flags,
                                       gpu_selection,
                                       std::nullopt,
                                       {}}};

    auto launch_config = emulator.launch_config();
    ASSERT_TRUE(launch_config.ok()) << launch_config.status();
    EXPECT_THAT(launch_config->args, testing::Contains("virtio-serial-pci,max_ports=8"));
    EXPECT_THAT(launch_config->args,
                testing::Not(testing::Contains("virtio-serial-pci.ioeventfd=off")));
    EXPECT_THAT(launch_config->args,
                testing::Not(testing::Contains("virtio-blk-pci.ioeventfd=off")));
    EXPECT_THAT(launch_config->args,
                testing::Not(testing::Contains("virtio-net-pci.ioeventfd=off")));
    EXPECT_THAT(launch_config->args, testing::Not(testing::Contains("virtio-mmio.ioeventfd=off")));
    EXPECT_THAT(launch_config->args, testing::Contains("iothread,id=disk-iothread"));
    EXPECT_THAT(launch_config->args,
                testing::Contains("virtio-blk-pci,addr=03.0,drive=system,iothread=disk-iothread"));
    EXPECT_THAT(launch_config->args,
                testing::Contains("virtio-blk-pci,addr=05.0,drive=userdata,write-cache=on,"
                                  "iothread=disk-iothread"));
    EXPECT_THAT(launch_config->args, testing::Contains("virtio-blk-pci,addr=04.0,drive=cache"));

    EXPECT_CALL(*avd, Arch()).WillRepeatedly(Return(Avd::CpuArchitecture::kArm));
    EXPECT_CALL(*avd, Abi()).WillRepeatedly(Return("arm64-v8a"));
    CpuDevice::forceHostArch_TestOnly(Avd::CpuArchitecture::kArm);
    LaunchQemu arm_emulator{EmulatorConfig{ports,
                                           chardev_endpoints,
                                           {},
                                           user_paths,
                                           emulator_paths,
                                           *avd,
                                           opts,
                                           feature_flags,
                                           gpu_selection,
                                           std::nullopt,
                                           {}}};
    auto arm_launch_config = arm_emulator.launch_config();
    ASSERT_TRUE(arm_launch_config.ok()) << arm_launch_config.status();
    EXPECT_THAT(arm_launch_config->args,
                testing::Not(testing::Contains("virtio-serial-pci.ioeventfd=off")));
    EXPECT_THAT(arm_launch_config->args,
                testing::Not(testing::Contains("virtio-blk-pci.ioeventfd=off")));
    EXPECT_THAT(arm_launch_config->args,
                testing::Not(testing::Contains("virtio-net-pci.ioeventfd=off")));
    EXPECT_THAT(arm_launch_config->args,
                testing::Not(testing::Contains("virtio-mmio.ioeventfd=off")));
    EXPECT_THAT(arm_launch_config->args, testing::Contains("iothread,id=disk-iothread"));
    EXPECT_THAT(
            arm_launch_config->args,
            testing::Contains(
                    "virtio-blk-device,bus=virtio-mmio-bus.29,drive=system,iothread=disk-iothread"));
    EXPECT_THAT(arm_launch_config->args,
                testing::Contains("virtio-blk-device,bus=virtio-mmio-bus.28,drive=userdata,"
                                  "write-cache=on,iothread=disk-iothread"));
    EXPECT_THAT(arm_launch_config->args,
                testing::Contains("virtio-blk-device,bus=virtio-mmio-bus.26,drive=cache"));
}

TEST_F(LauncherTest, FiltersLegacyAndroidCpuModelsFromQemuPassthroughArgs) {
    char qemu_args[] = "-L /custom/share/qemu -smp cores=2 -cpu android64-xts";
    opts.qemu = qemu_args;
    auto avd = CreateMockAvd();
    EmulatorPorts ports{.serial_number = 5554, .adb_port = 5555};
    ChardevEndpoints chardev_endpoints{.modem_simulator = "localhost:5678"};
    LaunchQemu emulator{EmulatorConfig{ports,
                                       chardev_endpoints,
                                       {},
                                       user_paths,
                                       emulator_paths,
                                       *avd,
                                       opts,
                                       feature_flags,
                                       gpu_selection,
                                       std::nullopt,
                                       {}}};

    auto launch_config = emulator.launch_config();
    ASSERT_TRUE(launch_config.ok()) << launch_config.status();
    EXPECT_THAT(launch_config->args, testing::Contains("/custom/share/qemu"));
    EXPECT_THAT(launch_config->args, testing::Contains("cores=2"));
    EXPECT_THAT(launch_config->args, testing::Not(testing::Contains("android64-xts")));
    EXPECT_THAT(launch_config->args, testing::Not(testing::Contains("android64")));
}

TEST_F(LauncherTest, KeepsOtherQemuPassthroughArgsAroundLegacyAndroidCpuModel) {
    char qemu_args[] = "-cpu android64 -L /custom/share/qemu -cpu custom-cpu-model";
    opts.qemu = qemu_args;
    auto avd = CreateMockAvd();
    EmulatorPorts ports{.serial_number = 5554, .adb_port = 5555};
    ChardevEndpoints chardev_endpoints{.modem_simulator = "localhost:5678"};
    LaunchQemu emulator{EmulatorConfig{ports,
                                       chardev_endpoints,
                                       {},
                                       user_paths,
                                       emulator_paths,
                                       *avd,
                                       opts,
                                       feature_flags,
                                       gpu_selection,
                                       std::nullopt,
                                       {}}};

    auto launch_config = emulator.launch_config();
    ASSERT_TRUE(launch_config.ok()) << launch_config.status();
    const std::vector<std::string>& args = launch_config->args;
    EXPECT_THAT(args, testing::Not(testing::Contains("android64")));
    // Only the legacy model and its -cpu are dropped; what follows is kept in order.
    const std::vector<std::string> kept = {"-L", "/custom/share/qemu", "-cpu", "custom-cpu-model"};
    EXPECT_NE(args.end(), std::search(args.begin(), args.end(), kept.begin(), kept.end()));
}

TEST_F(LauncherTest, DeviceHubDiscoveryTimeoutTerminatesEmulatorAndReturnsDeadlineExceeded) {
    auto avd = CreateMockAvd();
    opts.no_window = false;
    create_discovery_on_launch = false;
    device_hub_discovery_timeout = absl::Milliseconds(60);

    ::goldfish::async::ProcessLauncher::ExitCallback emulator_exit_cb;

    EXPECT_CALL(*mock_launcher, Launch(testing::Field(&::goldfish::async::LaunchConfig::exe_path,
                                                      emulator_paths.android_device_hub_binary),
                                       _))
            .Times(0);

    EXPECT_CALL(*mock_launcher, Launch(testing::Field(&::goldfish::async::LaunchConfig::exe_path,
                                                      ExpectedQemuBinary()),
                                       _))
            .WillOnce([&](const ::goldfish::async::LaunchConfig&,
                          ::goldfish::async::ProcessLauncher::ExitCallback exit_cb) {
                emulator_exit_cb = std::move(exit_cb);
                auto process = std::make_unique<MockManagedProcess>();
                EXPECT_CALL(*process, GetPid()).WillRepeatedly(Return(1234));
                EXPECT_CALL(*process, Kill(SIGTERM)).WillOnce([&](int) {
                    event_loop->Post([&]() { emulator_exit_cb(0, SIGTERM); }).IgnoreError();
                });
                return absl::StatusOr<std::unique_ptr<::goldfish::async::ManagedProcess>>(
                        std::move(process));
            });

    absl::StatusOr<int> status = RunLauncherStatus(std::move(avd));

    EXPECT_THAT(status, absl_testing::StatusIs(absl::StatusCode::kDeadlineExceeded,
                                               testing::HasSubstr("pid_1234.ini")));
}

TEST_F(LauncherTest, DeviceHubLaunchFailureTerminatesEmulatorAndReturnsError) {
    auto avd = CreateMockAvd();
    opts.no_window = false;

    absl::Notification emulator_launched;
    absl::Notification device_hub_failed;
    ::goldfish::async::ProcessLauncher::ExitCallback emulator_exit_cb;
    MockManagedProcess* mock_emulator_ptr = nullptr;

    ExpectEmulatorLaunch(emulator_launched, emulator_exit_cb, &mock_emulator_ptr);

    EXPECT_CALL(*mock_launcher, Launch(testing::Field(&::goldfish::async::LaunchConfig::exe_path,
                                                      emulator_paths.android_device_hub_binary),
                                       _))
            .WillOnce([&](const ::goldfish::async::LaunchConfig&,
                          ::goldfish::async::ProcessLauncher::ExitCallback) {
                EXPECT_CALL(*mock_emulator_ptr, Kill(SIGTERM)).WillOnce([&](int) {
                    event_loop->Post([&]() { emulator_exit_cb(0, SIGTERM); }).IgnoreError();
                });
                device_hub_failed.Notify();
                return absl::PermissionDeniedError("permission denied");
            });

    absl::ScopedMockLog log(absl::MockLogDefault::kIgnoreUnexpected);
    EXPECT_CALL(log, Log(absl::LogSeverity::kError, _,
                         testing::HasSubstr("Failed to launch Android Device Hub")))
            .Times(1);
    log.StartCapturingLogs();

    absl::StatusOr<int> status = RunLauncherStatus(std::move(avd));
    device_hub_failed.WaitForNotification();
    log.StopCapturingLogs();

    EXPECT_THAT(status, absl_testing::StatusIs(absl::StatusCode::kPermissionDenied,
                                               testing::HasSubstr("-no-window")));
}

TEST_F(LauncherTest,
       DeviceHubAbnormalExitAfterEmulatorSpawnsTerminatesEmulatorAndLogsBufferedOutput) {
    auto avd = CreateMockAvd();
    const fs::path avd_dir = avd->GetContentPath();
    const fs::path snapshot_lock_dir =
            android::base::file::ScopedFileLock::LockPathForTarget(avd_dir / SNAPSHOT_LOCK);
    feature_flags.SetEnabledOverride(android_studio::EmulatorFeatureFlagState::FORCE_GPU_SOFTWARE,
                                     true);
    opts.no_window = false;

    absl::Notification device_hub_launched;
    absl::Notification emulator_launched;
    ::goldfish::async::ProcessLauncher::ExitCallback device_hub_exit_cb;
    ::goldfish::async::ProcessLauncher::ExitCallback emulator_exit_cb;
    ::goldfish::async::LaunchConfig::OutputCallback device_hub_output_cb;
    MockManagedProcess* mock_emulator_ptr = nullptr;

    ExpectDeviceHubLaunch({
        .launched = &device_hub_launched,
        .exit_cb_out = &device_hub_exit_cb,
        .stdout_cb_out = &device_hub_output_cb,
        .on_launch =
                [](const ::goldfish::async::LaunchConfig& config) {
                    EXPECT_EQ(config.stdio_mode, ::goldfish::async::LaunchConfig::StdioMode::kPipe);
                    EXPECT_TRUE(config.redirect_stderr_to_stdout);
                    EXPECT_NE(config.pipe_stdout_callback, nullptr);
                    EXPECT_EQ(config.pipe_stderr_callback, nullptr);
                },
    });

    ExpectEmulatorLaunch(emulator_launched, emulator_exit_cb, &mock_emulator_ptr);
    ASSERT_OK_AND_ASSIGN(auto session_lock, AvdSessionLock::Acquire(avd_dir, "test_avd"));

    absl::ScopedMockLog log(absl::MockLogDefault::kIgnoreUnexpected);
    EXPECT_CALL(log,
                Log(absl::LogSeverity::kError, _,
                    testing::HasSubstr("Android Device Hub UI process terminated unexpectedly with "
                                       "signal")))
            .Times(1);
    EXPECT_CALL(log,
                Log(absl::LogSeverity::kError, _,
                    testing::HasSubstr("[android-device-hub] ... (earlier output truncated) ...")))
            .Times(1);
    EXPECT_CALL(log,
                Log(absl::LogSeverity::kError, _,
                    testing::HasSubstr(
                            "[android-device-hub] dyld: Library not loaded in /tmp/测试_🚀_é")))
            .Times(1);
    EXPECT_CALL(log, Log(absl::LogSeverity::kError, _,
                         testing::HasSubstr("[android-device-hub] Fatal: no display available")))
            .Times(1);
    log.StartCapturingLogs();

    std::thread trigger = TriggerEmulatorScript(
            emulator_launched,
            [&]() {
                EXPECT_CALL(*mock_emulator_ptr, Kill(SIGTERM)).WillOnce([&](int) {
                    // Shutdown lock must remain held while waiting for QEMU to exit.
                    EXPECT_TRUE(android::base::file::exists(snapshot_lock_dir));
                    event_loop->Post([&]() { emulator_exit_cb(0, SIGTERM); }).IgnoreError();
                });
                event_loop
                        ->Post([&]() {
                            if (device_hub_output_cb) {
                                device_hub_output_cb(std::string(70 * 1024, 'x') + "\n");
                                device_hub_output_cb(
                                        "dyld: Library not loaded in /tmp/测试_🚀_é\r\n");
                                device_hub_output_cb("Fatal: no display available\n");
                            }
                            device_hub_exit_cb(0, SIGABRT);
                        })
                        .IgnoreError();
            },
            &device_hub_launched);

    absl::StatusOr<int> status =
            RunLauncherStatus(std::move(avd), /*reporter=*/nullptr,
                              /*crash_system=*/nullptr, std::move(session_lock));
    trigger.join();
    log.StopCapturingLogs();

    EXPECT_FALSE(status.ok());
    EXPECT_TRUE(absl::IsInternal(status.status())) << status.status();
    EXPECT_FALSE(android::base::file::exists(snapshot_lock_dir));
}

TEST_F(LauncherTest, DeviceHubAbnormalExitEscalatesToSigkillWhenEmulatorHangsOnShutdown) {
    auto avd = CreateMockAvd();
    opts.no_window = false;
    qemu_shutdown_timeout = absl::Milliseconds(50);

    absl::Notification device_hub_launched;
    absl::Notification emulator_launched;
    ::goldfish::async::ProcessLauncher::ExitCallback device_hub_exit_cb;
    ::goldfish::async::ProcessLauncher::ExitCallback emulator_exit_cb;
    MockManagedProcess* mock_emulator_ptr = nullptr;

    ExpectDeviceHubLaunch({
        .launched = &device_hub_launched,
        .exit_cb_out = &device_hub_exit_cb,
    });

    ExpectEmulatorLaunch(emulator_launched, emulator_exit_cb, &mock_emulator_ptr);

    std::thread trigger = TriggerEmulatorScript(
            emulator_launched,
            [&]() {
                testing::InSequence seq;
                EXPECT_CALL(*mock_emulator_ptr, Kill(SIGTERM)).Times(1);
                EXPECT_CALL(*mock_emulator_ptr, Kill(SIGKILL)).WillOnce([&](int) {
                    event_loop->Post([&]() { emulator_exit_cb(0, SIGKILL); }).IgnoreError();
                });
                event_loop->Post([&]() { device_hub_exit_cb(1, 0); }).IgnoreError();
            },
            &device_hub_launched);

    absl::StatusOr<int> status = RunLauncherStatus(std::move(avd));
    trigger.join();
    EXPECT_FALSE(status.ok());
}

TEST_F(LauncherTest, DeviceHubNonZeroExitDuringSignalShutdownIsIgnored) {
    auto avd = CreateMockAvd();
    opts.no_window = false;

    absl::Notification device_hub_launched;
    absl::Notification emulator_launched;
    absl::Notification callback_set;
    ::goldfish::async::ProcessLauncher::ExitCallback device_hub_exit_cb;
    ::goldfish::async::ProcessLauncher::ExitCallback emulator_exit_cb;
    ::goldfish::async::SignalHandlers::Callback launcher_signal_cb;
    MockManagedProcess* mock_emulator_ptr = nullptr;

    EXPECT_CALL(*mock_signal_handlers, SetCallback(_))
            .WillOnce([&](::goldfish::async::SignalHandlers::Callback signal_cb) {
                launcher_signal_cb = std::move(signal_cb);
                callback_set.Notify();
            });

    ExpectDeviceHubLaunch({
        .launched = &device_hub_launched,
        .exit_cb_out = &device_hub_exit_cb,
    });

    ExpectEmulatorLaunch(emulator_launched, emulator_exit_cb, &mock_emulator_ptr);

    absl::ScopedMockLog log(absl::MockLogDefault::kIgnoreUnexpected);
    EXPECT_CALL(log, Log(absl::LogSeverity::kError, _,
                         testing::HasSubstr("Android Device Hub UI process exited unexpectedly")))
            .Times(0);
    log.StartCapturingLogs();

    std::thread trigger = TriggerEmulatorScript(
            emulator_launched,
            [&]() {
                ASSERT_TRUE(callback_set.WaitForNotificationWithTimeout(absl::Seconds(5)));
                EXPECT_CALL(*mock_emulator_ptr, Kill(SIGINT)).Times(1);
                event_loop
                        ->Post([&]() {
                            launcher_signal_cb(SIGINT);
                            device_hub_exit_cb(1, 0);
                            emulator_exit_cb(0, 0);
                        })
                        .IgnoreError();
            },
            &device_hub_launched);

    EXPECT_EQ(RunLauncher(std::move(avd)), 0);
    trigger.join();
    log.StopCapturingLogs();
}

TEST_F(LauncherTest, SignalDuringDeviceHubFailureShutdownEscalatesToSigkillImmediately) {
    auto avd = CreateMockAvd();
    opts.no_window = false;
    qemu_shutdown_timeout = absl::Seconds(60);

    absl::Notification device_hub_launched;
    absl::Notification emulator_launched;
    absl::Notification callback_set;
    ::goldfish::async::ProcessLauncher::ExitCallback device_hub_exit_cb;
    ::goldfish::async::ProcessLauncher::ExitCallback emulator_exit_cb;
    ::goldfish::async::SignalHandlers::Callback launcher_signal_cb;
    MockManagedProcess* mock_emulator_ptr = nullptr;

    EXPECT_CALL(*mock_signal_handlers, SetCallback(_))
            .WillOnce([&](::goldfish::async::SignalHandlers::Callback signal_cb) {
                launcher_signal_cb = std::move(signal_cb);
                callback_set.Notify();
            });

    EXPECT_CALL(*mock_launcher, Launch(testing::Field(&::goldfish::async::LaunchConfig::exe_path,
                                                      emulator_paths.android_device_hub_binary),
                                       _))
            .WillOnce([&](const ::goldfish::async::LaunchConfig&,
                          ::goldfish::async::ProcessLauncher::ExitCallback exit_cb) {
                device_hub_exit_cb = std::move(exit_cb);
                auto process = std::make_unique<MockManagedProcess>();
                EXPECT_CALL(*process, GetPid()).WillRepeatedly(Return(5678));
                EXPECT_CALL(*process, Kill(_)).Times(0);
                device_hub_launched.Notify();
                return absl::StatusOr<std::unique_ptr<::goldfish::async::ManagedProcess>>(
                        std::move(process));
            });

    ExpectEmulatorLaunch(emulator_launched, emulator_exit_cb, &mock_emulator_ptr);

    std::thread trigger = TriggerEmulatorScript(
            emulator_launched,
            [&]() {
                ASSERT_TRUE(callback_set.WaitForNotificationWithTimeout(absl::Seconds(5)));
                testing::InSequence seq;
                EXPECT_CALL(*mock_emulator_ptr, Kill(SIGTERM)).Times(1);
                EXPECT_CALL(*mock_emulator_ptr, Kill(SIGKILL)).WillOnce([&](int) {
                    event_loop->Post([&]() { emulator_exit_cb(0, SIGKILL); }).IgnoreError();
                });
                event_loop
                        ->Post([&]() {
                            device_hub_exit_cb(1, 0);
                            launcher_signal_cb(SIGINT);
                        })
                        .IgnoreError();
            },
            &device_hub_launched);

    absl::StatusOr<int> status = RunLauncherStatus(std::move(avd));
    trigger.join();
    EXPECT_FALSE(status.ok());
    EXPECT_TRUE(absl::IsInternal(status.status())) << status.status();
}

TEST_F(LauncherTest, ShutdownFallsBackToKillWhenDiscoveryDirectoryIsEmpty) {
    auto avd = CreateMockAvd();
    user_paths.discovery_directory.clear();

    absl::Notification emulator_launched;
    absl::Notification callback_set;
    ::goldfish::async::ProcessLauncher::ExitCallback emulator_exit_cb;
    ::goldfish::async::SignalHandlers::Callback launcher_signal_cb;
    MockManagedProcess* mock_emulator_ptr = nullptr;

    EXPECT_CALL(*mock_signal_handlers, SetCallback(_))
            .WillOnce([&](::goldfish::async::SignalHandlers::Callback signal_cb) {
                launcher_signal_cb = std::move(signal_cb);
                callback_set.Notify();
            });

    ExpectEmulatorLaunch(emulator_launched, emulator_exit_cb, &mock_emulator_ptr);

    absl::ScopedMockLog log(absl::MockLogDefault::kIgnoreUnexpected);
    EXPECT_CALL(log, Log(absl::LogSeverity::kWarning, _,
                         testing::HasSubstr("Emulator discovery directory must not be empty")))
            .Times(1);
    log.StartCapturingLogs();

    std::thread trigger = TriggerEmulatorScript(
            emulator_launched,
            [&]() {
                EXPECT_CALL(*mock_emulator_ptr, Kill(SIGTERM)).WillOnce([&](int) {
                    event_loop->Post([&]() { emulator_exit_cb(0, 0); }).IgnoreError();
                });
                event_loop->Post([&]() { launcher_signal_cb(SIGTERM); }).IgnoreError();
            },
            &callback_set);

    EXPECT_EQ(RunLauncher(std::move(avd)), 0);
    trigger.join();
    log.StopCapturingLogs();
}

TEST_F(LauncherTest, ShutdownFallsBackToKillWhenDiscoveryDirectoryIsNotADirectory) {
    auto avd = CreateMockAvd();
    const fs::path not_a_dir = temp_dir / "测试_🚀_é" / "not_a_dir_file";
    fs::create_directories(not_a_dir.parent_path());
    std::ofstream(not_a_dir).close();
    user_paths.discovery_directory = not_a_dir;

    absl::Notification emulator_launched;
    absl::Notification callback_set;
    ::goldfish::async::ProcessLauncher::ExitCallback emulator_exit_cb;
    ::goldfish::async::SignalHandlers::Callback launcher_signal_cb;
    MockManagedProcess* mock_emulator_ptr = nullptr;

    EXPECT_CALL(*mock_signal_handlers, SetCallback(_))
            .WillOnce([&](::goldfish::async::SignalHandlers::Callback signal_cb) {
                launcher_signal_cb = std::move(signal_cb);
                callback_set.Notify();
            });

    ExpectEmulatorLaunch(emulator_launched, emulator_exit_cb, &mock_emulator_ptr);

    absl::ScopedMockLog log(absl::MockLogDefault::kIgnoreUnexpected);
    EXPECT_CALL(log,
                Log(absl::LogSeverity::kWarning, _,
                    testing::HasSubstr("Emulator discovery directory does not exist or is not a "
                                       "directory")))
            .Times(1);
    log.StartCapturingLogs();

    std::thread trigger = TriggerEmulatorScript(
            emulator_launched,
            [&]() {
                EXPECT_CALL(*mock_emulator_ptr, Kill(SIGTERM)).WillOnce([&](int) {
                    event_loop->Post([&]() { emulator_exit_cb(0, 0); }).IgnoreError();
                });
                event_loop->Post([&]() { launcher_signal_cb(SIGTERM); }).IgnoreError();
            },
            &callback_set);

    EXPECT_EQ(RunLauncher(std::move(avd)), 0);
    trigger.join();
    log.StopCapturingLogs();
}

TEST_F(LauncherTest, LaunchQemuReadOnlyHandlesFreshWipedAndSnapshottedAvdStates) {
#if defined(__aarch64__) || defined(_M_ARM64) || defined(__arm64__)
    constexpr std::string_view kAbi = "arm64-v8a";
#else
    constexpr std::string_view kAbi = "x86_64";
#endif
    const fs::path sysimg_dir = user_paths.sdk_directory / "sysimg";
    fs::create_directories(sysimg_dir / "data");
    std::ofstream(sysimg_dir / "data" / "empty_data_disk").close();
    for (const char* f :
         {"kernel-ranchu", "ramdisk.img", "system.img", "vendor.img", "encryptionkey.img",
          "VerifiedBootParams.textproto", "advancedFeatures.ini"}) {
        std::ofstream(sysimg_dir / f).close();
    }
    {
        std::ofstream bp(sysimg_dir / "build.prop");
        bp << "ro.system.build.version.sdk=36\nro.product.cpu.abi=" << kAbi
           << "\nro.build.type=userdebug\n";
    }

    auto create_real_avd = [&](const std::string& name) {
        const fs::path avd_dir = user_paths.avd_directory / (name + ".avd");
        fs::create_directories(avd_dir);
        {
            std::ofstream ini(user_paths.avd_directory / (name + ".ini"));
            ini << "path=" << avd_dir.string() << "\ntarget=android-36\n";
        }
        {
            std::ofstream cfg(avd_dir / "config.ini");
            cfg << "AvdId=" << name << "\nabi.type=" << kAbi
                << "\nimage.sysdir.1=sysimg\nhw.sdCard=yes\nsdcard.size=64M\n"
                   "hw.lcd.width=1080\nhw.lcd.height=2400\n";
        }
        return avd_dir;
    };

    opts.read_only = true;
    char partition_size[] = "64";
    opts.partition_size = partition_size;
    EmulatorPorts ports{.serial_number = 5554, .adb_port = 5555};
    ChardevEndpoints chardev_endpoints{.modem_simulator = "localhost:5678"};

    // 1. Fresh unbooted AVD (config.ini only): materializes userdata + sdcard.emu in ro_temp_dir,
    // leaving base_dir with only config.ini.
    {
        const fs::path base_dir = create_real_avd("fresh_ro");
        ASSERT_OK_AND_ASSIGN(
                auto avd, Avd::Load({.opts = opts, .user_paths = user_paths, .name = "fresh_ro"}));
        ASSERT_OK(avd->PrepareWritableState(
                {.read_only = true, .tmp_directory = temp_dir / "tmp"}));
        const fs::path ro_dir = avd->GetContentPath();

        LaunchQemu emulator{EmulatorConfig{ports,
                                           chardev_endpoints,
                                           {},
                                           user_paths,
                                           emulator_paths,
                                           *avd,
                                           opts,
                                           feature_flags,
                                           gpu_selection,
                                           std::nullopt,
                                           {}}};
        ASSERT_OK_AND_ASSIGN(const auto launch_cfg, emulator.launch_config());
        EXPECT_TRUE(android::base::file::is_file(ro_dir / "userdata.img"));
        EXPECT_TRUE(::goldfish::fsimage::IsValidQcow2Image(ro_dir / "userdata.img.qcow2"));
        EXPECT_TRUE(android::base::file::is_file(ro_dir / "sdcard.emu.img"));
        EXPECT_TRUE(::goldfish::fsimage::IsValidQcow2Image(ro_dir / "sdcard.emu.img.qcow2"));
        EXPECT_TRUE(::goldfish::fsimage::IsValidQcow2Image(ro_dir / "snapshots.qcow2",
                                                           /*allow_empty_backing_path=*/true));
        EXPECT_THAT(launch_cfg.args, testing::Not(testing::Contains("-loadvm")));
        EXPECT_THAT(launch_cfg.args, testing::Not(testing::Contains("-savevm")));
        EXPECT_FALSE(android::base::file::exists(base_dir / "userdata.img"));
        EXPECT_FALSE(android::base::file::exists(base_dir / "sdcard.emu.img"));
        EXPECT_FALSE(android::base::file::exists(base_dir / CORE_HARDWARE_INI));
    }

    // 2. Studio-created / Studio-wiped AVD (userdata.img + sdcard.img, no .qcow2s): wraps both
    // base .img files in QCoW2 overlays without creating .img files in ro_dir or mutating base_dir.
    {
        const fs::path base_dir = create_real_avd("studio_wiped_ro");
        {
            std::ofstream(base_dir / "userdata.img") << std::string(4096, 'u');
            std::ofstream(base_dir / "sdcard.img") << std::string(4096, 's');
        }
        ASSERT_OK_AND_ASSIGN(
                auto avd,
                Avd::Load({.opts = opts, .user_paths = user_paths, .name = "studio_wiped_ro"}));
        ASSERT_OK(avd->PrepareWritableState(
                {.read_only = true, .tmp_directory = temp_dir / "tmp"}));
        const fs::path ro_dir = avd->GetContentPath();

        LaunchQemu emulator{EmulatorConfig{ports,
                                           chardev_endpoints,
                                           {},
                                           user_paths,
                                           emulator_paths,
                                           *avd,
                                           opts,
                                           feature_flags,
                                           gpu_selection,
                                           std::nullopt,
                                           {}}};
        ASSERT_OK_AND_ASSIGN(const auto launch_cfg, emulator.launch_config());
        EXPECT_FALSE(android::base::file::exists(ro_dir / "userdata.img"));
        EXPECT_FALSE(android::base::file::exists(ro_dir / "sdcard.img"));
        EXPECT_FALSE(android::base::file::exists(ro_dir / "sdcard.emu.img"));
        EXPECT_THAT(::goldfish::fsimage::ReadQcow2BackingPath(ro_dir / "userdata.img.qcow2"),
                    ::absl_testing::IsOkAndHolds(base_dir / "userdata.img"));
        EXPECT_THAT(::goldfish::fsimage::ReadQcow2BackingPath(ro_dir / "sdcard.img.qcow2"),
                    ::absl_testing::IsOkAndHolds(base_dir / "sdcard.img"));
        EXPECT_FALSE(android::base::file::exists(base_dir / "userdata.img.qcow2"));
        EXPECT_FALSE(android::base::file::exists(base_dir / "sdcard.img.qcow2"));
        EXPECT_THAT(launch_cfg.args, testing::Not(testing::Contains("-loadvm")));
    }

    // 3. Dirty AVD with Quickboot snapshot: stacks QCoW2 overlays onto base .qcow2s, isolates
    // snapshots.qcow2, omits -loadvm/-savevm, and leaves base snapshot metadata untouched.
    {
        const fs::path base_dir = create_real_avd("dirty_snap_ro");
        {
            std::ofstream(base_dir / "userdata.img") << std::string(4096, 'u');
            std::ofstream(base_dir / "sdcard.img") << std::string(4096, 's');
        }
        ASSERT_OK(::goldfish::fsimage::CreateQcow2Overlay(base_dir / "userdata.img.qcow2",
                                                          base_dir / "userdata.img"));
        ASSERT_OK(::goldfish::fsimage::CreateQcow2Overlay(base_dir / "sdcard.img.qcow2",
                                                          base_dir / "sdcard.img"));
        ASSERT_OK(::goldfish::fsimage::CreateQcow2Overlay(base_dir / "encryptionkey.img.qcow2",
                                                          sysimg_dir / "encryptionkey.img"));
        ASSERT_OK(::goldfish::fsimage::CreateQcow2Overlay(base_dir / "snapshots.qcow2",
                                                          android::base::StorageCapacity(0)));
        fs::create_directories(base_dir / "snapshots" / "default_boot");
        std::ofstream(base_dir / "snapshots" / "default_boot" / "version.txt") << "1\n";

        ASSERT_OK_AND_ASSIGN(
                auto avd,
                Avd::Load({.opts = opts, .user_paths = user_paths, .name = "dirty_snap_ro"}));
        ASSERT_OK(avd->PrepareWritableState(
                {.read_only = true, .tmp_directory = temp_dir / "tmp"}));
        const fs::path ro_dir = avd->GetContentPath();

        LaunchQemu emulator{EmulatorConfig{ports,
                                           chardev_endpoints,
                                           {},
                                           user_paths,
                                           emulator_paths,
                                           *avd,
                                           opts,
                                           feature_flags,
                                           gpu_selection,
                                           std::nullopt,
                                           {}}};
        ASSERT_OK_AND_ASSIGN(const auto launch_cfg, emulator.launch_config());
        EXPECT_THAT(::goldfish::fsimage::ReadQcow2BackingPath(ro_dir / "userdata.img.qcow2"),
                    ::absl_testing::IsOkAndHolds(base_dir / "userdata.img.qcow2"));
        EXPECT_THAT(::goldfish::fsimage::ReadQcow2BackingPath(ro_dir / "sdcard.img.qcow2"),
                    ::absl_testing::IsOkAndHolds(base_dir / "sdcard.img.qcow2"));
        EXPECT_THAT(::goldfish::fsimage::ReadQcow2BackingPath(ro_dir / "encryptionkey.img.qcow2"),
                    ::absl_testing::IsOkAndHolds(base_dir / "encryptionkey.img.qcow2"));
        EXPECT_FALSE(android::base::file::exists(ro_dir / "snapshots"));
        EXPECT_THAT(launch_cfg.args, testing::Not(testing::Contains("-loadvm")));
        EXPECT_THAT(launch_cfg.args, testing::Not(testing::Contains("-savevm")));
    }
}

struct ExitClassificationCase {
    const char* name;
    int exit_code;
    int term_signal;
    bool has_minidump;
    android::crashreport::ProcessType minidump_process_type =
            android::crashreport::ProcessType::kQemu;
    int64_t expected_crashes;
};

class LauncherExitClassificationTest : public LauncherTest,
                                       public testing::WithParamInterface<ExitClassificationCase> {
};

TEST_P(LauncherExitClassificationTest, ClassifiesCrashVsNonCrashExitsCorrectly) {
    const auto& tc = GetParam();
    auto avd = CreateMockAvd();
    ::goldfish::async::ProcessLauncher::ExitCallback emulator_exit_cb;
    absl::Notification launched;
    ExpectEmulatorLaunch(launched, emulator_exit_cb);

    std::thread trigger = TriggerEmulatorScript(launched, [&]() {
        event_loop
                ->Post([&, code = tc.exit_code, sig = tc.term_signal]() {
                    if (emulator_exit_cb) emulator_exit_cb(code, sig);
                })
                .IgnoreError();
    });

    const auto session_uuid = ::goldfish::metrics::Uuid::Generate();
    const std::string session_id = session_uuid.ToString();
    auto reporter = std::make_unique<::goldfish::metrics::MetricsReporter>(session_uuid);
    auto mock_writer = std::make_unique<MockMetricsWriter>();
    int64_t final_crashes = -1;
    EXPECT_CALL(*mock_writer, Write(_))
            .WillRepeatedly([&](::goldfish::metrics::MetricsEvent event) {
                if (event.as_event.emulator_details().has_crashes()) {
                    final_crashes = event.as_event.emulator_details().crashes();
                }
            });
    reporter->SetWriter(std::move(mock_writer));

    testing::NiceMock<MockCrashSystem> crash_system;
    absl::flat_hash_map<std::string, android::crashreport::CrashReportInfo> reports;
    if (tc.has_minidump) {
        reports.emplace(session_id, android::crashreport::CrashReportInfo{
                                        .uuid = "dump-1",
                                        .process_type = tc.minidump_process_type,
                                    });
    }
    ON_CALL(crash_system, GetReportsBySession()).WillByDefault(Return(reports));

    RunLauncher(std::move(avd), std::move(reporter), &crash_system);
    trigger.join();
    EXPECT_EQ(final_crashes, tc.expected_crashes);
}

INSTANTIATE_TEST_SUITE_P(
        AllExitClassifications, LauncherExitClassificationTest,
        testing::Values(
                ExitClassificationCase{
                    .name = "CrashSignal",
#ifdef _WIN32
                    .exit_code = static_cast<int>(0xC0000005U),
                    .term_signal = 0,
#else
                    .exit_code = 0,
                    .term_signal = SIGSEGV,
#endif
                    .has_minidump = false,
                    .expected_crashes = kMetricsCrashesConfirmed,
                },
                ExitClassificationCase{
                    .name = "MinidumpBackedExit",
                    .exit_code = 3,
                    .term_signal = 0,
                    .has_minidump = true,
                    .minidump_process_type = android::crashreport::ProcessType::kQemu,
                    .expected_crashes = kMetricsCrashesConfirmed,
                },
                ExitClassificationCase{
                    .name = "CleanExitIgnoresNonFatalMinidump",
                    .exit_code = 0,
                    .term_signal = 0,
                    .has_minidump = true,
                    .minidump_process_type = android::crashreport::ProcessType::kQemu,
                    .expected_crashes = kMetricsCrashesNone,
                },
                ExitClassificationCase{
                    .name = "LauncherMinidumpIgnoredForQemuExit",
                    .exit_code = 3,
                    .term_signal = 0,
                    .has_minidump = true,
                    .minidump_process_type = android::crashreport::ProcessType::kLauncher,
                    .expected_crashes = kMetricsCrashesNone,
                },
                ExitClassificationCase{
                    .name = "RpcTerminateExit",
                    .exit_code = android::base::kExitCodeTerminatedByRpc,
                    .term_signal = 0,
                    .has_minidump = false,
                    .expected_crashes = kMetricsCrashesNone,
                }),
        [](const testing::TestParamInfo<ExitClassificationCase>& info) { return info.param.name; });

}  // namespace
}  // namespace android::goldfish
