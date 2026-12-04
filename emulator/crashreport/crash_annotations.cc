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

#include "android/crashreport/crash_annotations.h"

#include <string>
#include <string_view>

#include "absl/container/flat_hash_map.h"
#include "absl/strings/str_format.h"

#include "android/base/system.h"
#include "android/crashreport/crash_reporter.h"

namespace android::crashreport {
namespace {

struct AnnotationFieldDescriptor {
    std::string_view annotation_key;
    std::string_view env_var;
    std::string SessionCrashAnnotations::* member;
};

constexpr AnnotationFieldDescriptor kSessionAnnotationFields[] = {
    {kAnnotationCoreVersion, kCrashCoreVersionEnvVar, &SessionCrashAnnotations::core_version},
    {kAnnotationUpdateChannel, kCrashUpdateChannelEnvVar, &SessionCrashAnnotations::update_channel},
    {kAnnotationHostArch, kCrashHostArchEnvVar, &SessionCrashAnnotations::host_arch},
    {kAnnotationCpuBrand, kCrashCpuBrandEnvVar, &SessionCrashAnnotations::cpu_brand},
    {kAnnotationHostEnv, kCrashHostEnvVar, &SessionCrashAnnotations::host_env},
    {kAnnotationHypervisor, kCrashHypervisorEnvVar, &SessionCrashAnnotations::hypervisor},
    {kAnnotationAvdSummary, kCrashAvdSummaryEnvVar, &SessionCrashAnnotations::avd_summary},
    {kAnnotationSystemImageBuild, kCrashSystemImageBuildEnvVar,
     &SessionCrashAnnotations::system_image_build},
    {kAnnotationGpuMode, kCrashGpuModeEnvVar, &SessionCrashAnnotations::gpu_mode},
    {kAnnotationVulkanIcd, kCrashVulkanIcdEnvVar, &SessionCrashAnnotations::vulkan_icd},
    {kAnnotationActiveVulkanGpu, kCrashActiveGpuEnvVar,
     &SessionCrashAnnotations::active_vulkan_gpu},
    {kAnnotationHostGpus, kCrashHostGpusEnvVar, &SessionCrashAnnotations::host_gpus},
};

}  // namespace

SessionCrashAnnotations SessionCrashAnnotations::FromEnv() {
    auto* sys = android::base::System::Get();
    SessionCrashAnnotations result;
    for (const auto& field : kSessionAnnotationFields) {
        if (std::string val = sys->EnvGet(field.env_var); !val.empty()) {
            result.*(field.member) = std::move(val);
        }
    }
    if (!result.vulkan_icd.empty()) {
        result.vulkan_icd = FormatVulkanIcdForCrashAnnotation(result.vulkan_icd);
    } else if (const std::string vk_icd = sys->EnvGet("ANDROID_EMU_VK_ICD"); !vk_icd.empty()) {
        result.vulkan_icd = FormatVulkanIcdForCrashAnnotation(vk_icd);
    }
    return result;
}

void SessionCrashAnnotations::AttachToCrashReporter(CrashReporter& crash_reporter) const {
    for (const auto& field : kSessionAnnotationFields) {
        const std::string& val = this->*(field.member);
        if (!val.empty()) {
            crash_reporter.SetAnnotation(field.annotation_key, val);
        }
    }
}

void SessionCrashAnnotations::InsertIntoEnv(
        absl::flat_hash_map<std::string, std::string>& env) const {
    for (const auto& field : kSessionAnnotationFields) {
        const std::string& val = this->*(field.member);
        if (!val.empty()) {
            env.insert_or_assign(field.env_var, val);
        }
    }
}

std::string FormatVulkanIcdForCrashAnnotation(std::string_view vk_icd) {
    if (vk_icd.empty() || vk_icd == "host_default") {
        return "host_default";
    }
    if (vk_icd == "lavapipe" || vk_icd == "kosmickrisp" || vk_icd == "moltenvk" ||
        vk_icd == "swiftshader") {
        return std::string(vk_icd);
    }
    return "custom";
}

std::string FormatSnapshotsForCrashAnnotation(const SnapshotsCrashAnnotation& info) {
    std::string out = absl::StrFormat("enabled=%d", info.enabled ? 1 : 0);
    if (info.quickboot.has_value()) {
        absl::StrAppendFormat(&out, " quickboot=%d", *info.quickboot ? 1 : 0);
    }
    absl::StrAppendFormat(&out, " snapshot_version=%d", info.snapshot_version);
    if (!info.last_op.empty()) {
        absl::StrAppendFormat(&out, " last_op=%s", info.last_op);
    }
    if (info.last_op_ok.has_value()) {
        absl::StrAppendFormat(&out, " ok=%d", *info.last_op_ok ? 1 : 0);
    }
    if (info.config_mismatch.has_value()) {
        absl::StrAppendFormat(&out, " mismatch=%d", *info.config_mismatch ? 1 : 0);
    }
    return out;
}

}  // namespace android::crashreport
