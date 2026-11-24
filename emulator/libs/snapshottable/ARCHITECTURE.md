# Component: Snapshottable Interface (`snapshottable`)

**Role:** Minimal C++ interface implemented by emulator state models and subsystems that participate in QEMU `savevm` / `loadvm` lifecycle hooks.
**Location:** `hardware/generic/goldfish/emulator/libs/snapshottable`
**Namespace:** `goldfish::snapshottable`

## Integration Guide

| Class / Interface | Bazel Target | Header Path | Description |
| :--- | :--- | :--- | :--- |
| `Snapshottable` | `:snapshottable` | `include/goldfish/snapshottable/snapshottable.h` | Pure interface defining `OnPreSave()`, `OnSave(archive::IWriter&) const`, `OnPostSave()`, `OnPreLoad()`, `OnLoad(archive::IReader&)`, and `OnPostLoad()`. |

## Dependencies

*   **Core:** `//emulator/libs/archive`, `@abseil-cpp//absl/status`.

## Threading Model

*   **QEMU Snapshot Callbacks:** Lifecycle hooks run on the QEMU main thread with the VM paused during snapshot save/load (invoked via `avd_start.cc` VMState callbacks on `AvdUniverse` / `AvdExtendedUniverse`, whose `OnPostLoad()` delegates to `ObservableValue::OnPostLoad()` in `//emulator/libs/eventing`, where each observable coordinates its own `absl::Mutex` against listeners).
