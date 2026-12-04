# `virtio-gpu-gfxstream` Device (`//emulator/plugin/hal/virtio_gpu_gfxstream/...`) — Agent Playbook

**QOM Types:** `virtio-gpu-gfxstream-device`, `virtio-gpu-gfxstream-pci` (`TYPE_VIRTIO_GPU_GFXSTREAM`)

Unlike the C++ `HalPlug` devices documented in [emulator/plugin/hal/AGENTS.md](../AGENTS.md), `virtio_gpu_gfxstream` is a GPL-2.0-or-later QEMU `VirtIOGPU` C device that loads `libgfxstream_backend` lazily via `GModule`. Architecture overview: [ARCHITECTURE.md](ARCHITECTURE.md).

---

## 1. Key Targets & Files

| Component | Bazel Target | Files | Role |
| :--- | :--- | :--- | :--- |
| QEMU device | `//emulator/plugin/hal/virtio_gpu_gfxstream:virtio_gpu_gfxstream` | [virtio_gpu_gfxstream.c](virtio_gpu_gfxstream.c), [virtio_gpu_gfxstream_pci.c](virtio_gpu_gfxstream_pci.c), [virtio_gpu_gfxstream_internal.h](virtio_gpu_gfxstream_internal.h), [virtio_gpu_gfxstream.h](include/goldfish/devices/virtio_gpu_gfxstream/virtio_gpu_gfxstream.h) | Near-verbatim fork of `third_party/qemu/hw/display/virtio-gpu-rutabaga.c` (`applicable_licenses = [":license_gpl"]`). Keep diffs minimal so fixes port cleanly. |
| Host read/transfer glue | `//emulator/plugin/hal/virtio_gpu_gfxstream:virtio_gpu_glue` | [virtio_gpu_glue.c](virtio_gpu_glue.c), [virtio_gpu_glue.h](include/goldfish/devices/virtio_gpu_gfxstream/virtio_gpu_glue.h) | QOM lookup and host-side image read-back / transfer (`virtioGpuGlueImageRead`, `virtioGpuGlueImageTransfer`). |
| Renderer & loader | `//emulator/plugin/hal/virtio_gpu_gfxstream:gfxstream_renderer`, `//emulator/plugin/hal/virtio_gpu_gfxstream:gfxstream_backend_loader` | [gfxstream_renderer.c](gfxstream_renderer.c), [gfxstream_backend_loader.c](gfxstream_backend_loader.c) | QEMU-free `gfxstream_*` shim and `GModule` dynamic loader over vendored `third_party/gfxstream/` headers (`:gfxstream_renderer_headers`). Never depend on `@gfxstream//host:gfxstream_backend_headers` from the plugin (its `-Wl,--fatal-warnings` linkopts fail plugin linking). |
| Unit tests & tidy | `//emulator/plugin/hal/virtio_gpu_gfxstream:gfxstream_renderer_test`, `:gfxstream_backend_loader_fake_test`, `:gfxstream_backend_loader_missing_test`, `:gfxstream_backend_loader_corrupt_test`, `:gfxstream_backend_loader_incomplete_test`, `:tidy` | [gfxstream_renderer_test.cc](gfxstream_renderer_test.cc), [gfxstream_backend_loader_test.cc](gfxstream_backend_loader_test.cc), [fake_gfxstream_backend.c](fake_gfxstream_backend.c) | Hermetic tests using `fake_complete` / `fake_incomplete` stand-in shared libraries (`linkshared = True` on raw `cc_binary`). |

---

## 2. BQL, BAR 1 Slots & Snapshot Invariants

1. **BQL discipline:** All command handling, reset, VMState save/load, and `virtioGpuGlueImage*` calls run on the QEMU main thread with the BQL held (`assert(bql_locked())`). Only `virtio_gpu_gfxstream_fence_cb()` and `virtio_gpu_gfxstream_debug_cb_ex()` run on gfxstream render/sync threads; they must touch only the lock-free `QSLIST` fence list, BH scheduling, and `error_report()`.
2. **Batch multi-slot `hostmem` updates:** Wrap multi-slot BAR 1 map/unmap loops (such as `gfxstream_unmap_all_slots()` and snapshot restore mappings) in `memory_region_transaction_begin()` / `memory_region_transaction_commit()`, making sure every early-return error path commits the transaction before returning.
3. **`memory_regions[MAX_SLOTS]` & `num_mapped_slots` sync:** Every slot attached to `vb->hostmem` must be tracked consistently in `memory_regions[MAX_SLOTS]` and `num_mapped_slots`. When iterating to unmap all slots, assert monotonic progress (so any desync fails fast instead of spinning under the BQL), and validate duplicate resource IDs and BAR range overflows/overlaps on snapshot restore.
4. **VMState v3 & `restore_incomplete`:** Preserve the `virtio-gpu-gfxstream` v3 and `virtio-gpu-gfxstream/slots` VMState layout (or bump `kSnapshotVersionBase` in `//emulator/libs/snapshot:snapshot_store` if incompatible). Maintain `restore_incomplete` across `pre_load` / `load` / `post_load` / `reset` so a failed restore cleanly tears down and re-initializes gfxstream on the next reset or load.
5. **Windows DLL symbol rules:** Populate `Property` and `VMStateField` tables at runtime in `virtio_gpu_gfxstream_init_tables()` rather than taking cross-DLL static addresses of QEMU data symbols.

---

## 3. C11 / C++20 Interop, Diagnostics & Verifier Tests

1. **Dual C11 / C++20 headers:** Any helper library added to this package that is included from both `.c` (`virtio_gpu_gfxstream.c`) and `.cc` GoogleTest/benchmark files must compile cleanly under strict C11 (`-Wall -Wextra -Wpedantic -Wconversion -Wshadow`) and C++20 with `-Wdocumentation -Wdocumentation-pedantic`. Document non-NULL preconditions and BQL-only concurrency contracts in the header `@file` and function Doxygen blocks, and keep `cc_binary_with_manifest` + `tags = ["benchmark"]` for standalone benchmarks.
2. **Actionable `x-verify-state` diagnostics:** When adding or updating `gfxstream_verify_*` checks (`off` / `log` / `enforce` / `strict`), log both observed and expected values (and resource/slot IDs), and report distinct failure conditions separately so logs pinpoint the failing invariant.
3. **Negative-control verifier tests:** Any invariant checker (`*Verify*`) or table/allocator helper must include negative tests for every failure mode (corruption, boundary/capacity exhaustion, wrap-around, overlap after removal) — never ship a verifier suite that only asserts `true`.

---

## 4. Build & Test Commands

```bash
bazel test --test_output=errors @goldfish//emulator/plugin/hal/virtio_gpu_gfxstream:all
bazel test --config=asan --test_output=errors @goldfish//emulator/plugin/hal/virtio_gpu_gfxstream:gfxstream_renderer_test \
  @goldfish//emulator/plugin/hal/virtio_gpu_gfxstream:gfxstream_backend_loader_fake_test
bazel test --config=tidy @goldfish//emulator/plugin/hal/virtio_gpu_gfxstream:tidy
```
