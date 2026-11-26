# Component: Windows Utilities (`windows`)

**Role:** Windows-specific RAII handles, UTF-8/UTF-16 string helpers, system error formatting, and private DACL security primitives.
**Location:** `hardware/generic/goldfish/emulator/libs/windows`
**Namespace:** `android::base`

## Integration Guide

| Class / Interface | Bazel Target | Header Path | Description |
| :--- | :--- | :--- | :--- |
| `Win32Utils`, `Win32UnicodeString` | `:win32_utils` | `include/android/base/win32_utils.h`, `include/android/base/win32_unicode_string.h` | `Win32Utils::getErrorString(DWORD)` (UTF-8 `FormatMessage` text), `getWindowsVersion()`, and UTF-8 ↔ UTF-16 `Win32UnicodeString` conversion helpers. |
| `Win32Security` | `:win32_security` | `include/android/base/win32_security.h` | `GetCurrentUserSid()`, `GetLocalSystemSid()`, and `SetPrivateDacl()` for owner-only Windows security descriptors. |
| `ScopedFileHandle` | `:scoped_file_handle` | `include/android/base/scoped_file_handle.h` | RAII wrapper closing Win32 `HANDLE` values via `CloseHandle`. |
| `ScopedLocalMem` | `:scoped_local_mem` | `include/android/base/scoped_local_mem.h` | RAII wrapper freeing Win32 `LocalAlloc` buffers via `LocalFree`. |
| `ScopedRegKey` | `:scoped_reg_key` | `include/android/base/scoped_reg_key.h` | RAII wrapper closing Win32 `HKEY` registry handles. |
| `ScopedComInitializer` | `:scoped_com_initializer` | `include/android/base/scoped_com_initializer.h` | RAII wrapper pairing `CoInitializeEx` / `CoUninitialize`. |

## Dependencies

*   **Core:** `//emulator/libs/base`, `@abseil-cpp//absl/status:statusor`, `@abseil-cpp//absl/strings`, `@abseil-cpp//absl/strings:str_format`.
*   **Platform:** Every target sets `target_compatible_with = ["@platforms//os:windows"]`. Gate dependents behind `select({"@platforms//os:windows": [...], "//conditions:default": []})`.

## Threading Model

*   **Stateless Utilities:** `Win32Utils` and `Win32Security` static helpers are thread-safe.
*   **RAII Wrappers:** Move-only single-owner semantics; `ScopedComInitializer` is thread-affine to the COM apartment thread that constructed it.
