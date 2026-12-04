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

#include <span>
#include <string>
#include <string_view>

#include "android/crashreport/crash_annotations.h"
#include "android/goldfish/avd.h"
#include "android/goldfish/device_type.h"
#include "emulator/launcher/gpu_info.h"
#include "emulator/launcher/gpu_selection.h"
#include "goldfish/metrics/studio_config.h"

namespace android::goldfish {

// Populates host/build-level fields on `annotations` (`core_version`,
// `update_channel`, `host_arch`, `cpu_brand`, and `host_env`). Safe to call
// early in startup before an AVD or GPU is selected.
void PopulateHostCrashAnnotations(android::crashreport::SessionCrashAnnotations& annotations);

// Populates hypervisor, AVD, system image build, and selected GPU/Vulkan
// fields on `annotations` once `avd` and `gpu_selection` are resolved.
void PopulateAvdAndGpuCrashAnnotations(android::crashreport::SessionCrashAnnotations& annotations,
                                       const Avd& avd,
                                       const ::goldfish::gpu::GpuSelection& gpu_selection);

std::string_view FormatUpdateChannelForCrashAnnotation(
        ::goldfish::metrics::studio::UpdateChannel channel);
std::string_view FormatDeviceTypeForCrashAnnotation(DeviceType type);
std::string FormatAvdSummaryForCrashAnnotation(const Avd& avd);
std::string FormatSystemImageBuildForCrashAnnotation(const Avd& avd);
// Formats the active GPU mode, renderer, and enabled flag. Unrecognized GPU
// modes from CLI or AVD config are mapped to "custom".
std::string FormatGpuModeForCrashAnnotation(const Avd& avd,
                                            const ::goldfish::gpu::GpuSelection& gpu_selection);
std::string FormatVulkanGpuForCrashAnnotation(const ::goldfish::gpu::VulkanGpuDeviceInfo& gpu);
std::string FormatHostGpusForCrashAnnotation(
        std::span<const ::goldfish::gpu::VulkanGpuDeviceInfo> host_gpus);

}  // namespace android::goldfish
