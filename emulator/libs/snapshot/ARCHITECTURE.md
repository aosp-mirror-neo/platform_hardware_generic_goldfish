# Component: Snapshot Store (`snapshot`)

**Role:** Manages per-snapshot metadata layout (`<avd>/snapshots/<name>/version.txt`, `renderer/`), snapshot name validation, and 32-bit snapshot version encoding shared between the launcher and QEMU plugin.
**Location:** `hardware/generic/goldfish/emulator/libs/snapshot`
**Namespace:** `goldfish::snapshot`

## Integration Guide

| Class / Interface | Bazel Target | Header Path | Description |
| :--- | :--- | :--- | :--- |
| `SnapshotStore`, `FileSnapshotStore` | `:snapshot_store` | `include/goldfish/snapshot/snapshot_store.h` | Abstracts `<avd>/snapshots/<name>/` and `<avd>/snapshots.qcow2` (`Root`, `Dir`, `VmStateImage`, `Exists`, `ReadVersion`, `IsCompatible`, `Prepare`, `WriteVersion`, `Remove`, `RemoveIncompatibleSnapshots`). |
| `MakeSnapshotVersion`, `SnapshotGpuDevice`, `DescribeSnapshotVersionMismatch` | `:snapshot_store` | `include/goldfish/snapshot/snapshot_store.h` | Encodes `[30..16]` gfxstream framebuffer version, `[15..14]` `SnapshotGpuDevice` (`kRutabaga` / `kGfxstream`), and `[13..0]` `kSnapshotVersionBase`. |
| `IsValidSnapshotName`, `ValidateSnapshotName` | `:snapshot_store` | `include/goldfish/snapshot/snapshot_store.h` | Rejects empty names, `.`, `..`, path separators, and Windows-reserved filename characters. |

## Critical Infrastructure

*   **No gfxstream Dependency:** `:snapshot_store` is linked into the QEMU plugin and must remain free of `@gfxstream//host:gfxstream_backend_headers` (which carries `-Wl,--warn-backrefs -Wl,--fatal-warnings` linkopts incompatible with the plugin). The launcher composes the full version via `MakeSnapshotVersion()` and passes it to QEMU through `avdstart`.
*   **Version Bumps:** Bump `kSnapshotVersionBase` whenever an incompatible VMState or `hardware-properties.ini` layout change lands on the goldfish side so older snapshots fall back cleanly to cold boot.

## Dependencies

*   **Core:** `//emulator/libs/file`, `//emulator/libs/status_macros`, `@abseil-cpp//absl/log`, `@abseil-cpp//absl/status`, `@abseil-cpp//absl/status:statusor`, `@abseil-cpp//absl/strings`.

## Threading Model

*   **Thread Safe:** `SnapshotStore` implementations must be safe to call from any thread; callers serialize concurrent operations targeting the same snapshot name and against store-wide cleanup (`RemoveIncompatibleSnapshots`).
