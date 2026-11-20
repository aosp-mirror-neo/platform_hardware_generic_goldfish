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

#include <grpcpp/generic/callback_generic_service.h>
#include <grpcpp/grpcpp.h>
#include <gtest/gtest.h>

#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "absl/status/status.h"
#include "absl/strings/str_cat.h"

#include "goldfish/avd/fake_avd_universe.h"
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

struct Error {
    std::string message;
};

namespace {

struct FakeQemuEnv {
    const TypeInfo* type_info = nullptr;
    DeviceClass device_class{};
    std::unordered_map<std::string, ObjectPropertyAccessor*> property_setters;
    Object* active_object = nullptr;
    std::string visitor_str;
    uint32_t visitor_uint32 = 0;

    void Reset() {
        active_object = nullptr;
        visitor_str.clear();
        visitor_uint32 = 0;
    }
};

FakeQemuEnv& GetFakeQemuEnv() {
    static auto* env = new FakeQemuEnv();
    return *env;
}

class DummyGenericService final : public grpc::CallbackGenericService {
  public:
    grpc::ServerGenericBidiReactor* CreateReactor(
            grpc::GenericCallbackServerContext* /*ctx*/) override {
        class Reactor final : public grpc::ServerGenericBidiReactor {
          public:
            Reactor() { Finish(grpc::Status::OK); }
            void OnDone() override { delete this; }
        };
        return new Reactor();
    }
};

class ScopedTestGrpcServer {
  public:
    ScopedTestGrpcServer() {
        grpc::ServerBuilder builder;
        builder.AddListeningPort("localhost:0", grpc::InsecureServerCredentials(), &port_);
        builder.RegisterCallbackGenericService(&service_);
        server_ = builder.BuildAndStart();
    }

    ~ScopedTestGrpcServer() {
        if (server_) {
            server_->Shutdown();
        }
    }

    int Port() const { return port_; }
    std::string Endpoint() const { return absl::StrCat("localhost:", port_); }

  private:
    int port_ = 0;
    DummyGenericService service_;
    std::unique_ptr<grpc::Server> server_;
};

class FakeConnectionInstance {
  public:
    explicit FakeConnectionInstance(const char* id) : id_(id) {
        const auto* info = GetFakeQemuEnv().type_info;
        storage_.resize(info->instance_size, std::byte{0});
        auto* dev = GetDevice();
        dev->id = id_.data();
        info->instance_init(GetObject());
        GetFakeQemuEnv().active_object = GetObject();
    }

    ~FakeConnectionInstance() {
        const auto* info = GetFakeQemuEnv().type_info;
        if (GetFakeQemuEnv().active_object == GetObject()) {
            GetFakeQemuEnv().active_object = nullptr;
        }
        info->instance_finalize(GetObject());
    }

    Object* GetObject() { return reinterpret_cast<Object*>(storage_.data()); }
    DeviceState* GetDevice() { return reinterpret_cast<DeviceState*>(storage_.data()); }

    void SetStrProperty(const std::string& name, const std::string& value) {
        auto it = GetFakeQemuEnv().property_setters.find(name);
        ASSERT_NE(it, GetFakeQemuEnv().property_setters.end()) << name;
        GetFakeQemuEnv().visitor_str = value;
        Error* err = nullptr;
        it->second(GetObject(), nullptr, name.c_str(), nullptr, &err);
        ASSERT_EQ(err, nullptr);
    }

  private:
    std::string id_;
    alignas(std::max_align_t) std::vector<std::byte> storage_;
};

}  // namespace

extern "C" {

Type type_register_static(const TypeInfo* info) {
    auto& env = GetFakeQemuEnv();
    env.type_info = info;
    env.device_class = DeviceClass{};
    env.property_setters.clear();
    if (info != nullptr && info->class_init != nullptr) {
        info->class_init(reinterpret_cast<ObjectClass*>(&env.device_class), info->class_data);
    }
    return nullptr;
}

ObjectProperty* object_class_property_add(ObjectClass* /*klass*/, const char* name,
                                          const char* /*type*/, ObjectPropertyAccessor* /*get*/,
                                          ObjectPropertyAccessor* set,
                                          ObjectPropertyRelease* /*release*/, void* /*opaque*/) {
    if (name != nullptr && set != nullptr) {
        GetFakeQemuEnv().property_setters[name] = set;
    }
    return nullptr;
}

ObjectClass* object_class_dynamic_cast_assert(ObjectClass* klass, const char* /*type_name*/,
                                              const char* /*file*/, int /*line*/,
                                              const char* /*func*/) {
    return klass;
}

Object* object_dynamic_cast_assert(Object* obj, const char* /*type_name*/, const char* /*file*/,
                                   int /*line*/, const char* /*func*/) {
    return obj;
}

char* object_get_canonical_path(const Object* /*obj*/) {
    return const_cast<char*>("/machine/peripheral/netsim");
}

Object* object_resolve_type_unambiguous(const char* /*type_name*/, Error** /*errp*/) {
    return GetFakeQemuEnv().active_object;
}

bool visit_type_str(Visitor* /*v*/, const char* /*name*/, char** obj, Error** /*errp*/) {
    if (obj == nullptr) {
        return false;
    }
    *obj = g_strdup(GetFakeQemuEnv().visitor_str.c_str());
    return true;
}

bool visit_type_uint32(Visitor* /*v*/, const char* /*name*/, uint32_t* obj, Error** /*errp*/) {
    if (obj == nullptr) {
        return false;
    }
    *obj = GetFakeQemuEnv().visitor_uint32;
    return true;
}

int add_deletable_object(Object* /*obj*/) {
    return 0;
}

void error_setg_internal(Error** errp, const char* /*src*/, int /*line*/, const char* /*func*/,
                         const char* fmt, ...) {
    if (errp == nullptr || *errp != nullptr) {
        return;
    }
    char buffer[256];
    va_list args;
    va_start(args, fmt);
    std::vsnprintf(buffer, sizeof(buffer), fmt, args);
    va_end(args);
    *errp = new Error{.message = buffer};
}

}  // extern "C"

namespace goldfish::netsim {
namespace {

class NetsimConnectionTest : public ::testing::Test {
  protected:
    static void SetUpTestSuite() { netsim_connection_register_types(); }

    void SetUp() override {
        GetFakeQemuEnv().Reset();
        ASSERT_NE(GetFakeQemuEnv().type_info, nullptr);
        ASSERT_NE(GetFakeQemuEnv().device_class.realize, nullptr);
        ASSERT_NE(GetFakeQemuEnv().device_class.unrealize, nullptr);
    }
};

TEST_F(NetsimConnectionTest, ReturnsNotFoundWhenDeviceMissingOrUnrealized) {
    EXPECT_EQ(get_netsim_websocket_endpoint().status().code(), absl::StatusCode::kNotFound);

    FakeConnectionInstance dev("netsim");
    dev.SetStrProperty("ws_endpoint", "localhost:8888");
    EXPECT_EQ(get_netsim_websocket_endpoint().status().code(), absl::StatusCode::kNotFound);
}

TEST_F(NetsimConnectionTest, RealizeAndUnrealizeManageEndpointsWithoutMutatingQomProperties) {
    avd::FakeAvdUniverse avd;
    ScopedTestGrpcServer server;

    {
        FakeConnectionInstance dev_without_ws("netsim");
        dev_without_ws.SetStrProperty("grpc_endpoint", server.Endpoint());

        Error* err = nullptr;
        GetFakeQemuEnv().device_class.realize(dev_without_ws.GetDevice(), &err);
        ASSERT_EQ(err, nullptr);
        EXPECT_EQ(avd.GetNetsimEndpoint(), server.Endpoint());
        EXPECT_EQ(get_netsim_websocket_endpoint().status().code(), absl::StatusCode::kNotFound);

        GetFakeQemuEnv().device_class.unrealize(dev_without_ws.GetDevice());
        EXPECT_TRUE(avd.GetNetsimEndpoint().empty());
    }

    FakeConnectionInstance dev("netsim");
    dev.SetStrProperty("grpc_endpoint", server.Endpoint());
    dev.SetStrProperty("ws_endpoint", "localhost:8888");

    Error* err = nullptr;
    GetFakeQemuEnv().device_class.realize(dev.GetDevice(), &err);
    ASSERT_EQ(err, nullptr);
    EXPECT_EQ(avd.GetNetsimEndpoint(), server.Endpoint());
    auto ws = get_netsim_websocket_endpoint();
    ASSERT_TRUE(ws.ok()) << ws.status();
    EXPECT_EQ(*ws, "localhost:8888");

    GetFakeQemuEnv().device_class.unrealize(dev.GetDevice());
    EXPECT_TRUE(avd.GetNetsimEndpoint().empty());
    EXPECT_EQ(get_netsim_websocket_endpoint().status().code(), absl::StatusCode::kNotFound);

    // Re-realizing preserves the configured QOM ws_endpoint property.
    GetFakeQemuEnv().device_class.realize(dev.GetDevice(), &err);
    ASSERT_EQ(err, nullptr);
    ws = get_netsim_websocket_endpoint();
    ASSERT_TRUE(ws.ok()) << ws.status();
    EXPECT_EQ(*ws, "localhost:8888");

    GetFakeQemuEnv().device_class.unrealize(dev.GetDevice());
}

}  // namespace
}  // namespace goldfish::netsim
