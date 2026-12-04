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

#include "goldfish/devices/xr/xr_device.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

#include "absl/log/check.h"
#include "absl/log/log.h"
#include "absl/status/status.h"
#include "absl/strings/escaping.h"

#include "goldfish/async/event_loop.h"
#include "goldfish/devices/qemud/qemud.h"
#include "lights_conn.pb.h"
#include "xr_emulator_conn.pb.h"

namespace goldfish::devices::xr {

using ::goldfish::avd_universe::xr::ObservableXrRequest;
using ::goldfish::avd_universe::xr::XrChannel;
using ::lights_conn_proto::LightStatus;
using ::xr_emulator_proto::EmulatorRequest;
using ::xr_emulator_proto::EmulatorResponse;

using XrRequestSubscription = std::unique_ptr<
        android::base::eventing::ScopedEventCallback<ObservableXrRequest, EmulatorRequest>>;

namespace {

constexpr size_t kMaxLoggedPayloadPrefixBytes = 16;

std::string FormatPayloadHexPrefix(const void* data, size_t size) {
    if (data == nullptr || size == 0) {
        return "";
    }
    const size_t prefix_len = std::min(size, kMaxLoggedPayloadPrefixBytes);
    return absl::BytesToHexString(std::string_view(static_cast<const char*>(data), prefix_len));
}

bool LoadQemudSnapshot(archive::IReader& reader, qemud::Parser& parser, uint32_t expected_version,
                       std::string_view service_name) {
    uint32_t version = 0;
    if (const absl::Status status = archive::ReadValue(reader, version); !status.ok()) {
        LOG(WARNING) << "Failed to load " << service_name << " snapshot version: " << status;
        return false;
    }
    if (version != expected_version) {
        LOG(WARNING) << "Unsupported " << service_name << " snapshot version " << version
                     << " (expected " << expected_version << ")";
        return false;
    }
    if (!parser.LoadFromSnapshot(reader)) {
        LOG(WARNING) << "Corrupt qemud parser state in " << service_name << " snapshot";
        return false;
    }
    return true;
}

}  // namespace

class XrDevice : public IXrDevice, public std::enable_shared_from_this<XrDevice> {
  public:
    XrDevice(XrChannel& channel, EventLoop* client_loop)
            : channel_(channel)
            , client_loop_(client_loop)
            , qemud_parser_(
                      [this](const void* data, size_t size) { return HandleMessage(data, size); }) {
        DCHECK(client_loop_ != nullptr);
        VLOG(1) << "XR device has been created";
    }

    void OnConnect() override {
        DCHECK(client_loop_->IsOnLoopThread());
        VLOG(1) << "XR device has been connected";
        StartRequestSubscription();
    }

    void OnRestore() override {
        DCHECK(client_loop_->IsOnLoopThread());
        VLOG(1) << "XR device has been restored";
        StartRequestSubscription();
    }

    void OnClose() override {
        DCHECK(client_loop_->IsOnLoopThread());
        VLOG(1) << "XR device has been disconnected";
        request_subscription_.reset();
    }

    void OnReceive(std::string_view data) override {
        DCHECK(client_loop_->IsOnLoopThread());
        qemud_parser_.OnReceive(data.data(), data.size());
    }

    bool SupportsSnapshot() const override { return true; }

    bool SaveToSnapshot(archive::IWriter& writer) const override {
        constexpr uint32_t kSnapshotVersion = 1;
        writer << kSnapshotVersion;
        qemud_parser_.SaveToSnapshot(writer);
        return true;
    }

    bool LoadFromSnapshot(archive::IReader& reader) override {
        DCHECK(client_loop_->IsOnLoopThread());
        constexpr uint32_t kSnapshotVersion = 1;
        return LoadQemudSnapshot(reader, qemud_parser_, kSnapshotVersion, IXrDevice::kServiceName);
    }

    void SendRequest(const EmulatorRequest& request) {
        DCHECK(client_loop_->IsOnLoopThread());
        // Ignore requests queued on `client_loop_` before `OnClose()`.
        if (!request_subscription_) {
            return;
        }
        if (!request.IsInitialized()) {
            LOG(ERROR) << "Dropping XR EmulatorRequest ("
                       << ::xr_emulator_proto::MsgType_Name(request.msg_type()) << "="
                       << static_cast<int>(request.msg_type()) << ") for "
                       << IXrDevice::kServiceName << ": missing required fields ("
                       << request.InitializationErrorString() << ")";
            return;
        }
        std::string payload;
        if (!request.SerializePartialToString(&payload)) {
            LOG(ERROR) << "Dropping XR EmulatorRequest ("
                       << ::xr_emulator_proto::MsgType_Name(request.msg_type()) << "="
                       << static_cast<int>(request.msg_type()) << ") for "
                       << IXrDevice::kServiceName << ": protobuf serialization failed ("
                       << request.ByteSizeLong() << " bytes)";
            return;
        }
        Socket()->Send(qemud::EncodeQemudPacket(payload));
    }

  private:
    void StartRequestSubscription() {
        DCHECK(client_loop_->IsOnLoopThread());
        // Post to `client_loop_` before calling `weak_self.lock()` so `~XrDevice()`
        // never runs synchronously under `HostToGuest()`'s mutex, and `Socket()` is
        // only accessed on `client_loop_` between `OnConnect()`/`OnRestore()` and `OnClose()`.
        request_subscription_ = android::base::eventing::MakeScopedCallback(
                channel_.HostToGuest(),
                [weak_self = weak_from_this(), loop = client_loop_](const EmulatorRequest& req) {
                    loop->Post([weak_self, req] {
                            if (const auto self = weak_self.lock()) {
                                self->SendRequest(req);
                            }
                        }).IgnoreError();
                });
    }

    bool HandleMessage(const void* data, size_t size) {
        EmulatorResponse response;
        if (response.ParseFromArray(data, static_cast<int>(size))) {
            channel_.OnGuestResponse(response);
        } else {
            LOG_EVERY_N_SEC(ERROR, 5) << "Failed to parse XR EmulatorResponse from guest on "
                                      << IXrDevice::kServiceName << " (" << size
                                      << " bytes, prefix hex=" << FormatPayloadHexPrefix(data, size)
                                      << "): malformed protobuf payload; dropping packet";
        }
        return true;
    }

    XrChannel& channel_;
    EventLoop* const client_loop_;
    qemud::Parser qemud_parser_;
    XrRequestSubscription request_subscription_;
};

class XrLightsDevice : public IXrLightsDevice {
  public:
    explicit XrLightsDevice(XrChannel& channel)
            : channel_(channel), qemud_parser_([this](const void* data, size_t size) {
                return HandleMessage(data, size);
            }) {
        VLOG(1) << "XR lights device has been created";
    }

    void OnConnect() override { VLOG(1) << "XR lights device has been connected"; }
    void OnClose() override { VLOG(1) << "XR lights device has been disconnected"; }

    void OnReceive(std::string_view data) override {
        qemud_parser_.OnReceive(data.data(), data.size());
    }

    bool SupportsSnapshot() const override { return true; }

    bool SaveToSnapshot(archive::IWriter& writer) const override {
        constexpr uint32_t kSnapshotVersion = 1;
        writer << kSnapshotVersion;
        qemud_parser_.SaveToSnapshot(writer);
        return true;
    }

    bool LoadFromSnapshot(archive::IReader& reader) override {
        constexpr uint32_t kSnapshotVersion = 1;
        return LoadQemudSnapshot(reader, qemud_parser_, kSnapshotVersion,
                                 IXrLightsDevice::kServiceName);
    }

  private:
    bool HandleMessage(const void* data, size_t size) {
        LightStatus status;
        if (status.ParseFromArray(data, static_cast<int>(size))) {
            channel_.OnLightStatus(status.light_id(), status.light_color());
        } else {
            LOG_EVERY_N_SEC(ERROR, 5)
                    << "Failed to parse XR LightStatus from guest on "
                    << IXrLightsDevice::kServiceName << " (" << size
                    << " bytes, prefix hex=" << FormatPayloadHexPrefix(data, size)
                    << "): malformed protobuf or missing required fields; dropping packet";
        }
        return true;
    }

    XrChannel& channel_;
    qemud::Parser qemud_parser_;
};

void IXrDevice::RegisterDevice(XrChannel* channel, IConnectorRegistry* registry,
                               EventLoop* client_loop, EventLoop* qemu_loop) {
    DCHECK(channel != nullptr);
    registry->RegisterHalQemuDevice(
            std::string(IXrDevice::kServiceName), client_loop, qemu_loop,
            [channel, client_loop](std::string_view /*args*/) -> std::shared_ptr<HalPlug> {
                return std::make_shared<XrDevice>(*channel, client_loop);
            });
}

void IXrLightsDevice::RegisterDevice(XrChannel* channel, IConnectorRegistry* registry,
                                     EventLoop* client_loop, EventLoop* qemu_loop) {
    DCHECK(channel != nullptr);
    registry->RegisterHalQemuDevice(
            std::string(IXrLightsDevice::kServiceName), client_loop, qemu_loop,
            [channel](std::string_view /*args*/) -> std::shared_ptr<HalPlug> {
                return std::make_shared<XrLightsDevice>(*channel);
            });
}

}  // namespace goldfish::devices::xr
