# Component: File System Primitives

**Role:** Cross-platform filesystem operations, atomic file writes, cross-process file locking, and path manipulation.
**Location:** `hardware/generic/goldfish/emulator/libs/file`
**Namespace:** `android::base::file`

## Integration Guide
| Class / Interface | Bazel Target | Header Path | Description |
| :--- | :--- | :--- | :--- |
| `File` | `:file` | `include/goldfish/file/file.h` | Helpers for file and path operations (`mkdir`, `rm`, `exists`, `read_symlink`, `touch`, `open_append`, `read_whole_file`, `free_space`, `kDiskPressureLimit`). |
| `AtomicFile` | `:file` | `include/goldfish/file/file_atomic.h` | Atomic write replacement using temporary files. |
| `PrivateDir` | `:private_dir` | `include/goldfish/file/private_dir.h` | Private directory creation and validation (`EnsurePrivateDir`, `CreatePrivateDirExclusive`) enforcing `0700` non-symlink ownership on POSIX and protected owner-only DACLs on Windows. |
| `ScopedTempDir` | `:scoped_temp_dir` | `include/goldfish/file/scoped_temp_dir.h` | Move-only RAII temporary directory (`ScopedTempDir::Create(temp_root, prefix)`) created with owner-only permissions (`0700` / protected DACL). |
| `ScopedFd` | `:scoped_fd` | `include/goldfish/file/scoped_fd.h` | POSIX RAII file descriptor wrapper (`UniqueHandle<int, -1, FdDeleter>`) with `EINTR`-safe close. |
| `ScopedFileLock` | `:file_lock` | `include/goldfish/file/file_lock.h` | Exclusive, PID-advertising cross-process lock (`<target>.lock` / `<target>.lock\pid`) compatible with Android Studio and legacy QEMU2, with stale-PID recovery. |
| `ScopedSharedFileLock` | `:shared_file_lock` | `include/goldfish/file/shared_file_lock.h` | Cross-process 1-Writer XOR N-Readers lock (`flock` / Win32 share modes, non-inheritable handles) compatible with `multiinstance.lock`. |

## Critical Infrastructure
* **Cross-Platform Path Handling:** Normalizes directory separators, path concatenation, and Windows UNC prefixes.
* **Atomic File Writes:** Guarantees that written files are flushed to disk before atomically replacing target files.
* **Non-Inheritable Cross-Process Locks:** `ScopedFileLock` and `ScopedSharedFileLock` open all descriptors/handles with `O_CLOEXEC` / `bInheritHandle = FALSE` so long-lived daemons (e.g. `netsimd`) never inherit active AVD locks.

## Dependencies
* **Base:** `//emulator/libs/base`, `//emulator/libs/status_macros`, `//emulator/libs/storage`, `//emulator/libs/system:eintr_wrapper`.
* **Abseil:** `@abseil-cpp//absl/status:statusor`, `@abseil-cpp//absl/strings`, `@abseil-cpp//absl/log`, `@abseil-cpp//absl/synchronization`, `@abseil-cpp//absl/time`, `@abseil-cpp//absl/time:clock_interface`.

## Threading Model
* **Thread Safe:** File helper functions and cross-process lock acquisitions are thread-safe. Move-only `ScopedFileLock` and `ScopedSharedFileLock` instances follow standard single-owner RAII semantics.
