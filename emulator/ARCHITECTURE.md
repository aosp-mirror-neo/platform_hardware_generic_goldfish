# Goldfish Emulator Architecture

**Role:** The top-level component for the Android Emulator (Goldfish). This directory orchestrates the build, packaging, and integration of all emulator sub-components.
**Location:** `hardware/generic/goldfish/emulator`
**Namespace:** N/A (Build root)

## System Overview

The Goldfish emulator is a modular system built on top of QEMU. It extends QEMU with Android-specific virtual hardware, a custom UI/Control service (gRPC), and a specialized launcher.

### Core Components

| Component | Description | Documentation |
| :--- | :--- | :--- |
| **[Launcher](launcher/ARCHITECTURE.md)** | The main entry point (`emulator`). Configures QEMU arguments, handles port allocation, and spawns the QEMU process. | [Architecture](launcher/ARCHITECTURE.md) |
| **[Plugins](plugin/ARCHITECTURE.md)** | QEMU extensions (Transport, Hardware, Control) loaded at runtime. Includes `virtio-goldfish-*` devices. | [Architecture](plugin/ARCHITECTURE.md) |
| **[HALs](plugin/hal/ARCHITECTURE.md)** | Host-side implementations of Android Hardware Abstraction Layers (Sensors, GPS, Camera, etc.). | [Architecture](plugin/hal/ARCHITECTURE.md) |
| **[gRPC](plugin/grpc/ARCHITECTURE.md)** | The control plane. Provides remote control, observability, and inter-process communication via gRPC. | [Architecture](plugin/grpc/ARCHITECTURE.md) |
| **[Libraries](libs/ARCHITECTURE.md)** | Shared C++ libraries (Async I/O, Logging, Math, Config) used across all components. | [Architecture](libs/ARCHITECTURE.md) |

### Supporting Infrastructure

| Component | Description | Documentation |
| :--- | :--- | :--- |
| **[Hardware Config](libs/hardware_config/ARCHITECTURE.md)** | Hardware configuration parsing (`config.ini`) and environment discovery (SDK/AVD paths). | [Architecture](libs/hardware_config/ARCHITECTURE.md) |
| **[Cmdline](launcher/cmdline/ARCHITECTURE.md)** | Command-line argument parsing and validation. | [Architecture](launcher/cmdline/ARCHITECTURE.md) |
| **[Crashreport](crashreport/ARCHITECTURE.md)** | Crashpad integration and hang detection. | [Architecture](crashreport/ARCHITECTURE.md) |
| **[VideoBridge](videobridge/ARCHITECTURE.md)** | WebRTC streaming of display, audio, and input (in-process and standalone). | [Architecture](videobridge/ARCHITECTURE.md) |
| **[Modem Simulator](modem_simulator/ARCHITECTURE.md)** | Simulated cellular RIL / AT modem daemon. | [Architecture](modem_simulator/ARCHITECTURE.md) |
| **[Telnet](telnet/ARCHITECTURE.md)** | Legacy telnet console bridge implementation. | [Architecture](telnet/ARCHITECTURE.md) |
| **[Aquarium UI](ui/aquarium/DESIGN.md)** | Example React/TypeScript web UI wrapper over `@aemu//api/web`. | [Design](ui/aquarium/DESIGN.md) |
| **[SDK](sdk/ARCHITECTURE.md)** | Local mock SDK environment for testing. | [Architecture](sdk/ARCHITECTURE.md) |
| **[Tests](tests/ARCHITECTURE.md)** | Integration tests (Boot, CTS, dEQP). | [Architecture](tests/ARCHITECTURE.md) |
| **[Tools](tools/ARCHITECTURE.md)** | Build-time utilities (Versioning, Packaging). | [Architecture](tools/ARCHITECTURE.md) |

## Build & Release

The root `BUILD.bazel` file orchestrates the final assembly of the emulator package:

*   **Binaries:** Collects `emulator` (launcher), `qemu-system-*` (from external repo), `crashpad_handler`, and `netsimd`.
*   **Plugins:** Collects all dynamic libraries (`libgoldfish.so`, `libgfxstream_backend.so`) into `lib/qemu/`.
*   **Graphics:** Bundles host-specific EGL/GLES libraries and Vulkan ICDs into `lib64/` (`:egl_binaries`, `:vulkan_binaries`). Contents differ per host; `//emulator/tests:release_zip_test` checks them against the release-zip manifests ([Linux](tests/testdata/release_zip_emulator_linux_x64.txt), [macOS](tests/testdata/release_zip_emulator_mac_aarch64.txt), [Windows](tests/testdata/release_zip_emulator_windows_x64.txt)):
    *   **Linux x64:** source-built ANGLE `libEGL` and `libGLESv2` in `lib64/gles_angle/` (unconditionally prepended to QEMU's `LD_LIBRARY_PATH` on Linux with `ANGLE_DEFAULT_PLATFORM=vulkan`; Mesa `libEGL`, `libGLESv1_CM`, `libGLESv2`, and `libgallium_dri` also remain in `lib64/`); `libvulkan` and Lavapipe (`libvulkan_lvp`) in `lib64/vulkan/`.
    *   **macOS arm64:** the ANGLE prebuilt package supplies `libEGL`, `libGLESv1_CM`, `libGLESv2`, `libshadertranslator`, and SwiftShader GLES (`libswiftshader_libEGL`, `libswiftshader_libGLESv2`); `libvulkan` ships with MoltenVK, KosmicKrisp (`libvulkan_kosmickrisp`), and Lavapipe ICDs.
    *   **Windows x64:** the ANGLE prebuilt package supplies `libEGL`, `libGLESv2`, `libshadertranslator`, and `d3dcompiler_47`; `vulkan-1` ships with the Lavapipe ICD.
*   **Resources:** Bundles QEMU ROMs, keymaps, and virtual scene data.
*   **Packaging:** Creates the final release ZIP (`sdk-repo-{platform}-emulator-{build_id}.zip`) and symbol packages.

## Architectural Constraints

*   **QEMU Dependency:** The core emulation engine is QEMU. Most Goldfish logic exists as plugins or sidecar processes communicating via shared memory or sockets.
*   **Cross-Platform:** The codebase must compile and run on Linux, macOS (x86_64/arm64), and Windows.
*   **Bazel:** The build system is Bazel, ensuring hermetic builds and clear dependency graphs.
