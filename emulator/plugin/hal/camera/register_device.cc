/* Copyright 2025 The Android Open Source Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 * http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include "goldfish/devices/camera/register_device.h"

#include <cstdlib>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/log/log.h"

#include "android/base/system.h"
#include "goldfish/camera_image_providers/virtualscene/virtualscene.h"
#include "goldfish/devices/camera/camera_device.h"
#include "goldfish/devices/camera/camera_device_enumerator.h"
#include "goldfish/devices/camera/camera_image_provider_registry.h"
#include "goldfish/devices/camera/camera_protocol_base.h"
#include "goldfish/devices/camera/create_camera_device.h"
#include "goldfish/devices/camera/gas_camera_client.h"
#include "goldfish/devices/camera/get_guest_emulated_camera_property.h"
#include "goldfish/devices/camera/serial_camera_client.h"
#include "goldfish/parsing/from_chars.h"
#include "goldfish/parsing/get_key_value_str.h"
#include "goldfish/parsing/split2.h"
#include "ver/virtual_environment_renderer.h"

namespace goldfish::devices::camera {
using namespace std::literals;

using goldfish::devices::cable::PlugPtr;
using goldfish::devices::cable::SocketPtr;

using goldfish::parsing::GetKeyValueStr;
using goldfish::parsing::Split2;

namespace {

// Minimum Android API level whose camera HAL uses the GAS wire protocol
// (`GasQemuCamera` / `EmulatedQemuCamera3`) instead of `SerialCameraClient`.
constexpr int kGasCameraMinApiLevel = 30;

enum class CameraClientProtocol {
    // Pixels are sent inline over the goldfish pipe channel.
    kSerial,

    // A guest-host shared memory (`goldfish_address_space`) offset is sent
    // over the channel; pixels are written to shared memory directly.
    kGas,

    // A virtio-gpu buffer handle is sent over the channel; pixels are written
    // to virtio-gpu directly.
    kMinigbm,
};

// Selects the camera client wire protocol from the active gralloc backend and
// guest API level, mirroring `getCameraClientProtocol` in `qemu-now`.
// Returns `std::nullopt` when the selected protocol requires a gralloc backend
// that is not available.
std::optional<CameraClientProtocol> getCameraClientProtocol(const GrallocType grallocType,
                                                            const int avdApi) {
    if (grallocType == GrallocType::kVirtioGpu) {
        return CameraClientProtocol::kMinigbm;
    }

    if (avdApi > 0 && avdApi < kGasCameraMinApiLevel) {
        return CameraClientProtocol::kSerial;
    }

    if (grallocType == GrallocType::kGoldfishAddressSpace) {
        return CameraClientProtocol::kGas;
    }

    return std::nullopt;
}

// Replies with a `ko:<message>` response to every query instead of closing the
// pipe with EOF, preventing an infinite busy-spin in shipped API <= 36 guests'
// `libqemupipe.ranchu` `qemu_pipe_read_fully` (b/583831902).
struct CameraErrorPlug final : public CameraProtocolBase {
    CameraErrorPlug(SocketPtr socket, std::string errorMessage)
            : CameraProtocolBase(std::move(socket)), mErrorMessage(std::move(errorMessage)) {}

  protected:
    bool processQuery(std::string_view /*query*/, std::string_view /*params*/) override {
        sendResponse(/*okko=*/false, mErrorMessage);
        return true;
    }

  private:
    const std::string mErrorMessage;
};

bool addImageProviderInfo(CameraImageProviderRegistry& dst, const std::string_view id,
                          const std::string_view params, const bool isBackFacing,
                          const sensors::PhysicalModel* physicalModel) {
    namespace cip = goldfish::camera_image_providers;

    if (id.empty() || (id == "none"sv) || (id == "emulated"sv)) {
        return true;
    }

    VerSceneConfig::Mode sceneMode = VerSceneConfig::Mode::Unknown;
    std::string_view sceneArgument = params;

    if (id.starts_with("webcam"sv)) {
        sceneMode = VerSceneConfig::Mode::Webcam;
        if (sceneArgument.empty()) {
            sceneArgument = id.substr(6);  // skip "webcam" in `id`
        }
    } else {
        sceneMode = VerSceneConfig::modeFromString(id);
    }

    if (sceneMode == VerSceneConfig::Mode::Unknown) {
        VLOG(1) << "Cam image id '" << id << "' is unknown.";
        return false;
    }

    const VerSceneConfig sceneConfig(sceneMode, sceneArgument);

    CameraImageProviderInfo info;
    if (!cip::virtualscene::getImageProviderInfo(&info, isBackFacing, physicalModel, sceneConfig)) {
        return false;
    }

    dst.add(info);
    return true;
}

}  // namespace

PlugPtr CreateCameraDevicePlug(SocketPtr socket, const std::string_view params,
                               const CameraImageProviderRegistry& registry, const int avdApi,
                               const GrallocProvider& grallocProvider) {
    auto makeErrorPlug = [&socket](std::string msg) -> PlugPtr {
        return std::make_shared<CameraErrorPlug>(std::move(socket), std::move(msg));
    };

    GrallocDetailsPtr grallocDetails = grallocProvider ? grallocProvider() : nullptr;
    const GrallocType grallocType = grallocDetails ? grallocDetails->GetType() : GrallocType::kNone;

    const std::optional<CameraClientProtocol> maybeProtocol =
            getCameraClientProtocol(grallocType, avdApi);
    if (!maybeProtocol) {
        LOG(WARNING) << "Can't instantiate gralloc details.";
        return makeErrorPlug("Gralloc is not available");
    }
    const CameraClientProtocol protocol = *maybeProtocol;

    constexpr std::string_view kParamName = "name"sv;

    const std::optional<std::string_view> maybeIndexStr = GetKeyValueStr(params, kParamName);
    if (!maybeIndexStr) {
        VLOG(1) << "Can't find the '" << kParamName << "' in '" << params << "'.";
        return makeErrorPlug("Missing 'name' parameter");
    }

    const std::string_view indexStr = maybeIndexStr.value();
    const std::optional<size_t> maybeIndex = parsing::FromChars<size_t>(indexStr);
    if (!maybeIndex) {
        VLOG(1) << "Can't parse the camera index from '" << indexStr << "'.";
        return makeErrorPlug("Invalid 'name' parameter");
    }

    const size_t index = maybeIndex.value();
    const CameraImageProviderInfoCpp* infoCpp = registry[index];
    if (!infoCpp) {
        VLOG(1) << "Can't find the camera with index=" << index << " in the registry.";
        return makeErrorPlug("Camera not found");
    }

    const CameraImageProviderInfo& info = infoCpp->getInfo();
    if (protocol == CameraClientProtocol::kGas &&
        (info.supportedFrameSizes == nullptr || info.supportedFrameSizesNum == 0U)) {
        VLOG(1) << "Camera with index=" << index << " has no supported frame dimensions.";
        return makeErrorPlug("Camera has no supported frame dimensions");
    }

    const CameraImageProviderVtbl* vtbl = nullptr;
    void* imageProvider = (info.vtbl->create)(&info, &vtbl);
    if (!imageProvider || !vtbl) {
        VLOG(1) << "Can't create an image provider for camera with index=" << index << ".";
        return makeErrorPlug("Cannot create camera image provider");
    }

    switch (protocol) {
    case CameraClientProtocol::kSerial:
        return std::make_shared<SerialCameraClient>(std::move(socket), imageProvider, vtbl);

    case CameraClientProtocol::kGas: {
        std::vector<CameraImageProviderRect> supportedSizes(
                info.supportedFrameSizes, info.supportedFrameSizes + info.supportedFrameSizesNum);
        return std::make_shared<GasCameraClient>(std::move(socket), imageProvider, vtbl,
                                                 std::move(grallocDetails),
                                                 std::move(supportedSizes));
    }

    case CameraClientProtocol::kMinigbm:
        return std::make_shared<CameraDevice>(std::move(socket), imageProvider, vtbl,
                                              std::move(grallocDetails));
    }

    (vtbl->dctor)(imageProvider);
    return makeErrorPlug("Unsupported camera client protocol");
}

void RegisterDevice(const sensors::PhysicalModel* physicalModel, IConnectorRegistry* registry,
                    std::string* emulatedCameraProp, const android::goldfish::HardwareConfig& hw,
                    const std::filesystem::path& avdContentPath, const int avdApi,
                    GrallocProvider grallocProvider) {
    if (const std::string launcherDir =
                android::base::System::Get()->EnvGet("ANDROID_EMULATOR_LAUNCHER_DIR");
        !launcherDir.empty()) {
        const std::filesystem::path baseDir(launcherDir);

        // Local path resources will be searched in the given order.
        // TODO: use 'resources' folder similar to qemu-now?
        std::vector<std::filesystem::path> resourceBasePaths = {
            avdContentPath,
            baseDir / "data" / "virtualscene" / "default",
            baseDir / "data" / "virtualscene" / "Toren1BD",
            baseDir,
        };

        ver_initialize(resourceBasePaths, baseDir / "lib64" / "vulkan");
    }

    const auto [frontCameraId, frontCameraParams] = Split2(hw.hw_camera_front, ':');
    bool frontCameraEmulated = (frontCameraId == "emulated"sv);

    const auto [backCameraId, backCameraParams] = Split2(hw.hw_camera_back, ':');
    bool backCameraEmulated = (backCameraId == "emulated"sv);

    auto imageProvidersRegistry = std::make_shared<CameraImageProviderRegistry>();

    if (!addImageProviderInfo(*imageProvidersRegistry, frontCameraId, frontCameraParams, false,
                              physicalModel)) {
        frontCameraEmulated = true;
    }

    if (!addImageProviderInfo(*imageProvidersRegistry, backCameraId, backCameraParams, true,
                              physicalModel)) {
        backCameraEmulated = true;
    }

    *emulatedCameraProp = getGuestEmulatedCameraProperty(frontCameraEmulated, backCameraEmulated);

    registry->RegisterQemuDevice(std::string(CameraDeviceBase::kServiceName),
                                 [imageProvidersRegistry = std::move(imageProvidersRegistry),
                                  avdApi, grallocProvider = std::move(grallocProvider)](
                                         SocketPtr socket, const std::shared_ptr<PingTopic>&,
                                         const std::string_view params) -> PlugPtr {
                                     if (params.empty()) {
                                         return std::make_shared<CameraDeviceEnumerator>(
                                                 std::move(socket), imageProvidersRegistry);
                                     } else {
                                         return CreateCameraDevicePlug(std::move(socket), params,
                                                                       *imageProvidersRegistry,
                                                                       avdApi, grallocProvider);
                                     }
                                 });
}

}  // namespace goldfish::devices::camera
