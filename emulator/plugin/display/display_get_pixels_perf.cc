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

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <optional>
#include <utility>
#include <variant>
#include <vector>

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/time/clock.h"
#include "absl/types/span.h"
#include "benchmark/benchmark.h"

#include "goldfish/async/event_loop.h"
#include "goldfish/async/libuv_event_loop.h"
#include "goldfish/async/threaded_event_loop.h"
#include "goldfish/display/cpu_read_pipeline.h"
#include "goldfish/display/display.h"
#include "goldfish/display/frame.h"
#include "goldfish/display/geometry.h"
#include "image_writer_test_utils.h"

namespace goldfish::display {
namespace {

using ::goldfish::async::EventLoop;
using ::goldfish::async::LibuvEventLoop;
using ::goldfish::async::ThreadedEventLoop;
using test_utils::MakeSyntheticScreenshot;

constexpr unsigned int kRgbaChannels = 4U;

class SyntheticRgbaSlot final : public Slot {
  public:
    SyntheticRgbaSlot(Dimensions dims, std::vector<uint8_t> pixels)
            : dims_(dims), pixels_(std::move(pixels)) {}

    Dimensions size() const override { return dims_; }

  protected:
    absl::Status DoReadInto(const ReadRequest& read, const ReadTarget& dst) const override {
        const auto* rgba = std::get_if<Rgba8888Target>(&dst);
        if (rgba == nullptr) {
            return absl::InvalidArgumentError(
                    "SyntheticRgbaSlot requires an Rgba8888Target destination; pass "
                    "ReadFormat::kRgba8888.");
        }
        const size_t total_bytes =
                static_cast<size_t>(read.output.width) * read.output.height * kRgbaChannels;
        std::memcpy(rgba->plane.data.data(), pixels_.data(), total_bytes);
        return absl::OkStatus();
    }

  private:
    Dimensions dims_;
    std::vector<uint8_t> pixels_;
};

class BenchDisplay final : public IDisplay {
  public:
    BenchDisplay(EventLoop* loop, uint8_t id, uint32_t width, uint32_t height)
            : IDisplay(loop, id, width, height) {}

    void SendEvDevEvent(uint16_t /*type*/, uint16_t /*code*/, uint32_t /*value*/) override {}
    void SendEvDevReport(EvDevEvents /*events*/) override {}
    void WriteEvDevReportOnLoop(absl::Span<const EvDevEvent> /*events*/) override {}
    bool IsInputActive() const override { return false; }
    uint64_t InputActiveGeneration() const override { return 0; }

    void PublishSlot(std::unique_ptr<const Slot> slot) {
        frames()->PublishFrame(SlotLease(std::move(slot)), absl::Now());
    }
};

struct RgbaReadFixture {
    Dimensions dims;
    SyntheticRgbaSlot slot;
    ReadRequest req;

    explicit RgbaReadFixture(const benchmark::State& state)
            : dims{.width = static_cast<uint32_t>(state.range(0)),
                   .height = static_cast<uint32_t>(state.range(1))}
            , slot(dims, MakeSyntheticScreenshot(dims.width, dims.height, kRgbaChannels))
            , req{.rotation = ImageRotation::kRotation0, .output = dims} {}
};

void ApplyCommonResolutions(benchmark::internal::Benchmark* b) {
    b->Args({1280, 720})->Args({1920, 1080})->Args({3840, 2160});
}

// Baseline IDisplay::GetPixels(PixelFormat::kPng) RGBA read stage: allocates and
// zero-initializes a fresh std::vector<uint8_t> on every call before ReadInto.
void BmGetPixelsPngRgbaVectorBaseline(benchmark::State& state) {
    const RgbaReadFixture fixture(state);
    size_t rgba_bytes = 0U;
    for (auto _ : state) {
        std::vector<uint8_t> rgba;
        absl::StatusOr<Dimensions> out = fixture.slot.ReadInto(
                fixture.req, [&](const ReadLayout& layout) -> absl::StatusOr<Rgba8888Target> {
                    rgba.resize(layout.total_bytes);
                    return Rgba8888Target{.plane = Plane{.data = absl::MakeSpan(rgba)}};
                });
        if (!out.ok()) {
            state.SkipWithError("Slot::ReadInto failed");
            return;
        }
        rgba_bytes = rgba.size();
        benchmark::DoNotOptimize(rgba.data());
        benchmark::ClobberMemory();
    }

    state.SetBytesProcessed(static_cast<int64_t>(state.iterations()) *
                            static_cast<int64_t>(rgba_bytes));
    state.counters["rgba_alloc_bytes_per_call"] = static_cast<double>(rgba_bytes);
}

// Optimized IDisplay::GetPixels(PixelFormat::kPng) RGBA read stage: leases an
// uninitialized ScratchBuffer from the process-wide pool and returns it on exit.
void BmGetPixelsPngRgbaScratchPool(benchmark::State& state) {
    const RgbaReadFixture fixture(state);
    size_t rgba_bytes = 0U;
    for (auto _ : state) {
        std::optional<ScratchBuffer> rgba;
        absl::StatusOr<Dimensions> out = fixture.slot.ReadInto(
                fixture.req, [&](const ReadLayout& layout) -> absl::StatusOr<Rgba8888Target> {
                    rgba.emplace(AcquireScratchBuffer(layout.total_bytes));
                    rgba_bytes = layout.total_bytes;
                    return Rgba8888Target{
                        .plane = Plane{.data = absl::MakeSpan(rgba->data(), layout.total_bytes)}};
                });
        if (!out.ok()) {
            state.SkipWithError("Slot::ReadInto failed");
            return;
        }
        benchmark::DoNotOptimize(rgba->data());
        benchmark::ClobberMemory();
    }

    const auto stats = internal::GetScratchPoolStatsForTesting();
    state.SetBytesProcessed(static_cast<int64_t>(state.iterations()) *
                            static_cast<int64_t>(rgba_bytes));
    state.counters["rgba_alloc_bytes_per_call"] = 0.0;
    state.counters["pooled_free_count"] = static_cast<double>(stats.free_count);
    state.counters["pooled_free_bytes"] = static_cast<double>(stats.free_bytes);
}

// End-to-end IDisplay::GetPixels(PixelFormat::kPng) steady-state benchmark.
void BmGetPixelsPngEndToEnd(benchmark::State& state) {
    const auto width = static_cast<uint32_t>(state.range(0));
    const auto height = static_cast<uint32_t>(state.range(1));
    auto loop = ThreadedEventLoop::Create(LibuvEventLoop::Create());
    BenchDisplay display(loop.get(), 0U, width, height);
    display.PublishSlot(std::make_unique<SyntheticRgbaSlot>(
            Dimensions{.width = width, .height = height},
            MakeSyntheticScreenshot(width, height, kRgbaChannels)));

    size_t png_capacity = 0U;
    (void)display.GetPixels(PixelFormat::kPng, static_cast<int>(width), static_cast<int>(height),
                            ImageRotation::kRotation0, nullptr, &png_capacity);
    if (png_capacity == 0U) {
        state.SkipWithError("Failed to probe PNG output size");
        return;
    }
    std::vector<uint8_t> png_out(png_capacity);

    for (auto _ : state) {
        size_t out_bytes = png_capacity;
        absl::StatusOr<FrameInfo> info = display.GetPixels(
                PixelFormat::kPng, static_cast<int>(width), static_cast<int>(height),
                ImageRotation::kRotation0, png_out.data(), &out_bytes);
        if (!info.ok()) {
            state.SkipWithError("IDisplay::GetPixels failed");
            return;
        }
        benchmark::DoNotOptimize(png_out.data());
        benchmark::ClobberMemory();
    }

    const size_t rgba_bytes = static_cast<size_t>(width) * height * kRgbaChannels;
    const auto stats = internal::GetScratchPoolStatsForTesting();
    state.SetBytesProcessed(static_cast<int64_t>(state.iterations()) *
                            static_cast<int64_t>(rgba_bytes));
    state.counters["rgba_frame_bytes"] = static_cast<double>(rgba_bytes);
    state.counters["pooled_free_count"] = static_cast<double>(stats.free_count);
    state.counters["pooled_free_bytes"] = static_cast<double>(stats.free_bytes);
}

BENCHMARK(BmGetPixelsPngRgbaVectorBaseline)
        ->Apply(ApplyCommonResolutions)
        ->Unit(benchmark::kMicrosecond);
BENCHMARK(BmGetPixelsPngRgbaScratchPool)
        ->Apply(ApplyCommonResolutions)
        ->Unit(benchmark::kMicrosecond);
BENCHMARK(BmGetPixelsPngEndToEnd)->Apply(ApplyCommonResolutions)->Unit(benchmark::kMillisecond);

}  // namespace
}  // namespace goldfish::display
