// Copyright 2024 The Android Open Source Project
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

#include "initrd_device.h"

#include <openssl/sha.h>
#include <stddef.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "absl/log/check.h"
#include "absl/log/log.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/ascii.h"
#include "absl/strings/escaping.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_format.h"
#include "absl/strings/str_join.h"
#include "absl/strings/str_replace.h"
#include "absl/strings/strip.h"
#include "google/protobuf/text_format.h"

#include "android/base/system.h"
#include "android/cmdline_definitions.h"
#include "android/goldfish/avd.h"
#include "android/goldfish/constants.h"
#include "android/goldfish/hardware_config.h"
#include "android/status/status_macros.h"
#include "bootconfig.h"
#include "goldfish/adb/adbkey.h"
#include "goldfish/file/file.h"
#include "goldfish/parsing/resizable_display_config.h"
#include "verified_boot_config.pb.h"

namespace android::goldfish {
namespace {

// Note: The ACPI _HID that follows devices/ must match the one defined in the
// ACPI tables (hw/i386/acpi_build.c)
constexpr std::string_view kSysfsAndroidDtDir =
        "/sys/bus/platform/devices/ANDR0001:00/properties/android/";
constexpr std::string_view kSysfsAndroidDtDirDtb = "/proc/device-tree/firmware/android/";
constexpr std::string_view kAndroidSerialNoPattern = "^[a-zA-Z0-9._,-]+$";

// Resolves the `androidboot.serialno` value for guest boot properties: returns
// `opts.android_serialno` verbatim when provided and valid per Android CDD
// 3.2.2, otherwise logs a warning on invalid input and falls back to
// `avd.Name()` with non-ASCII-alphanumeric characters replaced by 'X' (Play
// Store rejects '_' and '.' in fallback AVD names; b/479529417).
std::string ResolveAndroidSerialNo(const AndroidOptions& opts, const Avd& avd) {
    if (opts.android_serialno != nullptr) {
        if (IsValidAndroidSerialNo(opts.android_serialno)) {
            return std::string(opts.android_serialno);
        }
        const std::string escaped_serialno =
                absl::StrReplaceAll(absl::CEscape(opts.android_serialno), {{"\\'", "\\x27"}});
        LOG(WARNING) << "Ignoring invalid -android-serialno '" << escaped_serialno
                     << "': must be non-empty 7-bit ASCII matching \"" << kAndroidSerialNoPattern
                     << "\". Pass a matching serial number or omit the flag; falling back to the "
                        "sanitized AVD name.";
    }
    std::string serialno = avd.Name();
    std::replace_if(
            serialno.begin(), serialno.end(),
            [](unsigned char c) { return !absl::ascii_isalnum(c); }, 'X');
    return serialno;
}

// using android::base::splitTokens;
// using android::base::absl::StrFormat;

std::string getDeviceStateString(const HardwareConfig& hw) {
    // TODO(jansene): Foldable support.
    return "";
}

std::vector<std::pair<std::string, std::string>> getUserspaceBootProperties(
        std::string targetArch, std::string serialno, const int bootPropOpenglesVersion,
        const int apiLevel, std::string kernelSerialPrefix,
        const std::vector<std::string>& verifiedBootParameters, std::string_view vk_icd,
        const Avd& avd, const AndroidOptions& opts, const UserPaths& paths,
        const FeatureFlags& feature_flags) {
    if (apiLevel < kMinSupportedApiLevel) {
        LOG(QFATAL) << absl::StrFormat("API levels below %d are not supported yet.",
                                       kMinSupportedApiLevel);
    }
    using S = android_studio::EmulatorFeatureFlagState;
    const bool isX86ish = targetArch == "x86" || targetArch == "x86_64";
    const bool is_legacy = !UseVirtioGpu(apiLevel, feature_flags.IsEnabled(S::MINIGBM));
    const bool hasBootconfig = (apiLevel <= 0 || apiLevel >= 31) ||
                               feature_flags.IsEnabled(S::ANDROIDBOOT_PROPS) ||
                               feature_flags.IsEnabled(S::ANDROIDBOOT_PROPS2);
    const bool hasShellConsole = false;
    std::string androidbootVerityMode = "androidboot.veritymode";
    std::string androidbootHardwareGralloc = "androidboot.hardware.gralloc";
    std::string androidbootQemuSkin = "androidboot.qemu.skin";
    std::string checkjniProp = "androidboot.dalvik.vm.checkjni";
    std::string bootanimProp = "androidboot.debug.sf.nobootanimation";
    std::string bootanimPropValue = "1";
    std::string qemuScreenOffTimeoutProp =
            hasBootconfig ? "androidboot.qemu.settings.system.screen_off_timeout"
                          : "qemu.settings.system.screen_off_timeout";
    std::string qemuVsyncProp = hasBootconfig ? "androidboot.qemu.vsync" : "qemu.vsync";
    std::string qemuGltransportNameProp =
            hasBootconfig ? "androidboot.qemu.gltransport.name" : "qemu.gltransport";
    std::string hwGltransportNameProp = "androidboot.hardware.gltransport";
    std::string hwEglProp = "androidboot.hardwareegl";
    std::string aemuAngleOverridesDisabledProp =
            "androidboot.hardware.aemu_feature_overrides_disabled";
    std::string angleFeatureOverridesDisabledProp =
            "androidboot.hardware.angle_feature_overrides_disabled";
    std::string angleFeatureOverridesEnabledProp =
            "androidboot.hardware.angle_feature_overrides_enabled";
    std::string qemuDrawFlushIntervalProp =
            hasBootconfig ? "androidboot.qemu.gltransport.drawFlushInterval"
                          : "qemu.gltransport.drawFlushInterval";
    std::string qemuOpenglesVersionProp =
            hasBootconfig ? "androidboot.opengles.version" : "qemu.opengles.version";
    std::string qemuUirendererProp =
            hasBootconfig ? "androidboot.debug.hwui.renderer" : "qemu.uirenderer";
    std::string qemuRenderengineProp = "androidboot.debug.renderengine.backend";
    std::string qemuRenderengineGraphiteProp =
            "androidboot.surface_flinger.renderengine_graphite_vulkan";
    std::string dalvikVmHeapsizeProp =
            hasBootconfig ? "androidboot.dalvik.vm.heapsize" : "qemu.dalvik.vm.heapsize";
    std::string qemuLegacyFakeCameraProp =
            hasBootconfig ? "androidboot.qemu.legacy_fake_camera" : "qemu.legacy_fake_camera";
    std::string qemuCameraProtocolVerProp =
            hasBootconfig ? "androidboot.qemu.camera_protocol_ver" : "qemu.camera_protocol_ver";
    std::string qemuCameraHqEdgeProp = hasBootconfig ? "androidboot.qemu.camera_hq_edge_processing"
                                                     : "qemu.camera_hq_edge_processing";
    std::string qemuDisplaySettingsXmlProp =
            hasBootconfig ? "androidboot.qemu.display.settings.xml" : "qemu.display.settings.xml";
    std::string qemuVirtioWifiProp =
            hasBootconfig ? "androidboot.qemu.virtiowifi" : "qemu.virtiowifi";
    std::string qemuWifiProp = hasBootconfig ? "androidboot.qemu.wifi" : "qemu.wifi";
    std::string qemuHwcodecAvcdecProp =
            hasBootconfig ? "androidboot.qemu.hwcodec.avcdec" : "qemu.hwcodec.avcdec";
    std::string qemuHwcodecHevcdecProp =
            hasBootconfig ? "androidboot.qemu.hwcodec.hevcdec" : "qemu.hwcodec.hevcdec";
    std::string qemuHwcodecVpxdecProp =
            hasBootconfig ? "androidboot.qemu.hwcodec.vpxdec" : "qemu.hwcodec.vpxdec";
    std::string qemuHwcodecAv1decProp =
            hasBootconfig ? "androidboot.qemu.hwcodec.av1dec" : "qemu.hwcodec.av1dec";
    std::string qemuHwcodecAvcencProp =
            hasBootconfig ? "androidboot.qemu.hwcodec.avcenc" : "qemu.hwcodec.avcenc";
    std::string qemuHwcodecHevcencProp =
            hasBootconfig ? "androidboot.qemu.hwcodec.hevcenc" : "qemu.hwcodec.hevcenc";
    std::string qemuHwcodecVp8encProp =
            hasBootconfig ? "androidboot.qemu.hwcodec.vp8enc" : "qemu.hwcodec.vp8enc";
    std::string qemuHwcodecVp9encProp =
            hasBootconfig ? "androidboot.qemu.hwcodec.vp9enc" : "qemu.hwcodec.vp9enc";
    std::string qemuHwcodecAv1encProp =
            hasBootconfig ? "androidboot.qemu.hwcodec.av1enc" : "qemu.hwcodec.av1enc";
    std::string androidbootLogcatProp = "androidboot.logcat";
    std::string adbKeyProp = "androidboot.qemu.adb.pubkey";
    std::string avdNameProp = hasBootconfig ? "androidboot.qemu.avd_name" : "qemu.avd_name";
    std::string deviceStateProp =
            hasBootconfig ? "androidboot.qemu.device_state" : "qemu.device_state";
    std::string qemuCpuVulkanVersionProp =
            hasBootconfig ? "androidboot.qemu.cpuvulkan.version" : "qemu.cpuvulkan.version";
    std::string emulatorCircularProp =
            hasBootconfig ? "androidboot.emulator.circular" : "ro.emulator.circular";
    std::string autoRotateProp = hasBootconfig ? "androidboot.qemu.autorotate" : "qemu.autorotate";
    std::string qemuExternalDisplays =
            hasBootconfig ? "androidboot.qemu.external.displays" : "qemu.external.displays";
    std::string qemuDisplayConfigs0 = "androidboot.qemu.display.0.configs";
    std::string qemuRadioDataInterfaceName = "androidboot.qemu.radio.data_interface_name";

    std::vector<std::pair<std::string, std::string>> params;

    if (hasBootconfig) {
        params.push_back({"qemu.logcat_filter", "*:S"});
        params.push_back({"androidboot.qemu", "1"});
    } else {
        params.push_back({"qemu", "1"});
        params.push_back({"qemu.gles", "1"});
    }
    params.push_back({"androidboot.hardware", "ranchu"});

    if (opts.no_boot_anim) {
        params.push_back({bootanimProp, "1"});
        params.push_back({"android.bootanim", "0"});
    }

    if (!serialno.empty()) {
        params.push_back({"androidboot.serialno", std::move(serialno)});
    }

    // Enable Guest ANGLE when host Vulkan is enabled and the system image / feature
    // flags enable GuestAngle (API 37+ defaults on; API 31..36 requires guest opt-in).
    const GpuVulkanState gpu_vulkan = ResolveGpuVulkanState(apiLevel, opts, feature_flags);
    if (gpu_vulkan.guest_angle_enabled) {
        // Enable GuestAngle (ro.hardware.egl = angle).
        params.push_back({hwEglProp, "angle"});

        auto* sys = android::base::System::Get();
        std::string aemu_angle_overrides_disabled = sys->EnvGet("AEMU_ANGLE_OVERRIDES_DISABLED");
        std::string angle_overrides_enabled = sys->EnvGet("ANGLE_FEATURE_OVERRIDES_ENABLED");
        std::string angle_overrides_disabled = sys->EnvGet("ANGLE_FEATURE_OVERRIDES_DISABLED");

        if ((vk_icd == "lavapipe") && angle_overrides_enabled != "0" &&
            angle_overrides_enabled.find("supportsAndroidNativeFenceSync") == std::string::npos) {
            if (!angle_overrides_enabled.empty()) {
                angle_overrides_enabled += ";";
            }
            angle_overrides_enabled += "supportsAndroidNativeFenceSync";
        }

        if (angle_overrides_disabled.empty()) {
            // TODO(b/515372950): disable supportsBlendOperationAdvanced
            // which is added due to dEQP failures with lavapipe
            angle_overrides_disabled = "supportsBlend*";

            // TODO(b/515372950): detect host gpu before this point to automatically enable
            // appropriate angle overrides.
            std::string env_vk_nvidia = sys->EnvGet("AEMU_VK_NVIDIA");
            bool isVkNVIDIA = !env_vk_nvidia.empty() && env_vk_nvidia[0] == '1';
            if (isVkNVIDIA) {
                // enablePrecisionQualifiers
                angle_overrides_disabled += ":enablePrec*";
            }

            const int MAX_PARAM_LENGTH = 92;
            if (angle_overrides_disabled.length() > MAX_PARAM_LENGTH) {
                LOG(ERROR) << "Cannot add angle boot parameters!";
            }
        }

        if (aemu_angle_overrides_disabled != "0" && !aemu_angle_overrides_disabled.empty()) {
            params.push_back({aemuAngleOverridesDisabledProp, aemu_angle_overrides_disabled});
        }
        if (angle_overrides_disabled != "0" && !angle_overrides_disabled.empty()) {
            params.push_back({angleFeatureOverridesDisabledProp, angle_overrides_disabled});
        }
        if (angle_overrides_enabled != "0" && !angle_overrides_enabled.empty()) {
            params.push_back({angleFeatureOverridesEnabledProp, angle_overrides_enabled});
        }
    }

    if (gpu_vulkan.vulkan_enabled) {
        params.push_back({"androidboot.hardware.vulkan", "ranchu"});
    }

    // Put software vulkan driver version, based on software driver version
    // and the CTS requirements
    int vulkanVersion = 0x00402000;  // 1.2
    if (apiLevel >= 37) {
        vulkanVersion = 0x00404000;  // 1.4
    } else if (apiLevel >= 34) {
        vulkanVersion = 0x00403000;  // 1.3
    }
    params.push_back({qemuCpuVulkanVersionProp, absl::StrFormat("%d", vulkanVersion)});

    // Always on.
    params.push_back({qemuScreenOffTimeoutProp, "2147483647"});
    params.push_back({androidbootVerityMode, "enforcing"});

    if (!is_legacy) {
        // only work with minigbm gralloc
        params.push_back({androidbootHardwareGralloc, "minigbm"});
    }

    // setup skin

    auto skinName = avd.SkinName();
    if (!skinName.empty() && isalpha((unsigned char)(skinName[0]))) {
        params.push_back({androidbootQemuSkin, skinName});
    }

    auto hw = avd.Hw();
    // Set vsync rate
    params.push_back({qemuVsyncProp, absl::StrFormat("%u", hw.hw_lcd_vsync)});

    // Set gl transport props
    std::string gltransport = hw.hw_gltransport;
    uint32_t draw_flush_interval = hw.hw_gltransport_drawFlushInterval;
    if (is_legacy) {
        const bool use_asg = apiLevel >= 29 || feature_flags.IsEnabled(S::GL_DIRECT_MEM);
        if (gltransport.empty() || gltransport == "virtio-gpu-pipe" ||
            (use_asg && gltransport == "pipe")) {
            gltransport = use_asg ? "asg" : "pipe";
        }
        if (draw_flush_interval == 0) {
            draw_flush_interval = 10000;
        }
    }
    params.push_back({qemuGltransportNameProp, gltransport});
    if (hasBootconfig) {
        params.push_back({hwGltransportNameProp, gltransport});
    }

    params.push_back({qemuDrawFlushIntervalProp, absl::StrFormat("%u", draw_flush_interval)});

    // OpenGL ES related setup
    // 1. Set opengles.version and set Skia as UI renderer if
    // GLESDynamicVersion = on (i.e., is a reasonably good driver)
    params.push_back({qemuOpenglesVersionProp, absl::StrFormat("%d", bootPropOpenglesVersion)});

    const std::string default_systemui_renderer =
            (!is_legacy || gpu_vulkan.guest_angle_enabled) ? "skiavkthreaded" : "skiaglthreaded";
    std::string systemui_renderer =
            opts.systemui_renderer ? opts.systemui_renderer : default_systemui_renderer;
    bool enable_graphite = false;
    if (systemui_renderer == "graphite") {
        if (apiLevel >= 37) {
            systemui_renderer = "skiavkthreaded";
            enable_graphite = true;
        } else {
            LOG(WARNING) << absl::StrFormat(
                    "Ignoring -systemui-renderer graphite: Graphite RenderEngine requires API "
                    "level 37 or higher, got %d. Falling back to %s.",
                    apiLevel, default_systemui_renderer);
            systemui_renderer = default_systemui_renderer;
        }
    }

    // HWUI only recognizes "skiagl" and "skiavk"; "threaded" variants are for RenderEngine.
    if (apiLevel >= 27) {
        params.push_back({qemuUirendererProp,
                          std::string(absl::StripSuffix(systemui_renderer, "threaded"))});
    }
    if (hasBootconfig) {
        params.push_back({qemuRenderengineProp, systemui_renderer});
    }
    if (enable_graphite) {
        params.push_back({qemuRenderengineGraphiteProp, "true"});
    }

    const bool has_logcat_output = opts.logcat_output != nullptr && opts.logcat_output[0] != '\0' &&
                                   SupportsLogcatOutput(avd.BuildType());
    const bool has_logcat_filter =
            has_logcat_output && opts.logcat != nullptr && opts.logcat[0] != '\0';
    if (has_logcat_output) {
        params.push_back({androidbootLogcatProp,
                          has_logcat_filter
                                  ? absl::StrReplaceAll(opts.logcat, {{" ", ","}, {"\t", ","}})
                                  : "*:V"});
        if (UseLegacyLogcatPipe(apiLevel)) {
            // Legacy guests (API 24-30) run `/system/bin/logcat -Q`, which falls
            // back to `/proc/cmdline` when `qemu-props` has not set `qemu.cmdline`
            // yet (notably on API 28-29 where `goldfish-logcat` starts in `on boot`
            // before `class core`).
            params.push_back({"androidboot.consolepipe", "qemu_pipe,pipe:logcat"});
        }
    } else if (!UseLegacyLogcatPipe(apiLevel)) {
        // Silence guest `/dev/hvc1` logcat when host `-logcat-output` is
        // inactive (matching classic emulator; b/585979145), since `forhvc1` is
        // attached to `-chardev null`. Legacy API 24-30 guests omit
        // `androidboot.logcat` and `androidboot.consolepipe` instead so
        // `/system/bin/logcat -Q` exits immediately rather than holding a
        // `logdr` reader open (API 26 `logd` `logcat -c` busy bug; b/592478469).
        params.push_back({androidbootLogcatProp, "*:S"});
    }

    // Send adb public key to device
    if (hasBootconfig) {
        if (absl::StatusOr<std::string> key = ::goldfish::adb::ResolveHostAdbPublicKey(
                    paths.user_directory, paths.sdk_directory, paths.is_shared_user_directory);
            key.ok()) {
            params.push_back({adbKeyProp, *key});
        } else {
            LOG(WARNING) << "No ADB public key available to pass to the guest (" << key.status()
                         << "). Guest ADB connections may be unauthorized; resolve the issue "
                            "and restart the emulator.";
        }
    }

    // if (opts->bootchart) {
    //   params.push_back({"androidboot.bootchart", opts->bootchart});
    // }

    if (opts.selinux) {
        // TODO Must be "permissive"
        params.push_back({"androidboot.selinux", "permissive"});
    }

    if (hw.vm_heapSize.MiB() > 0) {
        params.push_back({dalvikVmHeapsizeProp, absl::StrCat(hw.vm_heapSize.MiB(), "m")});
    }

    // Camera config.
    // if (opts->legacy_fake_camera) {
    //   params.push_back({qemuLegacyFakeCameraProp, "1"});
    // }

    // if (!opts->camera_hq_edge) {
    //   params.push_back({qemuCameraHqEdgeProp, "0"});
    // }

    params.push_back({qemuCameraProtocolVerProp, "1"});

    if (!hasBootconfig) {
        if (feature_flags.IsEnabled(S::ENCRYPT_USER_DATA)) {
            params.push_back({"qemu.encrypt", "1"});
        }
        params.push_back({"android.qemud", "1"});
    }

    if (hasBootconfig) {
        // Keyboard config.
        params.push_back({"androidboot.qemu.keyboard_device", "QEMU Virtio Keyboard"});

        // Radio config
        params.push_back({qemuRadioDataInterfaceName, "eth0"});
    }

    if (isX86ish) {
        // x86 and x86_64 platforms use an alternative Android DT directory that
        // mimics the layout of /proc/device-tree/firmware/android/
        params.push_back({"androidboot.android_dt_dir", std::string(kSysfsAndroidDtDir)});
    }

    for (const std::string& param : verifiedBootParameters) {
        const size_t i = param.find('=');
        if (i == std::string::npos) {
            params.push_back({param, ""});
        } else {
            params.push_back({param.substr(0, i), param.substr(i + 1)});
        }
    }

    // display settings file name
    if (!hw.display_settings_xml.empty()) {
        params.push_back({qemuDisplaySettingsXmlProp, hw.display_settings_xml});
    }

    if (!opts.no_wifi) {
        if (feature_flags.IsEnabled(S::VIRTIO_WIFI)) {
            params.push_back({qemuVirtioWifiProp, "1"});
        } else if (feature_flags.IsEnabled(S::WIFI)) {
            params.push_back({qemuWifiProp, "1"});
        }
    }

    // Host video decoding (c2.goldfish.{h264,hevc,vp8,vp9,av1}.decoder). The
    // value tells the guest which transport reaches the host decoders: "2" is
    // /dev/goldfish_address_space, whose frame sink renders through the
    // legacy goldfish GPU, so it needs the legacy (non virtio-gpu) GPU path
    // and not just the device (an API <= 36 AVD with MINIGBM runs virtio-gpu
    // and the legacy renderer is not there); "3" is the vsock "media" pipe
    // (HalPlug) on API >= 37. "0" keeps the guest on its software codecs.
    // Shipped API 37 guest codecs that predate "3" compare against "2" and
    // stay off. Guest codecs below API 37 do not know the pipe, so "3" is
    // never advertised there.
    const bool host_video_decoder = feature_flags.IsEnabled(S::HARDWARE_DECODER);
    const char* hwcodec_value = !host_video_decoder                ? "0"
                                : apiLevel >= kVirtioReadyApiLevel ? "3"
                                : is_legacy                        ? "2"
                                                                   : "0";
    params.push_back({qemuHwcodecAvcdecProp, hwcodec_value});
    params.push_back({qemuHwcodecHevcdecProp, hwcodec_value});
    params.push_back({qemuHwcodecVpxdecProp, hwcodec_value});
    params.push_back({qemuHwcodecAv1decProp, hwcodec_value});
    params.push_back({qemuHwcodecAvcencProp, hwcodec_value});
    params.push_back({qemuHwcodecHevcencProp, hwcodec_value});
    params.push_back({qemuHwcodecVp8encProp, hwcodec_value});
    params.push_back({qemuHwcodecVp9encProp, hwcodec_value});
    params.push_back({qemuHwcodecAv1encProp, hwcodec_value});

    if (hasShellConsole) {
        params.push_back({"androidboot.console", absl::StrFormat("%s0", kernelSerialPrefix)});
    }

    params.push_back({avdNameProp, hasBootconfig ? hw.avd_name
                                                 : absl::StrReplaceAll(hw.avd_name, {{" ", "_"}})});

    std::string deviceState = getDeviceStateString(hw);
    if (!deviceState.empty()) {
        LOG(INFO) << " sending device_state_config:" << deviceState;
        params.push_back({deviceStateProp, deviceState});
    }

    if (hw.hw_sensor_hinge) {
        const int width = hw.hw_displayRegion_0_1_width;
        const int height = hw.hw_displayRegion_0_1_height;
        if (apiLevel >= kMinFoldableApiLevel && width > 0 && height > 0) {
            std::string display_list =
                    absl::StrFormat("1,%d,%d,%d,0", width, height, hw.hw_lcd_density);
            LOG(INFO) << "sending guest external displays: " << display_list;
            params.push_back({qemuExternalDisplays, display_list});
        }
        if (hw.hw_sensor_hinge_count > 0) {
            params.push_back({autoRotateProp, "1"});
        }
    }

    // Resizable AVDs (API >= kMinResizableApiLevel): the guest display settings
    // and display 0's mode list. Older images treat the AVD as a fixed display.
    const bool resizable =
            !hw.hw_resizable_configs.empty() && apiLevel >= kMinResizableApiLevel;
    if (resizable && hw.display_settings_xml.empty()) {
        params.push_back({qemuDisplaySettingsXmlProp, "resizable"});
    }

    for (auto i = opts.append_userspace_opt; i; i = i->next) {
        const char* const val = i->param;
        if (const char* const eq = strchr(val, '=')) {
            params.push_back({std::string(val, eq), eq + 1});
        } else {
            params.push_back({val, ""});
        }
    }

    if (hw.hw_lcd_circular) {
        params.push_back({emulatorCircularProp, "1"});
    }

    if (resizable) {
        const auto resizable_configs =
                ::goldfish::parsing::ParseResizableDisplayConfig(hw.hw_resizable_configs);

        if (!resizable_configs) {
            LOG(ERROR) << "Failed to parse hw_resizable_configs; display configs will be skipped. "
                          "config='"
                       << hw.hw_resizable_configs << "'";
        } else if (!resizable_configs->empty()) {
            // Images before kMinResizableDesktopModeApiLevel only know the PHONE,
            // FOLDABLE and TABLET modes.
            const std::vector<::goldfish::parsing::ResizableDisplayConfig> guest_configs =
                    SupportsResizableDesktopMode(apiLevel)
                            ? *resizable_configs
                            : ::goldfish::parsing::WithoutResizableDesktopMode(*resizable_configs);
            std::vector<std::string> display_configs;
            for (const auto& rc : guest_configs) {
                display_configs.push_back(absl::StrFormat("%d:%d:%d:%d:%d", rc.id, rc.width,
                                                          rc.height, rc.dpi, rc.dpi));
            }

            params.push_back({qemuDisplayConfigs0, absl::StrJoin(display_configs, ";")});
        }
    }

    return params;
}

std::string getDynamicPartitionBootDevice(const EmulatorConfig& emulator) {
    // return the system partition address
    switch (emulator.avd().Arch()) {
    case Avd::CpuArchitecture::kX86:
        return "pci0000:00/0000:00:03.0";
    case Avd::CpuArchitecture::kArm:
        return "a003a00.virtio_mmio";
    default:
        LOG(QFATAL) << "Unsupported AVD arch: " << static_cast<int>(emulator.avd().Arch());
    }
}

constexpr int kMaxVerifiedBootMajorVersion = 2;

std::vector<std::string> getVerifiedBootparams(const EmulatorConfig& emulator) {
    using S = android_studio::EmulatorFeatureFlagState;
    const auto& ff = emulator.feature_flags();
    std::vector<std::string> verified_boot_params;
    std::vector<std::string> dm_params;

    const fs::path& params_path = emulator.avd().GetSystemImagePaths().verified_boot_params;
    if (!params_path.empty()) {
        absl::StatusOr<std::string> contents =
                base::file::read_whole_file(params_path, /*binary=*/false);
        if (!contents.ok()) {
            LOG(WARNING) << "Failed to read verified boot params from " << params_path << ": "
                         << contents.status();
        } else {
            android::verifiedboot::VerifiedBootConfig config;
            google::protobuf::TextFormat::Parser parser;
            parser.AllowUnknownField(true);
            if (!parser.ParseFromString(*contents, &config)) {
                LOG(WARNING) << "Failed to parse verified boot params from " << params_path;
            } else if (config.has_major_version() &&
                       config.major_version() > kMaxVerifiedBootMajorVersion) {
                LOG(WARNING) << "Unsupported verified boot params major_version "
                             << config.major_version() << " in " << params_path;
            } else {
                for (const std::string& dm_param : config.dm_param()) {
                    dm_params.push_back(dm_param);
                }
                for (const std::string& param : config.param()) {
                    verified_boot_params.push_back(param);
                }
            }
        }
    }

    if (ff.IsEnabled(S::DYNAMIC_PARTITION)) {
        verified_boot_params.push_back(
                absl::StrCat("androidboot.boot_devices=", getDynamicPartitionBootDevice(emulator)));

        if (emulator.opts().writable_system) {
            verified_boot_params.push_back("androidboot.verifiedbootstate=orange");
        }
    } else if (ff.IsEnabled(S::SYSTEM_AS_ROOT)) {
        std::vector<std::string> sar_params = {"skip_initramfs", "rootwait", "ro", "init=/init"};
        if (emulator.opts().writable_system || dm_params.empty()) {
            sar_params.push_back("root=/dev/vda1");
        } else {
            sar_params.push_back(absl::StrCat("dm=\"", absl::StrJoin(dm_params, " "), "\""));
            sar_params.insert(sar_params.end(), verified_boot_params.begin(),
                              verified_boot_params.end());
        }
        verified_boot_params = std::move(sar_params);
    }
    return verified_boot_params;
}

struct FileHash {
    uint64_t size = 0;
    std::array<uint8_t, SHA_DIGEST_LENGTH> sha1 = {};

    bool operator==(const FileHash& other) const = default;
};

absl::StatusOr<FileHash> hashFile(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return absl::InternalError(
                absl::StrCat("Failed to open file for hashing: ", path.string()));
    }

    SHA_CTX ctx;
    SHA1_Init(&ctx);

    FileHash result;
    std::array<char, 8192> buffer;
    while (in) {
        in.read(buffer.data(), buffer.size());
        const auto bytes_read = static_cast<size_t>(in.gcount());
        if (bytes_read > 0) {
            SHA1_Update(&ctx, buffer.data(), bytes_read);
            result.size += bytes_read;
        }
    }
    if (in.bad()) {
        return absl::InternalError(
                absl::StrCat("Failed to read file for hashing: ", path.string()));
    }

    SHA1_Final(result.sha1.data(), &ctx);
    return result;
}

}  // namespace

bool IsValidAndroidSerialNo(std::string_view serialno) {
    if (serialno.empty()) {
        return false;
    }
    return std::all_of(serialno.begin(), serialno.end(), [](unsigned char c) {
        return absl::ascii_isalnum(c) || c == '.' || c == '_' || c == ',' || c == '-';
    });
}

std::vector<std::pair<std::string, std::string>> getBootProperties(const EmulatorConfig& emulator,
                                                                   std::string_view vk_icd) {
    const Avd& avd = emulator.avd();
    auto hw = avd.Hw();
    using S = android_studio::EmulatorFeatureFlagState;
    const int api_level = (avd.ApiLevel() > 0 && avd.ApiLevel() != Avd::kUnknownApiLevel)
                                  ? avd.ApiLevel()
                                  : 202504;
    const bool is_legacy = !UseVirtioGpu(api_level, emulator.feature_flags().IsEnabled(S::MINIGBM));

    int gles_major_version = 3;
    int gles_minor_version = is_legacy ? 1 : 2;
    int bootPropOpenglesVersion = gles_major_version << 16 | gles_minor_version;
    std::string real_console_tty_prefix = "hvc";
    auto verifiedBootParameters = getVerifiedBootparams(emulator);
    std::string serialno = ResolveAndroidSerialNo(emulator.opts(), avd);
    return getUserspaceBootProperties(hw.hw_cpu_arch, std::move(serialno), bootPropOpenglesVersion,
                                      api_level, real_console_tty_prefix, verifiedBootParameters,
                                      vk_icd, avd, emulator.opts(), emulator.user_paths(),
                                      emulator.feature_flags());
}

absl::Status InitrdDevice::initialize(const EmulatorConfig& emulator) {
    using S = android_studio::EmulatorFeatureFlagState;
    const auto& ff = emulator.feature_flags();
    if (emulator.avd().ApiLevel() >= kVirtioReadyApiLevel && !ff.IsEnabled(S::MINIGBM)) {
        return absl::InvalidArgumentError(
                ff.IsOverridden(S::MINIGBM)
                        ? "Minigbm feature is required by this emulator and cannot be disabled."
                        : "Minigbm feature is required by this emulator, but is not enabled by the "
                          "system image or host advancedFeatures.ini.");
    }
    if (emulator.avd().ApiLevel() >= 29 && !ff.IsEnabled(S::DYNAMIC_PARTITION)) {
        return absl::InvalidArgumentError(
                ff.IsOverridden(S::DYNAMIC_PARTITION)
                        ? "DynamicPartition feature is required by this emulator and cannot be "
                          "disabled."
                        : "DynamicPartition feature is required by this emulator, but is not "
                          "enabled by the system image or host advancedFeatures.ini.");
    }

    const Avd& avd = emulator.avd();
    fs::path system_ramdisk = avd.GetSystemImagePaths().ramdisk_image;

    const bool has_bootconfig = (avd.ApiLevel() <= 0 || avd.ApiLevel() >= 31);
    if (!has_bootconfig) {
        mUserRamdisk = std::move(system_ramdisk);
        return absl::OkStatus();
    }

    auto properties = getBootProperties(emulator, mGpuDevice.getVulkanIcd());

    mUserRamdisk = avd.GetContentPath() / "initrd";

    // QEMU loads -initrd into host memory (fw_cfg on x86, ROM list on ARM) at launch.
    // When resuming a snapshot (-loadvm), the guest has already unpacked initramfs and parsed
    // /proc/bootconfig from its original cold boot, so any changes written to mUserRamdisk here
    // are only picked up on a cold boot, an in-session guest reboot (e.g. `adb reboot`), or if
    // -loadvm fails and falls back to a cold boot.
    std::optional<FileHash> previous_initrd_hash;
    if (mSnapshotDevice.load_status() == SnapshotDevice::LoadStatus::kLoading &&
        base::file::exists(mUserRamdisk)) {
        if (auto hash = hashFile(mUserRamdisk); hash.ok()) {
            previous_initrd_hash = *hash;
        } else {
            LOG(WARNING) << "Failed to hash existing initrd " << mUserRamdisk << ": "
                         << hash.status();
        }
    }

    LOG(INFO) << "Creating initrd from " << system_ramdisk << " -> " << mUserRamdisk;
    RETURN_IF_ERROR(::goldfish::bootconfig::createRamdiskWithBootconfig(system_ramdisk,
                                                                        mUserRamdisk, properties));

    // If the initrd changed while loading a snapshot, warn that the new bootconfig fields
    // are not active in the resumed guest. In the future, we may choose to force a cold boot
    // when the initrd changes.
    if (previous_initrd_hash.has_value()) {
        if (auto new_hash = hashFile(mUserRamdisk); !new_hash.ok()) {
            LOG(WARNING) << "Failed to hash new initrd " << mUserRamdisk << ": "
                         << new_hash.status();
        } else if (*new_hash != *previous_initrd_hash) {
            LOG(WARNING) << "Initrd configuration has changed while loading snapshot '"
                         << SnapshotDevice::get_snapshot_name(emulator)
                         << "'. Changes will not take effect until a cold boot or guest reboot.";
        }
    }

    return absl::OkStatus();
}

// TODO(jansene) add Initrd versioning magic to add/subtract parameters,
std::vector<std::string> InitrdDevice::getQemuParameters(const EmulatorConfig& emulator) const {
    return {"-initrd", mUserRamdisk.string()};
}

}  // namespace android::goldfish
