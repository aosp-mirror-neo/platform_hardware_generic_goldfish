# VSOCK Goldfish Plugin (`//emulator/plugin/vsock_goldfish/...`) — Agent Playbook

**Namespaces:** `goldfish::vsock` (C++ core and port forwarding), `goldfish_virtio_vsock_*` (C QEMU bridge)

Host-side `virtio-vsock` device backend bridging guest connections to `//emulator/plugin/hal/connector` (`cable::IPlug` / `ISocket`) and host port forwarding. Overview: [ARCHITECTURE.md](ARCHITECTURE.md).

---

## 1. Key Targets & Files

| Component | Bazel Target | Files | Role |
| :--- | :--- | :--- | :--- |
| Public headers | `//emulator/plugin/vsock_goldfish:goldfish_vsock_hdrs` | [vsock_low_level.h](include/goldfish/vsock/vsock_low_level.h), [connect.h](include/goldfish/vsock/connect.h), [listen.h](include/goldfish/vsock/listen.h), [clear.h](include/goldfish/vsock/clear.h), [snapshot.h](include/goldfish/vsock/snapshot.h), [vsock_port_fwd.h](include/goldfish/vsock/vsock_port_fwd.h) | Host `Connect`/`Listen`/`clear` APIs and the C function-pointer ABI (`GoldfishVirtIOVSockDevAPI`) registered with QEMU. |
| Core stream engine | `//emulator/plugin/vsock_goldfish:vsock_core` | [vsock.cc](vsock.cc) | `GoldfishVirtioVsockDevice`, `VsockStream`, virtio-vsock control/RW state machine, credit tracking, and snapshot codec. |
| QEMU & port-fwd bridge | `//emulator/plugin/vsock_goldfish:vsock_impl`, `//emulator/plugin/vsock_goldfish:vsock_port_fwd_internal` | [vsock_low_level.c](vsock_low_level.c), [vsock_port_fwd.cc](vsock_port_fwd.cc), [vsock_port_fwd_internal.h](vsock_port_fwd_internal.h) | QOM `virtio-goldfish-vsock` registration, VMState hooks, and host-TCP ↔ guest-vsock forwarding. |
| Tests & benchmark | `//emulator/plugin/vsock_goldfish:vsock_unittests`, `//emulator/plugin/vsock_goldfish:vsock_perf` | [vsock_test.cc](vsock_test.cc), [vsock_perf.cc](vsock_perf.cc) | Hermetic unit tests (stubbing `qemu_get_buffer` / `qemu_put_buffer`) and Google Benchmark throughput/latency suite (`cc_binary_with_manifest`, `tags = ["benchmark"]`). |

---

## 2. Protocol & Flow-Control Invariants

1. **Android guest kernel TX credit window (CVE-2026-23086):** Android Common Kernels (`android14-6.1`, `android15-6.6`, `android16-6.12`, `virtio_transport_tx_buf_size()`) cap guest TX credit to `min(peer_buf_alloc, buf_alloc)`, default `VSOCK_DEFAULT_BUFFER_SIZE` to 256 KiB (used unchanged by `adbd`), and never emit `VIRTIO_VSOCK_OP_CREDIT_REQUEST` when TX space reaches 0 (`virtio_transport_notify_send_pre_block()` returns 0).
   - Never gate host RX `VIRTIO_VSOCK_OP_CREDIT_UPDATE` packets on a fixed threshold derived solely from `kHostBufAllocSize` (1 MiB): a fixed 256 KiB threshold deadlocks unidirectional guest → host streams whenever `guestBufAlloc < 256 KiB` and causes stop-and-wait stalls on default 256 KiB Android sockets.
   - Any credit-update coalescing must scale from `effective_window = (guestBufAlloc > 0) ? std::min(kHostBufAllocSize, guestBufAlloc) : kHostBufAllocSize` (e.g., `max(1U, effective_window / 4U)`), and must re-check the threshold in `onPacketReceiveControl()` when a guest `VIRTIO_VSOCK_OP_CREDIT_UPDATE` shrinks `stream.guestBufAlloc` (e.g. `SO_VM_SOCKETS_BUFFER_SIZE`).
2. **Outgoing `OP_RW` credit piggybacking & `sendOpMask` preservation:** Every outgoing `VIRTIO_VSOCK_OP_RW` carries the latest `fwd_cnt` in its header. If you suppress a queued `VIRTIO_VSOCK_OP_CREDIT_UPDATE` when an `OP_RW` is emitted in the same `sendPacketsLocked()` pass, keep `sendOpMask` intact whenever `VirtIOVSockSendIsVqFull(sendResult)` stops the send, and test both that the piggybacked `OP_RW` resets unadvertised RX bytes and that no stale `OP_CREDIT_UPDATE` fires later.
3. **`uint32_t` sequence wraparound:** `hostFwdCnt`, `guestFwdCnt`, and `hostSentCnt` are 32-bit wrapping byte counters; compare differences with modular unsigned subtraction (`uint32_t(a - b)`) rather than `<` / `>`.

---

## 3. Locking, Re-Entrancy & Snapshot Rules

1. **`mStateMutex` is a non-recursive `absl::Mutex`:** Release it with `MutexUnlock unlock(mStateMutex)` before invoking any `IPlug` callback (`OnConnect`, `OnReceive`, `OnUnplug`), because plugs can call back into `VsockStream::SendAsync()` or `ISocket::Unplug()` (`UnplugImpl()` → `unplugFromDevice()`). (`HostPortListener` in `processPacketOpRequestLocked()` runs under `mStateMutex` and returns `SocketPtr` on rejection so `PlugOrSocketVisitor` calls `socket.release()` without re-entering `unplugFromDevice()`.)
2. **Never write to `QEMUFile` under `mStateMutex`:** `saveToSnapshot()` serializes state into an in-memory `StringWriter` under `mStateMutex` and calls `writer.Write(...)` only after releasing the lock. Writing directly to a `QEMUFile` while holding `mStateMutex` self-deadlocks the QEMU main thread because `qemu_put_buffer()` can trigger `qemu_fflush()` → `aio_poll`, running a `MarshallingHalSocket` flush that calls `VsockStream::SendAsync()` on the same thread.
3. **RX lock handoff across C callbacks:** `onPacketReceiveRwStart()` acquires `mStateMutex` (`ABSL_EXCLUSIVE_TRYLOCK_FUNCTION`) and returns non-null only when locked; `onPacketReceiveRwEnd()` releases it (`ABSL_UNLOCK_FUNCTION`). Every early-return failure path in `onPacketReceiveRwStart()` must unlock before returning `nullptr`.
4. **Snapshot wire compatibility:** `saveStateLocked()` / `loadFromSnapshot()` encode `mTickCounter`, `mReturnedHostPorts`, `mSrcPortAllocator`, `mOrphanPackets`, and per-stream `flags = (isConnected ? 1U : 0U) | sendOpMask`, followed by `hostToGuestBuf` and `SavePlugToSnapshot()`. Streams whose plug returns `!SupportsLoadingFromSnapshot()` are not restored and instead queue an orphan `VIRTIO_VSOCK_OP_RST`. Keep `loadFromSnapshot()` bounds-checked (leaving the device cleared on failure), and do not change the wire layout without bumping `kSnapshotVersionBase` in `//emulator/libs/snapshot:snapshot_store`.

---

## 4. Testing

- [vsock_test.cc](vsock_test.cc) stubs `qemu_get_buffer` / `qemu_put_buffer` and exposes `g_put_buffer_hook` to reproduce re-entrant `aio_poll` flushes during snapshot save.
- For flow-control or coalescing changes, include regression tests for small `guestBufAlloc` (< 256 KiB), mid-stream `buf_alloc` shrink via `OP_CREDIT_UPDATE`, `OP_RW` piggybacking with VQ-full preservation, and snapshot restore; verify each new test fails when the production hunk is reverted.

```bash
bazel test --test_output=errors @goldfish//emulator/plugin/vsock_goldfish:vsock_unittests
bazel test --config=asan --test_output=errors @goldfish//emulator/plugin/vsock_goldfish:vsock_unittests
bazel test --config=tsan --test_output=errors @goldfish//emulator/plugin/vsock_goldfish:vsock_unittests
bazel build -c opt @goldfish//emulator/plugin/vsock_goldfish:vsock_perf
```
