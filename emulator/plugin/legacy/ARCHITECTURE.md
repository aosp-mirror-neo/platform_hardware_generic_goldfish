# Component: Legacy Goldfish Devices (`emulator/plugin/legacy`)

**Role:** QEMU devices and host transports for guests below `kVirtioReadyApiLevel` (API <= 36; [`constants.h`](../../launcher/include/android/goldfish/constants.h)), where virtio-gpu-gfxstream has not yet replaced `goldfish_pipe`, `goldfish_sync`, and `goldfish_address_space`. `goldfish_events` (API 24–28), `adb_pipe` (API 24–30), and `logcat_pipe` (API 24–30) serve narrower ranges.
**Location:** `hardware/generic/goldfish/emulator/plugin/legacy`
**Namespace:** `goldfish::legacy`

> [!IMPORTANT]
> **Agent Playbook:** Before modifying legacy MMIO devices, BQL/BAR 1 mappings, `goldfish_pipe`, or legacy snapshots, read [`AGENTS.md`](AGENTS.md) for lock ordering, `memory_region_transaction_begin/commit` batching, VMState section order, and `legacy/common` test doubles.

## Subpackage Index

There is no `emulator/plugin/legacy/BUILD.bazel`: each subpackage defines its own Bazel targets (`:impl` is the QEMU QOM/VMState C shim; the same-named library is the QEMU-free C++ core).

| Subpackage | Bazel Targets | Role | Documentation |
| :--- | :--- | :--- | :--- |
| **common** | `//emulator/plugin/legacy/common:common`, `:c_hdrs`, `:fake_guest_memory`, `:fake_bar1_mapper`, `:fake_qemu_file` | QEMU-free device interfaces (`IMmioDevice`, `IGuestMemory`, `IBar1Mapper`), C ABI ops headers, and unit-test fakes. | [Playbook](AGENTS.md) |
| **goldfish_gpu** | `//emulator/plugin/legacy/goldfish_gpu`, `:impl`, `:fake_goldfish_gpu` | gfxstream renderer host for API <= 36 (`pipe:opengles`, ASG blobs, sync timelines, snapshot orchestration). | [Architecture](goldfish_gpu/ARCHITECTURE.md) |
| **goldfish_pipe** | `//emulator/plugin/legacy/goldfish_pipe:goldfish_pipe`, `:impl`, `:goldfish_pipe_test`, `:goldfish_pipe_perf` | Legacy `goldfish_pipe` MMIO device (`GoldfishPipeDevice`, `IPipeService`) multiplexing `pipe:opengles`, GL process/refcount pipes, and QEMUD HAL bridges. | [Playbook](AGENTS.md) |
| **goldfish_address_space** | `//emulator/plugin/legacy/goldfish_address_space:goldfish_address_space`, `:impl`, `:goldfish_address_space_test` | Legacy PCI BAR 0/BAR 1 shared-memory device (`GoldfishAddressSpaceDevice`, `IAddressSpaceSubdevice`) backing ASG graphics, media, and host-memory allocators. | [Playbook](AGENTS.md) |
| **goldfish_sync** | `//emulator/plugin/legacy/goldfish_sync:goldfish_sync`, `:impl`, `:goldfish_sync_test` | Legacy MMIO sync timeline and fence signaling device (`GoldfishSyncDevice`). | [Playbook](AGENTS.md) |
| **goldfish_events** | `//emulator/plugin/legacy/goldfish_events:goldfish_events`, `:impl`, `:goldfish_events_test` | SysBus `goldfish-events` (`GFSH0002`, `"qwerty2"`) touch/keyboard fallback for API 24–28 guests lacking `CONFIG_VIRTIO_INPUT`. | [Playbook](AGENTS.md) |
| **adb_pipe** | `//emulator/plugin/legacy/adb_pipe:adb_pipe` (alias `:adb_qemud_pipe_plug`), `:adb_qemud_pipe_plug_test` | Bridges legacy `pipe:qemud:adb:<port>` guest pipes (API 24–30) to the host ADB TCP listener and `AdbHostServer`. | [Playbook](AGENTS.md) |
| **logcat_pipe** | `//emulator/plugin/legacy/logcat_pipe:logcat_pipe`, `:logcat_pipe_plug_test` | Streams legacy `pipe:logcat` guest logcat output (API 24–30) into a shared `LogcatPipeSink` (`-logcat-output` file or discard), with snapshot persistence. | [Playbook](AGENTS.md) |

## Threading & Lifecycle Summary

*   **QEMU Main / vCPU Threads (BQL):** Low-level C shims (`*_low_level.c`) execute MMIO read/write, PCI BAR 1 map/unmap, reset, and VMState hooks under the BQL.
*   **Client / Cleanup Loops:** `AdbQemudService` serializes state transitions on `client_loop_`; `GoldfishGpu` offloads blocking render-thread teardown to dedicated `ThreadedEventLoop`s (`process_cleanup_loop_`, `asg_destroy_loop_`) — see [goldfish_gpu/ARCHITECTURE.md](goldfish_gpu/ARCHITECTURE.md).
