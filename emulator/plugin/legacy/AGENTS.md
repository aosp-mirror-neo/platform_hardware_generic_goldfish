# Legacy Goldfish Devices (`//emulator/plugin/legacy/...`) — Agent Playbook

**Namespace:** `goldfish::legacy`

MMIO/PCI devices and bridges for API <= 36 guests (`goldfish_pipe`, `goldfish_address_space`, `goldfish_sync`, `goldfish_events`, `adb_pipe`, `logcat_pipe`, `goldfish_gpu`, and shared `common` interfaces/fakes). Package map: [ARCHITECTURE.md](ARCHITECTURE.md). For `GoldfishGpu` internals (transport verbs, 7-step snapshot phase machine, and lock nesting), read [goldfish_gpu/ARCHITECTURE.md](goldfish_gpu/ARCHITECTURE.md).

---

## 1. Architecture Pattern: QEMU-Free Core + C Shim

Each `IMmioDevice`-based hardware device (`goldfish_pipe`, `goldfish_address_space`, `goldfish_sync`) splits into two libraries so C++ logic is unit-tested hermetically without linking QEMU (note: `goldfish_events` keeps MMIO/VMState state in `goldfish_events_low_level.c` and puts only lock-free dispatch hooks in `:goldfish_events`):

1. **`<device>` (`cc_library`)**: Implements `IMmioDevice` (`//emulator/plugin/legacy/common:common`) against `IGuestMemory`, `IBar1Mapper`, `IGoldfishGpu`, and `archive::IReader`/`IWriter`.
2. **`:impl` (`*_low_level.c`)**: Thin QOM/PCI/SysBus C shim bridging QEMU callbacks and `VMStateDescription` into the C++ core via `//emulator/plugin/legacy/common:c_hdrs` (`mmio_core.h`, `device_env.h`).

| Test Double | Bazel Target | Header (`goldfish/legacy/...`) | Purpose |
| :--- | :--- | :--- | :--- |
| `FakeGuestMemory` | `//emulator/plugin/legacy/common:fake_guest_memory` | `common/fake_guest_memory.h` | In-memory guest RAM for MMIO/DMA/ring tests. |
| `FakeBar1Mapper` | `//emulator/plugin/legacy/common:fake_bar1_mapper` | `common/fake_bar1_mapper.h` | Records PCI BAR 1 map/unmap regions for `goldfish_address_space_test`. |
| `QEMUFile` | `//emulator/plugin/legacy/common:fake_qemu_file` | `common/fake_qemu_file.h` | `DequeArchive`-backed `struct QEMUFile` stub (`qemu_get_buffer` / `qemu_put_buffer`) for snapshot round-trips. |
| `FakeGoldfishGpu` | `//emulator/plugin/legacy/goldfish_gpu:fake_goldfish_gpu` | `goldfish_gpu/fake_goldfish_gpu.h` | Stub `IGoldfishGpu` for pipe, address-space, and sync unit tests. |

---

## 2. BQL, Locking & Teardown Rules

1. **Batch BAR 1 `MemoryRegion` updates inside QEMU transactions:** In `goldfish_address_space_low_level.c`, every stopped-VM multi-subregion update (`goldfish_as_unmap_all_subregions`, `goldfish_address_space_exit`, `goldfish_address_space_reset_hold`, `goldfish_address_space_vmstate_get`) must wrap map/unmap loops in `memory_region_transaction_begin()` / `memory_region_transaction_commit()`. Updating subregions outside a transaction triggers O(N) FlatView rebuilds and hypervisor memslot churn.
2. **Never hold `GoldfishPipeDevice::mu_` across `OnClose()`, service calls, or GPU calls:** In `goldfish_pipe.cc`, move closed or reset `PipeSlot` handlers into a local container under `mu_`, unlock `mu_`, then invoke `handler->OnClose()` (and run `ExecutePipeCommand` service/GPU operations outside `mu_`). Holding `mu_` across callbacks causes lock-order inversion or re-entrant deadlock when a plug signals wake flags back into `GoldfishPipeDevice`.
3. **Never block under the BQL in `GoldfishGpu` paths:** `CloseAsg()` runs under the BQL (including `call_rcu`) and must offload render-thread joins to `asg_destroy_loop_` (or retire entries while quiesced); `WriteOpenglesPipe()` must stay non-blocking (`UNAVAILABLE` on full channel). `FrameBuffer::Impl::m_lock` ranks above the BQL — see [goldfish_gpu/ARCHITECTURE.md](goldfish_gpu/ARCHITECTURE.md).
4. **`AdbQemudService` loop affinity:** All state-machine mutations (`RegisterWaitingPipe`, `UnregisterPipe`, `OnHostConnection`, `EnsureListeningOnClientLoop`, `ShutdownOnClientLoop`) run on `client_loop_`.
5. **`goldfish_events` lock-free fallback:** Display 0 touch and keyboard dispatch call `goldfish_events_is_active()` / `goldfish_events_send()` without QEMU locks for API 24–28 guests; preserve lock-free hook semantics.

---

## 3. Snapshot & Validation Rules

1. **VMState section ordering:** `goldfish_gpu_low_level.c` brackets legacy device snapshots with `"goldfish_gpu_begin"` (quiesce / `PreLoad`) before `goldfish_address_space`, `goldfish_pipe`, and `goldfish_sync` VMState sections, and `"goldfish_gpu_end"` (`PostLoad` / recreate consumers) after them. Device `SaveState()` / `LoadState()` hooks must not re-quiesce or tear down `GoldfishGpu` themselves.
2. **Transactional, bounds-checked `LoadState()` / `ParseSnapshot()`:**
   - Parse into a temporary `RestoredState` before mutating live device state (`GoldfishPipeDevice::ParseSnapshot`, `GoldfishSyncDevice::LoadState`), leaving the live device untouched on error and closing any partially constructed handlers outside `mu_`.
   - Enforce explicit magic/version checks and byte/entry caps (`kPipeSnapshotMagic`, `kPipeSnapshotVersion`, `kMaxSnapshotPipeCount`, `kMaxSnapshotQueuedBytes`), returning `absl::DataLossError` (naming field, observed value, and limit) for corrupt/truncated streams and `absl::FailedPreconditionError` for unsupported versions.
   - Override `IAddressSpaceSubdevice::HasMappingInRange()` in any subdevice that maps guest-allocated blocks into BAR 1 (like `MediaSubdevice`), so `kAsCmdDeallocateBlock` refuses to free a guest block under live mappings.

---

## 4. Build, Test & Benchmark Commands

```bash
bazel test --test_output=errors @goldfish//emulator/plugin/legacy/...
bazel test --config=asan --test_output=errors @goldfish//emulator/plugin/legacy/goldfish_pipe:goldfish_pipe_test \
  @goldfish//emulator/plugin/legacy/goldfish_address_space:goldfish_address_space_test \
  @goldfish//emulator/plugin/legacy/goldfish_sync:goldfish_sync_test
bazel test --config=tsan --test_output=errors @goldfish//emulator/plugin/legacy/goldfish_gpu/transport:asg_blob_table_test \
  @goldfish//emulator/plugin/legacy/goldfish_gpu/transport:opengles_pipe_table_test \
  @goldfish//emulator/plugin/legacy/adb_pipe:adb_qemud_pipe_plug_test \
  @goldfish//emulator/plugin/legacy/logcat_pipe:logcat_pipe_plug_test
bazel test --config=tidy @goldfish//emulator/plugin/legacy/goldfish_pipe:tidy \
  @goldfish//emulator/plugin/legacy/goldfish_address_space:tidy \
  @goldfish//emulator/plugin/legacy/adb_pipe:tidy \
  @goldfish//emulator/plugin/legacy/logcat_pipe:tidy \
  @goldfish//emulator/plugin/legacy/goldfish_events:tidy
bazel build -c opt @goldfish//emulator/plugin/legacy/goldfish_pipe:goldfish_pipe_perf
```
