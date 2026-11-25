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
#pragma once

#include <algorithm>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "absl/log/log.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_format.h"
#include "absl/strings/str_join.h"
#include "absl/types/span.h"

#include "goldfish/async/async_socket_factory.h"
#include "goldfish/async/async_socket_server.h"
#include "goldfish/async/event_loop.h"
#include "goldfish/network/dns_resolver.h"
#include "goldfish/network/endpoint.h"
#include "goldfish/network/ip_endpoint.h"
#include "goldfish/network/un_endpoint.h"

namespace goldfish::vsock {

inline constexpr std::string_view kUnixForwarderPrefix = "unix:";

inline bool IsIpv4Endpoint(const goldfish::network::Endpoint& endpoint) {
    return std::holds_alternative<goldfish::network::Ipv4Endpoint>(endpoint);
}

inline bool IsUnixForwarderAddress(std::string_view address) {
    return address.starts_with(kUnixForwarderPrefix);
}

template <typename IsBootCompletedFn>
inline bool ShouldProbeGuestPort(bool wait_for_boot, IsBootCompletedFn&& is_boot_completed) {
    return !wait_for_boot || std::forward<IsBootCompletedFn>(is_boot_completed)();
}

inline std::string BuildForwarderServerAddress(const char* address, int host_port) {
    const std::string_view host =
            (address != nullptr && address[0] != '\0') ? std::string_view(address) : "localhost";
    if (IsUnixForwarderAddress(host)) {
        return std::string(host);
    }
    return absl::StrFormat("%s:%d", host, host_port);
}

inline std::string FormatForwarderEndpoint(const goldfish::network::Endpoint& endpoint) {
    if (const auto* un_ep = std::get_if<goldfish::network::UnEndpoint>(&endpoint)) {
        const std::string& addr = un_ep->Address();
        if (!addr.empty() && addr[0] == '\0') {
            return absl::StrCat("unix:@", std::string_view(addr).substr(1));
        }
        return absl::StrCat("unix:", addr);
    }
    return goldfish::network::ToString(endpoint);
}

struct ForwarderEndpointFormatter {
    void operator()(std::string* out, const goldfish::network::Endpoint& endpoint) const {
        out->append(FormatForwarderEndpoint(endpoint));
    }
};

// Resolves `address` into network endpoints. If `address` starts with "unix:",
// parses a Unix domain socket path (converting a leading '@' to a NUL byte for
// Linux abstract sockets). Otherwise resolves TCP endpoints, ordering IPv4
// before IPv6 while retaining all candidates for fallback binding.
inline absl::StatusOr<std::vector<goldfish::network::Endpoint>> ResolveForwarderEndpoints(
        const std::string& address) {
    if (IsUnixForwarderAddress(address)) {
        const std::string_view path = std::string_view(address).substr(kUnixForwarderPrefix.size());
        if (path.empty()) {
            return absl::InvalidArgumentError(
                    "Invalid vsock port forwarder Unix socket address 'unix:': path must not be "
                    "empty");
        }
        std::string socket_addr(path);
#if defined(__linux__)
        if (socket_addr[0] == '@') {
            if (socket_addr.size() == 1) {
                return absl::InvalidArgumentError(
                        "Invalid vsock port forwarder abstract Unix socket address 'unix:@': name "
                        "must not be empty");
            }
            socket_addr[0] = '\0';
        }
#endif
        auto un_ep = goldfish::network::UnEndpoint::Create(std::move(socket_addr));
        if (!un_ep.ok()) {
            return absl::Status(
                    un_ep.status().code(),
                    absl::StrFormat("Invalid vsock port forwarder Unix socket address '%s': %s",
                                    address, un_ep.status().message()));
        }
        return std::vector<goldfish::network::Endpoint>{
            goldfish::network::Endpoint(*std::move(un_ep))};
    }

    auto endpoints = goldfish::network::ResolveEndpoints(address);
    if (!endpoints.ok()) {
        return absl::Status(
                endpoints.status().code(),
                absl::StrFormat("Failed to resolve vsock port forwarder address '%s': %s; verify "
                                "the hostname or IP address syntax and DNS/hosts configuration",
                                address, endpoints.status().message()));
    }
    if (endpoints->empty()) {
        return absl::NotFoundError(absl::StrFormat(
                "No network endpoints found for vsock port forwarder address '%s': verify the "
                "hostname or IP address resolves to at least one IPv4 or IPv6 address",
                address));
    }

    std::stable_partition(endpoints->begin(), endpoints->end(), IsIpv4Endpoint);
    if (!IsIpv4Endpoint(endpoints->front())) {
        LOG(WARNING) << "Vsock port forwarder address '" << address
                     << "' did not resolve to an IPv4 endpoint (resolved: ["
                     << absl::StrJoin(*endpoints, ", ", ForwarderEndpointFormatter())
                     << "]); falling back to non-IPv4 endpoint "
                     << FormatForwarderEndpoint(endpoints->front());
    }
    return *std::move(endpoints);
}

struct BoundForwarderServer {
    std::shared_ptr<goldfish::async::AsyncSocketServer> server;
    goldfish::network::Endpoint endpoint;
};

// Attempts to bind an AsyncSocketServer to each endpoint in `endpoints` in
// order until one succeeds.
inline absl::StatusOr<BoundForwarderServer> BindForwarderServer(
        goldfish::async::AsyncSocketFactory& socket_factory,
        goldfish::async::EventLoop* client_loop,
        absl::Span<const goldfish::network::Endpoint> endpoints, int guest_port,
        const goldfish::async::AsyncSocketServer::ConnectCallback& connect_callback) {
    if (endpoints.empty()) {
        return absl::InvalidArgumentError(absl::StrFormat(
                "Cannot bind vsock port forwarder for guest port %d: no host endpoints provided; "
                "pass at least one resolved host endpoint",
                guest_port));
    }

    for (const auto& endpoint : endpoints) {
        VLOG(1) << "Trying to bind to " << FormatForwarderEndpoint(endpoint);
        if (auto server = socket_factory.CreateServer(client_loop, endpoint, connect_callback)) {
            VLOG(1) << "Successfully bound to " << FormatForwarderEndpoint(endpoint);
            return BoundForwarderServer{
                .server = std::move(server),
                .endpoint = endpoint,
            };
        }
        LOG(WARNING) << "Failed to bind vsock port forwarder for guest port " << guest_port
                     << " to host endpoint " << FormatForwarderEndpoint(endpoint)
                     << " (resolved candidates: ["
                     << absl::StrJoin(endpoints, ", ", ForwarderEndpointFormatter())
                     << "]); trying next endpoint if available";
    }

    return absl::UnavailableError(absl::StrFormat(
            "The VSockProxy that forwards the guest port: %d to the host: [%s] could not be "
            "created: all resolved host endpoints failed to bind; verify the host port is not "
            "already in use and the address family is enabled",
            guest_port, absl::StrJoin(endpoints, ", ", ForwarderEndpointFormatter())));
}

}  // namespace goldfish::vsock
