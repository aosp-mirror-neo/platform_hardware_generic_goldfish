# Component: Host Configuration & Temp Directory Discovery

**Role:** Resolves host SDK, AVD, user configuration, and ephemeral temporary directories for the launcher and standalone host CLI tools.
**Location:** `hardware/generic/goldfish/emulator/libs/config_dirs`
**Namespace:** `android::goldfish`

## Integration Guide
| Class / Interface | Bazel Target | Header Path | Description |
| :--- | :--- | :--- | :--- |
| `ConfigDirs` | `@goldfish//emulator/libs/config_dirs` | `include/android/goldfish/config_dirs.h` | Resolves host user/AVD/SDK roots (`GetUserDirectory`, `GetSharedUserDirectory`, `GetAvdRootDirectory`, `GetSdkRootDirectory`), netsim discovery root (`GetNetsimDiscoveryDirectory`), and ephemeral temporary root (`GetTempDirectory`). |

## Critical Infrastructure
* **Launcher & Host CLI Boundary:** Visibility on `//emulator/libs/config_dirs` is restricted to the launcher, standalone host tools, and host gRPC client discovery; it is intentionally excluded from `//emulator/plugin/...` so QEMU plugins always consume explicit paths passed from the launcher.
* **Ephemeral Temp Root (`GetTempDirectory()`):** Consults `ANDROID_TMP`, `<TEST_TMPDIR>/android-tmp`, and per-user OS defaults (`/tmp/android-<USER>` with numeric `geteuid()` fallback on POSIX; `<GetTempPathA()>\AndroidEmulator` on Windows) via `System::Get()->EnvGet()`.

## Dependencies
* **Filesystem & System:** `//emulator/libs/file`, `//emulator/libs/system`.
* **Abseil:** `@abseil-cpp//absl/log`, `@abseil-cpp//absl/strings`.

## Threading Model
* **Thread Safe:** All `ConfigDirs` methods are stateless queries against `android::base::System::Get()`.
