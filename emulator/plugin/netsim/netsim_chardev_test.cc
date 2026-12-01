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

#include "goldfish/netsim/netsim_chardev.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "absl/status/status.h"

#include "emulator/plugin/netsim/packet_transport.h"
#include "fake_qemu_callbacks.h"
#include "goldfish/avd/avd_properties.h"
#include "goldfish/avd/fake_avd_universe.h"

extern "C" {
// clang-format off
// IWYU pragma: begin_keep
#include "qemu/osdep.h"
#include "chardev/char.h"
#include "migration/snapshot.h"
#include "qemu/main-loop.h"
#include "qemu/error-report.h"
#include "qom/object.h"
// IWYU pragma: end_keep
// clang-format on
}

#undef send

namespace {

struct FakeChardevEnv {
    std::unordered_map<std::string, TypeInfo> types;
    int transport_create_count = 0;
    int transport_destroy_count = 0;
    int next_recv_count = 0;
    goldfish::netsim::PacketTransport::RecvCallback recv_cb;
    std::optional<goldfish::netsim::ChipConfig> initialized_chip;
    std::vector<goldfish::netsim::Packet> sent_packets;
    std::vector<std::string> guest_writes;
};

FakeChardevEnv& GetFakeEnv() {
    static auto* env = new FakeChardevEnv();
    return *env;
}

class FakePacketTransport : public goldfish::netsim::PacketTransport {
  public:
    explicit FakePacketTransport(RecvCallback recv_cb) {
        ++GetFakeEnv().transport_create_count;
        GetFakeEnv().recv_cb = std::move(recv_cb);
    }
    ~FakePacketTransport() override { ++GetFakeEnv().transport_destroy_count; }
    absl::Status initialize(const goldfish::netsim::ChipConfig& chip) override {
        GetFakeEnv().initialized_chip = chip;
        return absl::OkStatus();
    }
    void send(goldfish::netsim::Packet packet) override {
        GetFakeEnv().sent_packets.push_back(std::move(packet));
    }
    void next_recv() override { ++GetFakeEnv().next_recv_count; }
};

}  // namespace

extern "C" {

Type type_register_static(const TypeInfo* info) {
    if (info != nullptr && info->name != nullptr) {
        GetFakeEnv().types[info->name] = *info;
    }
    return nullptr;
}

Object* object_dynamic_cast_assert(Object* obj, const char*, const char*, int, const char*) {
    return obj;
}

ObjectClass* object_class_dynamic_cast_assert(ObjectClass* k, const char*, const char*, int,
                                              const char*) {
    return k;
}

void qemu_chr_be_event(Chardev*, QEMUChrEvent) {}
void qemu_chr_be_write(Chardev*, const uint8_t* buf, int len) {
    GetFakeEnv().guest_writes.emplace_back(reinterpret_cast<const char*>(buf), len);
}
int error_printf(const char*, ...) {
    return 0;
}

}  // extern "C"

namespace goldfish::netsim {

// :netsim_chardev_core omits //emulator/plugin/netsim/grpc_transport so this
// test supplies CreatePacketTransport directly without a duplicate symbol.
std::unique_ptr<PacketTransport> CreatePacketTransport(PacketTransport::RecvCallback recv_cb) {
    return std::make_unique<FakePacketTransport>(std::move(recv_cb));
}

namespace {

class NetsimChardevTest : public ::testing::Test {
  protected:
    static constexpr std::string_view kExpectedResetAt =
            "AT+CREG=0;+CGREG=0;+CEREG=0;+CFUN=0;+CREG=2;+CGREG=2;+CEREG=2;+CMEE=1;+CMEE=?\r\n";

    void SetUp() override {
        GetFakeEnv() = FakeChardevEnv{};
        fake_avd_ = std::make_unique<::goldfish::avd::FakeAvdUniverse>();
        fake_qemu_reset();
        fake_qemu_set_bql_tracking(true);
        bql_lock();
        netsim_chardev_register_types();
        GetFakeEnv()
                .types.at("chardev-netsim")
                .class_init(reinterpret_cast<ObjectClass*>(&chr_class_), nullptr);
    }

    void TearDown() override {
        if (chr_ != nullptr) {
            GetFakeEnv()
                    .types.at("chardev-netsim")
                    .instance_finalize(reinterpret_cast<Object*>(chr_));
            chr_ = nullptr;
        }
        fake_qemu_reset();
        fake_avd_.reset();
    }

    void SetAvdProperties(std::unique_ptr<::goldfish::avd::AvdProperties> props) {
        fake_avd_.reset();
        fake_avd_ = std::make_unique<::goldfish::avd::FakeAvdUniverse>(std::move(props));
    }

    void CreateChardev(const std::string& type) {
        const TypeInfo& info = GetFakeEnv().types.at(type);
        storage_ = std::make_unique<uint8_t[]>(info.instance_size);
        std::memset(storage_.get(), 0, info.instance_size);
        chr_ = reinterpret_cast<Chardev*>(storage_.get());
        chr_->label = label_.data();
        info.instance_init(reinterpret_cast<Object*>(chr_));
    }

    static void FireLoad(QemuSnapshotPhase phase) {
        QemuSnapshotProgress progress{};
        progress.operation = QEMU_SNAPSHOT_OP_LOAD;
        progress.phase = phase;
        fake_qemu_fire_snapshot_progress(&progress);
    }

    void DeliverFromNetsim(std::string_view payload) {
        Packet pkt(payload.begin(), payload.end());
        EXPECT_FALSE(GetFakeEnv().recv_cb(pkt));
        fake_qemu_advance_ms(1);
    }

    void ExpectGuestCommandRoundTrip() {
        auto& env = GetFakeEnv();
        const size_t prior_sent = env.sent_packets.size();
        const size_t prior_writes = env.guest_writes.size();

        static constexpr std::string_view kGuestAt = "AT+CFUN=1\r";
        chr_class_.chr_write(chr_, reinterpret_cast<const uint8_t*>(kGuestAt.data()),
                             kGuestAt.size());
        ASSERT_EQ(env.sent_packets.size(), prior_sent + 1);
        EXPECT_EQ(std::string(env.sent_packets.back().begin(), env.sent_packets.back().end()),
                  kGuestAt);

        DeliverFromNetsim("OK\r\n");
        ASSERT_EQ(env.guest_writes.size(), prior_writes + 1);
        EXPECT_EQ(env.guest_writes.back(), "OK\r\n");
    }

    std::unique_ptr<::goldfish::avd::FakeAvdUniverse> fake_avd_;
    ChardevClass chr_class_{};
    std::unique_ptr<uint8_t[]> storage_;
    std::string label_ = "cellular";
    Chardev* chr_ = nullptr;
};

TEST_F(NetsimChardevTest, ReusesTransportAcrossFeOpenToggleAndDeliversPackets) {
    auto& env = GetFakeEnv();
    CreateChardev("chardev-netsim-cellular");

    chr_class_.chr_set_fe_open(chr_, 1);
    EXPECT_EQ(env.transport_create_count, 1);
    EXPECT_TRUE(env.guest_writes.empty());

    const std::string partial_at = "AT+CG";
    chr_class_.chr_write(chr_, reinterpret_cast<const uint8_t*>(partial_at.data()),
                         partial_at.size());
    Packet stale_packet{'+', 'C', 'R', 'E', 'G', ':', ' ', '1', '\r', '\n'};
    EXPECT_FALSE(env.recv_cb(stale_packet));
    EXPECT_TRUE(env.guest_writes.empty());
    EXPECT_EQ(env.next_recv_count, 0);

    chr_class_.chr_set_fe_open(chr_, 0);
    EXPECT_EQ(env.next_recv_count, 1);
    fake_qemu_advance_ms(1);
    EXPECT_TRUE(env.guest_writes.empty());
    EXPECT_EQ(env.next_recv_count, 1);

    chr_class_.chr_set_fe_open(chr_, 1);
    EXPECT_EQ(env.transport_create_count, 1);
    EXPECT_EQ(env.transport_destroy_count, 0);
    EXPECT_TRUE(env.guest_writes.empty());

    const std::string full_at = "AT+CFUN=1\r";
    chr_class_.chr_write(chr_, reinterpret_cast<const uint8_t*>(full_at.data()), full_at.size());
    ASSERT_EQ(env.sent_packets.size(), 1);
    EXPECT_EQ(std::string(env.sent_packets[0].begin(), env.sent_packets[0].end()), "AT+CFUN=1\r");

    Packet incoming{'O', 'K', '\r', '\n'};
    EXPECT_FALSE(env.recv_cb(incoming));
    EXPECT_TRUE(env.guest_writes.empty());
    EXPECT_EQ(env.next_recv_count, 1);

    fake_qemu_advance_ms(1);
    ASSERT_EQ(env.guest_writes.size(), 1);
    EXPECT_EQ(env.guest_writes.back(), "OK\r\n");
    EXPECT_EQ(env.next_recv_count, 2);

    env.types.at("chardev-netsim").instance_finalize(reinterpret_cast<Object*>(chr_));
    chr_ = nullptr;
    EXPECT_EQ(env.transport_destroy_count, 1);
}

TEST_F(NetsimChardevTest, SnapshotLoadResetsGuestOnNextOpenOnly) {
    auto& env = GetFakeEnv();
    CreateChardev("chardev-netsim-cellular");

    FireLoad(QEMU_SNAPSHOT_PHASE_PREPARING);
    FireLoad(QEMU_SNAPSHOT_PHASE_COMPLETED);
    chr_class_.chr_set_fe_open(chr_, 1);
    ASSERT_EQ(env.guest_writes.size(), 1);
    EXPECT_EQ(env.guest_writes[0], "+CFUN: 0\r\n");
    ASSERT_EQ(env.sent_packets.size(), 1);
    EXPECT_EQ(std::string(env.sent_packets[0].begin(), env.sent_packets[0].end()),
              kExpectedResetAt);

    DeliverFromNetsim("+CMEE: (0-2)\r\nOK\r\n");
    EXPECT_EQ(env.guest_writes.size(), 1);

    chr_class_.chr_set_fe_open(chr_, 0);
    chr_class_.chr_set_fe_open(chr_, 1);
    EXPECT_EQ(env.guest_writes.size(), 1);
    EXPECT_EQ(env.sent_packets.size(), 1);

    ExpectGuestCommandRoundTrip();
}

TEST_F(NetsimChardevTest, FailedSnapshotLoadDoesNotResetGuest) {
    auto& env = GetFakeEnv();
    CreateChardev("chardev-netsim-cellular");

    FireLoad(QEMU_SNAPSHOT_PHASE_PREPARING);
    FireLoad(QEMU_SNAPSHOT_PHASE_FAILED);
    chr_class_.chr_set_fe_open(chr_, 1);
    EXPECT_TRUE(env.guest_writes.empty());
    EXPECT_TRUE(env.sent_packets.empty());
}

TEST_F(NetsimChardevTest, RuntimeSnapshotLoadResetsNetsimAndSwallowsCmeeAck) {
    auto& env = GetFakeEnv();
    CreateChardev("chardev-netsim-cellular");

    // Cold boot sends no reset to guest or netsimd.
    chr_class_.chr_set_fe_open(chr_, 1);
    EXPECT_EQ(env.transport_create_count, 1);
    EXPECT_TRUE(env.guest_writes.empty());
    EXPECT_TRUE(env.sent_packets.empty());

    // Runtime snapshot load reuses transport and resets both guest and netsimd.
    FireLoad(QEMU_SNAPSHOT_PHASE_PREPARING);
    chr_class_.chr_set_fe_open(chr_, 0);
    FireLoad(QEMU_SNAPSHOT_PHASE_COMPLETED);
    chr_class_.chr_set_fe_open(chr_, 1);

    EXPECT_EQ(env.transport_create_count, 1);
    EXPECT_EQ(env.transport_destroy_count, 0);
    ASSERT_EQ(env.guest_writes.size(), 1);
    EXPECT_EQ(env.guest_writes[0], "+CFUN: 0\r\n");
    ASSERT_EQ(env.sent_packets.size(), 1);
    EXPECT_EQ(std::string(env.sent_packets[0].begin(), env.sent_packets[0].end()),
              kExpectedResetAt);

    // Coalesced reset response with leading/trailing CRLF is swallowed.
    DeliverFromNetsim("\r\n+CMEE: (0-2)\r\nOK\r\n");
    EXPECT_EQ(env.guest_writes.size(), 1);

    ExpectGuestCommandRoundTrip();
}

TEST_F(NetsimChardevTest, InFlightPacketsAndUrcsDoNotConsumePendingResetAck) {
    auto& env = GetFakeEnv();
    CreateChardev("chardev-netsim-cellular");

    FireLoad(QEMU_SNAPSHOT_PHASE_PREPARING);
    FireLoad(QEMU_SNAPSHOT_PHASE_COMPLETED);
    chr_class_.chr_set_fe_open(chr_, 1);
    ASSERT_EQ(env.guest_writes.size(), 1);
    ASSERT_EQ(env.sent_packets.size(), 1);

    // Earlier in-flight OK/ERROR replies and intervening URCs pass through to guest
    // without clearing pending_reset_ack_.
    DeliverFromNetsim("OK\r\n");
    DeliverFromNetsim("ERROR\r\n");
    DeliverFromNetsim("+CREG: 1\r\n");
    ASSERT_EQ(env.guest_writes.size(), 4);
    EXPECT_EQ(env.guest_writes[1], "OK\r\n");
    EXPECT_EQ(env.guest_writes[2], "ERROR\r\n");
    EXPECT_EQ(env.guest_writes[3], "+CREG: 1\r\n");

    // Only the reset command's +CMEE: (0-2) reply is swallowed and clears the flag.
    DeliverFromNetsim("+CMEE: (0-2)\r\nOK\r\n");
    EXPECT_EQ(env.guest_writes.size(), 4);

    DeliverFromNetsim("+CMEE: (0-2)\r\nOK\r\n");
    ASSERT_EQ(env.guest_writes.size(), 5);
    EXPECT_EQ(env.guest_writes[4], "+CMEE: (0-2)\r\nOK\r\n");

    ExpectGuestCommandRoundTrip();
}

TEST_F(NetsimChardevTest, FeOpenToggleKeepsPendingResetAckArmed) {
    auto& env = GetFakeEnv();
    CreateChardev("chardev-netsim-cellular");

    FireLoad(QEMU_SNAPSHOT_PHASE_PREPARING);
    FireLoad(QEMU_SNAPSHOT_PHASE_COMPLETED);
    chr_class_.chr_set_fe_open(chr_, 1);
    ASSERT_EQ(env.guest_writes.size(), 1);
    ASSERT_EQ(env.sent_packets.size(), 1);

    // Reopening the chardev before netsimd replies preserves pending_reset_ack_
    // on the persistent transport so the delayed +CMEE: (0-2) reply does not leak.
    chr_class_.chr_set_fe_open(chr_, 0);
    chr_class_.chr_set_fe_open(chr_, 1);
    EXPECT_EQ(env.guest_writes.size(), 1);
    EXPECT_EQ(env.sent_packets.size(), 1);

    DeliverFromNetsim("+CMEE: (0-2)\r\nOK\r\n");
    EXPECT_EQ(env.guest_writes.size(), 1);

    ExpectGuestCommandRoundTrip();
}

TEST_F(NetsimChardevTest, SnapshotLoadSendsUwbDeviceStateError) {
    auto& env = GetFakeEnv();
    CreateChardev("chardev-netsim-uwb");

    chr_class_.chr_set_fe_open(chr_, 1);
    EXPECT_TRUE(env.guest_writes.empty());

    chr_class_.chr_set_fe_open(chr_, 0);
    FireLoad(QEMU_SNAPSHOT_PHASE_COMPLETED);
    chr_class_.chr_set_fe_open(chr_, 1);
    ASSERT_EQ(env.guest_writes.size(), 1);
    EXPECT_EQ(env.guest_writes[0], std::string("\x60\x01\x00\x01\xff", 5));
}

TEST_F(NetsimChardevTest, CellularChardevForwardsConfiguredPhoneNumber) {
    auto props = std::make_unique<::goldfish::avd::AvdProperties>();
    props->phone_number = "+15551234567";
    SetAvdProperties(std::move(props));

    CreateChardev("chardev-netsim-cellular");
    chr_class_.chr_set_fe_open(chr_, 1);

    ASSERT_TRUE(GetFakeEnv().initialized_chip.has_value());
    EXPECT_EQ(GetFakeEnv().initialized_chip->kind, ChipKind::kCellular);
    ASSERT_TRUE(GetFakeEnv().initialized_chip->cellular_properties.has_value());
    EXPECT_EQ(GetFakeEnv().initialized_chip->cellular_properties->phone_number, "+15551234567");
}

TEST_F(NetsimChardevTest, CellularChardevOmitsCellularPropertiesWhenUnset) {
    CreateChardev("chardev-netsim-cellular");
    chr_class_.chr_set_fe_open(chr_, 1);

    ASSERT_TRUE(GetFakeEnv().initialized_chip.has_value());
    EXPECT_EQ(GetFakeEnv().initialized_chip->kind, ChipKind::kCellular);
    EXPECT_FALSE(GetFakeEnv().initialized_chip->cellular_properties.has_value());
}

}  // namespace
}  // namespace goldfish::netsim
