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

#include <string>
#include <string_view>

#include "absl/strings/str_cat.h"

#include "android/crashreport/log_sanitizer.h"

namespace android::crashreport {
namespace {

void BM_CleanDiagnosticFastPath(benchmark::State& state) {
    constexpr std::string_view kLine =
            "virtio_gpu_gfxstream: context 14 fence 908412 signaled after 3 ms";
    for (auto _ : state) {
        std::string out = SanitizeLogMessageForCrashAnnotation(kLine);
        benchmark::DoNotOptimize(out);
    }
    state.SetBytesProcessed(state.iterations() * kLine.size());
}
BENCHMARK(BM_CleanDiagnosticFastPath);

void BM_CleanDiagnosticWithSlashes(benchmark::State& state) {
    constexpr std::string_view kLine =
            "emulator/plugin/hal/virtio_gpu.c:118 Vulkan queue 3/4 stalled (VK_ERROR_DEVICE_LOST)";
    for (auto _ : state) {
        std::string out = SanitizeLogMessageForCrashAnnotation(kLine);
        benchmark::DoNotOptimize(out);
    }
    state.SetBytesProcessed(state.iterations() * kLine.size());
}
BENCHMARK(BM_CleanDiagnosticWithSlashes);

void BM_QemuBreadcrumbLineWithSpacedPath(benchmark::State& state) {
    constexpr std::string_view kLine =
            "emulator/plugin/avd/avd_start.cc:234 avd_dir specified is not a valid directory: "
            "/Users/Jane Doe/.android/avd/My Phone.avd/snapshots/work snap/renderer\n";
    for (auto _ : state) {
        std::string out = SanitizeLogMessageForCrashAnnotation(kLine);
        benchmark::DoNotOptimize(out);
    }
    state.SetBytesProcessed(state.iterations() * kLine.size());
}
BENCHMARK(BM_QemuBreadcrumbLineWithSpacedPath);

void BM_AvdStartKeyValueLine(benchmark::State& state) {
    constexpr std::string_view kLine =
            "avdstart,serial_number=5554,avd_display_name=Doe,, Jane,"
            "avd_dir=/home/Doe,, Jane/.android/avd/test.avd,"
            "snapshot_name=custom_snap,metrics_user_id=00112233-4455-6677-8899-aabbccddeeff";
    for (auto _ : state) {
        std::string out = SanitizeLogMessageForCrashAnnotation(kLine);
        benchmark::DoNotOptimize(out);
    }
    state.SetBytesProcessed(state.iterations() * kLine.size());
}
BENCHMARK(BM_AvdStartKeyValueLine);

void BM_Full8KBQemuBreadcrumbBuffer(benchmark::State& state) {
    std::string buffer;
    buffer.reserve(8192);
    while (buffer.size() < 8000) {
        absl::StrAppend(&buffer, "emulator/plugin/virtio_gpu.c:88 fence 41290 signaled\n",
                        "emulator/plugin/avd_start.cc:234 Failed to open "
                        "/Users/Jane Doe/.android/avd/Pixel_9.avd/snapshots/work/ram.bin: EIO\n");
    }
    for (auto _ : state) {
        std::string out = SanitizeLogMessageForCrashAnnotation(buffer);
        benchmark::DoNotOptimize(out);
    }
    state.SetBytesProcessed(state.iterations() * buffer.size());
}
BENCHMARK(BM_Full8KBQemuBreadcrumbBuffer);

}  // namespace
}  // namespace android::crashreport

BENCHMARK_MAIN();
