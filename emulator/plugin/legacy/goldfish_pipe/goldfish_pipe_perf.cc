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

#include <benchmark/benchmark.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/base/log_severity.h"
#include "absl/log/check.h"
#include "absl/log/globals.h"
#include "absl/log/initialize.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"

#include "goldfish/legacy/common/fake_guest_memory.h"
#include "goldfish/legacy/goldfish_gpu/fake_goldfish_gpu.h"
#include "goldfish_pipe.h"

extern "C" size_t qemu_get_buffer(  // NOLINT(readability-identifier-naming)
        QEMUFile* /*f*/, uint8_t* /*buf*/, size_t /*size*/) {
    return 0;
}

extern "C" void qemu_put_buffer(  // NOLINT(readability-identifier-naming)
        QEMUFile* /*f*/, const uint8_t* /*buf*/, size_t /*size*/) {}

namespace goldfish::legacy {
namespace {

constexpr uint64_t kGuestRamBytes = 512ULL * 1024;
constexpr uint64_t kOpenBufGpa = 0x1000;
constexpr uint64_t kSignalBufGpa = 0x1800;
constexpr uint64_t kCmdBufGpa = 0x2000;
constexpr uint64_t kHandshakeGpa = 0x3000;
constexpr uint64_t kWriteDataGpa = 0x4000;
constexpr uint64_t kReadDataGpa = 0x44000;
constexpr uint32_t kSignalBufEntries = 16;
constexpr uint32_t kMaxBenchBuffers = 32;
constexpr int32_t kBenchPipeId = 10;

class BenchGoldfishGpu final : public FakeGoldfishGpu {
  public:
    explicit BenchGoldfishGpu(size_t call_reply_bytes) : call_reply_(call_reply_bytes, 0x5AU) {}

    absl::StatusOr<uint32_t> CreateOpenglesPipe(OpenglesReadCallback on_host_data,
                                                OpenglesWritableCallback on_writable) override {
        on_host_data_ = std::move(on_host_data);
        on_writable_ = std::move(on_writable);
        return next_pipe_id_++;
    }

    absl::Status WriteOpenglesPipe(uint32_t /*id*/, const uint8_t* data, size_t size) override {
        benchmark::DoNotOptimize(data);
        bytes_written_ += size;
        if (!call_reply_.empty() && on_host_data_ != nullptr) {
            on_host_data_(call_reply_.data(), call_reply_.size());
        }
        return absl::OkStatus();
    }

    void PushHostData(const uint8_t* data, size_t size) {
        CHECK(on_host_data_ != nullptr);
        on_host_data_(data, size);
    }

    uint64_t BytesWritten() const { return bytes_written_; }

  private:
    OpenglesReadCallback on_host_data_;
    OpenglesWritableCallback on_writable_;
    std::vector<uint8_t> call_reply_;
    uint64_t bytes_written_ = 0;
    uint32_t next_pipe_id_ = 1;
};

struct OpenglesPipeRig {
    explicit OpenglesPipeRig(size_t call_reply_bytes)
            : gpu(call_reply_bytes)
            , owned_mem(std::make_unique<FakeGuestMemory>(kGuestRamBytes))
            , mem(owned_mem.get())
            , dev(std::move(owned_mem), [this](bool high) { irq_level = high; }, gpu) {
        dev.Write(kPipeRegOpenBufferHigh, 0);
        dev.Write(kPipeRegOpenBuffer, static_cast<uint32_t>(kOpenBufGpa));
        dev.Write(kPipeRegSignalBufferHigh, 0);
        dev.Write(kPipeRegSignalBuffer, static_cast<uint32_t>(kSignalBufGpa));
        dev.Write(kPipeRegSignalBufferCount, kSignalBufEntries);

        mem->Put(kOpenBufGpa, OpenCommandBuffer{
                                  .command_buffer_ptr = kCmdBufGpa,
                                  .rw_params_max_count = kMaxBenchBuffers,
                              });
        mem->Put(kCmdBufGpa, PipeCommandHeader{.cmd = kPipeCmdOpen, .id = kBenchPipeId});
        dev.Write(kPipeRegCmd, static_cast<uint32_t>(kBenchPipeId));
        CHECK_EQ(mem->Get<PipeCommandHeader>(kCmdBufGpa).status, kPipeStatusOk);

        constexpr std::string_view kHandshake = "pipe:opengles";
        CHECK(mem->Write(kHandshakeGpa, kHandshake.data(), kHandshake.size() + 1));
        StageCommand(kPipeCmdWrite,
                     {{.gpa = kHandshakeGpa, .size = static_cast<uint32_t>(kHandshake.size() + 1)}},
                     /*read_index=*/0);
        dev.Write(kPipeRegCmd, static_cast<uint32_t>(kBenchPipeId));
        CHECK_EQ(mem->Get<PipeCommandHeader>(kCmdBufGpa).consumed_size,
                 static_cast<uint32_t>(kHandshake.size() + 1));
    }

    void StageCommand(int32_t cmd, const std::vector<GuestIoBuffer>& bufs, uint32_t read_index) {
        CHECK_LE(bufs.size(), kMaxBenchBuffers);
        const uint64_t ptrs_gpa = kCmdBufGpa + sizeof(PipeCommandHeader);
        const uint64_t sizes_gpa =
                ptrs_gpa + static_cast<uint64_t>(kMaxBenchBuffers) * sizeof(uint64_t);
        const uint64_t read_index_gpa =
                sizes_gpa + static_cast<uint64_t>(kMaxBenchBuffers) * sizeof(uint32_t);
        for (size_t i = 0; i < bufs.size(); ++i) {
            mem->Put<uint64_t>(ptrs_gpa + i * sizeof(uint64_t), bufs[i].gpa);
            mem->Put<uint32_t>(sizes_gpa + i * sizeof(uint32_t), bufs[i].size);
        }
        mem->Put<uint32_t>(read_index_gpa, read_index);
        mem->Put(kCmdBufGpa, PipeCommandHeader{
                                 .cmd = cmd,
                                 .id = kBenchPipeId,
                                 .buffers_count = static_cast<uint32_t>(bufs.size()),
                             });
    }

    BenchGoldfishGpu gpu;
    std::unique_ptr<FakeGuestMemory> owned_mem;
    FakeGuestMemory* mem = nullptr;
    GoldfishPipeDevice dev;
    bool irq_level = false;
};

void BmOpenglesWriteContiguous(benchmark::State& state) {
    const size_t payload_bytes = static_cast<size_t>(state.range(0));
    OpenglesPipeRig rig(/*call_reply_bytes=*/0);
    const std::vector<uint8_t> payload(payload_bytes, 0xA5U);
    CHECK(rig.mem->Write(kWriteDataGpa, payload.data(), payload.size()));
    rig.StageCommand(kPipeCmdWrite,
                     {{.gpa = kWriteDataGpa, .size = static_cast<uint32_t>(payload_bytes)}},
                     /*read_index=*/0);

    for (auto _ : state) {
        rig.dev.Write(kPipeRegCmd, static_cast<uint32_t>(kBenchPipeId));
        benchmark::DoNotOptimize(rig.gpu.BytesWritten());
    }

    CHECK_EQ(rig.mem->Get<PipeCommandHeader>(kCmdBufGpa).consumed_size,
             static_cast<uint32_t>(payload_bytes));
    state.SetItemsProcessed(state.iterations());
    state.SetBytesProcessed(state.iterations() * static_cast<int64_t>(payload_bytes));
}

void BmOpenglesCall(benchmark::State& state) {
    const size_t leg_bytes = static_cast<size_t>(state.range(0));
    OpenglesPipeRig rig(/*call_reply_bytes=*/leg_bytes);
    const std::vector<uint8_t> request(leg_bytes, 0x7EU);
    CHECK(rig.mem->Write(kWriteDataGpa, request.data(), request.size()));
    rig.StageCommand(kPipeCmdCall,
                     {{.gpa = kWriteDataGpa, .size = static_cast<uint32_t>(leg_bytes)},
                      {.gpa = kReadDataGpa, .size = static_cast<uint32_t>(leg_bytes)}},
                     /*read_index=*/1);

    for (auto _ : state) {
        rig.dev.Write(kPipeRegCmd, static_cast<uint32_t>(kBenchPipeId));
        benchmark::DoNotOptimize(rig.gpu.BytesWritten());
    }

    CHECK_EQ(rig.mem->Get<PipeCommandHeader>(kCmdBufGpa).consumed_size,
             static_cast<uint32_t>(2 * leg_bytes));
    state.SetItemsProcessed(state.iterations());
    state.SetBytesProcessed(state.iterations() * static_cast<int64_t>(2 * leg_bytes));
}

void BmOpenglesReadContiguous(benchmark::State& state) {
    const size_t payload_bytes = static_cast<size_t>(state.range(0));
    OpenglesPipeRig rig(/*call_reply_bytes=*/0);
    const std::vector<uint8_t> host_payload(payload_bytes, 0x96U);
    rig.StageCommand(kPipeCmdRead,
                     {{.gpa = kReadDataGpa, .size = static_cast<uint32_t>(payload_bytes)}},
                     /*read_index=*/0);

    // Prime the pipe's SocketBuffer once so steady-state iterations measure
    // the pipe read path without cold capacity growth.
    rig.gpu.PushHostData(host_payload.data(), host_payload.size());
    rig.dev.Write(kPipeRegCmd, static_cast<uint32_t>(kBenchPipeId));

    for (auto _ : state) {
        rig.gpu.PushHostData(host_payload.data(), host_payload.size());
        rig.dev.Write(kPipeRegCmd, static_cast<uint32_t>(kBenchPipeId));
        benchmark::ClobberMemory();
    }

    CHECK_EQ(rig.mem->Get<PipeCommandHeader>(kCmdBufGpa).consumed_size,
             static_cast<uint32_t>(payload_bytes));
    state.SetItemsProcessed(state.iterations());
    state.SetBytesProcessed(state.iterations() * static_cast<int64_t>(payload_bytes));
}

BENCHMARK(BmOpenglesWriteContiguous)->Arg(64)->Arg(4096)->Arg(65536);
BENCHMARK(BmOpenglesCall)->Arg(64)->Arg(4096)->Arg(65536);
BENCHMARK(BmOpenglesReadContiguous)->Arg(64)->Arg(4096)->Arg(65536);

}  // namespace
}  // namespace goldfish::legacy

int main(int argc, char** argv) {
    absl::SetStderrThreshold(absl::LogSeverityAtLeast::kWarning);
    absl::InitializeLog();
    benchmark::Initialize(&argc, argv);
    if (benchmark::ReportUnrecognizedArguments(argc, argv)) {
        return 1;
    }
    benchmark::RunSpecifiedBenchmarks();
    benchmark::Shutdown();
    return 0;
}
