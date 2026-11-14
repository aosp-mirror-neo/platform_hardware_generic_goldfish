// Copyright (C) 2025 The Android Open Source Project
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
// http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS);
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include "launch_netsimd.h"

#include <chrono>
#include <filesystem>
#include <string_view>
#include <thread>

#include "absl/log/log.h"
#include "absl/strings/numbers.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_join.h"
#include "absl/strings/str_split.h"
#include "absl/time/time.h"
#include "google/protobuf/empty.pb.h"

#include "android/base/system.h"
#include "android/cmdline_option.h"
#include "android/emulation/control/absl_status_translate.h"
#include "android/goldfish/ini_file.h"
#include "android/status/status_macros.h"
#include "goldfish/async/launch_config.h"
#include "goldfish/network/dns_resolver.h"
#include "netsim/cell.grpc.pb.h"
#include "netsim/frontend.grpc.pb.h"

namespace android::goldfish::netsim {

namespace fs = std::filesystem;

namespace {

fs::path getEnvDir(std::string_view envvar, std::string_view subdir) {
    if (std::string env_p = android::base::System::Get()->EnvGet(envvar); !env_p.empty()) {
        return fs::path(env_p) / subdir;
    }
    LOG(WARNING) << "No discovery env for " << envvar << ", using tmp/";
    return fs::path("/tmp");
}

fs::path GetNetsimDiscoveryDir() {
    // $TMPDIR is the temp directory on buildbots (and Mac).
    if (std::string test_env_p = android::base::System::Get()->EnvGet("TMPDIR");
        !test_env_p.empty()) {
        return fs::path(test_env_p);
    }
#if defined(_WIN32)
    return getEnvDir("LOCALAPPDATA", "Temp");
#elif defined(__linux__)
    return getEnvDir("ANDROID_EMULATOR_DISCOVERY_DIR", "");
#elif defined(__APPLE__)
    return getEnvDir("HOME", "Library/Caches/TemporaryItems");
#else
#error This platform is not supported.
#endif
}

// Verifies that the target endpoint serves the `netsimd` gRPC protocol across
// `netsim.ini` discovery, explicit `-packet-streamer-endpoint` overrides, and
// newly spawned `netsimd` instances (preventing false positives when a dead
// `netsimd`'s port in `netsim.ini` is recycled to an unrelated HTTP/2 server
// or an explicit endpoint is not a live `netsimd`). Probe `CellService::List`
// first (`netsimd` registers it whether or not `--no-cli-ui` is passed, whereas
// `FrontendService` is omitted under `--no-cli-ui` when `NetsimCliUi` is
// disabled), and on `UNIMPLEMENTED` fall back to `FrontendService::GetVersion`
// for older `netsimd` builds that predate `CellService`.
absl::Status VerifyNetsimdGrpcServer(
        android::emulation::control::BlockingEmulatorGrpcClient& client,
        std::chrono::system_clock::time_point rpc_deadline) {
    using ::android::emulation::control::GrpcStatusToAbslStatus;
    {
        ASSIGN_OR_RETURN(auto cell_stub, client.Stub<::netsim::cell::CellService>());
        ASSIGN_OR_RETURN(auto context, client.NewContext());
        context->set_deadline(rpc_deadline);
        const ::netsim::cell::ListCellsRequest req;
        ::netsim::cell::ListCellsResponse resp;
        const absl::Status status =
                GrpcStatusToAbslStatus(cell_stub->List(context.get(), req, &resp));
        if (!absl::IsUnimplemented(status)) {
            return status;
        }
    }

    ASSIGN_OR_RETURN(auto stub, client.Stub<::netsim::frontend::FrontendService>());
    ASSIGN_OR_RETURN(auto context, client.NewContext());
    context->set_deadline(rpc_deadline);
    const ::google::protobuf::Empty req;
    ::netsim::frontend::VersionResponse resp;
    return GrpcStatusToAbslStatus(stub->GetVersion(context.get(), req, &resp));
}

}  // namespace

int NetsimConnector::ReadNetsimPort() {
    // TODO(whollins): Resolve this path with the others in launcher.cpp.
    // IniFile netsim_ini(mResolvedPaths.discovery_directory.parent_path().parent_path() /
    // "netsim.ini");
    IniFile netsim_ini(GetNetsimDiscoveryDir() / "netsim.ini");
    if (!netsim_ini.Read()) {
        VLOG(1) << "Failed to read netsim.ini";
        return 0;
    }
    return netsim_ini.GetInt("grpc.port", 0);
}

absl::StatusOr<NetsimConnection_ptr> NetsimConnector::ConnectToNetsim(
        const std::string& endpoint, absl::Duration connection_deadline) {
    VLOG(1) << "Trying to connect to netsimd at: " << endpoint;
    const auto rpc_deadline =
            std::chrono::system_clock::now() + absl::ToChronoMilliseconds(connection_deadline);
    android::emulation::control::Endpoint endpoint_config;
    endpoint_config.set_target(endpoint);

    ASSIGN_OR_RETURN(auto client, android::emulation::control::EmulatorGrpcClientBuilder()
                                          .WithEndpoint(endpoint_config)
                                          .BuildBlocking());
    RETURN_IF_ERROR(client->Connect(connection_deadline));
    if (absl::Status probe = VerifyNetsimdGrpcServer(*client, rpc_deadline); !probe.ok()) {
        const std::string detail = probe.message().empty() ? absl::StatusCodeToString(probe.code())
                                                           : std::string(probe.message());
        return absl::Status(probe.code(),
                            absl::StrCat("gRPC server at '", endpoint,
                                         "' failed the netsimd probe (CellService::List, "
                                         "FrontendService::GetVersion): ",
                                         detail));
    }
    return client;
}

absl::StatusOr<::goldfish::async::LaunchConfig> netsimd_launch_config(
        const std::filesystem::path& netsim_binary, const AndroidOptions& opts,
        const FeatureFlags& feature_flags) {
    using S = android_studio::EmulatorFeatureFlagState;
    const bool no_cli_ui = !feature_flags.IsEnabled(S::NETSIMCLIUI);
    const bool no_web_ui = !feature_flags.IsEnabled(S::NETSIMWEBUI);
    std::string host_dns = opts.dns_server ? opts.dns_server : "";
    if (host_dns.empty()) {
        if (auto al = ::goldfish::network::GetSystemDnsServers(); al.ok()) {
            host_dns = absl::StrJoin(al.value(), ",", [](std::string* out, const auto& ip) {
                absl::StrAppend(out, ::goldfish::network::ToString(ip));
            });
        } else {
            LOG(WARNING) << "Failed to retrieve the system DNS servers due to: " << al.status();
            LOG(WARNING) << "The network simulation will run with reduced functionality.";
        }
        VLOG(1) << "Netsim DNS set to: " << host_dns;
    }
    std::string_view http_proxy = opts.http_proxy ? opts.http_proxy : "";
    std::string_view netsim_args = opts.netsim_args ? opts.netsim_args : "";

    std::vector<std::string> args;
    if (no_cli_ui) {
        args.push_back("--no-cli-ui");
    }
    if (no_web_ui) {
        args.push_back("--no-web-ui");
    }
    if (!host_dns.empty()) {
        args.push_back(absl::StrCat("--host-dns=", host_dns));
    }
    if (!http_proxy.empty()) {
        args.push_back(absl::StrCat("--http-proxy=", http_proxy));
    }

    if (opts.verbose) {
        args.push_back("--logtostderr");
    }

    if (opts.netsim_startup_timeout && *opts.netsim_startup_timeout != '\0') {
        absl::Duration timeout;
        int64_t timeout_seconds = 0;
        if (absl::SimpleAtoi(opts.netsim_startup_timeout, &timeout_seconds)) {
            timeout = absl::Seconds(timeout_seconds);
        } else if (!absl::ParseDuration(opts.netsim_startup_timeout, &timeout)) {
            return absl::InvalidArgumentError(absl::StrCat(
                    "Invalid -netsim-startup-timeout value: '", opts.netsim_startup_timeout,
                    "'. Expected a duration (e.g. '30s' or '30000ms') or seconds."));
        }
        if (timeout <= absl::ZeroDuration()) {
            return absl::InvalidArgumentError(
                    absl::StrCat("-netsim-startup-timeout must be positive, got: '",
                                 opts.netsim_startup_timeout, "'"));
        }
        args.push_back(absl::StrCat("--startup-timeout=", absl::ToInt64Milliseconds(timeout)));
    }

    for (auto& flag : absl::StrSplit(netsim_args, " ", absl::SkipEmpty())) {
        args.push_back(std::string(flag));
    }

    LOG(INFO) << "Netsimd launch command: " << netsim_binary << " " << absl::StrJoin(args, " ");
    return ::goldfish::async::LaunchConfig{
        .exe_path = netsim_binary,
        .args = args,
        //.environment = {},
        .new_process_group = true,
        .stdio_mode = opts.netsim_stdout ? ::goldfish::async::LaunchConfig::StdioMode::kInherit
                                         : ::goldfish::async::LaunchConfig::StdioMode::kNone,
        .redirect_stderr_to_stdout = true,
    };
}

NetsimConnector::NetsimConnector(LaunchNetsimdFn launch_netsimd_on_loop,
                                 const std::atomic<bool>& shutting_down,
                                 std::optional<std::string> force_existing_netsimd_endpoint,
                                 ConnectFn connect_fn, PortReaderFn port_reader_fn)
        : launch_netsimd_fn_(std::move(launch_netsimd_on_loop))
        , shutting_down_(shutting_down)
        , force_existing_netsimd_endpoint_(std::move(force_existing_netsimd_endpoint))
        , connect_fn_(std::move(connect_fn))
        , get_netsimd_port_fn_(std::move(port_reader_fn)) {}

absl::StatusOr<NetsimConnection_ptr> NetsimConnector::Run() {
    if (shutting_down_) {
        return absl::CancelledError(
                "Cancelled netsimd connection sequence: emulator is shutting down");
    }
    if (force_existing_netsimd_endpoint_ && !force_existing_netsimd_endpoint_->empty()) {
        VLOG(1) << "Trying to connect to existing netsimd at: "
                << *force_existing_netsimd_endpoint_;
        return connect_fn_(*force_existing_netsimd_endpoint_, absl::Seconds(5));
    }

    int existing_port = get_netsimd_port_fn_();
    if (existing_port != 0) {
        // Already running netsimd (or discovery file not cleaned up)
        VLOG(1) << "Found existing netsim.ini with port: " << existing_port;
        auto conn = connect_fn_(absl::StrCat("localhost:", existing_port), absl::Seconds(5));
        if (conn.ok()) {
            VLOG(1) << "Launcher connection to existing netsimd established at port: "
                    << existing_port;
            return conn;
        }
        LOG(WARNING) << "Existing netsimd at port " << existing_port
                     << " is unreachable or not a netsimd server (" << conn.status()
                     << "). Assuming stale discovery file; proceeding to launch a new instance.";
    }

    if (shutting_down_) {
        return absl::CancelledError("Cancelled netsimd process launch: emulator is shutting down");
    }

    VLOG(1) << "No running netsimd found, launching netsimd...";
    RETURN_IF_ERROR(launch_netsimd_fn_());
    if (auto port = WaitForNewPort(existing_port, absl::Seconds(15)); !port.ok()) {
        LOG(WARNING) << "Failed to detect new netsimd port within 15s: " << port.status();
        return port.status();
    } else {
        if (auto conn = connect_fn_(absl::StrCat("localhost:", *port), absl::Seconds(5));
            conn.ok()) {
            VLOG(1) << "Launcher connection to netsim established at port: " << *port;
            return conn;
        } else {
            LOG(WARNING) << "Failed to connect to newly launched netsimd at port " << *port << ": "
                         << conn.status();
            return conn.status();
        }
    }
}

absl::StatusOr<int> NetsimConnector::WaitForNewPort(int old_port, absl::Duration timeout) {
    const auto deadline = absl::Now() + timeout;
    constexpr auto kPollInterval = std::chrono::milliseconds(50);

    while (absl::Now() < deadline && !shutting_down_) {
        int new_port = get_netsimd_port_fn_();
        if (new_port != 0 && new_port != old_port) {
            VLOG(1) << "netsim.ini updated with new grpc.port: " << new_port;
            return new_port;
        }
        std::this_thread::sleep_for(kPollInterval);
    }

    if (shutting_down_) {
        return absl::CancelledError(
                "Cancelled netsimd waiting for port: emulator is shutting down");
    }
    return absl::DeadlineExceededError(absl::StrCat(
            "Timed out after ", absl::FormatDuration(timeout),
            " waiting for the newly launched netsimd process to write its gRPC port to "
            "netsim.ini"));
}

}  // namespace android::goldfish::netsim
