# Component: Camera HAL

**Role:** Emulates camera devices, supporting various backends (Webcam, Video File, Virtual Scene).
**Location:** `emulator/plugin/hal/camera/` **Namespace:** `goldfish::devices::camera`

## Integration Guide

| Class / Interface      | Bazel Target          | Header Path                       | Description                                                    |
| :--------------------- | :-------------------- | :-------------------------------- | :------------------------------------------------------------- |
| `CameraDevice`         | `:camera`             | `.../camera_device.h`             | Minigbm/virtio-gpu camera protocol client (`configure` / `capture`). |
| `GasCameraClient`      | `:camera`             | `.../gas_camera_client.h`         | Legacy GAS camera protocol client (`connect`/`start`/`frame`/`stop`) for API 30–36 guests. |
| `CameraImageProvider`  | `:image_provider_api` | `.../camera_image_provider_api.h` | Interface for camera backends (webcam, file, etc.).            |
| `RegisterCameraDevice` | `:camera`             | `.../register_device.h`           | Helper to register camera devices with the connector registry. |

## Critical Infrastructure

- **Image Provider Registry:** Allows dynamic registration of camera backends (e.g., `webcam`,
  `videofile`).
- **Protocol:** Implements both the Minigbm (`CameraDevice`, via `virtio-gpu`) and legacy Goldfish
  Address Space (`GasCameraClient`, via `goldfish_address_space` BAR 1) camera wire protocols.
  Dispatch inspects `IGrallocDetails::GetType()` and the AVD API level (`avdApi >= 30` or `0` for
  GAS). Unsupported protocols (e.g. `API < 30` `SerialCameraClient`) and creation failures return a
  `ko:<reason>`-replying `CameraProtocolBase` plug rather than closing with EOF, preventing the
  `qemu_pipe_read_fully` busy-spin in shipped `API <= 36` guests.
- **Enumeration:** `CameraDeviceEnumerator` scans for available providers and configurations based
  on `HardwareConfig`.

## Dependencies

- **Core:** `//emulator/plugin/hal/connector` (Registration).
- **Imaging:** `//emulator/libs/imaging` (Pixel formats).
- **Config:** `//emulator/libs/hardware_config:hardware_config`.
- **Providers:** Uses `virtualscene` (`VirtualsceneImageProvider`), backed by VER (`//emulator/libs/ver`), for `virtualscene`, `videofile`, `imagefile`, and `webcam` camera sources.

## Threading Model

- **Thread Safe:** Inherits from `HalPlug`. Callbacks are serialized.
- **Image Sources:** Providers typically capture frames on their own threads and push them to the
  `CameraDevice`.
