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
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "goldfish/devices/cable/cable.h"
#include "goldfish/parsing/from_chars.h"

namespace goldfish::devices::camera {

/**
 * @brief Decoded wire reply from `CameraProtocolBase::sendResponse`.
 */
struct DecodedReply {
    bool valid = false;  ///< True when framing, length prefix, status, and delimiter are valid.
    bool ok = false;     ///< True for `"ok"`, false for `"ko"`.
    bool has_payload = false;  ///< True when `':'` delimiter was followed by payload bytes.
    std::string payload;  ///< Payload bytes following `':'` (empty when `has_payload` is false).
};

/**
 * @brief Decodes a framed `<8-hex-len><ok|ko><'\0'|':'>[payload]` protocol reply.
 * @param raw Raw bytes captured from `TestSocket::SendQuery`.
 * @return Decoded reply (`valid == false` on malformed framing).
 */
inline DecodedReply DecodeReply(const std::string_view raw) {
    using namespace std::literals;

    DecodedReply reply;
    if (raw.size() < 11U) {
        return reply;
    }
    const std::optional<size_t> maybe_len = parsing::FromChars<size_t>(raw.substr(0, 8), 16);
    if (!maybe_len || *maybe_len < 3U || raw.size() != 8U + *maybe_len) {
        return reply;
    }
    const std::string_view status = raw.substr(8, 2);
    if (status == "ok"sv) {
        reply.ok = true;
    } else if (status == "ko"sv) {
        reply.ok = false;
    } else {
        return reply;
    }
    const char sep = raw[10];
    if (sep == '\0') {
        if (*maybe_len != 3U) {
            return reply;
        }
        reply.has_payload = false;
    } else if (sep == ':') {
        reply.has_payload = true;
        reply.payload = std::string(raw.substr(11));
    } else {
        return reply;
    }
    reply.valid = true;
    return reply;
}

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
