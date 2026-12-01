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

#include "goldfish/legacy/goldfish_gpu/goldfish_gpu.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <ios>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#endif

#include "absl/base/no_destructor.h"
#include "absl/base/thread_annotations.h"
#include "absl/log/log.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "absl/synchronization/mutex.h"

#include "android/base/system.h"
#include "android/status/status_macros.h"
#include "gfxstream/host/features.h"
#include "goldfish/async/event_loop.h"
#include "goldfish/async/libuv_event_loop.h"
#include "goldfish/async/threaded_event_loop.h"
#include "goldfish/legacy/goldfish_gpu/goldfish_gpu_c_api.h"
#include "goldfish/legacy/goldfish_gpu/renderer/gfxstream_library_loader.h"
#include "goldfish/legacy/goldfish_gpu/renderer/render_lib_bridge.h"
#include "goldfish/legacy/goldfish_gpu/renderer/renderer_config.h"
#include "goldfish/legacy/goldfish_gpu/snapshot/gpu_snapshot_codec.h"
#include "goldfish/legacy/goldfish_gpu/snapshot/gpu_snapshot_files.h"
#include "goldfish/legacy/goldfish_gpu/snapshot/posted_frame_cache.h"
#include "goldfish/legacy/goldfish_gpu/snapshot/snapshot_phase_tracker.h"
#include "goldfish/legacy/goldfish_gpu/snapshot/snapshot_streams.h"
#include "goldfish/legacy/goldfish_gpu/transport/asg_blob_table.h"
#include "goldfish/legacy/goldfish_gpu/transport/opengles_pipe_table.h"
#include "goldfish/legacy/goldfish_gpu/verify/goldfish_gpu_verifier.h"
#include "render-utils/RenderLib.h"
#include "render-utils/Renderer.h"
#include "render-utils/renderer_enums.h"
#include "render-utils/snapshot_operations.h"
#include "render-utils/sync_device.h"
#include "render-utils/virtio_gpu_ops.h"

// The process-wide GoldfishGpu: the IGoldfishGpu facade that the legacy
// goldfish_pipe / goldfish_sync / goldfish_address_space devices and the QEMU
// VMState shim (goldfish_gpu_c_api.cc) talk to. It owns the gfxstream
// RenderLib/Renderer and sequences the snapshot steps documented in
// goldfish_gpu_c_api.h; everything else is delegated:
//
//   GfxstreamLibraryLoader  finds and dlopens libgfxstream_backend
//   renderer_config.h       ANDROID_EMU_RENDERER / feature-set / verify-mode parsing
//   RenderLibBridge         the C function-pointer tables gfxstream calls back through
//   AsgBlobTable            Address Space Graphics blobs and their consumers
//   OpenglesPipeTable       "pipe:opengles" render channels and reader threads
//   PostedFrameCache        the last posted frame (saved, replayed after a load)
//   SnapshotPhaseTracker    kRunning / kQuiesced / kSaved / kPreLoaded
//   gpu_snapshot_codec.h    the VMState meta blob format
//   GpuSnapshotFiles        gfxstream_render.bin / gfxstream_textures.bin on disk
//   goldfish_gpu_verifier.h invariant checks over read-only views of the above
//
// Locking: `mu_` guards only the facade's own fields (renderer, config,
// callbacks, phase, cleanup event loops) and is never held while a component or
// the renderer is called, except for the non-blocking AsgBlobTable::Close(),
// AsgConsumerEntry::MarkExitingAndHasConsumer(), and EventLoop::Post() in
// CloseAsg()/DestroyProcessContext(), which must be atomic with the
// phase/renderer check. Each table has its own mutex; none of them calls back
// into the facade.

namespace goldfish::legacy {
namespace {

// Arguments of AndroidVirtioGpuOps::update_color_buffer_from_framework_format
// for an I420 upload: gfxstream's FrameworkFormat::FRAMEWORK_FORMAT_YUV_420_888
// (host/common/include/gfxstream/host/framework_formats.h), GL_RGBA and
// GL_UNSIGNED_BYTE. Mirrors the legacy MediaHostRenderer::renderToHostColorBuffer.
constexpr uint32_t kFrameworkFormatYuv420888 = 2;
constexpr uint32_t kGlRgba = 0x1908;
constexpr uint32_t kGlUnsignedByte = 0x1401;
// Largest frame edge UploadYuv420Frame() accepts; keeps the frame size far
// from overflowing and rejects garbage dimensions from a guest.
constexpr uint32_t kMaxYuvFrameDimension = 16384;

// YuvColorAspects values (see goldfish_gpu.h).
constexpr uint32_t kPrimariesBt709 = 1;
constexpr uint32_t kPrimariesBt601 = 4;
constexpr uint32_t kPrimariesBt2020 = 6;
constexpr uint32_t kRangeFull = 1;
constexpr uint32_t kRangeLimited = 2;

// gfxstream's update_color_buffer_from_framework_format drops the color
// aspects it is handed and always converts YUV to RGB as limited-range
// BT.601. Frames in any other encoding are therefore re-encoded as
// limited-range BT.601 here, so that fixed conversion yields the right RGB.
bool NeedsBt601LimitedConversion(const YuvColorAspects& aspects) {
    const bool bt601 =
            aspects.primaries != kPrimariesBt709 && aspects.primaries != kPrimariesBt2020;
    return !bt601 || aspects.range == kRangeFull;
}

// Rewrites an I420 frame (planar Y, U, V; chroma planes width / 2 x height / 2,
// floored) from the encoding in `aspects` to limited-range BT.601. The
// transform is affine in (Y, U, V): chroma never depends on luma, and luma
// depends on chroma only when the matrix coefficients differ.
std::vector<uint8_t> ConvertI420ToBt601Limited(const uint8_t* i420, uint32_t width, uint32_t height,
                                               const YuvColorAspects& aspects) {
    double kr = 0.299;
    double kb = 0.114;
    if (aspects.primaries == kPrimariesBt709) {
        kr = 0.2126;
        kb = 0.0722;
    } else if (aspects.primaries == kPrimariesBt2020) {
        kr = 0.2627;
        kb = 0.0593;
    }
    const double kg = 1.0 - kr - kb;
    const bool full = aspects.range == kRangeFull;
    const double y_scale = full ? 255.0 : 219.0;
    const double c_scale = full ? 255.0 : 224.0;
    const double y_offset = full ? 0.0 : 16.0;

    // Source (cb, cr) to R - y, G - y, B - y.
    const double r_cr = 2.0 * (1.0 - kr);
    const double b_cb = 2.0 * (1.0 - kb);
    const double g_cb = -kb * b_cb / kg;
    const double g_cr = -kr * r_cr / kg;
    // BT.601 luma and chroma of those differences.
    constexpr double kKr601 = 0.299;
    constexpr double kKb601 = 0.114;
    constexpr double kKg601 = 1.0 - kKr601 - kKb601;
    const double y_cb = kKg601 * g_cb + kKb601 * b_cb;
    const double y_cr = kKr601 * r_cr + kKg601 * g_cr;
    const double cb_cb = (b_cb - y_cb) / (2.0 * (1.0 - kKb601));
    const double cb_cr = -y_cr / (2.0 * (1.0 - kKb601));
    const double cr_cb = -y_cb / (2.0 * (1.0 - kKr601));
    const double cr_cr = (r_cr - y_cr) / (2.0 * (1.0 - kKr601));

    constexpr int kShift = 14;
    constexpr double kOne = static_cast<double>(1 << kShift);
    const auto fixed = [](double v) { return static_cast<int32_t>(std::lround(v * kOne)); };
    const int32_t yy = fixed(219.0 / y_scale);
    const int32_t yu = fixed(219.0 * y_cb / c_scale);
    const int32_t yv = fixed(219.0 * y_cr / c_scale);
    const int32_t uu = fixed(224.0 * cb_cb / c_scale);
    const int32_t uv = fixed(224.0 * cb_cr / c_scale);
    const int32_t vu = fixed(224.0 * cr_cb / c_scale);
    const int32_t vv = fixed(224.0 * cr_cr / c_scale);
    const int32_t y_bias = fixed(16.0 - 219.0 * y_offset / y_scale) + (1 << (kShift - 1));
    const int32_t c_bias = (128 << kShift) + (1 << (kShift - 1));
    const auto clamp8 = [](int32_t v) {
        return static_cast<uint8_t>(std::clamp(v >> kShift, 0, 255));
    };

    const size_t luma_size = static_cast<size_t>(width) * height;
    const uint32_t chroma_w = width / 2;
    const uint32_t chroma_h = height / 2;
    const size_t chroma_size = static_cast<size_t>(chroma_w) * chroma_h;
    std::vector<uint8_t> out(luma_size + 2 * chroma_size);
    const uint8_t* src_u = i420 + luma_size;
    const uint8_t* src_v = src_u + chroma_size;

    for (uint32_t row = 0; row < height; ++row) {
        const uint8_t* src_y = i420 + static_cast<size_t>(row) * width;
        uint8_t* dst_y = out.data() + static_cast<size_t>(row) * width;
        // The last row / column of an odd-sized frame reuses the nearest chroma sample.
        const bool has_chroma = chroma_size != 0;
        const size_t chroma_row =
                has_chroma ? static_cast<size_t>(std::min(row / 2, chroma_h - 1)) * chroma_w : 0;
        for (uint32_t col = 0; col < width; ++col) {
            int32_t v = yy * src_y[col] + y_bias;
            if (has_chroma) {
                const size_t c = chroma_row + std::min(col / 2, chroma_w - 1);
                v += yu * (src_u[c] - 128) + yv * (src_v[c] - 128);
            }
            dst_y[col] = clamp8(v);
        }
    }
    uint8_t* dst_u = out.data() + luma_size;
    uint8_t* dst_v = dst_u + chroma_size;
    for (size_t i = 0; i < chroma_size; ++i) {
        const int32_t u = src_u[i] - 128;
        const int32_t v = src_v[i] - 128;
        dst_u[i] = clamp8(uu * u + uv * v + c_bias);
        dst_v[i] = clamp8(vu * u + vv * v + c_bias);
    }
    return out;
}

class GoldfishGpu final : public IGoldfishGpu, public HostCallbacks {
  public:
    static GoldfishGpu& Instance();

    GoldfishGpu() : asgs_([this](uint64_t gpa) { return ResolveDmaHostAddr(gpa); }) {
        RenderLibBridge::Install(this);
    }

    void SetRenderLibFactory(RenderLibFactory factory) ABSL_LOCKS_EXCLUDED(mu_) {
        absl::MutexLock lock(&mu_);
        render_lib_factory_ = std::move(factory);
    }

    void SetVerifyMode(GoldfishGpuVerifyMode mode) ABSL_LOCKS_EXCLUDED(mu_) override {
        absl::MutexLock lock(&mu_);
        config_.verify_mode = mode;
    }

    GoldfishGpuVerifyMode GetVerifyMode() const ABSL_LOCKS_EXCLUDED(mu_) override {
        absl::MutexLock lock(&mu_);
        return config_.verify_mode;
    }

    absl::Status VerifySteadyState() ABSL_LOCKS_EXCLUDED(mu_) override {
        return VerifyState(VerifyPhase::kSteady);
    }

    absl::Status Start(GoldfishGpuConfig config) ABSL_LOCKS_EXCLUDED(mu_) override {
        if (config.width == 0 || config.height == 0 || config.width > kGpuSnapshotMaxFrameDim ||
            config.height > kGpuSnapshotMaxFrameDim) {
            return absl::InvalidArgumentError(absl::StrCat(
                    "GoldfishGpu::Start requires primary dimensions in 1..",
                    kGpuSnapshotMaxFrameDim, " (got ", config.width, "x", config.height, ")"));
        }
        if ((config.secondary_width == 0) != (config.secondary_height == 0) ||
            config.secondary_width > kGpuSnapshotMaxFrameDim ||
            config.secondary_height > kGpuSnapshotMaxFrameDim) {
            return absl::InvalidArgumentError(
                    absl::StrCat("GoldfishGpu::Start requires secondary dimensions to be both 0 or "
                                 "in 1..",
                                 kGpuSnapshotMaxFrameDim, " (got ", config.secondary_width, "x",
                                 config.secondary_height, ")"));
        }
        if (config.guest_api_level == 0) {
            return absl::InvalidArgumentError(
                    "GoldfishGpu::Start requires a non-zero guest_api_level (the AVD's Android "
                    "API level)");
        }
        config.verify_mode = ParseVerifyMode(
                android::base::System::Get()->EnvGet("ANDROID_EMU_GOLDFISH_GPU_VERIFY"),
                config.verify_mode);

        StopImpl(/*destroy_renderer=*/true, /*clear_display_configs=*/false);

        gfxstream::host::FeatureSet features;
        const bool egl_on_egl = android::base::System::Get()->EnvGet("ANDROID_EGL_ON_EGL") == "1";
        RETURN_IF_ERROR(BuildFeatureSet(config.renderer_features, egl_on_egl, &features,
                                        config.guest_api_level));

        android::base::System* system = android::base::System::Get();
        system->EnvSet("ANDROID_EMU_HEADLESS", "1");
        const SelectedRenderer selected_renderer =
                ParseRendererBackend(system->EnvGet("ANDROID_EMU_RENDERER"));

        RenderLibFactory factory;
        {
            absl::MutexLock lock(&mu_);
            factory = render_lib_factory_;
        }

        gfxstream::RenderLibPtr render_lib;
        if (factory) {
            render_lib = factory();
            if (!render_lib) {
                return absl::InternalError("RenderLibFactory returned nullptr");
            }
        } else {
            ApplyRendererEnvDefaults(system, selected_renderer);
            absl::StatusOr<gfxstream::RenderLibPtr> loaded =
                    library_loader_.Load(system->EnvGet("ANDROID_EMULATOR_LIBRARY_DIR"));
            if (!loaded.ok()) {
                return loaded.status();
            }
            render_lib = *std::move(loaded);
        }

        const bool has_secondary = config.secondary_width != 0 && config.secondary_height != 0;
        RenderLibBridge::Configure(render_lib.get(), config.guest_api_level, selected_renderer,
                                   config.secondary_width, config.secondary_height);

        gfxstream::RendererPtr renderer = render_lib->initRenderer(
                static_cast<int>(config.width), static_cast<int>(config.height), features,
                /*useSubWindow=*/false);
        if (!renderer) {
            return absl::InternalError(absl::StrCat(
                    "gfxstream RenderLib::initRenderer(", config.width, "x", config.height,
                    ", features='", config.renderer_features, "') failed"));
        }

        bool need_asg_loop = false;
        bool need_proc_loop = false;
        {
            absl::MutexLock lock(&mu_);
            need_asg_loop = (asg_destroy_loop_ == nullptr);
            need_proc_loop = (process_cleanup_loop_ == nullptr);
        }
        std::unique_ptr<goldfish::async::ThreadedEventLoop> new_asg_loop;
        if (need_asg_loop) {
            new_asg_loop = goldfish::async::ThreadedEventLoop::Create(
                    goldfish::async::LibuvEventLoop::Create("gpu_asg_destroy"));
            if (!new_asg_loop) {
                return absl::InternalError("Failed to start GoldfishGpu ASG destroy event loop");
            }
        }
        std::unique_ptr<goldfish::async::ThreadedEventLoop> new_proc_loop;
        if (need_proc_loop) {
            new_proc_loop = goldfish::async::ThreadedEventLoop::Create(
                    goldfish::async::LibuvEventLoop::Create("gpu_proc_clean"));
            if (!new_proc_loop) {
                return absl::InternalError(
                        "Failed to start GoldfishGpu process cleanup event loop");
            }
        }

        std::map<int, DisplayConfigEntry> display_configs;
        int active_display_config = -1;
        {
            absl::MutexLock lock(&mu_);
            if (!asg_destroy_loop_) {
                asg_destroy_loop_ = std::move(new_asg_loop);
            }
            if (!process_cleanup_loop_) {
                process_cleanup_loop_ = std::move(new_proc_loop);
            }
            config_ = std::move(config);
            render_lib_ = std::move(render_lib);
            renderer_ = renderer;
            on_last_color_buffer_ref_ = render_lib_->getOnLastColorBufferRef();
            post_source_.read_pixels = renderer_->asyncReadbackSupported()
                                               ? renderer_->getReadPixelsCallback()
                                               : nullptr;
            post_source_.before_readback = GlFlushBeforeReadback();
            post_source_.on_post = config_.on_post;
            secondary_post_source_ = post_source_;
            secondary_post_source_.on_post = config_.secondary_on_post;
            flush_read_pixels_ = renderer_->getFlushReadPixelPipeline();
            frame_cache_.Clear();
            secondary_frame_cache_.Clear();
            last_posted_display_id_.store(0, std::memory_order_relaxed);
            color_buffers_.clear();
            next_puid_.store(1, std::memory_order_relaxed);
            next_timeline_id_.store(1, std::memory_order_relaxed);
            display_configs = display_configs_;
            active_display_config = active_display_config_;
        }

        ApplyDisplayConfigs(renderer.get(), display_configs, active_display_config);
        renderer->setPostCallback(&GoldfishGpu::OnPostCallback, this,
                                  /*useBgraReadback=*/true, /*displayId=*/0);
        if (has_secondary) {
            renderer->setPostCallback(&GoldfishGpu::OnPostCallback, this,
                                      /*useBgraReadback=*/true,
                                      /*displayId=*/RenderLibBridge::kExternalFoldableDisplayId);
        }
        return VerifyState(VerifyPhase::kSteady);
    }

    void Stop() ABSL_LOCKS_EXCLUDED(mu_) override {
        StopImpl(/*destroy_renderer=*/true, /*clear_display_configs=*/true);
    }

    void StopForProcessExit() ABSL_LOCKS_EXCLUDED(mu_) override {
        StopImpl(/*destroy_renderer=*/false, /*clear_display_configs=*/false);
    }

    // `destroy_renderer == false` stops every render thread but intentionally
    // leaks the Renderer and RenderLib: their destructors run
    // FrameBuffer::finalize(), which destroys every EGL context from the
    // calling thread and asserts (EglContext::~EglContext) at QEMU exit, when
    // the display is already being torn down. virtio-gpu-gfxstream never
    // finalizes the renderer at exit either.
    void StopImpl(bool destroy_renderer, bool clear_display_configs) ABSL_LOCKS_EXCLUDED(mu_) {
        gfxstream::ITextureLoaderPtr old_texture_loader;
        // Same order as in Start(): the Renderer is destroyed before the
        // RenderLib it came from when they go out of scope below.
        gfxstream::RenderLibPtr render_lib;
        gfxstream::RendererPtr renderer;
        bool quiesced = false;
        bool had_secondary = false;
        const std::vector<std::shared_ptr<AsgConsumerEntry>> asgs = asgs_.Reset();
        {
            absl::MutexLock lock(&mu_);
            old_texture_loader = std::move(active_texture_loader_);
            quiesced = phase_.IsQuiescedForSave();
            phase_.Reset();
            resuming_count_ = 0;
            had_secondary = HasSecondaryDisplayLocked();
            renderer = std::move(renderer_);
            render_lib = std::move(render_lib_);
            on_last_color_buffer_ref_ = nullptr;
            post_source_ = PostedFrameCache::Source{};
            secondary_post_source_ = PostedFrameCache::Source{};
            flush_read_pixels_ = nullptr;
            frame_cache_.Clear();
            secondary_frame_cache_.Clear();
            last_posted_display_id_.store(0, std::memory_order_relaxed);
            color_buffers_.clear();
            next_puid_.store(1, std::memory_order_relaxed);
            next_timeline_id_.store(1, std::memory_order_relaxed);
            if (clear_display_configs) {
                display_configs_.clear();
                active_display_config_ = -1;
            }
        }

        pipes_.Reset();

        if (old_texture_loader) {
            old_texture_loader->interrupt();
            old_texture_loader->join();
            old_texture_loader.reset();
        }

        if (renderer) {
            if (had_secondary) {
                renderer->setPostCallback(
                        nullptr, nullptr, /*useBgraReadback=*/false,
                        /*displayId=*/RenderLibBridge::kExternalFoldableDisplayId);
            }
            renderer->setPostCallback(nullptr, nullptr, /*useBgraReadback=*/false, /*displayId=*/0);
            // A render thread paused by Quiesce() (e.g. the VM was stopped
            // with RUN_STATE_SHUTDOWN and no exit snapshot was saved) parks in
            // gfxstream's doSnapshotOp() until it is resumed, and
            // addressSpaceGraphicsConsumerDestroy()/stop() wait for it to finish.
            UnparkRenderThreadsIfQuiesced(renderer, quiesced);
            AsgBlobTable::DestroyConsumers(renderer.get(), asgs);
            // Runtime CloseAsg() calls popped their entries before Reset() and
            // posted them to asg_destroy_loop_; flush them before shutting down
            // the renderer so addressSpaceGraphicsConsumerDestroy() never runs
            // after renderer->stop().
            FlushAsgDestroyLoop();
            renderer->stop(/*wait=*/true);
            // The render threads are gone, so pending process cleanups can no
            // longer block on them; finish them before the renderer goes away.
            FlushProcessCleanupLoop();
        }

        if (!destroy_renderer) {
            // Process exit (see the comment above): destroying the Renderer
            // would run FrameBuffer::finalize() and assert, so park both in
            // never-destroyed statics and let the OS reclaim them.
            static absl::NoDestructor<std::vector<gfxstream::RendererPtr>> leaked_renderers;
            static absl::NoDestructor<std::vector<gfxstream::RenderLibPtr>> leaked_libs;
            if (renderer) {
                leaked_renderers->push_back(std::move(renderer));
            }
            if (render_lib) {
                leaked_libs->push_back(std::move(render_lib));
            }
        }
    }

    void FlushReadPixelPipeline() ABSL_LOCKS_EXCLUDED(mu_) override {
        gfxstream::RendererPtr renderer;
        gfxstream::Renderer::FlushReadPixelPipeline flush_fn = nullptr;
        bool has_secondary = false;
        {
            absl::MutexLock lock(&mu_);
            if (!renderer_ || !phase_.IsRunning()) {
                return;
            }
            renderer = renderer_;
            flush_fn = flush_read_pixels_;
            has_secondary = HasSecondaryDisplayLocked();
        }
        FlushDisplayPipelines(flush_fn, has_secondary);
    }

    // Pauses the renderer, the ASG consumers and the opengles reader threads.
    // Idempotent: a second call while already paused (e.g. the VM change-state
    // handler's Quiesce followed by the "goldfish_gpu_begin" section's
    // pre_save) is a no-op. `snapshot_name` is only forwarded to the PostSave()
    // that undoes a failed pause, which ignores it.
    absl::Status Quiesce(std::string_view snapshot_name) ABSL_LOCKS_EXCLUDED(mu_) override {
        bool already_quiesced = false;
        {
            absl::MutexLock lock(&mu_);
            if (!renderer_) {
                return absl::OkStatus();
            }
            already_quiesced = phase_.IsQuiescedForSave();
        }
        if (already_quiesced) {
            return VerifyState(VerifyPhase::kPostQuiesce, snapshot_name);
        }
        RETURN_IF_ERROR(VerifyState(VerifyPhase::kSteady, snapshot_name));

        gfxstream::RendererPtr renderer;
        gfxstream::ITextureLoaderPtr active_texture_loader;
        {
            absl::MutexLock lock(&mu_);
            if (!renderer_ || !phase_.Enter(SnapshotPhase::kQuiesced, {SnapshotPhase::kRunning})) {
                return absl::OkStatus();
            }
            renderer = renderer_;
            active_texture_loader = active_texture_loader_;
        }

        if (active_texture_loader) {
            active_texture_loader->join();
        }
        FlushAsgDestroyLoop();

        pipes_.PauseAll();
        asgs_.PauseAll(*renderer);
        if (!renderer->pauseAllPreSave()) {
            PostSave(snapshot_name).IgnoreError();
            return absl::InternalError("gfxstream Renderer::pauseAllPreSave failed");
        }
        // pauseAllPreSave() and addressSpaceGraphicsConsumerPreSave() only
        // signal the render threads to pause; they finish the packet they are
        // decoding first and park inside RenderThread::doSnapshotOp()
        // (SnapshotState::Finished). Wait for every ASG consumer and render
        // channel to reach that parked state and flush active ColorBuffers
        // before returning, so no GPU thread is still touching guest RAM or
        // BAR 1 when QEMU starts its RAM save pass.
        std::vector<uint8_t> wait_sink_bytes;
        BufferStream wait_sink(&wait_sink_bytes);
        asgs_.WaitAllPaused(*renderer, &wait_sink);
        pipes_.WaitAllPaused(*renderer, &wait_sink);
        if (absl::Status st = VerifyState(VerifyPhase::kPostQuiesce, snapshot_name); !st.ok()) {
            PostSave(snapshot_name).IgnoreError();
            return st;
        }
        return absl::OkStatus();
    }

    // Ensures the GPU is quiesced, writes the gfxstream render/texture streams,
    // and encodes the ASG consumers, pipes, frame and counters into the cached
    // meta blob before goldfish_address_space saves the ASG ring storage.
    absl::Status PreSave(std::string_view snapshot_name) ABSL_LOCKS_EXCLUDED(mu_) override {
        RETURN_IF_ERROR(Quiesce(snapshot_name));
        return SaveStreamsAndCacheMeta(snapshot_name);
    }

    // Returns the meta blob cached by PreSave(). Save() is a pure read: it
    // never builds the blob itself, because the gfxstream ASG consumer save
    // must run in the "goldfish_gpu_begin" section's pre_save, before
    // goldfish_address_space snapshots the ASG ring memory. Calling it in any
    // phase other than kSaved is a sequencing bug and fails the section.
    absl::StatusOr<std::vector<uint8_t>> Save(std::string_view snapshot_name)
            ABSL_LOCKS_EXCLUDED(mu_) override {
        {
            absl::MutexLock lock(&mu_);
            if (!renderer_) {
                return std::vector<uint8_t>{};
            }
            if (phase_.phase() != SnapshotPhase::kSaved) {
                return absl::FailedPreconditionError(absl::StrCat(
                        "GoldfishGpu::Save called in snapshot phase ",
                        SnapshotPhaseName(phase_.phase()), "; PreSave must run first"));
            }
        }
        RETURN_IF_ERROR(VerifyState(VerifyPhase::kPostSaveStream, snapshot_name));
        absl::MutexLock lock(&mu_);
        return phase_.CachedMeta();
    }

    // PreSave step 2: writes the gfxstream render/texture streams and encodes
    // the meta blob into the phase tracker's cache (kQuiesced -> kSaved).
    // Idempotent: a repeat call in kSaved only re-verifies.
    absl::Status SaveStreamsAndCacheMeta(std::string_view snapshot_name) ABSL_LOCKS_EXCLUDED(mu_) {
        bool already_saved = false;
        {
            absl::MutexLock lock(&mu_);
            if (!renderer_) {
                return absl::OkStatus();
            }
            already_saved = phase_.phase() == SnapshotPhase::kSaved;
        }
        if (already_saved) {
            return VerifyState(VerifyPhase::kPostSaveStream, snapshot_name);
        }
        RETURN_IF_ERROR(VerifyState(VerifyPhase::kPreSaveStream, snapshot_name));

        gfxstream::RendererPtr renderer;
        gfxstream::Renderer::FlushReadPixelPipeline flush_fn = nullptr;
        bool has_secondary = false;
        std::filesystem::path snapshot_dir;
        const uint32_t saved_next_asg_handle = asgs_.NextId();
        const uint32_t saved_next_pipe_id = pipes_.NextId();
        const uint64_t saved_next_puid = next_puid_.load(std::memory_order_relaxed);
        const uint64_t saved_next_timeline_id = next_timeline_id_.load(std::memory_order_relaxed);
        {
            absl::MutexLock lock(&mu_);
            if (!renderer_ || phase_.phase() == SnapshotPhase::kSaved) {
                return absl::OkStatus();
            }
            renderer = renderer_;
            flush_fn = flush_read_pixels_;
            has_secondary = HasSecondaryDisplayLocked();
            snapshot_dir = config_.snapshot_directory;
        }

        // Render threads are already parked by Quiesce() and the BQL is dropped:
        // drain any in-flight async PBO readbacks before snapshotting the caches.
        FlushDisplayPipelines(flush_fn, has_secondary);

        if (absl::Status st = GpuSnapshotFiles(snapshot_dir).Save(snapshot_name, renderer.get());
            !st.ok()) {
            PostSave(snapshot_name).IgnoreError();
            return st;
        }

        const std::vector<uint32_t> asg_handles = asgs_.SortedIds();
        const std::vector<uint32_t> pipe_ids = pipes_.SortedIds();
        const GpuSnapshotFrame frame = LastPostedFrameCache().Last();
        const GpuSnapshotCounters counters{.next_asg_handle = saved_next_asg_handle,
                                           .next_pipe_id = saved_next_pipe_id,
                                           .next_puid = saved_next_puid,
                                           .next_timeline_id = saved_next_timeline_id};
        absl::StatusOr<std::vector<uint8_t>> encoded = EncodeGpuSnapshot(
                asg_handles,
                [&](uint32_t handle, gfxstream::Stream* out) {
                    asgs_.SaveEntry(renderer.get(), handle, out);
                },
                pipe_ids,
                [&](uint32_t id, gfxstream::Stream* out) {
                    pipes_.SaveEntry(renderer.get(), id, out);
                },
                frame, counters);
        if (!encoded.ok()) {
            PostSave(snapshot_name).IgnoreError();
            return encoded.status();
        }
        std::vector<uint8_t> meta_bytes = *std::move(encoded);
        {
            absl::MutexLock lock(&mu_);
            phase_.Enter(SnapshotPhase::kSaved, {SnapshotPhase::kQuiesced});
            phase_.SetCachedMeta(meta_bytes);
        }
        if (absl::Status st = VerifyState(VerifyPhase::kPostSaveStream, snapshot_name); !st.ok()) {
            PostSave(snapshot_name).IgnoreError();
            return st;
        }
        return absl::OkStatus();
    }

    absl::Status PostSave(std::string_view snapshot_name) ABSL_LOCKS_EXCLUDED(mu_) override {
        ResumeAfterSnapshot();
        return VerifyState(VerifyPhase::kPostSave, snapshot_name);
    }

    void OnSnapshotOperationFinished() ABSL_LOCKS_EXCLUDED(mu_) override {
        gfxstream::RendererPtr renderer;
        {
            absl::MutexLock lock(&mu_);
            if (phase_.IsRunning()) {
                return;
            }
            LOG(WARNING) << "goldfish_gpu: snapshot operation finished without "
                         << (phase_.IsPreLoaded() ? "PostLoad" : "PostSave")
                         << " (an earlier VMState section failed); resuming the renderer";
            // Check and reset under one lock hold: this is reachable from both
            // the VM change-state handler and the snapshot-progress bottom
            // half, and exactly one of them must perform the resume.
            phase_.Reset();
            if (renderer_) {
                ++resuming_count_;
                renderer = renderer_;
            }
        }
        ResumeRendererAndTables(renderer);
    }

    // Shared by PostSave() and OnSnapshotOperationFinished(): clears the
    // snapshot-in-progress flags, resumes the renderer and the ASG consumers,
    // and un-pauses the pipe channels (restarting their reader threads when a
    // Load() created them without one).
    void ResumeAfterSnapshot() ABSL_LOCKS_EXCLUDED(mu_) {
        gfxstream::RendererPtr renderer;
        {
            absl::MutexLock lock(&mu_);
            phase_.Reset();
            DropPendingColorBuffersLocked();
            if (renderer_) {
                ++resuming_count_;
                renderer = renderer_;
            }
        }
        ResumeRendererAndTables(renderer);
    }

    // The resume proper, after the phase tracker was reset and (when a renderer
    // exists) `resuming_count_` incremented under `mu_`. Keeps CloseAsg() in
    // retire mode until ResumeAll() finishes so `asg_destroy_loop_` cannot
    // destroy a consumer concurrently with addressSpaceGraphicsConsumerPostSave().
    void ResumeRendererAndTables(const gfxstream::RendererPtr& renderer) ABSL_LOCKS_EXCLUDED(mu_) {
        if (!renderer) {
            asgs_.DrainRetired(nullptr);
            return;
        }
        renderer->resumeAll();
        asgs_.ResumeAll(*renderer);
        {
            absl::MutexLock lock(&mu_);
            if (resuming_count_ > 0) {
                --resuming_count_;
            }
        }
        // Blobs retired by CloseAsg() while the GPU was quiesced or resuming:
        // their render threads are unparked now, so they can be torn down.
        asgs_.DrainRetired(renderer.get());
        pipes_.ResumeAll();
    }

    absl::Status PreLoad(std::string_view snapshot_name) ABSL_LOCKS_EXCLUDED(mu_) override {
        bool already_pre_loaded = false;
        {
            absl::MutexLock lock(&mu_);
            if (!renderer_) {
                return absl::OkStatus();
            }
            already_pre_loaded = phase_.IsPreLoaded();
        }
        if (already_pre_loaded) {
            return VerifyState(VerifyPhase::kPreLoad, snapshot_name);
        }

        gfxstream::ITextureLoaderPtr old_texture_loader;
        gfxstream::RendererPtr renderer;
        bool quiesced = false;
        {
            absl::MutexLock lock(&mu_);
            if (!renderer_) {
                return absl::OkStatus();
            }
            quiesced = phase_.IsQuiescedForSave();
            if (!phase_.Enter(SnapshotPhase::kPreLoaded,
                              {SnapshotPhase::kRunning, SnapshotPhase::kQuiesced,
                               SnapshotPhase::kSaved})) {
                return absl::OkStatus();
            }
            color_buffers_.clear();
            frame_cache_.Clear();
            secondary_frame_cache_.Clear();
            last_posted_display_id_.store(0, std::memory_order_relaxed);
            old_texture_loader = std::move(active_texture_loader_);
            renderer = renderer_;
        }

        if (old_texture_loader) {
            old_texture_loader->interrupt();
            old_texture_loader->join();
            old_texture_loader.reset();
        }

        pipes_.StopAll();
        asgs_.MarkAllExiting();
        // The VM change-state handler quiesces the GPU (Quiesce) when the VM
        // stops for RUN_STATE_RESTORE_VM, before this runs from the
        // "goldfish_gpu_begin" section's pre_load. Paused render threads park
        // in gfxstream's doSnapshotOp() and only leave it through resume(), while
        // addressSpaceGraphicsConsumerDestroy() and preLoad() (cleanupRenderThreads)
        // wait for them to finish: unpark them first. Pausing drained the ASG
        // rings and render channels, and `exiting` is already set, so the threads
        // exit without decoding anything.
        UnparkRenderThreadsIfQuiesced(renderer, quiesced);

        // Includes the blobs qemu_system_reset() retired through the RCU-deferred
        // CloseAsg() while the GPU was quiesced.
        asgs_.StopAll(renderer.get());
        FlushAsgDestroyLoop();

        renderer->preLoad();
        FlushProcessCleanupLoop();
        if (absl::Status st = VerifyState(VerifyPhase::kPreLoad, snapshot_name); !st.ok()) {
            ResumeAfterSnapshot();
            return st;
        }
        return absl::OkStatus();
    }

    // Resumes every render thread that Quiesce() paused (render channels and ASG
    // consumers) so that it can be torn down. No-op unless `quiesced`.
    static void UnparkRenderThreadsIfQuiesced(const gfxstream::RendererPtr& renderer,
                                              bool quiesced) {
        if (quiesced && renderer) {
            renderer->resumeAll();
        }
    }

    absl::Status Load(std::string_view snapshot_name, const uint8_t* meta_data, size_t meta_size)
            ABSL_LOCKS_EXCLUDED(mu_) override {
        absl::Status st = LoadImpl(snapshot_name, meta_data, meta_size);
        if (!st.ok()) {
            // PreLoad() paused the renderer, the ASG consumers and the pipe
            // channels; PostLoad() will not run after a failed section, and
            // OnSnapshotOperationFinished() only acts while the phase is kPreLoaded
            // still set, so resume (and clear the flags) here.
            ResumeAfterSnapshot();
        }
        return st;
    }

    absl::Status LoadImpl(std::string_view snapshot_name, const uint8_t* meta_data,
                          size_t meta_size) ABSL_LOCKS_EXCLUDED(mu_) {
        gfxstream::RendererPtr renderer;
        std::filesystem::path snapshot_dir;
        {
            absl::MutexLock lock(&mu_);
            if (!renderer_) {
                return absl::OkStatus();
            }
            renderer = renderer_;
            snapshot_dir = config_.snapshot_directory;
        }
        RETURN_IF_ERROR(VerifyState(VerifyPhase::kPreLoad, snapshot_name));

        const GpuSnapshotFiles files(snapshot_dir);
        const bool has_meta = meta_data != nullptr && meta_size != 0;
        if (has_meta && !files.IsOnDisk(snapshot_name)) {
            // Save() in in-memory mode only drives Renderer::save() for its
            // bookkeeping and discards the stream, so there is nothing to
            // Renderer::load() here; recreating ASG consumers and render
            // channels against an unrestored renderer would reference GL
            // state that does not exist. Refuse instead of guessing.
            return absl::FailedPreconditionError(
                    absl::StrCat("GoldfishGpu snapshot '", snapshot_name, "' carries ", meta_size,
                                 " bytes of GPU state but no renderer state is on disk (",
                                 snapshot_dir.empty() ? "no snapshot directory configured"
                                                      : "snapshot has no name",
                                 "); the renderer cannot be restored"));
        }
        // Must precede files.Load(): gfxstream's FrameBuffer::onLoad() recreates
        // every saved display through the display ops table, so stale guest
        // displays from the pre-load session are dropped first.
        RenderLibBridge::ResetSecondaryDisplays();
        absl::StatusOr<gfxstream::ITextureLoaderPtr> texture_loader =
                files.Load(snapshot_name, renderer.get());
        if (!texture_loader.ok()) {
            return texture_loader.status();
        }
        if (*texture_loader) {
            absl::MutexLock lock(&mu_);
            active_texture_loader_ = *std::move(texture_loader);
        }

        if (!has_meta) {
            RETURN_IF_ERROR(pipes_.VerifyNoPendingRestores());
            {
                absl::MutexLock lock(&mu_);
                ActivatePendingColorBuffersLocked();
            }
            return VerifyState(VerifyPhase::kPostLoadStream, snapshot_name);
        }
        absl::StatusOr<GpuSnapshotTail> tail = DecodeGpuSnapshot(
                meta_data, meta_size,
                [&](uint32_t handle, gfxstream::Stream* in) {
                    return asgs_.LoadEntry(renderer.get(), handle, in);
                },
                [&](uint32_t id, gfxstream::Stream* in) {
                    return pipes_.LoadEntry(renderer.get(), id, in);
                });
        if (!tail.ok()) {
            return tail.status();
        }
        RETURN_IF_ERROR(pipes_.VerifyNoPendingRestores());
        uint32_t sec_w = 0;
        uint32_t sec_h = 0;
        uint32_t pri_w = 0;
        uint32_t pri_h = 0;
        {
            absl::MutexLock lock(&mu_);
            ActivatePendingColorBuffersLocked();
            pri_w = config_.width;
            pri_h = config_.height;
            sec_w = config_.secondary_width;
            sec_h = config_.secondary_height;
        }
        asgs_.RaiseNextId(tail->counters.next_asg_handle);
        pipes_.RaiseNextId(tail->counters.next_pipe_id);
        frame_cache_.Clear();
        secondary_frame_cache_.Clear();
        const bool restore_to_secondary = sec_w != 0 && sec_h != 0 && tail->frame.width == sec_w &&
                                          tail->frame.height == sec_h &&
                                          (pri_w != sec_w || pri_h != sec_h);
        if (restore_to_secondary) {
            secondary_frame_cache_.Set(std::move(tail->frame));
            last_posted_display_id_.store(RenderLibBridge::kExternalFoldableDisplayId,
                                          std::memory_order_relaxed);
        } else {
            frame_cache_.Set(std::move(tail->frame));
            last_posted_display_id_.store(0, std::memory_order_relaxed);
        }
        RaiseAtomicTo(&next_puid_, tail->counters.next_puid);
        RaiseAtomicTo(&next_timeline_id_, tail->counters.next_timeline_id);
        return VerifyState(VerifyPhase::kPostLoadStream, snapshot_name);
    }

    static void RaiseAtomicTo(std::atomic<uint64_t>* counter, uint64_t value) {
        uint64_t cur = counter->load(std::memory_order_relaxed);
        while (cur < value &&
               !counter->compare_exchange_weak(cur, value, std::memory_order_relaxed)) {
        }
    }

    absl::Status PostLoad(std::string_view snapshot_name) ABSL_LOCKS_EXCLUDED(mu_) override {
        gfxstream::RendererPtr renderer;
        GoldfishPostCallback on_post;
        GoldfishPostCallback secondary_on_post;
        std::map<int, DisplayConfigEntry> display_configs;
        int active_display_config = -1;
        {
            absl::MutexLock lock(&mu_);
            phase_.Enter(SnapshotPhase::kRunning, {SnapshotPhase::kPreLoaded});
            if (renderer_) {
                ++resuming_count_;
                renderer = renderer_;
                on_post = config_.on_post;
                secondary_on_post = config_.secondary_on_post;
                display_configs = display_configs_;
                active_display_config = active_display_config_;
            }
        }
        if (!renderer) {
            asgs_.DrainRetired(nullptr);
            return absl::OkStatus();
        }

        asgs_.ReloadRingConfigs(*renderer);
        renderer->postLoad();
        ApplyDisplayConfigs(renderer.get(), display_configs, active_display_config);
        renderer->resumeAll();
        {
            absl::MutexLock lock(&mu_);
            if (resuming_count_ > 0) {
                --resuming_count_;
            }
        }
        // Blobs retired by CloseAsg() between Load() and here (including while
        // ReloadRingConfigs() / resumeAll() were running) are unparked now and
        // can be torn down safely.
        asgs_.DrainRetired(renderer.get());
        pipes_.ResumeAll();

        frame_cache_.Replay(on_post);
        secondary_frame_cache_.Replay(secondary_on_post);
        return VerifyState(VerifyPhase::kPostLoad, snapshot_name);
    }

    void SetMemoryMappingCallbacks(MapUserMemoryCallback map_cb, UnmapUserMemoryCallback unmap_cb,
                                   ResolveDmaHostAddrCallback resolve_dma_cb)
            ABSL_LOCKS_EXCLUDED(mu_) override {
        absl::MutexLock lock(&mu_);
        map_user_memory_cb_ = std::move(map_cb);
        unmap_user_memory_cb_ = std::move(unmap_cb);
        resolve_dma_cb_ = std::move(resolve_dma_cb);
    }

    void SetBar1AccessCallbacks(IsBar1MappingValidCallback is_valid_cb,
                                WriteBar1MappingCallback write_cb)
            ABSL_LOCKS_EXCLUDED(mu_) override {
        absl::MutexLock lock(&mu_);
        is_bar1_mapping_valid_cb_ = std::move(is_valid_cb);
        write_bar1_mapping_cb_ = std::move(write_cb);
    }

    bool HasBar1Access() const ABSL_LOCKS_EXCLUDED(mu_) override {
        absl::MutexLock lock(&mu_);
        return static_cast<bool>(is_bar1_mapping_valid_cb_) &&
               static_cast<bool>(write_bar1_mapping_cb_);
    }

    bool IsBar1MappingValid(uint64_t bar_offset, uint64_t size) const
            ABSL_LOCKS_EXCLUDED(mu_) override {
        IsBar1MappingValidCallback cb;
        {
            absl::MutexLock lock(&mu_);
            cb = is_bar1_mapping_valid_cb_;
        }
        return cb ? cb(bar_offset, size) : false;
    }

    bool WriteBar1Mapping(uint64_t bar_offset, const void* src, size_t size)
            ABSL_LOCKS_EXCLUDED(mu_) override {
        WriteBar1MappingCallback cb;
        {
            absl::MutexLock lock(&mu_);
            cb = write_bar1_mapping_cb_;
        }
        return cb ? cb(bar_offset, src, size) : false;
    }

    absl::StatusOr<AsgBlob> CreateAsgBlob(uint64_t size) override { return asgs_.Create(size); }

    absl::StatusOr<AsgBlob> RestoreAsgBlob(uint32_t context_handle, uint64_t size) override {
        return asgs_.Restore(context_handle, size);
    }

    absl::Status StartAsg(const AsgBlob& blob) ABSL_LOCKS_EXCLUDED(mu_) override {
        gfxstream::RendererPtr renderer = GetRenderer();
        return asgs_.Start(renderer.get(), blob);
    }

    absl::Status PingAsg(const AsgBlob& blob) override { return asgs_.Ping(blob); }

    // Runs with the BQL held (from goldfish_address_space's RCU-deferred
    // teardown), so it must never wait for a render thread that may itself
    // need the BQL. While the GPU is quiesced or resuming (Quiesce, PreLoad,
    // ResumeAfterSnapshot, OnSnapshotOperationFinished, or PostLoad in
    // progress) the consumer's render thread is parked or being resumed by the
    // snapshot path, so the entry is only unlinked here and its consumer
    // destroyed by whichever of PreLoad(), ResumeAfterSnapshot(), PostLoad() or
    // StopImpl() drains retired entries. While running steadily, consumer
    // teardown is posted to `asg_destroy_loop_` so
    // addressSpaceGraphicsConsumerDestroy() joins the render thread off the BQL
    // while keeping `entry` (and its page-aligned ring/buffer storage) alive
    // until the consumer thread finishes (b/584581856).
    void CloseAsg(const AsgBlob& blob) ABSL_LOCKS_EXCLUDED(mu_) override {
        absl::MutexLock lock(&mu_);
        const bool retire = renderer_ != nullptr && (!phase_.IsRunning() || resuming_count_ > 0);
        std::shared_ptr<AsgConsumerEntry> entry = asgs_.Close(blob, retire);
        if (entry && entry->MarkExitingAndHasConsumer() && renderer_ && asg_destroy_loop_) {
            asg_destroy_loop_
                    ->Post([renderer = renderer_, entry = std::move(entry)]() {
                        AsgBlobTable::DestroyConsumers(renderer.get(), {entry});
                    })
                    .IgnoreError();
        }
    }

    void SetTimelineIncCallback(TimelineIncCallback callback) ABSL_LOCKS_EXCLUDED(mu_) override {
        absl::MutexLock lock(&mu_);
        timeline_inc_cb_ = std::move(callback);
    }

    void TriggerHostWait(uint64_t glsync_handle, uint64_t thread_handle,
                         uint64_t guest_timeline_handle) ABSL_LOCKS_EXCLUDED(mu_) override {
        gfxstream_sync_trigger_wait_t trigger_fn = nullptr;
        {
            absl::MutexLock lock(&mu_);
            trigger_fn = trigger_wait_fn_;
        }
        if (trigger_fn != nullptr) {
            trigger_fn(glsync_handle, thread_handle, guest_timeline_handle);
        }
    }

    uint64_t CreateProcessContext() ABSL_LOCKS_EXCLUDED(mu_) override {
        const uint64_t puid = next_puid_.fetch_add(1, std::memory_order_relaxed);
        gfxstream::RendererPtr renderer = GetRenderer();
        if (renderer) {
            renderer->onGuestGraphicsProcessCreate(puid);
        }
        return puid;
    }

    // Called from the vCPU thread (BQL held) when the guest closes a
    // GLProcessPipe; gfxstream's cleanupGuestProcess() waits for the process'
    // render threads (which need guest opengles pipe closes under the BQL to
    // exit), so it runs on `process_cleanup_loop_` (b/500168635). Flushed in
    // PreLoad() after pipes/ASGs stop and Renderer::preLoad() runs (draining
    // qemu_system_reset() cleanups before Load()) and in StopImpl() after
    // Renderer::stop() — never in Quiesce(), because vCPUs are halted during
    // snapshot capture.
    void DestroyProcessContext(uint64_t puid) ABSL_LOCKS_EXCLUDED(mu_) override {
        absl::MutexLock lock(&mu_);
        if (renderer_ && process_cleanup_loop_ && !phase_.IsPreLoaded()) {
            process_cleanup_loop_
                    ->Post([renderer = renderer_, puid]() { renderer->cleanupProcGLObjects(puid); })
                    .IgnoreError();
        }
    }

    void WaitForProcessCleanupsForTesting() ABSL_LOCKS_EXCLUDED(mu_) { FlushProcessCleanupLoop(); }

    void WaitForAsgDestroysForTesting() ABSL_LOCKS_EXCLUDED(mu_) { FlushAsgDestroyLoop(); }

    // "pipe:refcount": the guest writes the handle of a ColorBuffer whose
    // lifetime is tied to the pipe. Handle 0 is gfxstream's "no ColorBuffer"
    // (what createColorBuffer returns on failure) and is not tracked, so that
    // ColorBufferLastRef() never tells gfxstream to release a buffer that does
    // not exist.
    void ColorBufferRef(uint32_t handle) ABSL_LOCKS_EXCLUDED(mu_) override {
        if (handle == 0) {
            return;
        }
        absl::MutexLock lock(&mu_);
        // While a snapshot is being loaded the refcount pipes are restored
        // before Load() recreates the renderer state; they become active in
        // ActivatePendingColorBuffersLocked() once that succeeded.
        color_buffers_[handle] = !phase_.IsPreLoaded();
    }

    void ColorBufferLastRef(uint32_t handle) ABSL_LOCKS_EXCLUDED(mu_) override {
        if (handle == 0) {
            return;
        }
        gfxstream::OnLastColorBufferRef cb;
        {
            absl::MutexLock lock(&mu_);
            color_buffers_.erase(handle);
            if (!phase_.IsPreLoaded()) {
                cb = on_last_color_buffer_ref_;
            }
        }
        if (cb) {
            cb(handle);
        }
    }

    absl::Status ReadColorBuffer(uint32_t handle, uint32_t width, uint32_t height,
                                 void* rgba_pixels, size_t pixels_size)
            ABSL_LOCKS_EXCLUDED(mu_) override {
        constexpr uint32_t kGlRgba = 0x1908;
        constexpr uint32_t kGlUnsignedByte = 0x1401;
        constexpr auto kMaxDim = static_cast<uint32_t>(std::numeric_limits<int>::max());
        if (handle == 0 || width == 0 || height == 0 || width > kMaxDim || height > kMaxDim ||
            rgba_pixels == nullptr) {
            return absl::InvalidArgumentError(absl::StrCat(
                    "Invalid GoldfishGpu::ReadColorBuffer arguments (handle=", handle, ", ", width,
                    "x", height, ", pixels=", rgba_pixels != nullptr ? "non-null" : "null", ")"));
        }
        const uint64_t required_bytes = uint64_t{width} * uint64_t{height} * 4ULL;
        if (pixels_size < required_bytes) {
            return absl::InvalidArgumentError(
                    absl::StrCat("GoldfishGpu::ReadColorBuffer buffer size ", pixels_size,
                                 " is smaller than required ", required_bytes, " bytes"));
        }

        gfxstream::RendererPtr renderer;
        {
            absl::MutexLock lock(&mu_);
            if (!renderer_) {
                return absl::FailedPreconditionError(
                        "GoldfishGpu::ReadColorBuffer called when renderer is not started");
            }
            if (!phase_.IsRunning()) {
                return absl::UnavailableError(
                        "GoldfishGpu::ReadColorBuffer unavailable while renderer is quiesced");
            }
            renderer = renderer_;
        }

        struct AndroidVirtioGpuOps* ops = renderer->getVirtioGpuOps();
        if (ops == nullptr || ops->read_color_buffer2 == nullptr) {
            return absl::FailedPreconditionError(
                    "GoldfishGpu::ReadColorBuffer unavailable: renderer exposes no virtio-gpu ops");
        }
        ops->read_color_buffer2(handle, /*x=*/0, /*y=*/0, static_cast<int>(width),
                                static_cast<int>(height), kGlRgba, kGlUnsignedByte, rgba_pixels,
                                pixels_size);
        return absl::OkStatus();
    }

    void SetDisplayConfigs(int config_id, int w, int h, int dpi_x, int dpi_y)
            ABSL_LOCKS_EXCLUDED(mu_) override {
        if (config_id < 0 || w <= 0 || h <= 0) {
            return;
        }
        gfxstream::RendererPtr renderer;
        {
            absl::MutexLock lock(&mu_);
            display_configs_[config_id] = DisplayConfigEntry{
                .width = w,
                .height = h,
                .dpi_x = dpi_x,
                .dpi_y = dpi_y,
            };
            renderer = renderer_;
        }
        if (renderer) {
            renderer->setDisplayConfigs(config_id, w, h, dpi_x, dpi_y);
        }
    }

    void SetDisplayActiveConfig(int config_id) ABSL_LOCKS_EXCLUDED(mu_) override {
        if (config_id < 0) {
            return;
        }
        gfxstream::RendererPtr renderer;
        {
            absl::MutexLock lock(&mu_);
            active_display_config_ = config_id;
            renderer = renderer_;
        }
        if (renderer) {
            renderer->setDisplayActiveConfig(config_id);
        }
    }

    bool GetDisplayConfig(int config_id, int* w, int* h, int* dpi_x, int* dpi_y) const
            ABSL_LOCKS_EXCLUDED(mu_) override {
        absl::MutexLock lock(&mu_);
        auto it = display_configs_.find(config_id);
        if (it == display_configs_.end()) {
            return false;
        }
        if (w != nullptr) {
            *w = it->second.width;
        }
        if (h != nullptr) {
            *h = it->second.height;
        }
        if (dpi_x != nullptr) {
            *dpi_x = it->second.dpi_x;
        }
        if (dpi_y != nullptr) {
            *dpi_y = it->second.dpi_y;
        }
        return true;
    }

    int GetDisplayActiveConfig() const ABSL_LOCKS_EXCLUDED(mu_) override {
        absl::MutexLock lock(&mu_);
        return active_display_config_;
    }

    // Called by the goldfish_address_space kMedia subdevice after dropping the
    // QEMU BQL (`IBar1Mapper::RunWithoutBql`). Must never be called with the
    // BQL held: gfxstream's `update_color_buffer_from_framework_format`
    // acquires `FrameBuffer::Impl::m_lock`, which ranks above the QEMU BQL
    // (gfxstream render threads acquire `m_lock` / `VkEmulation::mMutex` before
    // taking the BQL for BAR 1 memory mappings). Refused while the renderer is
    // quiesced or pre-loaded: the ColorBuffer may be gone or half-restored, and
    // the render threads are parked.
    absl::Status UploadYuv420Frame(uint32_t handle, uint32_t width, uint32_t height,
                                   const uint8_t* i420, size_t size, const YuvColorAspects& aspects)
            ABSL_LOCKS_EXCLUDED(mu_) override {
        if (handle == 0) {
            return absl::InvalidArgumentError("UploadYuv420Frame: ColorBuffer handle 0");
        }
        if (width == 0 || height == 0 || width > kMaxYuvFrameDimension ||
            height > kMaxYuvFrameDimension) {
            return absl::InvalidArgumentError(
                    absl::StrCat("UploadYuv420Frame: bad dimensions ", width, "x", height));
        }
        // gfxstream reads YUV_420_888 as planar Y, U, V with width / 2 x
        // height / 2 chroma planes (YUVConverter's YV21 layout), floored.
        const size_t expected = static_cast<size_t>(width) * height +
                                2 * static_cast<size_t>(width / 2) * (height / 2);
        if (i420 == nullptr || size != expected) {
            return absl::InvalidArgumentError(absl::StrCat("UploadYuv420Frame: ", width, "x",
                                                           height, " I420 needs ", expected,
                                                           " bytes, got ", size));
        }
        gfxstream::RendererPtr renderer;
        {
            absl::MutexLock lock(&mu_);
            if (!renderer_ || !phase_.IsRunning()) {
                return absl::FailedPreconditionError(absl::StrCat(
                        "UploadYuv420Frame: renderer ",
                        renderer_ ? SnapshotPhaseName(phase_.phase()) : "not started"));
            }
            renderer = renderer_;
        }
        AndroidVirtioGpuOps* ops = renderer->getVirtioGpuOps();
        if (ops == nullptr || ops->update_color_buffer_from_framework_format == nullptr) {
            return absl::UnimplementedError(
                    "UploadYuv420Frame: renderer has no update_color_buffer_from_framework_format");
        }
        // gfxstream YUVConverter::checkAndUpdateColorAspectsChanged reads this
        // 32-byte block: type 1 = color aspects, then primaries/range/transfer.
        struct YuvConverterMetadata {
            uint64_t type;
            uint64_t primaries;
            uint64_t range;
            uint64_t transfer;
        } metadata{1, aspects.primaries, aspects.range, aspects.transfer};
        static_assert(sizeof(YuvConverterMetadata) == 32);
        std::vector<uint8_t> converted;
        if (NeedsBt601LimitedConversion(aspects)) {
            converted = ConvertI420ToBt601Limited(i420, width, height, aspects);
            i420 = converted.data();
            // Describe the bytes as they are now, in case the renderer reads this.
            metadata.primaries = kPrimariesBt601;
            metadata.range = kRangeLimited;
        }
        ops->update_color_buffer_from_framework_format(
                handle, 0, 0, static_cast<int>(width), static_cast<int>(height),
                kFrameworkFormatYuv420888, kGlRgba, kGlUnsignedByte,
                const_cast<uint8_t*>(i420),  // gfxstream takes void*, it only reads
                &metadata);
        return absl::OkStatus();
    }

    absl::StatusOr<uint32_t> CreateOpenglesPipe(OpenglesReadCallback on_host_data,
                                                OpenglesWritableCallback on_writable)
            ABSL_LOCKS_EXCLUDED(mu_) override {
        gfxstream::RendererPtr renderer = GetRenderer();
        if (!renderer) {
            return absl::FailedPreconditionError(
                    "GoldfishGpu::CreateOpenglesPipe called before Start()");
        }
        return pipes_.Create(renderer.get(), std::move(on_host_data), std::move(on_writable));
    }

    // Load, device half: goldfish_pipe re-announces a saved pipe id with its
    // callbacks (at MIG_PRI_DEFAULT, before Load() recreates the channel at
    // MIG_PRI_LOW), so the table stages them until LoadEntry(); Load() checks
    // that every staged restore was matched.
    absl::Status RestoreOpenglesPipe(uint32_t id, OpenglesReadCallback on_host_data,
                                     OpenglesWritableCallback on_writable) override {
        return pipes_.Restore(id, std::move(on_host_data), std::move(on_writable));
    }

    // Never blocks; see OpenglesPipeTable.
    absl::Status WriteOpenglesPipe(uint32_t id, const uint8_t* data, size_t size) override {
        return pipes_.Write(id, data, size);
    }

    void CloseOpenglesPipe(uint32_t id) override { pipes_.Close(id); }

  private:
    struct DisplayConfigEntry {
        int width = 0;
        int height = 0;
        int dpi_x = 0;
        int dpi_y = 0;
    };

    static void ApplyDisplayConfigs(gfxstream::Renderer* renderer,
                                    const std::map<int, DisplayConfigEntry>& configs,
                                    int active_config) {
        if (renderer == nullptr) {
            return;
        }
        for (const auto& [config_id, cfg] : configs) {
            renderer->setDisplayConfigs(config_id, cfg.width, cfg.height, cfg.dpi_x, cfg.dpi_y);
        }
        if (active_config >= 0) {
            renderer->setDisplayActiveConfig(active_config);
        }
    }

    // HostCallbacks (reached from gfxstream render threads through RenderLibBridge).
    // Returns false (and logs) when no mapping callback is installed or the
    // BAR 1 mapping fails, so gfxstream can report it instead of silently
    // leaving the guest with an unmapped host-visible allocation.
    bool MapUserMemory(uint64_t gpa, void* hva, uint64_t size) ABSL_LOCKS_EXCLUDED(mu_) override {
        MapUserMemoryCallback cb;
        {
            absl::MutexLock lock(&mu_);
            cb = map_user_memory_cb_;
        }
        if (!cb) {
            LOG(ERROR) << "goldfish_gpu: map_user_memory(gpa=0x" << std::hex << gpa << ", size=0x"
                       << size << ", hva=" << hva
                       << ") called with no memory-mapping callback installed";
            return false;
        }
        if (!cb(gpa, hva, size)) {
            LOG(ERROR) << "goldfish_gpu: map_user_memory(gpa=0x" << std::hex << gpa << ", size=0x"
                       << size << ", hva=" << hva << ") failed";
            return false;
        }
        return true;
    }

    bool UnmapUserMemory(uint64_t gpa, uint64_t size) ABSL_LOCKS_EXCLUDED(mu_) override {
        UnmapUserMemoryCallback cb;
        {
            absl::MutexLock lock(&mu_);
            cb = unmap_user_memory_cb_;
        }
        if (!cb) {
            LOG(ERROR) << "goldfish_gpu: unmap_user_memory(gpa=0x" << std::hex << gpa << ", size=0x"
                       << size << ") called with no memory-mapping callback installed";
            return false;
        }
        if (!cb(gpa, size)) {
            LOG(ERROR) << "goldfish_gpu: unmap_user_memory(gpa=0x" << std::hex << gpa << ", size=0x"
                       << size << ") failed";
            return false;
        }
        return true;
    }

    uint64_t CreateSyncTimeline() override {
        return next_timeline_id_.fetch_add(1, std::memory_order_relaxed);
    }

    void SyncTimelineInc(uint64_t timeline, uint32_t how_much) ABSL_LOCKS_EXCLUDED(mu_) override {
        TimelineIncCallback cb;
        {
            absl::MutexLock lock(&mu_);
            cb = timeline_inc_cb_;
        }
        if (cb) {
            cb(timeline, how_much);
        }
    }

    void RegisterSyncTriggerWait(gfxstream_sync_trigger_wait_t trigger_fn)
            ABSL_LOCKS_EXCLUDED(mu_) override {
        absl::MutexLock lock(&mu_);
        trigger_wait_fn_ = trigger_fn;
    }

    bool SyncDeviceExists() ABSL_LOCKS_EXCLUDED(mu_) override {
        absl::MutexLock lock(&mu_);
        return static_cast<bool>(timeline_inc_cb_);
    }

    // Windows/ANGLE: glFlush() on the posting context before the PBO readback,
    // otherwise the readback thread maps a PBO whose glReadPixels has not been
    // submitted yet and the first repaint after a snapshot load shows a stale
    // frame (b/445476051). Resolved from libGLESv2.dll, which gfxstream has
    // already loaded; null (no-op) elsewhere or when the symbol is missing.
    static std::function<void()> GlFlushBeforeReadback() {
#if defined(_WIN32)
        if (HMODULE gles2 = ::GetModuleHandleW(L"libGLESv2.dll"); gles2 != nullptr) {
            using GlFlushFn = void (*)();
            if (auto fn = reinterpret_cast<GlFlushFn>(::GetProcAddress(gles2, "glFlush"))) {
                return fn;
            }
        }
#endif
        return nullptr;
    }

    static void OnPostCallback(void* context, uint32_t display_id, int width, int height,
                               int /*ydir*/, int /*format*/, int /*type*/, unsigned char* pixels) {
        if (context == nullptr) {
            return;
        }
        auto* self = static_cast<GoldfishGpu*>(context);
        const bool secondary = display_id == RenderLibBridge::kExternalFoldableDisplayId;
        PostedFrameCache& cache = secondary ? self->secondary_frame_cache_ : self->frame_cache_;
        PostedFrameCache::Source source;
        {
            absl::MutexLock lock(&self->mu_);
            source = secondary ? self->secondary_post_source_ : self->post_source_;
        }
        // Only fresh posts (pixels != nullptr) advance last_posted_display_id_;
        // flushReadPipeline() passes pixels == nullptr to drain trailing PBOs and
        // must not overwrite a newer display's post across a posture switch.
        if (pixels != nullptr) {
            self->last_posted_display_id_.store(secondary ? display_id : 0,
                                                std::memory_order_relaxed);
        }
        cache.OnPost(source, display_id, width, height, pixels);
    }

    void* ResolveDmaHostAddr(uint64_t gpa) ABSL_LOCKS_EXCLUDED(mu_) override {
        ResolveDmaHostAddrCallback cb;
        {
            absl::MutexLock lock(&mu_);
            cb = resolve_dma_cb_;
        }
        return cb ? cb(gpa) : nullptr;
    }

    // Verifies state invariants across the component tables and the snapshot
    // artifacts (mirroring virtio_gpu_gfxstream_verify); see goldfish_gpu_verifier.h.
    absl::Status VerifyState(VerifyPhase phase, std::string_view snapshot_name = "")
            ABSL_LOCKS_EXCLUDED(mu_) {
        GpuVerifyInput in;
        in.phase = phase;
        std::filesystem::path snapshot_dir;
        {
            absl::MutexLock lock(&mu_);
            if (!renderer_) {
                return absl::OkStatus();
            }
            in.mode = config_.verify_mode;
            if (in.mode == GoldfishGpuVerifyMode::kOff) {
                return absl::OkStatus();
            }
            snapshot_dir = config_.snapshot_directory;
            in.has_renderer = renderer_ != nullptr;
            in.has_render_lib = render_lib_ != nullptr;
            in.width = config_.width;
            in.height = config_.height;
            in.guest_api_level = config_.guest_api_level;
            in.snapshot_phase = phase_.phase();
            in.cached_meta_size = phase_.CachedMeta().size();
            in.has_texture_loader = active_texture_loader_ != nullptr;
            in.active_color_buffer_count = 0;
            for (const auto& [handle, is_active] : color_buffers_) {
                in.active_color_buffer_count += is_active ? 1 : 0;
            }
            in.has_zero_color_buffer_handle = color_buffers_.count(0) != 0;
        }
        in.next_puid = next_puid_.load(std::memory_order_relaxed);
        in.next_timeline_id = next_timeline_id_.load(std::memory_order_relaxed);
        in.asgs = asgs_.Snapshot();
        in.pipes = pipes_.Snapshot();
        in.frame = LastPostedFrameCache().LastShape();
        in.snapshot_artifacts = GpuSnapshotFiles(snapshot_dir).ArtifactsPresent(snapshot_name);
        return VerifyGoldfishGpuState(in);
    }

    gfxstream::RendererPtr GetRenderer() const ABSL_LOCKS_EXCLUDED(mu_) {
        absl::MutexLock lock(&mu_);
        return renderer_;
    }

    // True when the AVD has an outer foldable display (host display 6).
    bool HasSecondaryDisplayLocked() const ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
        return config_.secondary_width != 0 && config_.secondary_height != 0;
    }

    void FlushDisplayPipelines(const gfxstream::Renderer::FlushReadPixelPipeline& flush_fn,
                               bool has_secondary) const {
        if (flush_fn == nullptr) {
            return;
        }
        if (!has_secondary) {
            flush_fn(/*displayId=*/0);
            return;
        }
        // Flush the non-active display first and `last_posted_display_id_` second
        // so the active display's readback callback runs last.
        const int active = (last_posted_display_id_.load(std::memory_order_relaxed) ==
                            RenderLibBridge::kExternalFoldableDisplayId)
                                   ? static_cast<int>(RenderLibBridge::kExternalFoldableDisplayId)
                                   : 0;
        const int other =
                (active == 0) ? static_cast<int>(RenderLibBridge::kExternalFoldableDisplayId) : 0;
        flush_fn(other);
        flush_fn(active);
    }

    // Picks the frame cache of the display that posted most recently.
    const PostedFrameCache& LastPostedFrameCache() const {
        return last_posted_display_id_.load(std::memory_order_relaxed) ==
                               RenderLibBridge::kExternalFoldableDisplayId
                       ? secondary_frame_cache_
                       : frame_cache_;
    }

    // Load succeeded: the ColorBuffers re-announced by the restored refcount
    // pipes are now backed by renderer state.
    void ActivatePendingColorBuffersLocked() ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
        for (auto& [handle, is_active] : color_buffers_) {
            is_active = true;
        }
    }

    // Load failed or was abandoned: forget the handles that were only pending.
    void DropPendingColorBuffersLocked() ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
        for (auto it = color_buffers_.begin(); it != color_buffers_.end();) {
            it = it->second ? std::next(it) : color_buffers_.erase(it);
        }
    }

    void FlushAsgDestroyLoop() ABSL_LOCKS_EXCLUDED(mu_) {
        goldfish::async::EventLoop* loop = nullptr;
        {
            absl::MutexLock lock(&mu_);
            loop = asg_destroy_loop_.get();
        }
        if (loop != nullptr) {
            loop->Flush();
        }
    }

    void FlushProcessCleanupLoop() ABSL_LOCKS_EXCLUDED(mu_) {
        goldfish::async::EventLoop* loop = nullptr;
        {
            absl::MutexLock lock(&mu_);
            loop = process_cleanup_loop_.get();
        }
        if (loop != nullptr) {
            loop->Flush();
        }
    }

    mutable absl::Mutex mu_;
    // Background ThreadedEventLoops (created once in Start()) that run blocking
    // gfxstream teardowns off BQL-holding callers. Kept separate because ASG
    // consumer destroys must flush in Quiesce(), PreLoad(), and before
    // Renderer::stop() in StopImpl(), whereas GLProcessPipe cleanups wait on
    // guest render threads and are flushed only after render threads stop (in
    // PreLoad() after Renderer::preLoad() and in StopImpl() after
    // Renderer::stop()).
    std::unique_ptr<goldfish::async::ThreadedEventLoop> asg_destroy_loop_ ABSL_GUARDED_BY(mu_);
    std::unique_ptr<goldfish::async::ThreadedEventLoop> process_cleanup_loop_ ABSL_GUARDED_BY(mu_);
    // Renderer lifetime.
    RenderLibFactory render_lib_factory_ ABSL_GUARDED_BY(mu_);
    GfxstreamLibraryLoader library_loader_;
    GoldfishGpuConfig config_ ABSL_GUARDED_BY(mu_);
    gfxstream::RenderLibPtr render_lib_ ABSL_GUARDED_BY(mu_);
    gfxstream::RendererPtr renderer_ ABSL_GUARDED_BY(mu_);
    gfxstream::OnLastColorBufferRef on_last_color_buffer_ref_ ABSL_GUARDED_BY(mu_);
    gfxstream::Renderer::FlushReadPixelPipeline flush_read_pixels_ ABSL_GUARDED_BY(mu_) = nullptr;
    PostedFrameCache::Source post_source_ ABSL_GUARDED_BY(mu_);
    PostedFrameCache::Source secondary_post_source_ ABSL_GUARDED_BY(mu_);

    // Callbacks installed by the goldfish_address_space / goldfish_sync devices.
    MapUserMemoryCallback map_user_memory_cb_ ABSL_GUARDED_BY(mu_);
    UnmapUserMemoryCallback unmap_user_memory_cb_ ABSL_GUARDED_BY(mu_);
    ResolveDmaHostAddrCallback resolve_dma_cb_ ABSL_GUARDED_BY(mu_);
    IsBar1MappingValidCallback is_bar1_mapping_valid_cb_ ABSL_GUARDED_BY(mu_);
    WriteBar1MappingCallback write_bar1_mapping_cb_ ABSL_GUARDED_BY(mu_);
    TimelineIncCallback timeline_inc_cb_ ABSL_GUARDED_BY(mu_);
    gfxstream_sync_trigger_wait_t trigger_wait_fn_ ABSL_GUARDED_BY(mu_) = nullptr;

    // Snapshot state.
    SnapshotPhaseTracker phase_ ABSL_GUARDED_BY(mu_);
    gfxstream::ITextureLoaderPtr active_texture_loader_ ABSL_GUARDED_BY(mu_);

    // goldfish_pipe GPU service bookkeeping: ColorBuffer handle -> is_active
    // (false while only re-announced by a restored refcount pipe during a load).
    std::unordered_map<uint32_t, bool> color_buffers_ ABSL_GUARDED_BY(mu_);
    std::map<int, DisplayConfigEntry> display_configs_ ABSL_GUARDED_BY(mu_);
    int active_display_config_ ABSL_GUARDED_BY(mu_) = -1;
    // Non-zero while ResumeAll() or ReloadRingConfigs()/resumeAll() is running
    // after `phase_` returned to kRunning, keeping CloseAsg() in retire mode
    // until consumer resume calls finish and DrainRetired() runs.
    uint32_t resuming_count_ ABSL_GUARDED_BY(mu_) = 0;
    std::atomic<uint64_t> next_puid_{1};
    std::atomic<uint64_t> next_timeline_id_{1};
    std::atomic<uint32_t> last_posted_display_id_{0};

    // Components with their own locks (see the file comment).
    AsgBlobTable asgs_;
    OpenglesPipeTable pipes_;
    PostedFrameCache frame_cache_;
    PostedFrameCache secondary_frame_cache_;
};

GoldfishGpu& GoldfishGpu::Instance() {
    static absl::NoDestructor<GoldfishGpu> instance;
    return *instance;
}

}  // namespace

IGoldfishGpu& GetGoldfishGpu() {
    return GoldfishGpu::Instance();
}

void SetRenderLibFactoryForTesting(RenderLibFactory factory) {
    GoldfishGpu::Instance().SetRenderLibFactory(std::move(factory));
}

void WaitForProcessCleanupsForTesting() {
    GoldfishGpu::Instance().WaitForProcessCleanupsForTesting();
}

void WaitForAsgDestroysForTesting() {
    GoldfishGpu::Instance().WaitForAsgDestroysForTesting();
}

}  // namespace goldfish::legacy
