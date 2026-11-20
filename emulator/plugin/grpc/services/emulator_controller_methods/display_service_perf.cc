// Copyright 2026 The Android Open Source Project
// SPDX-License-Identifier: Apache-2.0

/**
 * @file display_service_perf.cc
 * @brief Google Benchmark suite for DisplayServiceImpl screenshot buffer
 *        allocation and reuse across variable-size frames and RGBA scratch
 *        buffers.
 *
 * Benchmark results (`bazel run -c opt //emulator/plugin/grpc/services/emulator_controller_methods:display_service_perf`):
 * ----------------------------------------------------------------------------------------------------
 * Benchmark                                                  Time             CPU   Iterations
 * ----------------------------------------------------------------------------------------------------
 * BM_StandardAllocator_SetAllocatedBaseline/65536         1886 ns         1884 ns       371950  32.3936Gi/s
 * BM_StandardAllocator_SetAllocatedBaseline/262144        7243 ns         7242 ns        96985  33.6941Gi/s
 * BM_StandardAllocator_SetAllocatedBaseline/1048576      49417 ns        49401 ns        14063  19.7662Gi/s
 * BM_StandardAllocator_SetAllocatedBaseline/4194304     209256 ns       209200 ns         3329   18.672Gi/s
 * BM_StandardAllocator_SetAllocatedBaseline/8388608     450729 ns       450636 ns         1566  17.3366Gi/s
 * BM_StandardAllocator_ResizeReuse/65536                  15.9 ns         15.9 ns     44156692  3.75101Ti/s
 * BM_StandardAllocator_ResizeReuse/262144                 15.7 ns         15.7 ns     44419751  15.1743Ti/s
 * BM_StandardAllocator_ResizeReuse/1048576                12.3 ns         12.3 ns     56706716  77.3198Ti/s
 * BM_StandardAllocator_ResizeReuse/4194304                12.4 ns         12.4 ns     56631618   308.84Ti/s
 * BM_StandardAllocator_ResizeReuse/8388608                13.8 ns         13.8 ns     50842086  552.712Ti/s
 * BM_PngRgbaScratch_VectorZeroInitBaseline/921600        99205 ns        99184 ns         7164  8.65378Gi/s
 * BM_PngRgbaScratch_VectorZeroInitBaseline/3686400      524292 ns       524148 ns         1344   6.5499Gi/s
 * BM_PngRgbaScratch_VectorZeroInitBaseline/8294400     1136216 ns      1136038 ns          607   6.7966Gi/s
 * BM_PngRgbaScratch_PooledScratchBuffer/921600           79595 ns        79583 ns         8754   10.785Gi/s
 * BM_PngRgbaScratch_PooledScratchBuffer/3686400         342453 ns       342396 ns         2043  10.0267Gi/s
 * BM_PngRgbaScratch_PooledScratchBuffer/8294400         703784 ns       703667 ns         1002  10.9728Gi/s
 */

#include <benchmark/benchmark.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include "emulator_controller.pb.h"
#include "goldfish/display/cpu_read_pipeline.h"
#include "goldfish/display/write_png.h"
#include "image_writer_test_utils.h"

namespace android::emulation::control {
namespace {

using ::goldfish::display::test_utils::MakeSyntheticScreenshot;

constexpr int64_t kMinFrameBytes = int64_t{64} << 10;
constexpr int64_t kMaxFrameBytes = int64_t{8} << 20;
constexpr int kRangeMultiplier = 4;
constexpr size_t kFrameSizeToggleDelta = 64U;
constexpr uint8_t kTestFillByte = 0xAB;
constexpr unsigned int kRgbaChannels = 4U;
constexpr int64_t kRgba360pBytes = int64_t{640} * 360 * 4;
constexpr int64_t kRgba720pBytes = int64_t{1280} * 720 * 4;
constexpr int64_t kRgba1080pBytes = int64_t{1920} * 1080 * 4;

#if defined(__GNUC__) || defined(__clang__)
__attribute__((noinline))
#endif
uint8_t* StandardAllocatorSetAllocatedBaseline(Image* img, size_t size) {
    if (img->image().size() != size) {
        img->set_allocated_image(new std::string(size, 0));
    }
    return reinterpret_cast<uint8_t*>(img->mutable_image()->data());
}

#if defined(__GNUC__) || defined(__clang__)
__attribute__((noinline))
#endif
uint8_t* StandardAllocatorResizeReuse(Image* img, size_t size) {
    std::string* image = img->mutable_image();
    image->resize(size);
    return reinterpret_cast<uint8_t*>(image->data());
}

// NOLINTNEXTLINE(readability-identifier-naming)
void BM_StandardAllocator_SetAllocatedBaseline(benchmark::State& state) {
    const auto base_size = static_cast<size_t>(state.range(0));
    Image reply;
    size_t toggle = 0;

    for (auto _ : state) {
        // Variable-size frames (such as compressed PNG frames in streamScreenshot)
        // vary slightly in size on every frame.
        const size_t frame_size = base_size - (toggle & kFrameSizeToggleDelta);
        toggle += kFrameSizeToggleDelta;
        uint8_t* dst = StandardAllocatorSetAllocatedBaseline(&reply, frame_size);
        dst[0] = static_cast<uint8_t>(toggle);
        dst[frame_size - 1] = static_cast<uint8_t>(toggle);
        benchmark::DoNotOptimize(dst);
        benchmark::ClobberMemory();
    }

    state.SetBytesProcessed(static_cast<int64_t>(state.iterations()) *
                            static_cast<int64_t>(base_size));
}

// NOLINTNEXTLINE(readability-identifier-naming)
void BM_StandardAllocator_ResizeReuse(benchmark::State& state) {
    const auto base_size = static_cast<size_t>(state.range(0));
    Image reply;
    size_t toggle = 0;

    for (auto _ : state) {
        const size_t frame_size = base_size - (toggle & kFrameSizeToggleDelta);
        toggle += kFrameSizeToggleDelta;
        uint8_t* dst = StandardAllocatorResizeReuse(&reply, frame_size);
        dst[0] = static_cast<uint8_t>(toggle);
        dst[frame_size - 1] = static_cast<uint8_t>(toggle);
        benchmark::DoNotOptimize(dst);
        benchmark::ClobberMemory();
    }

    state.SetBytesProcessed(static_cast<int64_t>(state.iterations()) *
                            static_cast<int64_t>(base_size));
}

// NOLINTNEXTLINE(readability-identifier-naming)
void BM_PngRgbaScratch_VectorZeroInitBaseline(benchmark::State& state) {
    const auto total_bytes = static_cast<size_t>(state.range(0));
    const std::vector<uint8_t> source(total_bytes, kTestFillByte);

    for (auto _ : state) {
        std::vector<uint8_t> rgba;
        rgba.resize(total_bytes);
        std::memcpy(rgba.data(), source.data(), total_bytes);
        benchmark::DoNotOptimize(rgba.data());
        benchmark::ClobberMemory();
    }

    state.SetBytesProcessed(static_cast<int64_t>(state.iterations()) *
                            static_cast<int64_t>(total_bytes));
}

// NOLINTNEXTLINE(readability-identifier-naming)
void BM_PngRgbaScratch_PooledScratchBuffer(benchmark::State& state) {
    const auto total_bytes = static_cast<size_t>(state.range(0));
    const std::vector<uint8_t> source(total_bytes, kTestFillByte);

    for (auto _ : state) {
        ::goldfish::display::ScratchBuffer rgba =
                ::goldfish::display::AcquireScratchBuffer(total_bytes);
        std::memcpy(rgba.data(), source.data(), total_bytes);
        benchmark::DoNotOptimize(rgba.data());
        benchmark::ClobberMemory();
    }

    state.SetBytesProcessed(static_cast<int64_t>(state.iterations()) *
                            static_cast<int64_t>(total_bytes));
}

// Baseline MMAP + PNG path: allocates and grows a fresh std::vector<uint8_t> on every
// frame, copies the encoded PNG into SharedMemory, and frees the vector on return.
void BmMmapPngVectorStagingBaseline(benchmark::State& state) {
    const auto width = static_cast<unsigned int>(state.range(0));
    const auto height = static_cast<unsigned int>(state.range(1));
    const std::vector<uint8_t> rgba = MakeSyntheticScreenshot(width, height, kRgbaChannels);
    std::vector<uint8_t> shared_memory(rgba.size());
    Image reply;
    uint64_t total_transient_alloc_bytes = 0U;
    size_t encoded_bytes = 0U;

    for (auto _ : state) {
        std::vector<uint8_t> png_bytes;
        if (!::goldfish::display::write_png(kRgbaChannels, width, height, rgba.data(), png_bytes)) {
            state.SkipWithError("PNG encoding failed");
            return;
        }
        std::memcpy(shared_memory.data(), png_bytes.data(), png_bytes.size());
        total_transient_alloc_bytes += png_bytes.capacity();
        encoded_bytes = png_bytes.size();
        benchmark::DoNotOptimize(shared_memory.data());
        benchmark::DoNotOptimize(reply);
        benchmark::ClobberMemory();
    }

    state.SetBytesProcessed(static_cast<int64_t>(state.iterations()) *
                            static_cast<int64_t>(rgba.size()));
    state.counters["per_frame_alloc_bytes"] = static_cast<double>(total_transient_alloc_bytes) /
                                              static_cast<double>(state.iterations());
    state.counters["retained_reply_buf_bytes"] = static_cast<double>(reply.image().capacity());
    state.counters["wire_image_bytes"] = static_cast<double>(reply.image().size());
    state.counters["encoded_png_bytes"] = static_cast<double>(encoded_bytes);
}

// Optimized MMAP + PNG path: encodes into *reply.mutable_image(), copies into
// SharedMemory, and clears reply.mutable_image() so wire size stays 0 while heap
// capacity is reused across streamScreenshot frames with zero steady-state allocations.
void BmMmapPngReplyStringReuse(benchmark::State& state) {
    const auto width = static_cast<unsigned int>(state.range(0));
    const auto height = static_cast<unsigned int>(state.range(1));
    const std::vector<uint8_t> rgba = MakeSyntheticScreenshot(width, height, kRgbaChannels);
    std::vector<uint8_t> shared_memory(rgba.size());
    Image reply;
    // Warm up frame 0 outside the timed steady-state loop.
    {
        std::string& warm_out = *reply.mutable_image();
        if (!::goldfish::display::write_png(kRgbaChannels, width, height, rgba.data(), warm_out)) {
            state.SkipWithError("PNG encoding failed");
            return;
        }
        std::memcpy(shared_memory.data(), warm_out.data(), warm_out.size());
        warm_out.clear();
    }
    const char* prev_data = reply.image().data();
    size_t steady_state_reallocs = 0U;
    size_t encoded_bytes = 0U;

    for (auto _ : state) {
        std::string& png_out = *reply.mutable_image();
        if (!::goldfish::display::write_png(kRgbaChannels, width, height, rgba.data(), png_out)) {
            state.SkipWithError("PNG encoding failed");
            return;
        }
        if (png_out.data() != prev_data) {
            ++steady_state_reallocs;
            prev_data = png_out.data();
        }
        encoded_bytes = png_out.size();
        std::memcpy(shared_memory.data(), png_out.data(), png_out.size());
        png_out.clear();
        benchmark::DoNotOptimize(shared_memory.data());
        benchmark::DoNotOptimize(png_out.data());
        benchmark::ClobberMemory();
    }

    state.SetBytesProcessed(static_cast<int64_t>(state.iterations()) *
                            static_cast<int64_t>(rgba.size()));
    state.counters["per_frame_alloc_bytes"] = 0.0;
    state.counters["steady_state_reallocs"] = static_cast<double>(steady_state_reallocs);
    state.counters["retained_reply_buf_bytes"] = static_cast<double>(reply.image().capacity());
    state.counters["wire_image_bytes"] = static_cast<double>(reply.image().size());
    state.counters["encoded_png_bytes"] = static_cast<double>(encoded_bytes);
}

BENCHMARK(BM_StandardAllocator_SetAllocatedBaseline)
        ->RangeMultiplier(kRangeMultiplier)
        ->Range(kMinFrameBytes, kMaxFrameBytes);
BENCHMARK(BM_StandardAllocator_ResizeReuse)
        ->RangeMultiplier(kRangeMultiplier)
        ->Range(kMinFrameBytes, kMaxFrameBytes);
BENCHMARK(BM_PngRgbaScratch_VectorZeroInitBaseline)
        ->Arg(kRgba360pBytes)
        ->Arg(kRgba720pBytes)
        ->Arg(kRgba1080pBytes);
BENCHMARK(BM_PngRgbaScratch_PooledScratchBuffer)
        ->Arg(kRgba360pBytes)
        ->Arg(kRgba720pBytes)
        ->Arg(kRgba1080pBytes);
BENCHMARK(BmMmapPngVectorStagingBaseline)
        ->Args({640, 360})
        ->Args({1280, 720})
        ->Args({1920, 1080})
        ->Args({3840, 2160});
BENCHMARK(BmMmapPngReplyStringReuse)
        ->Args({640, 360})
        ->Args({1280, 720})
        ->Args({1920, 1080})
        ->Args({3840, 2160});

}  // namespace
}  // namespace android::emulation::control

BENCHMARK_MAIN();
