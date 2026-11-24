# Component: Host Common Constants (`host-common`)

**Role:** Header-only legacy emulator constants shared across launcher, AVD config, and display code (base console port, config/lock filenames, and standard Android LCD DPI buckets).
**Location:** `hardware/generic/goldfish/emulator/libs/host-common`
**Namespace:** Global C preprocessor macros

## Integration Guide

| Class / Interface | Bazel Target | Header Path | Description |
| :--- | :--- | :--- | :--- |
| `MAX_ANDROID_EMULATORS`, `ANDROID_CONSOLE_BASEPORT`, `CORE_CONFIG_INI`, `CORE_HARDWARE_INI`, `SNAPSHOT_LOCK`, `MULTIINSTANCE_LOCK` | `:host-common` | `include/host-common/constants.h` | Canonical port bounds (`5554`), AVD `.ini` filenames, and lock/version filenames. |
| `LCD_DENSITY_*` | `:host-common` | `include/host-common/hw-lcd.h` | Standard Android LCD density DPI macro definitions (`LDPI` through `XXXHDPI`). |

## Dependencies

*   **None:** Header-only C/C++ macro definitions (`tags = ["no-tidy"]`).

## Threading Model

*   **N/A:** Compile-time constants only.
