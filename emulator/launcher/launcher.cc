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

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "absl/log/log.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/numbers.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_split.h"
#include "absl/strings/substitute.h"
#include "absl/time/clock.h"
#include "absl/time/time.h"

#include "android/base/system.h"
#include "android/cmdline_option.h"
#include "android/crashreport/crash_annotations.h"
#include "android/crashreport/crash_reporter.h"
#include "android/crashreport/crash_system.h"
#include "android/emulation/control/absl_status_translate.h"
#include "android/emulation/control/emulator_grpc_client.h"
#include "android/goldfish/avd.h"
#include "android/goldfish/constants.h"
#include "android/goldfish/input_paths.h"
#include "android/status/status_macros.h"
#include "emulator_controller.grpc.pb.h"
#include "exit_classifier.h"
#include "goldfish/async/async_socket_server.h"
#include "goldfish/async/libuv_event_loop.h"
#include "goldfish/async/libuv_process_launcher.h"
#include "goldfish/async/libuv_signal_handlers.h"
#include "goldfish/async/libuv_socket_factory.h"
#include "goldfish/async/when_all.h"
#include "goldfish/discovery/emulator_advertisement.h"
#include "goldfish/file/file.h"
#include "goldfish/file/file_lock.h"
#include "goldfish/metrics/metrics_reporter.h"
#include "goldfish/metrics/snapshot_metrics.h"
#include "goldfish/metrics/studio_file_metrics_writer.h"
#include "goldfish/modem_simulator/modem_simulator_service.h"
#include "goldfish/network/endpoint.h"
#include "goldfish/timezone/host_timezone.h"
#include "host_info.h"
#include "launch_device_hub.h"
#include "launch_netsimd.h"
#include "launch_qemu/emulator_config.h"
#include "launch_qemu/launch_qemu.h"
#include "launch_qemu/snapshot_device.h"
#include "launcher_crash_annotations.h"
#include "legacy_console_controller.h"
#include "logging.h"
#include "output_buffer.h"

namespace android::goldfish {
namespace {

constexpr int kMinTcpPort = 1;
constexpr int kMaxTcpPort = 65535;
constexpr int kMaxPortsRangeStart = kMaxTcpPort - 1;
constexpr int kMinPortsRangeEnd = kMinTcpPort + 1;
constexpr int kDefaultPortsRangeStart = 5554;
constexpr int kDefaultPortsRangeEnd = 5585;

static_assert(kDefaultPortsRangeStart >= kMinTcpPort &&
              kDefaultPortsRangeStart <= kMaxPortsRangeStart);
static_assert(kDefaultPortsRangeEnd >= kMinPortsRangeEnd && kDefaultPortsRangeEnd <= kMaxTcpPort);
static_assert(kDefaultPortsRangeStart < kDefaultPortsRangeEnd);

struct PortRange {
    int start = -1;
    int end = -1;
};

// Parses and validates "-ports-search-range <start>,<end>" (half-open
// [start, end)), returning the default range [5554, 5585) when raw_value is
// null.
absl::StatusOr<PortRange> ParsePortsSearchRangeOption(const char* raw_value) {
    if (raw_value == nullptr) {
        return PortRange{.start = kDefaultPortsRangeStart, .end = kDefaultPortsRangeEnd};
    }
    const std::vector<std::string_view> parts = absl::StrSplit(raw_value, ',');
    if (parts.size() != 2) {
        return absl::InvalidArgumentError(
                absl::StrCat("Failed to parse -ports-search-range '", raw_value,
                             "': expected '<start>,<end>' (e.g. 5554,5585)."));
    }
    PortRange range;
    if (!absl::SimpleAtoi(parts[0], &range.start)) {
        return absl::InvalidArgumentError(
                absl::StrCat("Failed to parse start port from -ports-search-range '", raw_value,
                             "': expected an integer TCP port in [", kMinTcpPort, ", ",
                             kMaxPortsRangeStart, "]."));
    }
    if (!absl::SimpleAtoi(parts[1], &range.end)) {
        return absl::InvalidArgumentError(
                absl::StrCat("Failed to parse end port from -ports-search-range '", raw_value,
                             "': expected an integer TCP port in [", kMinPortsRangeEnd, ", ",
                             kMaxTcpPort, "]."));
    }
    if (range.start < kMinTcpPort || range.start > kMaxPortsRangeStart) {
        return absl::InvalidArgumentError(
                absl::StrCat("Invalid -ports-search-range start value ", range.start,
                             ": port must be in [", kMinTcpPort, ", ", kMaxPortsRangeStart, "]."));
    }
    if (range.end < kMinPortsRangeEnd || range.end > kMaxTcpPort) {
        return absl::InvalidArgumentError(absl::StrCat("Invalid -ports-search-range end value ",
                                                       range.end, ": port must be in [",
                                                       kMinPortsRangeEnd, ", ", kMaxTcpPort, "]."));
    }
    if (range.start >= range.end) {
        return absl::InvalidArgumentError(
                absl::StrCat("Invalid -ports-search-range [", range.start, ", ", range.end,
                             "): start (", range.start, ") must be less than end (", range.end,
                             ") so at least one console/ADB port pair fits in the range."));
    }
    return range;
}

absl::Status send_emulator_grpc_shutdown(int serial_number,
                                         const std::filesystem::path& discovery_directory) {
    if (discovery_directory.empty()) {
        return absl::InvalidArgumentError("Emulator discovery directory must not be empty");
    }
    if (!android::base::file::is_dir(discovery_directory)) {
        return absl::NotFoundError(
                absl::StrCat("Emulator discovery directory does not exist or is not a directory: ",
                             discovery_directory.string()));
    }
    // TODO it would be good to share this grpc connection with the telnet console.
    ASSIGN_OR_RETURN(
            auto client,
            android::emulation::control::EmulatorGrpcClientBuilder()
                    .ForDiscoveredEmulator(
                            {{"port.serial", std::to_string(serial_number)}},
                            ::goldfish::discovery::EmulatorAdvertisement(discovery_directory))
                    .BuildBlocking());
    RETURN_IF_ERROR(client->Connect(absl::Seconds(2)));

    ASSIGN_OR_RETURN(auto stub, client->Stub<android::emulation::control::EmulatorController>());
    ASSIGN_OR_RETURN(auto context, client->NewContext());
    context->set_deadline(std::chrono::system_clock::now() + std::chrono::milliseconds(500));

    android::emulation::control::VmRunState request;
    request.set_state(android::emulation::control::VmRunState::SHUTDOWN);
    google::protobuf::Empty response;
    return android::emulation::control::GrpcStatusToAbslStatus(
            stub->setVmState(context.get(), request, &response));
}

using ::goldfish::async::WhenAll;
using WhenAllChardevEndpoints = std::shared_ptr<WhenAll<ChardevEndpoints>>;

using ::goldfish::modem_simulator::ModemSimulatorService;

bool ShouldUseNetsim(const LauncherConfig& config) {
    if (config.opts.no_netsim) {
        return false;
    }
    const bool has_endpoint_override = config.opts.packet_streamer_endpoint != nullptr &&
                                       *config.opts.packet_streamer_endpoint != '\0';
    return has_endpoint_override || config.emulator_paths.HasNetsim();
}

void FillMissingField(std::string& dst, std::string&& fallback) {
    if (dst.empty()) {
        dst = std::move(fallback);
    }
}

LauncherConfig CompleteCrashAnnotations(LauncherConfig config) {
    auto& ann = config.crash_annotations;
    if (ann.core_version.empty() || ann.update_channel.empty() || ann.host_arch.empty() ||
        ann.cpu_brand.empty() || ann.host_env.empty()) {
        android::crashreport::SessionCrashAnnotations host_fallback;
        PopulateHostCrashAnnotations(host_fallback);
        FillMissingField(ann.core_version, std::move(host_fallback.core_version));
        FillMissingField(ann.update_channel, std::move(host_fallback.update_channel));
        FillMissingField(ann.host_arch, std::move(host_fallback.host_arch));
        FillMissingField(ann.cpu_brand, std::move(host_fallback.cpu_brand));
        FillMissingField(ann.host_env, std::move(host_fallback.host_env));
    }
    if (config.avd &&
        (ann.hypervisor.empty() || ann.avd_summary.empty() || ann.system_image_build.empty() ||
         ann.gpu_mode.empty() || ann.vulkan_icd.empty() ||
         (config.gpu_selection.active_vulkan_gpu.has_value() && ann.active_vulkan_gpu.empty()) ||
         (!config.gpu_selection.host_gpus.empty() && ann.host_gpus.empty()))) {
        android::crashreport::SessionCrashAnnotations avd_fallback;
        PopulateAvdAndGpuCrashAnnotations(avd_fallback, *config.avd, config.gpu_selection);
        FillMissingField(ann.hypervisor, std::move(avd_fallback.hypervisor));
        FillMissingField(ann.avd_summary, std::move(avd_fallback.avd_summary));
        FillMissingField(ann.system_image_build, std::move(avd_fallback.system_image_build));
        FillMissingField(ann.gpu_mode, std::move(avd_fallback.gpu_mode));
        FillMissingField(ann.vulkan_icd, std::move(avd_fallback.vulkan_icd));
        FillMissingField(ann.active_vulkan_gpu, std::move(avd_fallback.active_vulkan_gpu));
        FillMissingField(ann.host_gpus, std::move(avd_fallback.host_gpus));
    }
    ann.AttachToCrashReporter();
    return config;
}

void SetCrashPhase(std::string_view phase, bool exit_started) {
    auto& crash_reporter = android::crashreport::CrashReporter::Get();
    crash_reporter.SetAnnotation(android::crashreport::kAnnotationSessionPhase, phase);
    crash_reporter.SetAnnotation(android::crashreport::kAnnotationExitStarted,
                                 exit_started ? "true" : "false");
}

class Launcher {
  public:
    Launcher(LauncherConfig config)
            : config_(CompleteCrashAnnotations(std::move(config)))
            , use_netsim_(ShouldUseNetsim(config_))
            , is_embedded_device_hub_(config_.opts.qt_hide_window != 0)
            , host_timezone_(::goldfish::timezone::GetHostTimezone()) {
        SetCrashPhase("LAUNCHER", /*exit_started=*/false);
        config_.signal_handlers->SetCallback(
                [this](int signal) { forwarding_signal_handler(signal); });
        config_.event_loop
                .Post([this] {
                    if (auto s = setup_emulator_ports(config_.opts, config_.event_loop); !s.ok()) {
                        fail_startup(absl::Status(
                                s.code(), absl::StrCat("Failed to set ports: ", s.message())));
                        return;
                    }

                    auto chardevs = std::make_shared<WhenAll<ChardevEndpoints>>(
                            &config_.event_loop,
                            [this](ChardevEndpoints ce) { launch_emulator(ce); });

                    if (!config_.opts.no_netsim && !use_netsim_) {
                        LOG(WARNING)
                                << "netsimd binary not found in '"
                                << config_.emulator_paths.binary_directory.string()
                                << "'; emulated Wi-Fi, Bluetooth, UWB, and NFC radios are "
                                   "unavailable, and guest networking/telephony will fall back to "
                                   "QEMU SLIRP (eth0) and the host modem simulator. Pass "
                                   "'-packet-streamer-endpoint <uri>' to connect to an external "
                                   "netsimd instance, or '-no-netsim' to suppress this warning.";
                    }

                    if (use_netsim_) {
                        netsimd_connector_thread_ = std::thread([this, chardevs]() {
                            std::optional<std::string> endpoint_override;
                            if (const char* ep = config_.opts.packet_streamer_endpoint; ep && *ep) {
                                endpoint_override = ep;
                            }
                            netsim::NetsimConnector connector(
                                    [this] { return launch_netsimd(); }, shutting_down_,
                                    std::move(endpoint_override),
                                    config_.user_paths.netsim_discovery_directory);

                            if (auto connection = connector.Run(); connection.ok()) {
                                config_.event_loop
                                        .Post([this, res = *std::move(connection),
                                               chardevs = std::move(chardevs)]() mutable {
                                            VLOG(1) << "Launcher connection to netsim established";
                                            if (netsimd_connector_thread_.joinable()) {
                                                netsimd_connector_thread_.join();
                                            }
                                            netsimd_connection_ = std::move(res.grpc_client);
                                            chardevs->MutableResults().netsim_grpc =
                                                    netsimd_connection_->GetEndpoint().target();
                                            chardevs->MutableResults().netsim_websocket =
                                                    std::move(res.ws_endpoint);
                                        })
                                        .IgnoreError();
                            } else if (!shutting_down_) {
                                config_.event_loop
                                        .Post([this, status = connection.status()]() {
                                            fail_startup(absl::Status(
                                                    status.code(),
                                                    absl::StrCat("Emulator launch aborted: Failed "
                                                                 "to connect to netsimd (required "
                                                                 "for Wi-Fi, Bluetooth, and "
                                                                 "Telephony). Status: ",
                                                                 status.message())));
                                        })
                                        .IgnoreError();
                            }
                        });
                    }
                    if (!use_netsim_ ||
                        !UseNetsimModem(config_.opts.no_netsim_modem, config_.avd->ApiLevel())) {
                        config_.event_loop
                                .Post([this, chardevs]() { init_modem_simulator(chardevs); })
                                .IgnoreError();
                    }
                })
                .IgnoreError();
    }

    int emulator_exit_status() const { return emulator_exit_status_; }
    const absl::Status& startup_status() const { return startup_status_; }

    void join_shutdown_thread() {
        if (netsimd_connector_thread_.joinable()) {
            netsimd_connector_thread_.join();
        }
        if (shutdown_thread_.joinable()) {
            shutdown_thread_.join();
        }
    }

  private:
    void fail_startup(absl::Status status) { fail_or_stop_emulator(std::move(status)); }

    void fail_or_stop_emulator(absl::Status status) {
        if (startup_status_.ok()) {
            startup_status_ = std::move(status);
        }
        if (auto* p = emulator_process_.get()) {
            SetCrashPhase("EXIT_GENERAL", /*exit_started=*/true);
            initiate_emulator_shutdown(*p, SIGTERM);
        } else {
            shutdown();
        }
    }

    void initiate_emulator_shutdown(::goldfish::async::ManagedProcess& emulator_proc,
                                    int fallback_signal) {
        if (qemu_shutdown_requested_) {
            return;
        }
        qemu_shutdown_requested_ = true;
        SetCrashPhase("EXIT_GENERAL", /*exit_started=*/true);
        device_hub_discovery_timer_.reset();
        if (quickboot_save_enabled_ && !shutdown_snapshot_lock_.has_value()) {
            shutdown_snapshot_lock_ = config_.avd_session_lock.AcquireShutdownSnapshotLock();
        }
        if (auto s = send_emulator_grpc_shutdown(ports_.serial_number,
                                                 config_.user_paths.discovery_directory);
            !s.ok()) {
            const int child_sig = NormalizeKillSignalForChild(fallback_signal);
            LOG(WARNING) << "Graceful gRPC shutdown failed; falling back to forceful kill with "
                            "signal: "
                         << child_sig << " (from " << fallback_signal << ") - " << s;
            // Note that on Windows this terminates the child via TerminateProcess().
            emulator_proc.Kill(child_sig);
        }
        qemu_shutdown_timeout_ = config_.event_loop.ScheduleDelayed(
                [this] {
                    if (auto* proc = emulator_process_.get()) {
                        LOG(WARNING)
                                << "Emulator did not exit within " << config_.qemu_shutdown_timeout
                                << " after shutdown request; sending SIGKILL";
                        proc->Kill(SIGKILL);
                    }
                },
                config_.qemu_shutdown_timeout);
    }

    void forwarding_signal_handler(int signum) {
        VLOG(1) << "forwarding_signal_handler called with signum: " << signum;
        if (shutting_down_) {
            return;
        }
        if (auto* p = emulator_process_.get()) {
            if (qemu_shutdown_requested_) {
                // If the user has sent another signal, e.g. another INT or TERM, then they
                // must really want us to exit immediately so don't wait any longer.
                LOG(WARNING)
                        << "Signal " << signum
                        << " received while already shutting down; sending SIGKILL to emulator";
                qemu_shutdown_timeout_.reset();
                p->Kill(SIGKILL);
                return;
            }
            LOG(ERROR) << "Signal received, sending shutdown command to emulator: " << signum;
            initiate_emulator_shutdown(*p, signum);
        } else {
            // If there is no emulator process yet then we want to shutdown directly.
            shutdown();
        }
    }

    void init_modem_simulator(const WhenAllChardevEndpoints& chardevs) {
        std::optional<std::filesystem::path> icc_profile_override;
        if (const char* icc_profile = config_.opts.icc_profile) {
            icc_profile_override = std::filesystem::path(icc_profile);
        }

        modem_simulator_service_ = ModemSimulatorService::Create(
                *config_.avd, icc_profile_override,
                ::goldfish::timezone::GetGuestTimezone(config_.opts.timezone, host_timezone_)
                        .value_or(""));
        if (modem_simulator_service_) {
            chardevs->MutableResults().modem_simulator =
                    modem_simulator_service_->ChardevEndpoint();
            chardevs->MutableResults().modem_simulator_host_id = modem_simulator_service_->HostId();
        }
    }

    static absl::StatusOr<std::shared_ptr<::goldfish::async::AsyncSocketServer>>
    open_tcp_server_port(::goldfish::async::EventLoop& event_loop,
                         ::goldfish::async::AsyncSocketFactory& factory, int port) {
        using ::goldfish::network::ToEndpoint;
        using ::goldfish::network::ToIpv4Address;
        const auto k_ipv4_loopback = ToIpv4Address(127, 0, 0, 1);

        auto e = ToEndpoint(k_ipv4_loopback, port);
        auto sock = factory.CreateServer(&event_loop, std::move(e), [](auto) {
            VLOG(1) << "Ignoring connection to serial port reservation server";
            return false;
        });
        if (sock != nullptr) {
            return sock;
        }
        return absl::UnavailableError("unable to open server socket");
    }

    absl::Status hunt_for_free_telnet_port(
            ::goldfish::telnet::LegacyConsoleController& console_controller,
            const PortRange ports_range) {
        int port = ports_range.start;
        for (; port < ports_range.end; port += 2) {
            if (auto s = console_controller.Start(port); s.ok()) {
                ports_.serial_number = port;
                ports_.adb_port = port + 1;
                return absl::OkStatus();
            }
        }
        const int last_console_port = port - 2;
        const std::string probed_ports =
                ports_range.start == last_console_port
                        ? absl::StrCat(ports_range.start)
                        : absl::StrCat(ports_range.start, "-", last_console_port);
        return absl::UnavailableError(absl::StrCat(
                "No available emulator serial console port (", probed_ports, ") in range [",
                ports_range.start, ", ", ports_range.end,
                "). Close a running emulator or adjust -ports-search-range (or pass -port)."));
    }

    absl::Status setup_emulator_ports(const AndroidOptions& opts,
                                      ::goldfish::async::EventLoop& event_loop) {
        auto console_controller = std::make_unique<::goldfish::telnet::LegacyConsoleController>(
                *config_.socket_factory, &event_loop, *config_.metrics_reporter);
        // -port/-ports skip the free port search, so they may run with only IPv6
        // loopback (b/505949436).
        constexpr auto kExplicitPort =
                ::goldfish::telnet::LegacyConsoleController::LoopbackRequirement::kAnyFamily;
        if (opts.ports) {
            // Format should be console_port,adb_port
            std::vector<std::string_view> parts = absl::StrSplit(opts.ports, ',');
            if (parts.size() != 2) {
                return absl::InvalidArgumentError(
                        absl::StrCat("Failed to parse -ports: ", opts.ports));
            }
            if (!absl::SimpleAtoi(parts[0], &ports_.serial_number)) {
                return absl::InvalidArgumentError(absl::StrCat(
                        "Failed to parse serial port number from -ports: ", opts.ports));
            }
            if (!absl::SimpleAtoi(parts[1], &ports_.adb_port)) {
                return absl::InvalidArgumentError(
                        absl::StrCat("Failed to parse ADB port number from -ports: ", opts.ports));
            }
            if (auto s = console_controller->Start(ports_.serial_number, kExplicitPort); !s.ok()) {
                return s;
            }
        } else if (opts.port) {
            // opts.port specifies the telnet console port and by default ADB port is that +1
            int port;
            if (!absl::SimpleAtoi(opts.port, &port)) {
                return absl::InvalidArgumentError(
                        absl::StrCat("Failed to parse serial port number from -port ", opts.port));
            }
            ports_.serial_number = port;
            ports_.adb_port = port + 1;
            if (auto s = console_controller->Start(port, kExplicitPort); !s.ok()) {
                return s;
            }
        } else {
            ASSIGN_OR_RETURN(const PortRange ports_range,
                             ParsePortsSearchRangeOption(opts.ports_search_range));
            RETURN_IF_ERROR(hunt_for_free_telnet_port(*console_controller, ports_range));
        }

        if (ports_.adb_port < 5555 || ports_.adb_port > 5585) {
            LOG(WARNING)
                    << "ADB port specified is out of range [5555,5585], adb may not work properly: "
                    << ports_.adb_port;
        }
        if (ports_.adb_port % 2 != 1) {
            LOG(WARNING) << "ADB port specified is not an odd number, adb may not work properly: "
                         << ports_.adb_port;
        }

        console_controller_ = std::move(console_controller);
        return absl::OkStatus();
    }

    static constexpr absl::Duration kDeviceHubDiscoveryPollInterval = absl::Milliseconds(50);

    bool is_qemu_discovery_ready() const {
        if (qemu_pid_ <= 0 || config_.user_paths.discovery_directory.empty()) {
            return false;
        }
        const std::filesystem::path discovery_file =
                config_.user_paths.discovery_directory / absl::StrCat("pid_", qemu_pid_, ".ini");
        if (!android::base::file::exists(discovery_file)) {
            return false;
        }
        auto size = android::base::file::file_size(discovery_file);
        return size.ok() && size->Bytes() > 0;
    }

    void schedule_device_hub_launch() {
        const absl::Time deadline = absl::Now() + config_.device_hub_discovery_timeout;
        device_hub_discovery_timer_ = config_.event_loop.ScheduleRepeating(
                [this, deadline]() -> bool {
                    if (shutting_down_ || qemu_shutdown_requested_ || !emulator_process_) {
                        return false;
                    }
                    if (is_qemu_discovery_ready()) {
                        launch_device_hub();
                        return false;
                    }
                    if (absl::Now() >= deadline) {
                        const std::filesystem::path discovery_file =
                                config_.user_paths.discovery_directory /
                                absl::StrCat("pid_", qemu_pid_, ".ini");
                        if (is_embedded_device_hub_) {
                            LOG(WARNING)
                                    << "Timed out after "
                                    << absl::FormatDuration(config_.device_hub_discovery_timeout)
                                    << " waiting for emulator discovery file '"
                                    << discovery_file.string()
                                    << "' before launching embedded Android Device Hub helper; "
                                       "emulator continues running, and Extended Controls will be "
                                       "unavailable. Re-run with '-verbose' to inspect QEMU gRPC "
                                       "startup logs.";
                            return false;
                        }
                        const std::string msg = absl::StrCat(
                                "Timed out after ",
                                absl::FormatDuration(config_.device_hub_discovery_timeout),
                                " waiting for emulator discovery file '", discovery_file.string(),
                                "' before launching Android Device Hub. Re-run with '-verbose' to "
                                "inspect QEMU gRPC startup logs, or pass '-no-window' to run "
                                "headless.");
                        LOG(ERROR) << msg;
                        fail_or_stop_emulator(absl::DeadlineExceededError(msg));
                        return false;
                    }
                    return true;
                },
                absl::ZeroDuration(), kDeviceHubDiscoveryPollInterval);
    }

    void device_hub_exit(int64_t exit_status, int term_signal) {
        device_hub_process_.reset();
        const OutputBuffer::Contents output = device_hub_output_.Take();
        const bool shutdown_in_progress = shutting_down_ || qemu_shutdown_requested_;
        if (is_embedded_device_hub_) {
            ::goldfish::launcher::device_hub::LogEmbeddedExit(exit_status, term_signal,
                                                              shutdown_in_progress, output);
            return;
        }
        const auto outcome = ::goldfish::launcher::device_hub::ClassifyWindowedExit(
                exit_status, term_signal, shutdown_in_progress, output);
        switch (outcome.disposition) {
        case ::goldfish::launcher::device_hub::ExitDisposition::kIgnoredDuringShutdown:
            return;
        case ::goldfish::launcher::device_hub::ExitDisposition::kStopEmulatorCleanly:
            if (auto* p = emulator_process_.get()) {
                initiate_emulator_shutdown(*p, SIGTERM);
            } else {
                shutdown();
            }
            return;
        case ::goldfish::launcher::device_hub::ExitDisposition::kUnexpectedFailure:
            fail_or_stop_emulator(outcome.status);
            return;
        }
    }

    void launch_device_hub() {
        if (shutting_down_ || qemu_shutdown_requested_) {
            return;
        }
        device_hub_output_.Clear();
        const ::goldfish::launcher::device_hub::LaunchOptions launch_options{
            .device_hub_binary = config_.emulator_paths.android_device_hub_binary,
            .serial_number = ports_.serial_number,
            .discovery_directory = config_.user_paths.discovery_directory,
            .excluded_library_dirs =
                    {
                        config_.emulator_paths.library_directory,
                        config_.emulator_paths.lib64_directory,
                    },
            .verbose = config_.opts.verbose != 0,
            .output_callback = [this](std::string_view chunk) { device_hub_output_.Append(chunk); },
        };
        auto device_hub_config =
                is_embedded_device_hub_
                        ? ::goldfish::launcher::device_hub::BuildEmbeddedLaunchConfig(
                                  launch_options)
                        : ::goldfish::launcher::device_hub::BuildWindowedLaunchConfig(
                                  launch_options);
        if (!device_hub_config.ok()) {
            if (is_embedded_device_hub_) {
                LOG(WARNING) << "Failed to configure embedded Android Device Hub helper: "
                             << device_hub_config.status().message()
                             << " Emulator continues running without Extended Controls.";
                return;
            }
            const std::string msg = absl::StrCat(
                    "Failed to configure Android Device Hub launch: ",
                    device_hub_config.status().message());
            LOG(ERROR) << msg;
            fail_or_stop_emulator(absl::Status(device_hub_config.status().code(), msg));
            return;
        }
        auto proc = config_.process_launcher->Launch(
                *std::move(device_hub_config),
                [this](int64_t status, int signal) { device_hub_exit(status, signal); });
        if (!proc.ok()) {
            if (is_embedded_device_hub_) {
                LOG(WARNING) << "Failed to launch embedded Android Device Hub helper at '"
                             << config_.emulator_paths.android_device_hub_binary.string()
                             << "': " << proc.status().message()
                             << "; emulator continues running, and Extended Controls will be "
                                "unavailable. Verify executable permissions under "
                                "'android-device-hub'.";
                return;
            }
            const std::string msg = absl::StrCat(
                    "Failed to launch Android Device Hub at '",
                    config_.emulator_paths.android_device_hub_binary.string(),
                    "': ", proc.status().message(),
                    ". Verify executable permissions or pass '-no-window' to run headless.");
            LOG(ERROR) << msg;
            fail_or_stop_emulator(absl::Status(proc.status().code(), msg));
            return;
        }
        device_hub_process_ = *std::move(proc);
        LOG(INFO) << "Running Android Device Hub as pid: " << device_hub_process_->GetPid();
    }

    void netsimd_exit(int64_t exit_status, int term_signal) {
        LOG(INFO) << "Netsimd exited with status " << exit_status << ", signal " << term_signal;
        netsimd_process_.reset();
    }

    absl::Status launch_netsimd() {
        return config_.event_loop.PostAndWait([this]() -> absl::Status {
            if (shutting_down_) {
                return absl::CancelledError(
                        "Cancelled netsimd launch: emulator launcher is shutting down");
            }

            ASSIGN_OR_RETURN(auto netsim_config,
                             netsim::netsimd_launch_config(config_.emulator_paths.netsim_binary,
                                                           config_.opts, config_.feature_flags));
            ASSIGN_OR_RETURN(auto proc, config_.process_launcher->Launch(
                                                netsim_config, [this](int64_t status, int signal) {
                                                    netsimd_exit(status, signal);
                                                }));
            netsimd_process_ = std::move(proc);
            VLOG(1) << "Running netsimd as pid: " << netsimd_process_->GetPid();
            config_.process_launcher->ForgetProcess(*netsimd_process_);
            return absl::OkStatus();
        });
    }

    void finalize_qemu_spool_files() const {
        if (config_.metrics_writer_config.type == ::goldfish::metrics::MetricsWriterType::kStudio &&
            qemu_pid_ > 0 && !config_.metrics_writer_config.studio_spool_dir.empty() &&
            config_.metrics_reporter) {
            ::goldfish::metrics::StudioFileMetricsWriter::FinalizeProcessFiles(
                    config_.metrics_writer_config.studio_spool_dir,
                    config_.metrics_reporter->session_id(), static_cast<uint32_t>(qemu_pid_));
        }
    }

    bool has_qemu_minidump() const {
        if (!config_.metrics_reporter || config_.crash_system == nullptr) {
            return false;
        }
        const auto reports = config_.crash_system->GetReportsBySession();
        const auto it = reports.find(config_.metrics_reporter->session_id());
        return it != reports.end() &&
               it->second.process_type != android::crashreport::ProcessType::kLauncher;
    }

    void emulator_exit(int64_t exit_status, int term_signal) {
        LOG(INFO) << "emulator exited with status " << exit_status << ", signal " << term_signal;
        qemu_shutdown_requested_ = false;
        qemu_shutdown_timeout_.reset();
        device_hub_discovery_timer_.reset();
        emulator_exit_status_ = static_cast<int>(exit_status);
        emulator_process_.reset();

        finalize_qemu_spool_files();

        const bool confirmed_crash = IsConfirmedCrashExit({
            .exit_status = exit_status,
            .term_signal = term_signal,
            .has_minidump =
                    ShouldCheckMinidumpForExit(exit_status, term_signal) && has_qemu_minidump(),
        });
        const int64_t crashes = confirmed_crash ? kMetricsCrashesConfirmed : kMetricsCrashesNone;
        LOG(INFO) << "Emulator exit crashes=" << crashes;

        if (config_.metrics_reporter) {
            config_.metrics_reporter->Report([crashes](android_studio::AndroidStudioEvent& event) {
                event.mutable_emulator_details()->set_crashes(crashes);
            });
        }

        shutdown();
    }

    void launch_emulator(ChardevEndpoints chardev_endpoints) {
        if (shutting_down_) {
            return;
        }
        AndroidOptions qemu_opts = config_.opts;
        if (!use_netsim_) {
            qemu_opts.no_netsim = true;
        }
        LaunchQemu emulator{EmulatorConfig{ports_,
                                           chardev_endpoints,
                                           {
                                               .session_id = config_.metrics_reporter->session_id(),
                                               .writer_config = config_.metrics_writer_config,
                                           },
                                           config_.user_paths,
                                           config_.emulator_paths,
                                           *config_.avd,
                                           qemu_opts,
                                           config_.feature_flags,
                                           config_.gpu_selection,
                                           host_timezone_,
                                           config_.crash_annotations}};

        if (auto emulator_config = emulator.launch_config(); emulator_config.ok()) {
            if (const auto* snapshot = emulator.get<SnapshotDevice>("snapshot")) {
                quickboot_save_enabled_ =
                        (snapshot->save_status() == SnapshotDevice::SaveStatus::kSaving);
                android::crashreport::CrashReporter::Get().SetAnnotation(
                        android::crashreport::kAnnotationSnapshots,
                        android::crashreport::FormatSnapshotsForCrashAnnotation({
                            .enabled = snapshot->snapshots_enabled(),
                            .snapshot_version = kSnapshotVersion,
                            .quickboot = snapshot->is_enabled(),
                        }));
            }

            if (auto s = config_.process_launcher->Launch(
                        *std::move(emulator_config),
                        [this](int64_t status, int signal) { emulator_exit(status, signal); });
                s.ok()) {
                emulator_process_ = *std::move(s);
                qemu_pid_ = emulator_process_->GetPid();
                LOG(INFO) << "Running emulator as pid: " << qemu_pid_;
                SetCrashPhase("INIT_GENERAL", /*exit_started=*/false);
                report_host_info_metrics();
                report_quickboot_metrics(emulator);
                if (ShouldLaunchDeviceHub(config_.opts)) {
                    if (is_embedded_device_hub_ &&
                        (config_.opts.no_grpc || !config_.emulator_paths.HasAndroidDeviceHub())) {
                        VLOG(1) << "Skipping embedded Android Device Hub helper launch";
                    } else {
                        schedule_device_hub_launch();
                    }
                }
            } else {
                fail_startup(
                        absl::Status(s.status().code(),
                                     absl::StrCat("Fatal error whilst launching the emulator: ",
                                                  s.status().message())));
            }
        } else {
            fail_startup(absl::Status(emulator_config.status().code(),
                                      absl::StrCat("Fatal error whilst launching the emulator: ",
                                                   emulator_config.status().message())));
        }
    }

    void report_quickboot_metrics(const LaunchQemu& emulator) {
        if (const auto* snapshot = emulator.get<SnapshotDevice>("snapshot")) {
            ::goldfish::metrics::ReportQuickbootSkippedMetrics(
                    *config_.metrics_reporter, snapshot->load_status(), snapshot->save_status());
        }
    }

    void report_host_info_metrics() {
        config_.metrics_reporter->Report([this](android_studio::AndroidStudioEvent& event) {
            android::goldfish::FillEmulatorHostEvent(
                    event, *config_.avd, config_.feature_flags,
                    /*launcher_pid=*/android::base::System::GetCurrentProcessPid(),
                    /*qemu_pid=*/emulator_process_->GetPid(), config_.opts.metrics_collection,
                    config_.opts.fuchsia, config_.gpu_selection);
        });
    }

    void shutdown() {
        if (shutting_down_.exchange(true)) {
            return;
        }
        SetCrashPhase("EXIT_GENERAL", /*exit_started=*/true);

        device_hub_discovery_timer_.reset();
        // Shut down Android Device Hub if it's running.
        if (auto* p = device_hub_process_.get()) {
            p->Kill(SIGTERM);
        }

        if (console_controller_) {
            if (auto s = console_controller_->Stop(); !s.ok()) {
                LOG(WARNING) << "Failed to gracefully stop console controller: " << s;
            }
            console_controller_.reset();
        }

        if (config_.metrics_reporter) {
            config_.metrics_reporter->Shutdown();
        }

        if (netsimd_connection_) {
            netsimd_connection_->Disconnect();
            netsimd_connection_.reset();
        }

        VLOG(1) << "Shutting down";
        shutdown_thread_ = std::thread([this] {
            // Shut down the signal handlers before the loop.
            config_.signal_handlers->close();
            // This can't run on the loop itself.
            if (auto s = config_.event_loop.ShutdownAndWait(absl::Seconds(10)); !s.ok()) {
                LOG(ERROR) << "Event loop shutdown error: " << s;
            } else {
                VLOG(1) << "Event loop shutdown succeeded";
            }
        });
    }

    // Declared before `config_` so ~Launcher() releases the Quickboot shutdown
    // snapshot lock last, after `config_.avd_session_lock` has already unlocked
    // `multiinstance.lock` and `hardware-qemu.ini.lock`.
    std::optional<android::base::file::ScopedFileLock> shutdown_snapshot_lock_;
    const LauncherConfig config_;
    const bool use_netsim_;
    const bool is_embedded_device_hub_;
    // The zoneinfo name of the host timezone, or std::nullopt if it is unknown.
    const std::optional<std::string> host_timezone_;

    EmulatorPorts ports_;
    std::unique_ptr<::goldfish::telnet::LegacyConsoleController> console_controller_;

    // Keep a handle open from the launcher to keep netsimd alive.
    // This should avoid any races between discovery and qemu device connection.
    netsim::NetsimConnection_ptr netsimd_connection_;

    std::thread netsimd_connector_thread_;

    // Declared before `device_hub_process_` so `~Launcher()` destroys the child
    // process (cancelling pipe callbacks) before destroying the output buffer.
    OutputBuffer device_hub_output_{OutputBuffer::kDefaultCapacity};
    std::unique_ptr<::goldfish::async::ManagedProcess> device_hub_process_;
    std::unique_ptr<::goldfish::async::ManagedProcess> netsimd_process_;
    std::unique_ptr<::goldfish::async::ManagedProcess> emulator_process_;
    ::goldfish::async::EventLoop::ScopedTimer device_hub_discovery_timer_;
    ::goldfish::async::EventLoop::ScopedTimer qemu_shutdown_timeout_;
    std::shared_ptr<ModemSimulatorService> modem_simulator_service_;

    int emulator_exit_status_ = 0;
    int64_t qemu_pid_ = 0;
    bool quickboot_save_enabled_ = false;
    absl::Status startup_status_ = absl::OkStatus();

    std::thread shutdown_thread_;

    std::atomic<bool> shutting_down_{false};
    bool qemu_shutdown_requested_ = false;
};

}  // namespace

absl::StatusOr<int> RunLauncher(LauncherConfig config) {
    auto& event_loop = config.event_loop;

    Launcher l(std::move(config));

    auto run_status = event_loop.Run();
    l.join_shutdown_thread();

    if (!run_status.ok()) {
        return absl::Status(run_status.code(), absl::StrCat("Event loop run failed with error: ",
                                                            run_status.message()));
    }

    if (!l.startup_status().ok()) {
        return l.startup_status();
    }

    return l.emulator_exit_status();
}

}  // namespace android::goldfish
