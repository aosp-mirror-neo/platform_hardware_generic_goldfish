# Component: GLib Packaging Smoke Tests (`glib`)

**Role:** Verifies that `@glib//glib` and `@glib//gmodule` link and load cleanly in both static and shared-library (`DLL`) Bazel configurations.
**Location:** `hardware/generic/goldfish/emulator/libs/glib`
**Namespace:** N/A (test-only package)

## Integration Guide

| Class / Interface | Bazel Target | Header Path | Description |
| :--- | :--- | :--- | :--- |
| `glib_static_test` | `:glib_static_test` | `glib_test.cc` | Unit test verifying static linking of `@glib//glib` and `@glib//gmodule`. |
| `glib_dll_test` | `:glib_dll_test` | `glib_test.cc` | Unit test verifying dynamic linking and `collect_plugins` binplacing of `glib_shared` / `gmodule_shared`. |

## Dependencies

*   **Core:** `@glib//glib`, `@glib//gmodule`, `//emulator/libs/test:googletest_main`, `//emulator/tools:plugins.bzl`.

## Threading Model

*   **Single-Threaded Test:** Runs standard GoogleTest assertions.
