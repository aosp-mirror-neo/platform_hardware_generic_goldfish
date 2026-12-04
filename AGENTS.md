# Goldfish (`hardware/generic/goldfish`) — Agent Guide

Architecture overview: [ARCHITECTURE.md](ARCHITECTURE.md). `emu-dev-cli docs search "<topic>"` searches the ARCHITECTURE/DESIGN/AGENTS docs (not source code).

## Subsystem Playbooks

Before exploring source in one of these areas, read its playbook:

| Code | Playbook |
| :--- | :--- |
| `emulator/launcher/`: CLI flags, QEMU argv `Device` builders, AVD/SDK paths | [emulator/launcher/AGENTS.md](emulator/launcher/AGENTS.md) |
| `emulator/plugin/grpc/`: gRPC services and streaming RPCs | [emulator/plugin/grpc/AGENTS.md](emulator/plugin/grpc/AGENTS.md) |
| `emulator/libs/grpc_utils/`: reactor library internals | [emulator/libs/grpc_utils/AGENTS.md](emulator/libs/grpc_utils/AGENTS.md) |
| `emulator/plugin/hal/`: guest↔host HAL devices, adding a HAL | [emulator/plugin/hal/AGENTS.md](emulator/plugin/hal/AGENTS.md) |
| `emulator/plugin/hal/virtio_gpu_gfxstream/`: QEMU `VirtIOGPU` C device, BAR 1 slots, VMState v3, `x-verify-state` | [emulator/plugin/hal/virtio_gpu_gfxstream/AGENTS.md](emulator/plugin/hal/virtio_gpu_gfxstream/AGENTS.md) |
| `emulator/plugin/vsock_goldfish/`: virtio-vsock transport, TX credit flow control, snapshots | [emulator/plugin/vsock_goldfish/AGENTS.md](emulator/plugin/vsock_goldfish/AGENTS.md) |
| `emulator/plugin/legacy/`: API <= 36 `goldfish_pipe`, `goldfish_address_space`, `goldfish_sync`, `goldfish_gpu`, `adb_pipe` | [emulator/plugin/legacy/AGENTS.md](emulator/plugin/legacy/AGENTS.md) |
| `emulator/plugin/display/`, `emulator/libs/display_pipeline/`: displays, frame capture, screen recording | [emulator/plugin/display/AGENTS.md](emulator/plugin/display/AGENTS.md) |
| `emulator/plugin/vminterface/`, or code calling `VmOperations` / `ScopedVmLock` | [emulator/plugin/vminterface/AGENTS.md](emulator/plugin/vminterface/AGENTS.md) |
| `emulator/videobridge/`: WebRTC streaming, hardware video encoders | [emulator/videobridge/AGENTS.md](emulator/videobridge/AGENTS.md) |
| `emulator/libs/async/`, `emulator/libs/eventing/`: event loops, sockets, `ObservableValue` | [emulator/libs/async/AGENTS.md](emulator/libs/async/AGENTS.md) |
| `emulator/crashreport/`: Crashpad, breadcrumbs, `HangDetector` | [emulator/crashreport/AGENTS.md](emulator/crashreport/AGENTS.md) |

## Build & Test

- Run Bazel from the checkout root (the directory that contains `hardware/`), not from this directory: `hardware/generic/goldfish/MODULE.bazel` is a placeholder. Labels written `//emulator/...` in these docs mean `@goldfish//emulator/...` from the root:
  ```bash
  bazel test --test_output=errors @goldfish//emulator/libs/async:all
  ```
- Sanitizers: add `--config=tsan` or `--config=asan`. clang-tidy: add `--config=tidy`, optionally scoped with `--@aemu//tools/clang_tidy:clang_tidy_check_files=<path substring>`.

## Rules for All Goldfish Code

- **Reuse `//emulator/libs/*` and Abseil** instead of writing helpers or test fakes (see [emulator/libs/ARCHITECTURE.md](emulator/libs/ARCHITECTURE.md) for the full catalog):
  - **Files & FDs:** `android::base::file` (`//emulator/libs/file`, `goldfish/file/file.h`) reads, copies (`base::file::cp_file()`), and moves files but has no general writer; write with `IniFile::Write()`, `CreatePrivateFileExclusive()` (`goldfish/file/file_atomic.h`), or `std::ofstream` on an `fs::path`. Use `android::base::file::ScopedFd` (`//emulator/libs/file:scoped_fd`, `goldfish/file/scoped_fd.h`) and `HANDLE_EINTR` / `IGNORE_EINTR` (`//emulator/libs/system:eintr_wrapper`, `android/base/eintr_wrapper.h`) instead of manual `::close` lambdas or local `EINTR` loops.
  - **Cross-platform paths & clocks:** pass `fs::path`, not a narrow `std::string`, to `std::ifstream` / `std::ofstream` (use `_wfopen(path.c_str(), ...)` on Windows if C `FILE*` is required; narrow paths handle non-ASCII on Windows only in UTF-8-manifested processes, Windows 10 1903+). Construct non-ASCII `fs::path` literals from `std::u8string_view(u8"...")` and convert `u8string()` (`std::u8string` under C++20+) to `std::string` (or `goldfish::parsing::Utf16ToUtf8(path.u16string())` on Windows) rather than calling `string()` (which uses `CP_ACP`). Prefer `android::base::file::last_write_time()` (`//emulator/libs/file`) over raw `fs::file_time_type`; if converting manually, `std::chrono::file_clock::to_sys()` handles all POSIX toolchains (including Linux ARM64 `libstdc++`'s 2174 epoch), while Windows uses the 1601 `FILETIME` epoch (and MSVC STL lacks `to_sys()`).
  - **Windows helpers:** reuse `android::base::Win32Utils::getErrorString()` (`//emulator/libs/windows:win32_utils`, `android/base/win32_utils.h`), `ScopedFileHandle` (`//emulator/libs/windows:scoped_file_handle`), and `Win32Security` (`//emulator/libs/windows:win32_security`) instead of raw Win32 error numbers or handle wrappers.
  - **INI files:** `android::goldfish::IniFile` (`//emulator/libs/ini_file`).
  - **Environment:** `android::base::System::Get()->EnvGet()` / `EnvSet()` (`//emulator/libs/system`), faked by `android::base::TestSystem` (`//emulator/libs/system:test-headers`). Construct it as `TestSystem sys("");`; it reports Windows unless you call `SetOsType()`. The static `System::GetEnvironmentVariable()` / `SetEnvironmentVariable()` use the real process environment and bypass `TestSystem`.
  - **HTTP:** `goldfish::http::WebServer` (`//emulator/libs/http:web_server`) and `goldfish::network::HttpClient` (`//emulator/libs/network:http_client`, created with `CreateCurlHttpClient()`), in tests too.
  - **Event loops, sockets, timers:** `goldfish::async`; see [emulator/libs/async/AGENTS.md](emulator/libs/async/AGENTS.md).
  - **Test log assertions:** use `absl::ScopedMockLog` (`@abseil-cpp//absl/log:scoped_mock_log`, `absl/log/scoped_mock_log.h`); do not hand-roll custom `absl::LogSink` capture classes.
- **Windows UTF-8 manifest (b/572839247):** executables use `cc_binary_with_manifest` (`load("//emulator/tools:cc_binary_with_manifest.bzl", "cc_binary_with_manifest")`). Raw `cc_binary` is only for `linkshared = True` libraries, because the macro always emits an `.exe` manifest. `cc_test` stays raw but must depend on `//emulator/libs/test:googletest_main` (which embeds the same manifest), not `@googletest//:gtest_main`.
- Tests of path handling include a non-ASCII path (e.g. `"测试_🚀_é"`).
- After editing an `AGENTS.md` or `ARCHITECTURE.md`, run `emu-dev-cli docs lint` from the checkout root. It checks relative links, Bazel packages and `:target` names, and that every playbook is listed above and linked from its co-located `ARCHITECTURE.md`. It does **not** check C++ signatures, symbol names, or commands; verify those against the source.

## Pre-Upload & Review Gate Checklist

Check these before uploading a CL to `studio-main` (these catch the most common pre-human review round-trips):

- **Public headers & C++ API:**
  - Document every new or modified public type, function, enum, and struct member with Doxygen (`///`, `/** ... */` with `@param`/`@return`, and `///<` on members), including nullability and locking/threading contracts; verify clean under `-Wdocumentation -Wdocumentation-pedantic`.
  - Do not add new C++ default parameter values (use explicit overloads instead).
  - Follow `absl::StatusOr` conventions (go/totw/181): no `_or` variable suffixes; check `.ok()` before `*` / `->`, and consume with `*std::move(val)` rather than `.value()`.
  - Add direct `#include`s and direct `BUILD.bazel` `deps` for every symbol you reference (`goldfish` has no `layering_check`), and format touched `BUILD.bazel` files with `buildifier`.
- **Error & warning messages (go/error-messages / TotT 607):**
  - Name the failed operation, the accurate cause (do not collapse distinct error branches into one misleading message), observed vs. expected values or limits, and a concrete next step for the user/caller.
  - Pick canonical `absl::StatusCode`s (avoid generic `UnknownError` or collapsing `ERROR_ACCESS_DENIED` into `InternalError`). Never recommend deprecated `swiftshader`/`swangle` (use `lavapipe`) or leak internal flag names in user-facing text.
- **Test strength (red → green):**
  - Every bug fix, new branch, error path, or invariant verifier (`Verify*`) needs a test that fails if the production logic is reverted or stubbed out (e.g., negative/corruption cases for validators, not only happy-path assertions).
- **Commit message & pre-flight commands:**
  - Format subjects as `<type>(<scope>): <Imperative description>` (`<= 72` chars, 50 preferred, no trailing period), wrap body lines at 72 cols (`<= 150` words), and include domain-matching `Bug:` and `Test:` footers.
  - When authoring on behalf of a human requester, place `ORIGINAL_AUTHOR=<ldap>` on its own paragraph above the blank line preceding the Git trailer block (so `git interpret-trailers --parse` keeps `Change-Id:` intact); never place it inside or after the trailer block, and never include `CONVERSATION=`, `CONV=`, `TAG=`, or `AGY=` anywhere.
  - Run `emu-dev-cli gerrit stack pre-upload` (add `--strict` only when enforcing `<= 50`-char subjects and zero advisory warnings; requires `emu-dev-cli` updated with `<= 72`-char subject and above-trailer `ORIGINAL_AUTHOR=` support, since older builds reject `ORIGINAL_AUTHOR=` and subjects > 50 chars), `--config=tidy` on touched packages, and `emu-dev-cli docs lint` when touching docs.

## Concurrency & Lifetime Tests

Any change that touches threads, locks, event-loop posting, callbacks, or object lifetimes needs a test that **fails without the change**: run it red first (or capture the TSAN/ASAN report), then green. A concurrency test that has never failed proves nothing.

| Bug class | How to expose it |
| :--- | :--- |
| Data race | Drive the API from two or more threads released by a `std::atomic<bool>` start barrier, and run with `--config=tsan`. |
| Lock-order inversion | Run both nesting orders (path A takes L1 then L2, path B takes L2 then L1) on the same objects in one test binary; running them sequentially is enough. Non-TSAN debug and fastbuild tests abort on `absl::Mutex` cycles ("Potential Mutex deadlock"); `--config=tsan` reports `lock-order-inversion` for `absl::Mutex` and `std::mutex`. |
| Deadlock via blocking waits (`PostAndWait`, `RemoveCallback` from inside a callback, firing an event while holding a lock the listener takes) | Reproduce the re-entrant path and wait with `absl::Notification::WaitForNotificationWithTimeout`, so the test fails instead of hanging the shard. |
| Use-after-free and teardown | Force the order deterministically (destroy or cancel while a callback is pending, self-deleting fakes, stepping a `TestEventLoop`), and run with `--config=asan`. |
| Wrong-thread calls | Keep `DCHECK(loop->IsOnLoopThread())` in the code; in tests, call through `loop->Post(...)` and `RunAll()`, and use death tests for fatal misuse. |

- Prefer deterministic interleavings (a manually stepped `TestEventLoop`, the fakes listed in each playbook) to sleeps. Add a bounded stress test on top, and shake it with `emu-dev-cli flakiness reproduce --test <label> --target emulator_linux_x64_tsan --iterations 50`.
- Use `absl::Mutex` with `ABSL_GUARDED_BY` / `ABSL_EXCLUSIVE_LOCKS_REQUIRED` / `ABSL_LOCKS_EXCLUDED`: the Linux and macOS toolchains compile with `-Wthread-safety`, and only `absl::Mutex` gets Abseil's lock-order checker.
