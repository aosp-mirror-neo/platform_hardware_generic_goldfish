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
#include <string>
#include <vector>

#include "benchmark/benchmark.h"

#include "goldfish/display/write_png.h"
#include "image_writer_test_utils.h"

namespace goldfish::display {
namespace {

using test_utils::MakeSyntheticScreenshot;

constexpr unsigned int kRgbaChannels = 4U;

// Baseline v1 path: allocates an intermediate std::vector<uint8_t> on every call,
// encodes PNG into it, then resizes and copies into the destination std::string.
void BmWritePngVectorAndCopyToString(benchmark::State& state) {
    const auto width = static_cast<unsigned int>(state.range(0));
    const auto height = static_cast<unsigned int>(state.range(1));
    const std::vector<uint8_t> frame = MakeSyntheticScreenshot(width, height, kRgbaChannels);

    std::string payload;
    size_t intermediate_bytes = 0U;
    size_t output_bytes = 0U;
    size_t encoded_bytes = 0U;

    for (auto _ : state) {
        std::vector<uint8_t> png_bytes;
        if (!write_png(kRgbaChannels, width, height, frame.data(), png_bytes)) {
            state.SkipWithError("PNG encoding failed");
            return;
        }
        payload.resize(png_bytes.size());
        std::memcpy(payload.data(), png_bytes.data(), png_bytes.size());
        intermediate_bytes = png_bytes.capacity();
        output_bytes = payload.capacity();
        encoded_bytes = payload.size();
        benchmark::DoNotOptimize(payload.data());
        benchmark::ClobberMemory();
    }

    state.SetBytesProcessed(static_cast<int64_t>(state.iterations()) *
                            static_cast<int64_t>(frame.size()));
    state.counters["intermediate_buf_bytes"] = static_cast<double>(intermediate_bytes);
    state.counters["output_buf_bytes"] = static_cast<double>(output_bytes);
    state.counters["total_png_buf_bytes"] = static_cast<double>(intermediate_bytes + output_bytes);
    state.counters["encoded_png_bytes"] = static_cast<double>(encoded_bytes);
}

// Baseline v2 path: retains a persistent std::vector<uint8_t> scratch buffer and
// assigns encoded PNG bytes into the destination std::string on every frame.
void BmWritePngPersistentScratchAndAssign(benchmark::State& state) {
    const auto width = static_cast<unsigned int>(state.range(0));
    const auto height = static_cast<unsigned int>(state.range(1));
    const std::vector<uint8_t> frame = MakeSyntheticScreenshot(width, height, kRgbaChannels);

    std::vector<uint8_t> png_scratch;
    std::string payload;
    size_t intermediate_bytes = 0U;
    size_t output_bytes = 0U;
    size_t encoded_bytes = 0U;

    for (auto _ : state) {
        png_scratch.clear();
        if (!write_png(kRgbaChannels, width, height, frame.data(), png_scratch)) {
            state.SkipWithError("PNG encoding failed");
            return;
        }
        payload.assign(reinterpret_cast<const char*>(png_scratch.data()), png_scratch.size());
        intermediate_bytes = png_scratch.capacity();
        output_bytes = payload.capacity();
        encoded_bytes = payload.size();
        benchmark::DoNotOptimize(payload.data());
        benchmark::ClobberMemory();
    }

    state.SetBytesProcessed(static_cast<int64_t>(state.iterations()) *
                            static_cast<int64_t>(frame.size()));
    state.counters["intermediate_buf_bytes"] = static_cast<double>(intermediate_bytes);
    state.counters["output_buf_bytes"] = static_cast<double>(output_bytes);
    state.counters["total_png_buf_bytes"] = static_cast<double>(intermediate_bytes + output_bytes);
    state.counters["encoded_png_bytes"] = static_cast<double>(encoded_bytes);
}

// Optimized path: encodes PNG directly into the destination std::string,
// eliminating the intermediate vector allocation and copy while reusing capacity.
void BmWritePngDirectToString(benchmark::State& state) {
    const auto width = static_cast<unsigned int>(state.range(0));
    const auto height = static_cast<unsigned int>(state.range(1));
    const std::vector<uint8_t> frame = MakeSyntheticScreenshot(width, height, kRgbaChannels);

    std::string payload;
    size_t output_bytes = 0U;
    size_t encoded_bytes = 0U;

    for (auto _ : state) {
        if (!write_png(kRgbaChannels, width, height, frame.data(), payload)) {
            state.SkipWithError("PNG encoding failed");
            return;
        }
        output_bytes = payload.capacity();
        encoded_bytes = payload.size();
        benchmark::DoNotOptimize(payload.data());
        benchmark::ClobberMemory();
    }

    state.SetBytesProcessed(static_cast<int64_t>(state.iterations()) *
                            static_cast<int64_t>(frame.size()));
    state.counters["intermediate_buf_bytes"] = 0.0;
    state.counters["output_buf_bytes"] = static_cast<double>(output_bytes);
    state.counters["total_png_buf_bytes"] = static_cast<double>(output_bytes);
    state.counters["encoded_png_bytes"] = static_cast<double>(encoded_bytes);
}

BENCHMARK(BmWritePngVectorAndCopyToString)
        ->Args({1280, 720})
        ->Args({1920, 1080})
        ->Args({3840, 2160})
        ->Unit(benchmark::kMillisecond);
BENCHMARK(BmWritePngPersistentScratchAndAssign)
        ->Args({1280, 720})
        ->Args({1920, 1080})
        ->Args({3840, 2160})
        ->Unit(benchmark::kMillisecond);
BENCHMARK(BmWritePngDirectToString)
        ->Args({1280, 720})
        ->Args({1920, 1080})
        ->Args({3840, 2160})
        ->Unit(benchmark::kMillisecond);

}  // namespace
}  // namespace goldfish::display
