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

#include "goldfish/netsim/netsim_connection.h"

#include <memory>
#include <string>
#include <utility>

#include "absl/log/log.h"
#include "absl/status/status.h"
#include "absl/strings/str_cat.h"
#include "absl/time/clock.h"
#include "absl/time/time.h"

#include "android/emulation/control/emulator_grpc_client.h"
#include "android/status/status_macros.h"
#include "emulator/telnet/netsim_connection_provider.h"
#include "goldfish/avd/avd_info.h"
#include "netsim_connection_internal.h"

extern "C" {
// clang-format off
// IWYU pragma: begin_keep
#include "qemu/osdep.h"
#include <glib.h>
#include "hw/core/qdev.h"
#include "qapi/error.h"
#include "qapi/visitor.h"
#include "qom/object.h"
// IWYU pragma: end_keep
// clang-format on
}

namespace goldfish::netsim {

namespace {

constexpr absl::Duration kDefaultConnectionDeadline = absl::Seconds(15);
constexpr uint32_t kDefaultMaxRetries = 2;
constexpr absl::Duration kDefaultRetryInterval = absl::Seconds(1);

struct NetsimConnectionData {
    std::string endpoint;
    std::string ws_endpoint;
    absl::Duration deadline = kDefaultConnectionDeadline;
    uint32_t max_retries = kDefaultMaxRetries;
    absl::Duration retry_interval = kDefaultRetryInterval;
    std::shared_ptr<android::emulation::control::BlockingEmulatorGrpcClient> grpc_client;
};

struct NetsimConnectionDev {
    DeviceClass parent_class;
    NetsimConnectionData* data;
};

absl::StatusOr<std::unique_ptr<android::emulation::control::BlockingEmulatorGrpcClient>> Connect(
        const std::string& endpoint, absl::Duration deadline, uint32_t max_retries,
        absl::Duration retry_interval) {
    VLOG(1) << "netsim-connection: creating channel to netsimd endpoint - " << endpoint;

    android::emulation::control::Endpoint endpoint_config;
    endpoint_config.set_target(endpoint);

    ASSIGN_OR_RETURN(auto grpc_client,
                     android::emulation::control::EmulatorGrpcClientBuilder()
                             .WithEndpoint(endpoint_config)
                             // TODO(whollins): re-add interceptiors e.g.
                             //.WithInterceptor(std::make_unique<MetricsInterceptorFactory>());
                             .BuildBlocking());

    const uint32_t total_attempts = max_retries + 1;
    uint32_t attempt = 1;
    while (true) {
        if (auto s = grpc_client->Connect(deadline); s.ok()) {
            VLOG(1) << "netsim-connection: connected on attempt " << attempt;
            return grpc_client;
        } else {
            LOG(WARNING) << "netsim-connection: connection attempt " << attempt << "/"
                         << total_attempts << " failed: " << s;
            if (attempt == total_attempts) {
                return s;
            }
            ++attempt;
            absl::SleepFor(retry_interval);
            LOG(WARNING) << "netsim-connection: retrying connection to " << endpoint << " (attempt "
                         << attempt << "/" << total_attempts << ")";
        }
    }
}

// Captures a weak_ptr to grpc_client rather than calling get_connected_netsim_grpc_client() so
// off-BQL callers (gRPC worker threads, globalEventLoop timers, telnet console) never walk QEMU's
// BQL-guarded QOM tree via object_resolve_type_unambiguous().
::goldfish::telnet::NetsimConnectionProvider::ClientFactory MakeNetsimClientFactory(
        std::weak_ptr<android::emulation::control::BlockingEmulatorGrpcClient> weak_client,
        std::string endpoint) {
    return [weak_client = std::move(weak_client), endpoint = std::move(endpoint)]()
                   -> absl::StatusOr<std::shared_ptr<
                           android::emulation::control::BlockingEmulatorGrpcClient>> {
        auto locked_client = weak_client.lock();
        if (!locked_client) {
            return absl::UnavailableError(absl::StrCat(
                    "Failed to acquire netsimd gRPC client for endpoint '", endpoint,
                    "': netsim-connection device has been unrealized. Verify that the emulator is "
                    "still running."));
        }
        if (locked_client->GetConnectionState() !=
            android::emulation::control::ConnectionState::kConnected) {
            return absl::UnavailableError(absl::StrCat(
                    "Failed to acquire netsimd gRPC client for endpoint '", endpoint,
                    "': client is not connected. Verify that netsimd is running and reachable."));
        }
        return locked_client;
    };
}

#define TYPE_NETSIM_CONNECTION "netsim-connection"
#define NETSIM_CONNECTION_DEV(obj) OBJECT_CHECK(NetsimConnectionDev, (obj), TYPE_NETSIM_CONNECTION)
#define NETSIM_CONNECTION_DEVICE_GET_CLASS(obj) \
    OBJECT_GET_CLASS(NetsimConnectionDev, obj, TYPE_NETSIM_CONNECTION)

void NetsimConnectionRealize(DeviceState* dev, Error** errp) {
    VLOG(1) << "NetsimConnectionRealize: " << object_get_canonical_path(OBJECT(dev));

    NetsimConnectionDev* nc = NETSIM_CONNECTION_DEV(dev);
    if (nc->data->endpoint.empty()) {
        error_setg(errp, "grpc_endpoint not set");
        return;
    }
    if (auto client = Connect(nc->data->endpoint, nc->data->deadline, nc->data->max_retries,
                              nc->data->retry_interval);
        !client.ok()) {
        error_setg(errp, "failed to establish netsim connection: %s - %s", dev->id,
                   client.status().ToString().c_str());
    } else {
        LOG(INFO) << "netsim-connection: successfully connected to " << nc->data->endpoint;
        nc->data->grpc_client = *std::move(client);
        // Note: netsim-connection is sequenced before the grpc device in launch_qemu.cc,
        // ensuring AvdUniverse has the verified endpoint when grpc_realize writes discovery.
        std::string avd_display_name;
        if (auto* avd = goldfish::avd::GetNullableAvd()) {
            avd->SetNetsimEndpoint(nc->data->endpoint);
            avd_display_name = avd->Props().avd_display_name;
        } else {
            LOG(WARNING)
                    << "netsim-connection: AvdUniverse is not initialized; unable to register "
                       "netsim.endpoint ('"
                    << nc->data->endpoint
                    << "') for discovery. Downstream tooling (e.g., Android Studio, E2E tests) "
                       "will not auto-discover this netsimd instance. Ensure the avdstart "
                       "device is instantiated before netsim-connection.";
        }
        VLOG(1) << "NetsimConnectionRealize: connected to netsim successfully";
        ::goldfish::telnet::NetsimConnectionProvider::Register(
                MakeNetsimClientFactory(nc->data->grpc_client, nc->data->endpoint),
                [avd_display_name = std::move(avd_display_name)]() -> std::string {
                    return avd_display_name;
                });
    }
}

void NetsimConnectionUnrealize(DeviceState* dev) {
    VLOG(1) << "NetsimConnectionUnrealize";
    auto* nc = NETSIM_CONNECTION_DEV(dev);
    if (nc->data->grpc_client) {
        nc->data->grpc_client->Disconnect();
        nc->data->grpc_client.reset();
    }
    ::goldfish::telnet::NetsimConnectionProvider::Reset();
    if (auto* avd = goldfish::avd::GetNullableAvd()) {
        avd->SetNetsimEndpoint("");
    }
}

void NetsimConnectionSetGrpcEndpoint(Object* obj, Visitor* v, const char* name, void* opaque,
                                     Error** errp) {
    auto* nc = NETSIM_CONNECTION_DEV(obj);
    char* endpoint;
    if (!visit_type_str(v, name, &endpoint, errp)) {
        return;
    }
    VLOG(1) << "netsim-connection: grpc_endpoint = " << endpoint;
    nc->data->endpoint = endpoint;
    g_free(endpoint);
}

void NetsimConnectionSetWsEndpoint(Object* obj, Visitor* v, const char* name, void* opaque,
                                   Error** errp) {
    auto* nc = NETSIM_CONNECTION_DEV(obj);
    char* endpoint;
    if (!visit_type_str(v, name, &endpoint, errp)) {
        return;
    }
    VLOG(1) << "netsim-connection: ws_endpoint = " << endpoint;
    nc->data->ws_endpoint = endpoint;
    g_free(endpoint);
}

void NetsimConnectionSetDeadline(Object* obj, Visitor* v, const char* name, void* opaque,
                                 Error** errp) {
    auto* nc = NETSIM_CONNECTION_DEV(obj);
    uint32_t value;
    if (!visit_type_uint32(v, name, &value, errp)) {
        return;
    }
    VLOG(1) << "netsim-connection: deadline = " << value;
    nc->data->deadline = absl::Seconds(value);
}

void NetsimConnectionSetMaxRetries(Object* obj, Visitor* v, const char* name, void* opaque,
                                   Error** errp) {
    auto* nc = NETSIM_CONNECTION_DEV(obj);
    uint32_t value;
    if (!visit_type_uint32(v, name, &value, errp)) {
        return;
    }
    VLOG(1) << "netsim-connection: max_retries = " << value;
    nc->data->max_retries = value;
}

void NetsimConnectionSetRetryInterval(Object* obj, Visitor* v, const char* name, void* opaque,
                                      Error** errp) {
    auto* nc = NETSIM_CONNECTION_DEV(obj);
    uint32_t value;
    if (!visit_type_uint32(v, name, &value, errp)) {
        return;
    }
    VLOG(1) << "netsim-connection: retry_interval = " << value;
    nc->data->retry_interval = absl::Seconds(value);
}

void NetsimConnectionClassInit(ObjectClass* oc, const void* data) {
    object_class_property_add(oc, "grpc_endpoint", "str", nullptr, NetsimConnectionSetGrpcEndpoint,
                              nullptr, nullptr);
    object_class_property_add(oc, "ws_endpoint", "str", nullptr, NetsimConnectionSetWsEndpoint,
                              nullptr, nullptr);
    object_class_property_add(oc, "deadline", "int", nullptr, NetsimConnectionSetDeadline, nullptr,
                              nullptr);
    object_class_property_add(oc, "max_retries", "int", nullptr, NetsimConnectionSetMaxRetries,
                              nullptr, nullptr);
    object_class_property_add(oc, "retry_interval", "int", nullptr,
                              NetsimConnectionSetRetryInterval, nullptr, nullptr);

    DeviceClass* dc = DEVICE_CLASS(oc);
    dc->realize = NetsimConnectionRealize;
    dc->unrealize = NetsimConnectionUnrealize;
}

void NetsimConnectionInstanceInit(Object* obj) {
    NETSIM_CONNECTION_DEV(obj)->data = new NetsimConnectionData;
    add_deletable_object(obj);
}

void NetsimConnectionInstanceFinalize(Object* obj) {
    auto* nc = NETSIM_CONNECTION_DEV(obj);
    delete nc->data;
}

const TypeInfo kNetsimConnectionTypeInfo = {
    .name = TYPE_NETSIM_CONNECTION,
    .parent = TYPE_DEVICE,
    .instance_size = sizeof(NetsimConnectionDev),
    .instance_init = NetsimConnectionInstanceInit,
    .instance_finalize = NetsimConnectionInstanceFinalize,
    .class_init = NetsimConnectionClassInit,
};

}  // namespace

void netsim_connection_register_types(void) {
    type_register_static(&goldfish::netsim::kNetsimConnectionTypeInfo);
}

absl::StatusOr<std::shared_ptr<android::emulation::control::BlockingEmulatorGrpcClient>>
get_connected_netsim_grpc_client() {
    Object* obj = object_resolve_type_unambiguous(TYPE_NETSIM_CONNECTION, nullptr);
    if (obj == nullptr) {
        return absl::NotFoundError("no netsim-connection found");
    }
    auto* nc = NETSIM_CONNECTION_DEV(obj);
    if (!nc->data->grpc_client) {
        return absl::NotFoundError("netsim-connection does not have a grpc client");
    }
    if (nc->data->grpc_client->GetConnectionState() !=
        android::emulation::control::ConnectionState::kConnected) {
        return absl::NotFoundError("netsim-connection grpc client is not connected");
    }
    return nc->data->grpc_client;
}

absl::StatusOr<std::string> get_netsim_websocket_endpoint() {
    Object* obj = object_resolve_type_unambiguous(TYPE_NETSIM_CONNECTION, nullptr);
    if (obj == nullptr) {
        return absl::NotFoundError("no netsim-connection found");
    }
    auto* nc = NETSIM_CONNECTION_DEV(obj);
    if (!nc->data->grpc_client) {
        return absl::NotFoundError("netsim-connection is not realized");
    }
    if (nc->data->ws_endpoint.empty()) {
        return absl::NotFoundError("netsim-connection does not have a ws_endpoint configured");
    }
    return nc->data->ws_endpoint;
}

}  // namespace goldfish::netsim
