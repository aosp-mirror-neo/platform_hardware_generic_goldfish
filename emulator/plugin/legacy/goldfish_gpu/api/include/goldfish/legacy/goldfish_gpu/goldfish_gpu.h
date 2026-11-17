// Copyright 2026 The Android Open Source Project
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
// http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "absl/status/status.h"
#include "absl/status/statusor.h"

namespace gfxstream {
class RenderLib;
}  // namespace gfxstream

namespace goldfish::legacy {

struct AsgBlob {
    uint8_t* external_addr = nullptr;
    uint64_t size = 0;
    uint32_t context_handle = 0;
    uint32_t blob_id = 0;
};

using TimelineIncCallback = std::function<void(uint64_t timeline, uint32_t count)>;
using OpenglesReadCallback = std::function<void(const uint8_t* data, size_t size)>;
// Invoked (from a renderer thread) once a `WriteOpenglesPipe()` that returned
// UNAVAILABLE may be retried.
using OpenglesWritableCallback = std::function<void()>;
using MapUserMemoryCallback = std::function<bool(uint64_t gpa, void* hva, uint64_t size)>;
using UnmapUserMemoryCallback = std::function<bool(uint64_t gpa, uint64_t size)>;
using ResolveDmaHostAddrCallback = std::function<void*(uint64_t gpa)>;
using IsBar1MappingValidCallback = std::function<bool(uint64_t bar_offset, uint64_t size)>;
using WriteBar1MappingCallback =
        std::function<bool(uint64_t bar_offset, const void* src, size_t size)>;
using GoldfishPostCallback =
        std::function<void(uint32_t width, uint32_t height, const uint8_t* bgra_pixels)>;

// Color aspects of a YUV frame handed to `UploadYuv420Frame()`, in the Android
// ColorAspects numbering (the same values goldfish::media::MediaColorMetadata
// carries and gfxstream's YUVConverter selects its conversion matrix by):
//   primaries: 1 = BT.709, 4 = BT.601, 6 = BT.2020
//   range:     1 = full, 2 = limited
//   transfer:  3 = SMPTE 170M
struct YuvColorAspects {
    uint32_t primaries = 4;
    uint32_t range = 2;
    uint32_t transfer = 3;
};

// Controls how state-invariant verification in GoldfishGpu reacts to a
// violation at snapshot and lifecycle boundaries (mirrors GfxstreamVerifyMode
// in virtio_gpu_gfxstream). Can also be overridden via the
// ANDROID_EMU_GOLDFISH_GPU_VERIFY environment variable ("off", "log",
// "enforce", "strict").
enum class GoldfishGpuVerifyMode {
    kOff = 0,      // Skip all invariant checks.
    kLog = 1,      // Log each violation as ERROR and continue (default).
    kEnforce = 2,  // Log each violation and fail the operation.
    kStrict = 3,   // Log each violation as FATAL (abort immediately).
};

struct GoldfishGpuConfig {
    uint32_t width = 0;
    uint32_t height = 0;
    // Android API level of the guest system image (`RenderLib::setGuestAndroidApiLevel`).
    // Required: `Start()` rejects 0.
    uint32_t guest_api_level = 0;
    // gfxstream feature overrides: a ';'- (or ',') separated list of
    // "<Feature>:enabled|disabled" entries, e.g.
    // "Vulkan:disabled;GlAsyncSwap:enabled" (the same entries as the -feature
    // command line option). Parsed by BuildFeatureSet() in renderer_config.h;
    // empty keeps gfxstream's defaults.
    std::string renderer_features;
    // Where the renderer state of each snapshot is kept
    // (<snapshot_directory>/<snapshot name>/renderer/); empty disables on-disk
    // renderer snapshots.
    std::filesystem::path snapshot_directory;
    // Optional secondary foldable display dimensions (`head=1`, host display 6).
    // When non-zero, pre-allocates a dedicated readback buffer on display 6 and
    // delivers outer-display frames via `secondary_on_post`.
    uint32_t secondary_width = 0;
    uint32_t secondary_height = 0;
    GoldfishPostCallback on_post;
    GoldfishPostCallback secondary_on_post;
    GoldfishGpuVerifyMode verify_mode = GoldfishGpuVerifyMode::kLog;
};

class IGoldfishGpu {
  public:
    virtual ~IGoldfishGpu() = default;

    // Lifecycle & configuration.
    virtual absl::Status Start(GoldfishGpuConfig config) = 0;
    virtual void Stop() = 0;
    // Like Stop(), but for process exit: quiesces the render threads and
    // channels without destroying the gfxstream Renderer/RenderLib, whose
    // teardown (FrameBuffer::finalize) is not safe once QEMU is exiting.
    virtual void StopForProcessExit() = 0;
    virtual void FlushReadPixelPipeline() = 0;
    // The verify mode is normally part of GoldfishGpuConfig; this changes it
    // at any time, also after Start() (tests switch to kEnforce/kStrict for a
    // single scenario without restarting the renderer).
    virtual void SetVerifyMode(GoldfishGpuVerifyMode mode) = 0;
    virtual GoldfishGpuVerifyMode GetVerifyMode() const = 0;
    virtual absl::Status VerifySteadyState() = 0;

    // Snapshot operations.
    virtual absl::Status Quiesce(std::string_view snapshot_name) = 0;
    virtual absl::Status PreSave(std::string_view snapshot_name) = 0;
    // Returns the meta blob that `PreSave()` cached. Pure read: FAILED_PRECONDITION
    // unless `PreSave()` completed for this snapshot (empty when not started).
    virtual absl::StatusOr<std::vector<uint8_t>> Save(std::string_view snapshot_name) = 0;
    virtual absl::Status PostSave(std::string_view snapshot_name) = 0;
    virtual absl::Status PreLoad(std::string_view snapshot_name) = 0;
    virtual absl::Status Load(std::string_view snapshot_name, const uint8_t* meta_data,
                              size_t meta_size) = 0;
    virtual absl::Status PostLoad(std::string_view snapshot_name) = 0;
    // Called when QEMU reports that a snapshot save or load finished (completed
    // or failed). Undoes a `Quiesce()`/`PreSave()`/`PreLoad()` whose matching
    // `PostSave()`/`PostLoad()` never ran because an earlier VMState section
    // failed, so the renderer does not stay paused after the VM resumes.
    virtual void OnSnapshotOperationFinished() = 0;

    // Goldfish Address Space / ASG operations. The ASG and the opengles pipe
    // surfaces share one lifecycle vocabulary: Create (fresh id) | Restore
    // (device re-announces a saved id on snapshot load) -> ... -> Close.
    virtual void SetMemoryMappingCallbacks(MapUserMemoryCallback map_cb,
                                           UnmapUserMemoryCallback unmap_cb,
                                           ResolveDmaHostAddrCallback resolve_dma_cb) = 0;
    // Registers thread-safe, bounds-checked BAR 1 accessors keyed by BAR 1-relative
    // offset (not GPA), so host devices such as GasCameraClient can validate and write
    // guest-shared BAR 1 memory without acquiring the QEMU BQL.
    virtual void SetBar1AccessCallbacks(IsBar1MappingValidCallback is_valid_cb,
                                        WriteBar1MappingCallback write_cb) = 0;
    // True while a goldfish_address_space device has registered BAR 1 accessors.
    virtual bool HasBar1Access() const = 0;
    // Returns true iff [bar_offset, bar_offset + size) lies wholly within a single
    // live BAR 1 mapping.
    virtual bool IsBar1MappingValid(uint64_t bar_offset, uint64_t size) const = 0;
    // Atomically validates [bar_offset, bar_offset + size) and copies `size` bytes
    // from `src` into the mapped host buffer under the mapping-table lock.
    virtual bool WriteBar1Mapping(uint64_t bar_offset, const void* src, size_t size) = 0;
    virtual absl::StatusOr<AsgBlob> CreateAsgBlob(uint64_t size) = 0;
    // Snapshot load: registers storage for a saved `context_handle` before
    // `Load()` recreates its gfxstream consumer.
    virtual absl::StatusOr<AsgBlob> RestoreAsgBlob(uint32_t context_handle, uint64_t size) = 0;
    virtual absl::Status StartAsg(const AsgBlob& blob) = 0;
    virtual absl::Status PingAsg(const AsgBlob& blob) = 0;
    // Never blocks (runs with the BQL held from an RCU-deferred teardown).
    virtual void CloseAsg(const AsgBlob& blob) = 0;

    // Goldfish Sync operations.
    virtual void SetTimelineIncCallback(TimelineIncCallback callback) = 0;
    virtual void TriggerHostWait(uint64_t glsync_handle, uint64_t thread_handle,
                                 uint64_t guest_timeline_handle) = 0;

    // Goldfish Pipe GPU service operations.
    virtual uint64_t CreateProcessContext() = 0;
    // Asynchronous: the gfxstream cleanup waits for the process' render
    // threads, which need the guest (and the BQL) to make progress, so it runs
    // on a worker thread and this returns immediately.
    virtual void DestroyProcessContext(uint64_t puid) = 0;
    virtual void ColorBufferRef(uint32_t handle) = 0;
    virtual void ColorBufferLastRef(uint32_t handle) = 0;
    // Reads the RGBA8888 pixels of a guest ColorBuffer (`handle`) into
    // `rgba_pixels` (`pixels_size` must be >= `width * height * 4`).
    // Returns:
    //   - `OK` on success;
    //   - `INVALID_ARGUMENT` when `handle == 0`, dimensions are 0 / out of
    //     range, or `rgba_pixels` / `pixels_size` cannot hold the frame;
    //   - `FAILED_PRECONDITION` when GoldfishGpu has not been started (e.g.
    //     API 37+ virtio-gpu guests) or the renderer exposes no readback ops;
    //   - `UNAVAILABLE` when GoldfishGpu is started but currently quiesced or
    //     restoring a snapshot.
    // Must never be called while holding the QEMU BQL: gfxstream's
    // `FrameBuffer::readColorBuffer` acquires `FrameBuffer::Impl::m_lock`,
    // whereas gfxstream render threads acquire `m_lock` before the BQL.
    virtual absl::Status ReadColorBuffer(uint32_t handle, uint32_t width, uint32_t height,
                                         void* rgba_pixels, size_t pixels_size) = 0;
    // Resizable AVDs: display 0's modes (`hw.resizable.configs`) and the active
    // one. Cached before Start() so the renderer is preconfigured for every mode,
    // forwarded immediately while running, and re-applied after a snapshot load.
    virtual void SetDisplayConfigs(int config_id, int w, int h, int dpi_x, int dpi_y) = 0;
    virtual void SetDisplayActiveConfig(int config_id) = 0;
    virtual bool GetDisplayConfig(int config_id, int* w, int* h, int* dpi_x,
                                  int* dpi_y) const = 0;
    // -1 until SetDisplayActiveConfig() was called.
    virtual int GetDisplayActiveConfig() const = 0;
    // Host video decoding (goldfish_address_space kMedia subdevice): uploads an
    // 8-bit planar I420 frame (Y of `width * height` bytes, then U and V of
    // `(width / 2) * (height / 2)` bytes each, the YV21 layout gfxstream
    // reads for FRAMEWORK_FORMAT_YUV_420_888) into the
    // gfxstream ColorBuffer `handle`; gfxstream converts it to the buffer's
    // RGBA texture on the host using `aspects`.
    // Must never be called while holding the QEMU BQL: gfxstream's
    // `update_color_buffer_from_framework_format` (`FrameBuffer::updateColorBuffer`)
    // acquires `FrameBuffer::Impl::m_lock`, whereas gfxstream render threads
    // acquire `m_lock` (and `VkEmulation::mMutex`) before the BQL.
    // FAILED_PRECONDITION while the renderer is not running (before Start(),
    // quiesced for a snapshot, or during a snapshot pre-load), INVALID_ARGUMENT
    // when `size` does not match the dimensions or `handle` is 0.
    virtual absl::Status UploadYuv420Frame(uint32_t handle, uint32_t width, uint32_t height,
                                           const uint8_t* i420, size_t size,
                                           const YuvColorAspects& aspects) = 0;
    virtual absl::StatusOr<uint32_t> CreateOpenglesPipe(OpenglesReadCallback on_host_data,
                                                        OpenglesWritableCallback on_writable) = 0;
    // Snapshot load: re-attaches the pipe's callbacks to a saved `id`. The
    // pipe device loads before `Load()` recreates the render channel, so the
    // callbacks are staged until then; `Load()` fails if any stay unmatched.
    virtual absl::Status RestoreOpenglesPipe(uint32_t id, OpenglesReadCallback on_host_data,
                                             OpenglesWritableCallback on_writable) = 0;
    // Never blocks. Returns UNAVAILABLE when the render channel cannot accept
    // `size` bytes right now; the caller must retry after `on_writable` fires.
    virtual absl::Status WriteOpenglesPipe(uint32_t id, const uint8_t* data, size_t size) = 0;
    virtual void CloseOpenglesPipe(uint32_t id) = 0;
};

IGoldfishGpu& GetGoldfishGpu();

using RenderLibFactory = std::function<std::unique_ptr<gfxstream::RenderLib>()>;
void SetRenderLibFactoryForTesting(RenderLibFactory factory);
// Blocks until every DestroyProcessContext() cleanup queued so far has run.
void WaitForProcessCleanupsForTesting();
// Blocks until every runtime CloseAsg() consumer destroy queued so far has run.
void WaitForAsgDestroysForTesting();

}  // namespace goldfish::legacy
