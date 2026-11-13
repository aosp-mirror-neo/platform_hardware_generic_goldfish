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

#pragma once

#include <string_view>

#include "goldfish/async/event_loop.h"
#include "goldfish/avd_universe/xr/xr_channel.h"
#include "goldfish/devices/connector_registry.h"
#include "goldfish/devices/internal/hal_plug.h"

namespace goldfish::devices::xr {

using goldfish::async::EventLoop;
using namespace std::string_view_literals;

class IXrDevice : public HalPlug {
  public:
    static constexpr std::string_view kServiceName = "xr_service"sv;

    static void RegisterDevice(avd_universe::xr::XrChannel* channel, IConnectorRegistry* registry,
                               EventLoop* client_loop, EventLoop* qemu_loop);
};

class IXrLightsDevice : public HalPlug {
  public:
    static constexpr std::string_view kServiceName = "xrlightsservice"sv;

    static void RegisterDevice(avd_universe::xr::XrChannel* channel, IConnectorRegistry* registry,
                               EventLoop* client_loop, EventLoop* qemu_loop);
};

}  // namespace goldfish::devices::xr
