# Component: XR HAL (`xr`)

**Role:** Host-side QEMUD HAL devices bridging Android XR input/state (`xr_service`) and XR lighting (`xrlightsservice`) between the guest and `avd_universe::xr::XrChannel`.
**Location:** `hardware/generic/goldfish/emulator/plugin/hal/xr`
**Namespace:** `goldfish::devices::xr`

## Integration Guide

| Class / Interface | Bazel Target | Header Path | Description |
| :--- | :--- | :--- | :--- |
| `IXrDevice` (`kServiceName = "xr_service"`) | `:xr_device` | `include/goldfish/devices/xr/xr_device.h` | `HalPlug` device for `pipe:qemud:xr_service` protobuf messages over `XrChannel`. |
| `IXrLightsDevice` (`kServiceName = "xrlightsservice"`) | `:xr_device` | `include/goldfish/devices/xr/xr_device.h` | `HalPlug` device for `pipe:qemud:xrlightsservice` lighting messages over `XrChannel`. |

## Dependencies

*   **Core:** `//emulator/plugin/hal/plug:hal_plug`, `//emulator/plugin/hal/connector:connector_registry`, `//emulator/plugin/hal/connector:qemud`, `//emulator/libs/async:async_api`.
*   **State & Protos:** `//emulator/plugin/avd_universe:xr_channel`, `//emulator/plugin/avd_universe/protos:xr_emulator_conn_cc_proto`, `//emulator/plugin/avd_universe/protos:lights_conn_cc_proto`.

## Threading Model

*   **Standard `HalPlug` Lifecycle:** Factories run on the QEMU main thread under the BQL; `OnConnect()`, `OnReceive()`, and `OnClose()` are serialized on `client_loop` (see [emulator/plugin/hal/AGENTS.md](../AGENTS.md)).
