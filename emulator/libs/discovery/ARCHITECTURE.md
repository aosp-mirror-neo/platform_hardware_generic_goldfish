# Component: Emulator Discovery & Advertisement

**Role:** Manages discovery files (`pid_<pid>.ini`) that advertise running emulator instances, gRPC endpoints, auth tokens, and netsimd endpoints to host tools (like Android Studio and test runners).
**Location:** `hardware/generic/goldfish/emulator/libs/discovery`
**Namespace:** `goldfish::discovery`

## Integration Guide
| Class / Interface | Bazel Target | Header Path | Description |
| :--- | :--- | :--- | :--- |
| `EmulatorAdvertisement` | `:emulator_advertisement` | `include/goldfish/discovery/emulator_advertisement.h` | RAII owner for an emulator's `pid_<pid>.ini` file and `<pid>/` JWK directory (removes and garbage-collects on destruction). |
| `DiscoverRunningEmulators` / `DiscoverEmulatorWithProperties` | `:emulator_advertisement` | `include/goldfish/discovery/emulator_advertisement.h` | Read-only free functions for querying active emulator discovery files without constructing an RAII advertiser. |
| `BuildDiscoveryCmdline`, `EncodeCmdlineTags`, `DecodeCmdlineTags` | `:discovery_cmdline` | `include/goldfish/discovery/discovery_cmdline.h` | Encodes/decodes repeatable `-tag` metadata and builds the quoted discovery `cmdline` string. |

## Critical Infrastructure
* **Discovery Directory:** Writes to `$ANDROID_EMULATOR_HOME/discovery/` or OS-specific discovery directory.
* **Advertisement Properties:** Advertises `grpc.port`, `grpc.token`, `grpc.jwks_path`, `netsim.endpoint`, `pid`, and `serial.port`.
* **Process Lifecycle Binding:** Discovery files are removed upon clean shutdown or cleaned up on stale PID detection.

## Dependencies
* **Filesystem & Config:** `//emulator/libs/file`, `//emulator/libs/ini_file`, `//emulator/libs/process`.
* **Abseil:** `@abseil-cpp//absl/status:statusor`, `@abseil-cpp//absl/strings`.

## Threading Model
* **Thread Safe:** Stateless file parsing methods and atomic write helpers are thread-safe.
