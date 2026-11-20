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

#include <gtest/gtest.h>

#include <cstddef>
#include <string>
#include <string_view>
#include <utility>

#include "goldfish/devices/cable/cable.h"

namespace goldfish::devices::camera {

struct TestSocket : public cable::ISocket {
    void SendAsync(const void* str, size_t size) override {
        data.append(static_cast<const char*>(str), size);
    }

    cable::PlugPtr SwitchPlug(cable::PlugPtr new_plug) override {
        plug.swap(new_plug);
        return new_plug;
    }

    cable::PlugPtr UnplugImpl() override { return std::move(plug); }

    std::string SendQuery(std::string_view query) {
        data.clear();
        std::string nul_terminated(query);
        nul_terminated.push_back('\0');
        EXPECT_TRUE(plug != nullptr &&
                    plug->OnReceive(nul_terminated.data(), nul_terminated.size()));
        return data;
    }

    cable::PlugPtr plug;
    std::string data;
};

}  // namespace goldfish::devices::camera
