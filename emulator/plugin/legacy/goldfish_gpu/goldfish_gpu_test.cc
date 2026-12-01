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

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "absl/base/thread_annotations.h"
#include "absl/cleanup/cleanup.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/synchronization/mutex.h"
#include "absl/synchronization/notification.h"
#include "absl/time/clock.h"
#include "absl/time/time.h"

#include "android/base/testing/test_system.h"
#include "android/base/testing/test_temp_dir.h"
#include "android/status/status_matcher_macros.h"
#include "gfxstream/host/features.h"
#include "goldfish/legacy/goldfish_gpu/goldfish_gpu_c_api.h"
#include "goldfish/legacy/goldfish_gpu/testing/mock_gfxstream.h"
#include "render-utils/RenderLib.h"
#include "render-utils/Renderer.h"
#include "render-utils/renderer_enums.h"

namespace goldfish::legacy {
namespace {

using ::absl_testing::StatusIs;
using ::testing::HasSubstr;

using ::goldfish::legacy::testing::MockRenderer;
using ::goldfish::legacy::testing::MockRenderLib;

// Installs a callback via `install` that records entry and blocks until
// `AllowToFinish()` (or `kSafetyTimeout`). Restores a no-op callback and
// unblocks any in-flight call on destruction.
class BlockingHook {
  public:
    static constexpr absl::Duration kSafetyTimeout = absl::Seconds(5);

    template <typename Setter>
    explicit BlockingHook(Setter install)
            : state_(std::make_shared<State>()), reset_([install]() { install([] {}); }) {
        install([state = state_]() {
            absl::MutexLock lock(state->mu);
            state->started = true;
            state->mu.AwaitWithTimeout(absl::Condition(&state->allow_finish), kSafetyTimeout);
        });
    }

    ~BlockingHook() {
        Reset();
        AllowToFinish();
    }

    BlockingHook(const BlockingHook&) = delete;
    BlockingHook& operator=(const BlockingHook&) = delete;

    [[nodiscard]] bool WaitUntilStarted(absl::Duration timeout) const {
        absl::MutexLock lock(state_->mu);
        return state_->mu.AwaitWithTimeout(absl::Condition(&state_->started), timeout);
    }

    void AllowToFinish() {
        absl::MutexLock lock(state_->mu);
        state_->allow_finish = true;
    }

    void Reset() {
        absl::MutexLock lock(reset_mu_);
        if (reset_) {
            std::exchange(reset_, nullptr)();
        }
    }

  private:
    struct State {
        absl::Mutex mu;
        bool started ABSL_GUARDED_BY(mu) = false;
        bool allow_finish ABSL_GUARDED_BY(mu) = false;
    };

    std::shared_ptr<State> state_;
    absl::Mutex reset_mu_;
    std::function<void()> reset_ ABSL_GUARDED_BY(reset_mu_);
};

class GoldfishGpuTest : public ::testing::Test {
  protected:
    void SetUp() override {
        renderer_ = std::make_shared<MockRenderer>();
        MockRenderer::last_flushed_display_id_ = -1;
        MockRenderLib::last_glsync_ = 0;
        MockRenderLib::last_thread_ = 0;
        MockRenderLib::last_timeline_ = 0;
        SetRenderLibFactoryForTesting([this]() {
            auto lib = std::make_unique<MockRenderLib>(renderer_);
            last_lib_ = lib.get();
            return lib;
        });
        // Every flow exercised here must be violation-free: fail (not just
        // log) on any invariant violation unless a test opts out.
        test_sys_.EnvSet("ANDROID_EMU_GOLDFISH_GPU_VERIFY", "enforce");
    }

    void TearDown() override {
        GetGoldfishGpu().SetBar1AccessCallbacks(nullptr, nullptr);
        GetGoldfishGpu().Stop();
        EXPECT_FALSE(renderer_->WasAnyAsgDestroyedAfterStop());
        EXPECT_FALSE(renderer_->WasAnyAsgUsedAfterDestroy());
        SetRenderLibFactoryForTesting(nullptr);
    }

    android::base::TestSystem test_sys_{""};
    // Snapshot directory for tests that round-trip a meta blob: Load() refuses
    // a blob in in-memory mode (nothing to restore the renderer from).
    android::base::TestTempDir snap_dir_{"goldfish_gpu_fixture_snap"};
    std::shared_ptr<MockRenderer> renderer_;
    MockRenderLib* last_lib_ = nullptr;
};

TEST_F(GoldfishGpuTest, StartConfiguresRenderLibAndFeatures) {
    test_sys_.EnvSet("ANDROID_EMU_RENDERER", "lavapipe");

    uint32_t posted_w = 0;
    uint32_t posted_h = 0;
    std::vector<uint8_t> posted_pixels;

    GoldfishGpuConfig cfg;
    cfg.width = 4;
    cfg.height = 2;
    cfg.guest_api_level = 36;
    cfg.renderer_features = "VulkanSnapshots:enabled;GlAsyncSwap:disabled;GuestVulkanOnly:enabled";
    cfg.on_post = [&](uint32_t w, uint32_t h, const uint8_t* bgra) {
        posted_w = w;
        posted_h = h;
        posted_pixels.assign(bgra, bgra + static_cast<size_t>(w) * h * 4);
    };

    ASSERT_TRUE(GetGoldfishGpu().Start(cfg).ok());
    ASSERT_NE(last_lib_, nullptr);
    EXPECT_EQ(last_lib_->api_level, 36);
    EXPECT_EQ(last_lib_->gralloc, GOLDFISH_GRALLOC);
    EXPECT_EQ(last_lib_->selected_renderer, SELECTED_RENDERER_LAVAPIPE);
    EXPECT_EQ(last_lib_->width, 4);
    EXPECT_EQ(last_lib_->height, 2);
    EXPECT_FALSE(last_lib_->use_sub_window);
    EXPECT_TRUE(last_lib_->features.RefCountPipe.enabled());
    EXPECT_TRUE(last_lib_->features.VulkanAstcEmulation.enabled());
    EXPECT_TRUE(last_lib_->features.VulkanEtc2Emulation.enabled());
    EXPECT_TRUE(last_lib_->features.HostComposition.enabled());
    EXPECT_TRUE(last_lib_->features.HwcMultiConfigs.enabled());
    EXPECT_FALSE(last_lib_->features.GlAsyncSwap.enabled());
    EXPECT_TRUE(last_lib_->features.Vulkan.enabled());
    // "VulkanSnapshots:enabled" and "GuestVulkanOnly:enabled" are forwarded
    // when Vulkan is enabled (API 31..36).
    EXPECT_TRUE(last_lib_->features.VulkanSnapshots.enabled());
    EXPECT_TRUE(last_lib_->features.GuestVulkanOnly.enabled());
    EXPECT_EQ(test_sys_.EnvGet("ANDROID_EMU_HEADLESS"), "1");

    std::vector<uint8_t> frame(4ULL * 2ULL * 4ULL, 0x12);
    renderer_->SimulatePostFrame(4, 2, frame.data());
    EXPECT_EQ(posted_w, 4U);
    EXPECT_EQ(posted_h, 2U);
    ASSERT_EQ(posted_pixels.size(), 32U);
    // Alpha byte forced to 0xff.
    EXPECT_EQ(posted_pixels[3], 0xff);
    EXPECT_EQ(posted_pixels[0], 0x12);

    GetGoldfishGpu().FlushReadPixelPipeline();
    EXPECT_EQ(MockRenderer::last_flushed_display_id_, 0);
}

TEST_F(GoldfishGpuTest, StartForwardsHostRendererBackend) {
    GoldfishGpuConfig cfg;
    cfg.width = 4;
    cfg.height = 2;
    cfg.guest_api_level = 36;

    for (const char* renderer_env : {"host", "on"}) {
        last_lib_ = nullptr;
        test_sys_.EnvSet("ANDROID_EMU_RENDERER", renderer_env);
        ASSERT_OK(GetGoldfishGpu().Start(cfg));
        ASSERT_NE(last_lib_, nullptr);
        EXPECT_EQ(last_lib_->selected_renderer, SELECTED_RENDERER_HOST) << renderer_env;
    }
}

TEST_F(GoldfishGpuTest, InvalidRendererFeaturesReturnsError) {
    GoldfishGpuConfig cfg;
    cfg.width = 320;
    cfg.height = 240;
    cfg.guest_api_level = 36;
    cfg.renderer_features = "NotAFeature:enabled";
    absl::Status st = GetGoldfishGpu().Start(cfg);
    EXPECT_EQ(st.code(), absl::StatusCode::kInvalidArgument);
}

TEST_F(GoldfishGpuTest, GuestApiLevelIsRequiredAndForwardedToRenderLib) {
    GoldfishGpuConfig cfg;
    cfg.width = 2;
    cfg.height = 2;
    cfg.guest_api_level = 0;
    EXPECT_THAT(GetGoldfishGpu().Start(cfg),
                StatusIs(absl::StatusCode::kInvalidArgument, HasSubstr("guest_api_level")));
    EXPECT_EQ(last_lib_, nullptr);

    cfg.guest_api_level = 34;
    ASSERT_OK(GetGoldfishGpu().Start(cfg));
    ASSERT_NE(last_lib_, nullptr);
    EXPECT_EQ(last_lib_->api_level, 34);
    EXPECT_TRUE(last_lib_->features.Vulkan.enabled());
    EXPECT_TRUE(last_lib_->features.HostComposition.enabled());
    EXPECT_FALSE(last_lib_->features.VulkanSnapshots.enabled());
    EXPECT_FALSE(last_lib_->features.GlDma.enabled());
    EXPECT_FALSE(last_lib_->features.GlDma2.enabled());
    EXPECT_TRUE(last_lib_->features.GlDirectMem.enabled());

    // API 31 enables Vulkan; API 30 and API 37 disable Vulkan even if requested.
    cfg.guest_api_level = 31;
    ASSERT_OK(GetGoldfishGpu().Start(cfg));
    EXPECT_TRUE(last_lib_->features.Vulkan.enabled());

    cfg.guest_api_level = 30;
    cfg.renderer_features = "Vulkan:enabled;VulkanSnapshots:enabled";
    ASSERT_OK(GetGoldfishGpu().Start(cfg));
    EXPECT_FALSE(last_lib_->features.Vulkan.enabled());
    EXPECT_FALSE(last_lib_->features.VulkanSnapshots.enabled());
}

TEST_F(GoldfishGpuTest, SyncAndMemoryCallbacks) {
    GoldfishGpuConfig cfg;
    cfg.width = 2;
    cfg.height = 2;
    cfg.guest_api_level = 36;
    ASSERT_TRUE(GetGoldfishGpu().Start(cfg).ok());

    uint64_t mapped_gpa = 0;
    uint64_t unmapped_gpa = 0;
    uint8_t dummy_host = 42;
    GetGoldfishGpu().SetMemoryMappingCallbacks(
            [&](uint64_t gpa, void* /*hva*/, uint64_t /*size*/) {
                mapped_gpa = gpa;
                return true;
            },
            [&](uint64_t gpa, uint64_t /*size*/) {
                unmapped_gpa = gpa;
                return true;
            },
            [&](uint64_t gpa) -> void* { return gpa == 0x1000 ? &dummy_host : nullptr; });

    last_lib_->vm_ops.map_user_memory(0x2000, &dummy_host, 4096);
    EXPECT_EQ(mapped_gpa, 0x2000U);
    last_lib_->vm_ops.unmap_user_memory(0x2000, 4096);
    EXPECT_EQ(unmapped_gpa, 0x2000U);
    EXPECT_EQ(last_lib_->dma_ops.get_host_addr(0x1000), &dummy_host);

    uint64_t inc_timeline = 0;
    uint32_t inc_count = 0;
    GetGoldfishGpu().SetTimelineIncCallback([&](uint64_t tl, uint32_t count) {
        inc_timeline = tl;
        inc_count = count;
    });
    EXPECT_TRUE(last_lib_->sync_device_exists());
    last_lib_->sync_timeline_inc(0x99, 3);
    EXPECT_EQ(inc_timeline, 0x99U);
    EXPECT_EQ(inc_count, 3U);

    GetGoldfishGpu().TriggerHostWait(11, 22, 33);
    EXPECT_EQ(MockRenderLib::last_glsync_, 11U);
    EXPECT_EQ(MockRenderLib::last_thread_, 22U);
    EXPECT_EQ(MockRenderLib::last_timeline_, 33U);

    uint64_t puid = GetGoldfishGpu().CreateProcessContext();
    GetGoldfishGpu().DestroyProcessContext(puid);
    WaitForProcessCleanupsForTesting();
    ASSERT_EQ(renderer_->created_puids.size(), 1U);
    EXPECT_EQ(renderer_->created_puids[0], puid);
    {
        absl::MutexLock lock(renderer_->proc_cleanup_mu);
        ASSERT_EQ(renderer_->cleaned_puids.size(), 1U);
        EXPECT_EQ(renderer_->cleaned_puids[0], puid);
    }

    GetGoldfishGpu().ColorBufferLastRef(77);
    EXPECT_EQ(last_lib_->last_color_buffer_ref, 77U);
}

TEST_F(GoldfishGpuTest, AsgLifecycleAndSnapshot) {
    android::base::TestTempDir temp_dir("goldfish_gpu_snap");
    // Include a non-ASCII directory component per AGENTS.md.
    const std::filesystem::path snap_root = temp_dir.path / "测试_🚀_é";

    uint32_t posted_w = 0;
    uint32_t posted_h = 0;
    GoldfishGpuConfig cfg;
    cfg.width = 2;
    cfg.height = 2;
    cfg.guest_api_level = 36;
    cfg.snapshot_directory = snap_root.string();
    cfg.on_post = [&](uint32_t w, uint32_t h, const uint8_t* /*bgra*/) {
        posted_w = w;
        posted_h = h;
    };
    ASSERT_TRUE(GetGoldfishGpu().Start(cfg).ok());

    ASSERT_OK_AND_ASSIGN(AsgBlob blob, GetGoldfishGpu().CreateAsgBlob(
                                               gfxstream::kAsgConsumerRingStorageSize + 65536));
    EXPECT_EQ(reinterpret_cast<uintptr_t>(blob.external_addr) % 16384U, 0U);
    ASSERT_TRUE(GetGoldfishGpu().StartAsg(blob).ok());
    ASSERT_EQ(renderer_->asg_consumers.size(), 1U);
    EXPECT_EQ(renderer_->asg_consumers[0]->info.buffer,
              reinterpret_cast<char*>(blob.external_addr));
    EXPECT_EQ(renderer_->asg_consumers[0]->info.ring_storage,
              reinterpret_cast<char*>(blob.external_addr + 65536));
    EXPECT_EQ(renderer_->asg_consumers[0]->info.buffer_size, 65536U);

    // Verify PingAsg wakes OnUnavailableRead with kContinue.
    ASSERT_TRUE(GetGoldfishGpu().PingAsg(blob).ok());
    EXPECT_EQ(renderer_->asg_consumers[0]->info.callbacks.onUnavailableRead(),
              gfxstream::AsgOnUnavailableReadStatus::kContinue);

    // Open an OpenGLES pipe channel.
    absl::Notification read_done;
    std::vector<uint8_t> received;
    ASSERT_OK_AND_ASSIGN(const uint32_t pipe_id, GetGoldfishGpu().CreateOpenglesPipe(
                                                         [&](const uint8_t* data, size_t size) {
                                                             received.assign(data, data + size);
                                                             if (!read_done.HasBeenNotified()) {
                                                                 read_done.Notify();
                                                             }
                                                         },
                                                         /*on_writable=*/nullptr));
    const uint8_t payload[] = {1, 2, 3, 4};
    ASSERT_OK(GetGoldfishGpu().WriteOpenglesPipe(pipe_id, payload, sizeof(payload)));
    ASSERT_TRUE(read_done.WaitForNotificationWithTimeout(absl::Seconds(5)));
    EXPECT_EQ(received, std::vector<uint8_t>({1, 2, 3, 4}));

    // Post a frame and allocate a process context before saving snapshot.
    const uint64_t pre_save_puid = GetGoldfishGpu().CreateProcessContext();
    EXPECT_EQ(pre_save_puid, 1U);
    std::vector<uint8_t> frame(2ULL * 2ULL * 4ULL, 0x44);
    renderer_->SimulatePostFrame(2, 2, frame.data());

    // Snapshot Save sequence (including idempotent repeat calls across devices).
    ASSERT_TRUE(GetGoldfishGpu().Quiesce("snap_1").ok());
    ASSERT_TRUE(GetGoldfishGpu().Quiesce("snap_1").ok());
    EXPECT_EQ(renderer_->asg_consumers[0]->info.callbacks.onUnavailableRead(),
              gfxstream::AsgOnUnavailableReadStatus::kPauseForSnapshot);
    ASSERT_OK(GetGoldfishGpu().PreSave("snap_1"));
    ASSERT_OK(GetGoldfishGpu().PreSave("snap_1"));
    ASSERT_OK_AND_ASSIGN(const std::vector<uint8_t> meta, GetGoldfishGpu().Save("snap_1"));
    ASSERT_OK_AND_ASSIGN(const std::vector<uint8_t> repeated_meta, GetGoldfishGpu().Save("snap_1"));
    EXPECT_EQ(meta, repeated_meta);
    ASSERT_TRUE(GetGoldfishGpu().PostSave("snap_1").ok());
    EXPECT_EQ(renderer_->asg_consumers[0]->info.callbacks.onUnavailableRead(),
              gfxstream::AsgOnUnavailableReadStatus::kResumeAfterSnapshot);

    // Snapshot Load sequence (with RCU-deferred CloseAsg of old blob after RestoreAsgBlob).
    posted_w = 0;
    posted_h = 0;
    ASSERT_TRUE(GetGoldfishGpu().PreLoad("snap_1").ok());
    ASSERT_TRUE(GetGoldfishGpu().PreLoad("snap_1").ok());
    ASSERT_OK_AND_ASSIGN(
            const AsgBlob restored_blob,
            GetGoldfishGpu().RestoreAsgBlob(blob.context_handle,
                                            gfxstream::kAsgConsumerRingStorageSize + 65536));
    // Deferred RCU retirement of the old blob must not evict the newly restored blob.
    GetGoldfishGpu().CloseAsg(blob);
    blob = restored_blob;
    ASSERT_OK(GetGoldfishGpu().Load("snap_1", meta.data(), meta.size()));
    EXPECT_EQ(renderer_->loaded_texture_magic, 0x54455837U);

    absl::Notification post_load_read;
    ASSERT_OK(GetGoldfishGpu().RestoreOpenglesPipe(
            pipe_id,
            [&](const uint8_t* /*data*/, size_t /*size*/) {
                if (!post_load_read.HasBeenNotified()) {
                    post_load_read.Notify();
                }
            },
            /*on_writable=*/nullptr));
    ASSERT_TRUE(GetGoldfishGpu().PostLoad("snap_1").ok());
    EXPECT_EQ(posted_w, 2U);
    EXPECT_EQ(posted_h, 2U);

    // Verify the texture loader stays alive after Load/PostLoad for lazy texture restore.
    {
        auto lazy_loader = renderer_->captured_texture_loader_wptr.lock();
        ASSERT_NE(lazy_loader, nullptr);
        uint32_t lazy_tex = 0;
        lazy_loader->loadTexture(7, [&lazy_tex](gfxstream::Stream* s) { lazy_tex = s->getBe32(); });
        EXPECT_EQ(lazy_tex, 0x54455837U);
    }

    ASSERT_OK(GetGoldfishGpu().WriteOpenglesPipe(pipe_id, payload, sizeof(payload)));
    ASSERT_TRUE(post_load_read.WaitForNotificationWithTimeout(absl::Seconds(5)));

    // Verify next_puid_ was restored from the snapshot and does not collide with pre_save_puid.
    const uint64_t post_load_puid = GetGoldfishGpu().CreateProcessContext();
    EXPECT_GT(post_load_puid, pre_save_puid);

    GetGoldfishGpu().CloseOpenglesPipe(pipe_id);
    GetGoldfishGpu().CloseAsg(blob);
}

// Exercises the C ABI used by goldfish_gpu_low_level.c: the quiesce section's pre_save
// (Quiesce + Save), the blob section's put (Save again, cached), goldfish_pipe's post_save
// (PostSave), then the load side in the same order.
TEST_F(GoldfishGpuTest, CApiSnapshotRoundTrip) {
    android::base::TestTempDir temp_dir("goldfish_gpu_c_api_snap");
    const std::filesystem::path snap_root = temp_dir.path / "c_api";

    uint32_t posted_w = 0;
    uint32_t posted_h = 0;
    GoldfishGpuConfig cfg;
    cfg.width = 2;
    cfg.height = 2;
    cfg.guest_api_level = 36;
    cfg.snapshot_directory = snap_root.string();
    cfg.on_post = [&](uint32_t w, uint32_t h, const uint8_t* /*bgra*/) {
        posted_w = w;
        posted_h = h;
    };
    ASSERT_OK(GetGoldfishGpu().Start(cfg));

    ASSERT_OK_AND_ASSIGN(AsgBlob blob, GetGoldfishGpu().CreateAsgBlob(
                                               gfxstream::kAsgConsumerRingStorageSize + 65536));
    ASSERT_OK(GetGoldfishGpu().StartAsg(blob));
    ASSERT_EQ(renderer_->asg_consumers.size(), 1U);
    ASSERT_OK_AND_ASSIGN(const uint32_t pipe_id,
                         GetGoldfishGpu().CreateOpenglesPipe([](const uint8_t*, size_t) {},
                                                             /*on_writable=*/nullptr));
    std::vector<uint8_t> frame(2ULL * 2ULL * 4ULL, 0x44);
    renderer_->SimulatePostFrame(2, 2, frame.data());

    // vm_stop quiesces; the "goldfish_gpu_begin" section's pre_save computes and caches the blob.
    ASSERT_TRUE(GoldfishGpuCoreQuiesce("c_api_snap"));
    EXPECT_EQ(renderer_->asg_consumers[0]->info.callbacks.onUnavailableRead(),
              gfxstream::AsgOnUnavailableReadStatus::kPauseForSnapshot);
    ASSERT_TRUE(GoldfishGpuCorePreSave("c_api_snap"));
    uint8_t* first = nullptr;
    size_t first_size = 0;
    ASSERT_TRUE(GoldfishGpuCoreSave("c_api_snap", &first, &first_size));
    ASSERT_NE(first, nullptr);
    ASSERT_GT(first_size, 0U);
    EXPECT_GE(GoldfishGpuCoreMaxSnapshotSize(), first_size);
    EXPECT_EQ(GoldfishGpuCoreMaxSnapshotSize(), static_cast<size_t>(256U << 20));

    // Blob section put: the cached blob is returned byte-for-byte.
    uint8_t* second = nullptr;
    size_t second_size = 0;
    ASSERT_TRUE(GoldfishGpuCoreSave("c_api_snap", &second, &second_size));
    ASSERT_EQ(second_size, first_size);
    EXPECT_EQ(std::memcmp(first, second, first_size), 0);
    const std::vector<uint8_t> meta(first, first + first_size);
    GoldfishGpuCoreFreeBuffer(second);
    GoldfishGpuCoreFreeBuffer(first);
    GoldfishGpuCoreFreeBuffer(nullptr);

    // "goldfish_gpu_end" section post_save resumes the renderer.
    ASSERT_TRUE(GoldfishGpuCorePostSave("c_api_snap"));
    EXPECT_EQ(renderer_->asg_consumers[0]->info.callbacks.onUnavailableRead(),
              gfxstream::AsgOnUnavailableReadStatus::kResumeAfterSnapshot);

    // Load side: "goldfish_gpu_begin" pre_load, goldfish_address_space restores the blob,
    // goldfish_pipe stages the opengles pipe callback (at MIG_PRI_DEFAULT), then the
    // "goldfish_gpu_end" section (at MIG_PRI_LOW) loads and its post_load resumes the renderer.
    posted_w = 0;
    posted_h = 0;
    ASSERT_TRUE(GoldfishGpuCorePreLoad("c_api_snap"));
    ASSERT_OK_AND_ASSIGN(
            const AsgBlob restored_blob,
            GetGoldfishGpu().RestoreAsgBlob(blob.context_handle,
                                            gfxstream::kAsgConsumerRingStorageSize + 65536));
    GetGoldfishGpu().CloseAsg(blob);
    blob = restored_blob;
    ASSERT_OK(GetGoldfishGpu().RestoreOpenglesPipe(
            pipe_id, [](const uint8_t*, size_t) {},
            /*on_writable=*/nullptr));
    ASSERT_TRUE(GoldfishGpuCoreLoad("c_api_snap", meta.data(), meta.size()));
    ASSERT_TRUE(GoldfishGpuCorePostLoad("c_api_snap"));
    EXPECT_EQ(posted_w, 2U);
    EXPECT_EQ(posted_h, 2U);

    // An unmatched pending restore (a pipe id not present in the GPU snapshot) is rejected by
    // Load().
    ASSERT_TRUE(GoldfishGpuCorePreLoad("c_api_snap"));
    ASSERT_OK(GetGoldfishGpu().RestoreOpenglesPipe(
            pipe_id + 999, [](const uint8_t*, size_t) {},
            /*on_writable=*/nullptr));
    EXPECT_FALSE(GoldfishGpuCoreLoad("c_api_snap", meta.data(), meta.size()));

    // A corrupt blob is rejected through the C ABI (and the renderer is resumed again).
    ASSERT_TRUE(GoldfishGpuCorePreLoad("c_api_snap"));
    std::vector<uint8_t> bad = meta;
    bad[0] ^= 0xFF;
    EXPECT_FALSE(GoldfishGpuCoreLoad("c_api_snap", bad.data(), bad.size()));
    EXPECT_FALSE(GoldfishGpuCoreLoad("c_api_snap", nullptr, 4));

    GetGoldfishGpu().CloseOpenglesPipe(pipe_id);
    GetGoldfishGpu().CloseAsg(blob);
}

TEST_F(GoldfishGpuTest, SnapshotOperationFinishedUndoesQuiesceWithoutPostSave) {
    GoldfishGpuConfig cfg;
    cfg.width = 2;
    cfg.height = 2;
    cfg.guest_api_level = 36;
    ASSERT_OK(GetGoldfishGpu().Start(cfg));
    ASSERT_OK_AND_ASSIGN(const uint32_t pipe_id,
                         GetGoldfishGpu().CreateOpenglesPipe([](const uint8_t*, size_t) {},
                                                             /*on_writable=*/nullptr));

    // A save where a later VMState section failed: Quiesce + PreSave + Save ran, PostSave never
    // did.
    ASSERT_OK(GetGoldfishGpu().Quiesce("snap_a"));
    ASSERT_OK(GetGoldfishGpu().PreSave("snap_a"));
    ASSERT_OK_AND_ASSIGN(const std::vector<uint8_t> first_meta, GetGoldfishGpu().Save("snap_a"));
    EXPECT_TRUE(renderer_->paused_all);
    EXPECT_FALSE(renderer_->resumed_all);

    GetGoldfishGpu().OnSnapshotOperationFinished();
    EXPECT_TRUE(renderer_->resumed_all);
    // A second notification with nothing pending is a no-op.
    renderer_->resumed_all = false;
    GetGoldfishGpu().OnSnapshotOperationFinished();
    EXPECT_FALSE(renderer_->resumed_all);

    // The pipe is no longer paused: a write is delivered to the reader.
    absl::Notification read_after;
    const uint8_t payload[] = {9, 9};
    ASSERT_OK(GetGoldfishGpu().RestoreOpenglesPipe(
            pipe_id,
            [&](const uint8_t*, size_t) {
                if (!read_after.HasBeenNotified()) {
                    read_after.Notify();
                }
            },
            /*on_writable=*/nullptr));
    ASSERT_OK(GetGoldfishGpu().WriteOpenglesPipe(pipe_id, payload, sizeof(payload)));
    ASSERT_TRUE(read_after.WaitForNotificationWithTimeout(absl::Seconds(5)));

    // The next save must produce a fresh blob (one more pipe) instead of the
    // cached one from the failed save.
    ASSERT_OK_AND_ASSIGN(const uint32_t second_pipe,
                         GetGoldfishGpu().CreateOpenglesPipe([](const uint8_t*, size_t) {},
                                                             /*on_writable=*/nullptr));
    renderer_->paused_all = false;
    ASSERT_OK(GetGoldfishGpu().Quiesce("snap_b"));
    EXPECT_TRUE(renderer_->paused_all);
    ASSERT_OK(GetGoldfishGpu().PreSave("snap_b"));
    ASSERT_OK_AND_ASSIGN(const std::vector<uint8_t> second_meta, GetGoldfishGpu().Save("snap_b"));
    EXPECT_NE(first_meta, second_meta);
    EXPECT_EQ(second_meta.size(), first_meta.size() + 8);  // be32 id + be32 channel tag
    ASSERT_OK(GetGoldfishGpu().PostSave("snap_b"));

    // Same for a PreLoad whose Load/PostLoad never ran.
    renderer_->resumed_all = false;
    ASSERT_OK(GetGoldfishGpu().PreLoad("snap_b"));
    EXPECT_TRUE(renderer_->pre_loaded);
    GetGoldfishGpu().OnSnapshotOperationFinished();
    EXPECT_TRUE(renderer_->resumed_all);
    GetGoldfishGpu().CloseOpenglesPipe(pipe_id);
    GetGoldfishGpu().CloseOpenglesPipe(second_pipe);
}

// Offsets of the count fields inside the meta blob written by Save() for the
// state built by SaveStateForBadInputTest(): one ASG consumer, one pipe.
// magic, version, asg_count, {handle, marker}: the pipe_count field.
constexpr size_t kMetaPipeCountOffset = 8 + 4 + 8;

void PutBe32(std::vector<uint8_t>* bytes, size_t offset, uint32_t value) {
    (*bytes)[offset] = static_cast<uint8_t>(value >> 24);
    (*bytes)[offset + 1] = static_cast<uint8_t>(value >> 16);
    (*bytes)[offset + 2] = static_cast<uint8_t>(value >> 8);
    (*bytes)[offset + 3] = static_cast<uint8_t>(value);
}

// The meta blob format itself is exercised in gpu_snapshot_codec_test; this
// checks what the facade adds: a failed Load() resumes what PreLoad() paused,
// a rejected blob creates no render channel, and the intact blob still loads
// afterwards.
TEST_F(GoldfishGpuTest, FailedLoadResumesRendererAndIntactBlobStillLoads) {
    GoldfishGpuConfig cfg;
    cfg.width = 2;
    cfg.height = 2;
    cfg.guest_api_level = 36;
    cfg.snapshot_directory = snap_dir_.path.string();
    ASSERT_OK(GetGoldfishGpu().Start(cfg));
    ASSERT_OK_AND_ASSIGN(
            const AsgBlob blob,
            GetGoldfishGpu().CreateAsgBlob(gfxstream::kAsgConsumerRingStorageSize + 65536));
    ASSERT_OK(GetGoldfishGpu().StartAsg(blob));
    ASSERT_OK_AND_ASSIGN(const uint32_t pipe_id,
                         GetGoldfishGpu().CreateOpenglesPipe([](const uint8_t*, size_t) {},
                                                             /*on_writable=*/nullptr));
    ASSERT_OK(GetGoldfishGpu().Quiesce("snap"));
    ASSERT_OK(GetGoldfishGpu().PreSave("snap"));
    ASSERT_OK_AND_ASSIGN(const std::vector<uint8_t> meta, GetGoldfishGpu().Save("snap"));
    ASSERT_OK(GetGoldfishGpu().PostSave("snap"));

    const auto expect_rejected = [&](const std::vector<uint8_t>& bad, const std::string& what) {
        // PreLoad is idempotent per load attempt; a failed Load re-arms it.
        renderer_->resumed_all = false;
        ASSERT_OK(GetGoldfishGpu().PreLoad("snap"));
        const absl::Status st = GetGoldfishGpu().Load("snap", bad.data(), bad.size());
        EXPECT_THAT(st, StatusIs(absl::StatusCode::kDataLoss)) << what;
        // A failed Load resumes what PreLoad paused; PostLoad never runs and
        // OnSnapshotOperationFinished() must then have nothing left to do.
        EXPECT_TRUE(renderer_->resumed_all) << what;
        renderer_->resumed_all = false;
        GetGoldfishGpu().OnSnapshotOperationFinished();
        EXPECT_FALSE(renderer_->resumed_all) << what;
    };

    expect_rejected(std::vector<uint8_t>(meta.begin(), meta.begin() + 9), "truncated blob");

    std::vector<uint8_t> bad = meta;
    PutBe32(&bad, kMetaPipeCountOffset, 0xffffffff);
    const size_t channels_before = renderer_->channels.size();
    expect_rejected(bad, "pipe_count = 0xffffffff");
    // No render channel (and thus no render thread) was created for the bogus count.
    EXPECT_EQ(renderer_->channels.size(), channels_before);

    // The intact blob still loads after the rejected attempts.
    ASSERT_OK(GetGoldfishGpu().PreLoad("snap"));
    ASSERT_OK(GetGoldfishGpu().Load("snap", meta.data(), meta.size()));
    ASSERT_OK(GetGoldfishGpu().PostLoad("snap"));
    EXPECT_EQ(renderer_->asg_consumers.size(), 1U);
    GetGoldfishGpu().CloseOpenglesPipe(pipe_id);
    GetGoldfishGpu().CloseAsg(blob);
}

// Without a snapshot directory Save() only drives Renderer::save() into a
// discarded stream, so a meta blob cannot be loaded back: Load() must refuse
// (FAILED_PRECONDITION) before creating any ASG consumer or render channel
// against the unrestored renderer, and must resume what PreLoad() paused.
TEST_F(GoldfishGpuTest, InMemoryModeRefusesToLoadMetaBlob) {
    GoldfishGpuConfig cfg;
    cfg.width = 2;
    cfg.height = 2;
    cfg.guest_api_level = 36;
    ASSERT_OK(GetGoldfishGpu().Start(cfg));
    ASSERT_OK_AND_ASSIGN(const uint32_t pipe_id,
                         GetGoldfishGpu().CreateOpenglesPipe([](const uint8_t*, size_t) {},
                                                             /*on_writable=*/nullptr));
    ASSERT_OK(GetGoldfishGpu().Quiesce("snap"));
    ASSERT_OK(GetGoldfishGpu().PreSave("snap"));
    ASSERT_OK_AND_ASSIGN(const std::vector<uint8_t> meta, GetGoldfishGpu().Save("snap"));
    ASSERT_OK(GetGoldfishGpu().PostSave("snap"));

    renderer_->resumed_all = false;
    ASSERT_OK(GetGoldfishGpu().PreLoad("snap"));
    const size_t channels_before = renderer_->channels.size();
    EXPECT_THAT(GetGoldfishGpu().Load("snap", meta.data(), meta.size()),
                StatusIs(absl::StatusCode::kFailedPrecondition,
                         HasSubstr("no snapshot directory configured")));
    EXPECT_EQ(renderer_->channels.size(), channels_before);
    EXPECT_TRUE(renderer_->resumed_all);

    // An empty blob (no GPU state to restore) is still fine in-memory.
    ASSERT_OK(GetGoldfishGpu().PreLoad("snap"));
    ASSERT_OK(GetGoldfishGpu().Load("snap", nullptr, 0));
    ASSERT_OK(GetGoldfishGpu().PostLoad("snap"));
    GetGoldfishGpu().CloseOpenglesPipe(pipe_id);
}

TEST_F(GoldfishGpuTest, QuiesceBeforeSaveAndLoadAndPauseResume) {
    GoldfishGpuConfig cfg;
    cfg.width = 2;
    cfg.height = 2;
    cfg.guest_api_level = 36;
    cfg.snapshot_directory = snap_dir_.path.string();
    ASSERT_OK(GetGoldfishGpu().Start(cfg));
    ASSERT_OK_AND_ASSIGN(
            const AsgBlob blob,
            GetGoldfishGpu().CreateAsgBlob(gfxstream::kAsgConsumerRingStorageSize + 65536));
    ASSERT_OK(GetGoldfishGpu().StartAsg(blob));

    // 1. Plain VM pause/resume (vm_stop(RUN_STATE_PAUSED) -> vm_start()):
    //    GoldfishGpuCoreQuiesce(nullptr) pauses the renderer, and
    //    GoldfishGpuCoreOnSnapshotFinished() resumes it when no snapshot ran.
    renderer_->paused_all = false;
    renderer_->resumed_all = false;
    ASSERT_TRUE(GoldfishGpuCoreQuiesce(nullptr));
    EXPECT_TRUE(renderer_->paused_all);
    GoldfishGpuCoreOnSnapshotFinished();
    EXPECT_TRUE(renderer_->resumed_all);

    // 2. Save path: vm_stop(RUN_STATE_SAVE_VM) calls GoldfishGpuCoreQuiesce(nullptr)
    //    before the RAM pass, followed by GoldfishGpuCorePreSave("snap") from
    //    the "goldfish_gpu_begin" VMState section (idempotent quiesce + stream
    //    save) and GoldfishGpuCoreSave/PostSave from "goldfish_gpu_end".
    renderer_->paused_all = false;
    ASSERT_TRUE(GoldfishGpuCoreQuiesce(nullptr));
    EXPECT_TRUE(renderer_->paused_all);
    renderer_->paused_all = false;
    ASSERT_TRUE(GoldfishGpuCorePreSave("snap"));
    EXPECT_FALSE(renderer_->paused_all);
    uint8_t* meta = nullptr;
    size_t meta_size = 0;
    ASSERT_TRUE(GoldfishGpuCoreSave("snap", &meta, &meta_size));
    ASSERT_TRUE(GoldfishGpuCorePostSave("snap"));

    // 3. Load path: vm_stop(RUN_STATE_RESTORE_VM) calls GoldfishGpuCoreQuiesce(nullptr),
    //    and GoldfishGpuCorePreLoad("snap") unparks the paused threads before
    //    tearing them down in preLoad().
    renderer_->resumed_all = false;
    ASSERT_TRUE(GoldfishGpuCoreQuiesce(nullptr));
    ASSERT_TRUE(GoldfishGpuCorePreLoad("snap"));
    EXPECT_TRUE(renderer_->resumed_all);
    ASSERT_TRUE(GoldfishGpuCoreLoad("snap", meta, meta_size));
    ASSERT_TRUE(GoldfishGpuCorePostLoad("snap"));
    GoldfishGpuCoreFreeBuffer(meta);

    GetGoldfishGpu().CloseAsg(blob);
}

TEST_F(GoldfishGpuTest, CAbiLifecycleStartFlushAndStop) {
    char err_buf[128] = {0};
    // Guest API level 0 is rejected and populates err_buf.
    EXPECT_FALSE(GoldfishGpuCoreStart(/*width=*/2, /*height=*/2, /*secondary_width=*/0,
                                      /*secondary_height=*/0, /*guest_api_level=*/0, nullptr,
                                      nullptr, nullptr, nullptr, err_buf, sizeof(err_buf)));
    EXPECT_THAT(std::string_view(err_buf), HasSubstr("guest_api_level"));

    struct Posted {
        uint32_t head = 99;
        uint32_t w = 0;
        uint32_t h = 0;
    } posted;
    auto on_frame =
            +[](void* opaque, uint32_t head, uint32_t w, uint32_t h, const uint8_t* /*bgra*/) {
                auto* out = static_cast<Posted*>(opaque);
                out->head = head;
                out->w = w;
                out->h = h;
            };
    ASSERT_TRUE(GoldfishGpuCoreStart(/*width=*/4, /*height=*/2, /*secondary_width=*/2,
                                     /*secondary_height=*/3, /*guest_api_level=*/36,
                                     "Vulkan:disabled", nullptr, on_frame, &posted, err_buf,
                                     sizeof(err_buf)));
    std::vector<uint8_t> inner_frame(4ULL * 2ULL * 4ULL, 0x11);
    renderer_->SimulatePostFrameForDisplay(/*display_id=*/0, 4, 2, inner_frame.data());
    EXPECT_EQ(posted.head, 0U);
    EXPECT_EQ(posted.w, 4U);
    EXPECT_EQ(posted.h, 2U);

    std::vector<uint8_t> outer_frame(2ULL * 3ULL * 4ULL, 0x22);
    renderer_->SimulatePostFrameForDisplay(/*display_id=*/6, 2, 3, outer_frame.data());
    EXPECT_EQ(posted.head, 1U);
    EXPECT_EQ(posted.w, 2U);
    EXPECT_EQ(posted.h, 3U);

    MockRenderer::flushed_display_ids_.clear();
    GoldfishGpuCoreFlush();
    EXPECT_THAT(MockRenderer::flushed_display_ids_, ::testing::ElementsAre(0, 6));

    GoldfishGpuCoreStopForProcessExit();
    GoldfishGpuCoreStop();
}

TEST_F(GoldfishGpuTest, FoldableSnapshotRestoresFrameToLastPostedDisplay) {
    struct Posted {
        int calls = 0;
        uint32_t w = 0;
        uint32_t h = 0;
    };
    Posted primary;
    Posted secondary;
    auto run_round_trip = [&](uint32_t width, uint32_t height, bool unfold_before_save,
                              const char* name) {
        GoldfishGpuConfig cfg;
        cfg.width = width;
        cfg.height = height;
        cfg.secondary_width = 2;
        cfg.secondary_height = 3;
        cfg.guest_api_level = 36;
        cfg.snapshot_directory = snap_dir_.path.string();
        cfg.on_post = [&](uint32_t w, uint32_t h, const uint8_t*) {
            ++primary.calls;
            primary.w = w;
            primary.h = h;
        };
        cfg.secondary_on_post = [&](uint32_t w, uint32_t h, const uint8_t*) {
            ++secondary.calls;
            secondary.w = w;
            secondary.h = h;
        };
        ASSERT_OK(GetGoldfishGpu().Start(cfg));
        primary = Posted{};
        secondary = Posted{};

        // Exercise both caches populated (0 -> 6, and optionally 6 -> 0 before save).
        std::vector<uint8_t> inner_frame(static_cast<size_t>(width) * height * 4ULL, 0x11);
        renderer_->SimulatePostFrameForDisplay(/*display_id=*/0, static_cast<int>(width),
                                               static_cast<int>(height), inner_frame.data());
        std::vector<uint8_t> outer_frame(2ULL * 3ULL * 4ULL, 0x22);
        renderer_->SimulatePostFrameForDisplay(/*display_id=*/6, 2, 3, outer_frame.data());
        if (unfold_before_save) {
            renderer_->SimulatePostFrameForDisplay(/*display_id=*/0, static_cast<int>(width),
                                                   static_cast<int>(height), inner_frame.data());
        } else {
            // A trailing async flush on display 0 (pixels == nullptr) must not overwrite
            // last_posted_display_id_ after display 6 has already posted.
            renderer_->SimulatePostFrameForDisplay(/*display_id=*/0, static_cast<int>(width),
                                                   static_cast<int>(height), /*pixels=*/nullptr);
        }

        ASSERT_TRUE(GoldfishGpuCoreQuiesce(name));
        // Runtime flush while quiesced is a no-op; PreSave explicitly drains both pipelines.
        MockRenderer::flushed_display_ids_.clear();
        GoldfishGpuCoreFlush();
        EXPECT_TRUE(MockRenderer::flushed_display_ids_.empty());
        ASSERT_TRUE(GoldfishGpuCorePreSave(name));
        EXPECT_EQ(MockRenderer::flushed_display_ids_.size(), 2U);
        uint8_t* meta = nullptr;
        size_t meta_size = 0;
        ASSERT_TRUE(GoldfishGpuCoreSave(name, &meta, &meta_size));
        ASSERT_TRUE(GoldfishGpuCorePostSave(name));

        primary = Posted{};
        secondary = Posted{};
        ASSERT_TRUE(GoldfishGpuCorePreLoad(name));
        ASSERT_TRUE(GoldfishGpuCoreLoad(name, meta, meta_size));
        ASSERT_TRUE(GoldfishGpuCorePostLoad(name));
        GoldfishGpuCoreFreeBuffer(meta);
        GetGoldfishGpu().Stop();
    };

    // 0 -> 6 with distinct geometry: restored frame is replayed on the outer display.
    run_round_trip(/*width=*/4, /*height=*/2, /*unfold_before_save=*/false, "fold_snap");
    EXPECT_EQ(secondary.calls, 1);
    EXPECT_EQ(secondary.w, 2U);
    EXPECT_EQ(secondary.h, 3U);
    EXPECT_EQ(primary.calls, 0);

    // 0 -> 6 -> 0 unfold before save: restored frame is replayed on the primary display.
    run_round_trip(/*width=*/4, /*height=*/2, /*unfold_before_save=*/true, "unfold_snap");
    EXPECT_EQ(primary.calls, 1);
    EXPECT_EQ(primary.w, 4U);
    EXPECT_EQ(primary.h, 2U);
    EXPECT_EQ(secondary.calls, 0);

    // Identical geometry is ambiguous; the restored frame falls back to the primary display.
    run_round_trip(/*width=*/2, /*height=*/3, /*unfold_before_save=*/false, "fold_snap_tie");
    EXPECT_EQ(primary.calls, 1);
    EXPECT_EQ(primary.w, 2U);
    EXPECT_EQ(primary.h, 3U);
    EXPECT_EQ(secondary.calls, 0);
}

TEST_F(GoldfishGpuTest, VerifyModeConfigAndEnvOverride) {
    test_sys_.EnvSet("ANDROID_EMU_GOLDFISH_GPU_VERIFY", "");
    GoldfishGpuConfig cfg;
    cfg.width = 2;
    cfg.height = 2;
    cfg.guest_api_level = 36;
    ASSERT_OK(GetGoldfishGpu().Start(cfg));
    EXPECT_EQ(GetGoldfishGpu().GetVerifyMode(), GoldfishGpuVerifyMode::kLog);

    GetGoldfishGpu().SetVerifyMode(GoldfishGpuVerifyMode::kEnforce);
    EXPECT_EQ(GetGoldfishGpu().GetVerifyMode(), GoldfishGpuVerifyMode::kEnforce);

    // The environment overrides cfg.verify_mode (aliases: renderer_config_test).
    test_sys_.EnvSet("ANDROID_EMU_GOLDFISH_GPU_VERIFY", "off");
    ASSERT_OK(GetGoldfishGpu().Start(cfg));
    EXPECT_EQ(GetGoldfishGpu().GetVerifyMode(), GoldfishGpuVerifyMode::kOff);
}

// Production same-session reload: goldfish_address_space restores the blob
// for a handle while the entry from before the load is still registered, and
// the old blob is only retired (RCU-deferred CloseAsg) after the GPU Load.
TEST_F(GoldfishGpuTest, SameSessionReloadRetiresOldBlobAfterLoad) {
    GoldfishGpuConfig cfg;
    cfg.width = 2;
    cfg.height = 2;
    cfg.guest_api_level = 36;
    cfg.snapshot_directory = snap_dir_.path.string();
    ASSERT_OK(GetGoldfishGpu().Start(cfg));
    ASSERT_OK_AND_ASSIGN(
            const AsgBlob old_blob,
            GetGoldfishGpu().CreateAsgBlob(gfxstream::kAsgConsumerRingStorageSize + 65536));
    ASSERT_OK(GetGoldfishGpu().StartAsg(old_blob));

    ASSERT_OK(GetGoldfishGpu().Quiesce("snap"));
    ASSERT_OK(GetGoldfishGpu().PreSave("snap"));
    ASSERT_OK_AND_ASSIGN(const std::vector<uint8_t> meta, GetGoldfishGpu().Save("snap"));
    ASSERT_OK(GetGoldfishGpu().PostSave("snap"));

    // vm_stop quiesces, then the quiesce section's pre_load runs.
    ASSERT_TRUE(GoldfishGpuCoreQuiesce(nullptr));
    ASSERT_OK(GetGoldfishGpu().PreLoad("snap"));
    ASSERT_OK_AND_ASSIGN(
            const AsgBlob new_blob,
            GetGoldfishGpu().RestoreAsgBlob(old_blob.context_handle,
                                            gfxstream::kAsgConsumerRingStorageSize + 65536));
    EXPECT_NE(new_blob.blob_id, old_blob.blob_id);
    ASSERT_OK(GetGoldfishGpu().Load("snap", meta.data(), meta.size()));
    ASSERT_EQ(renderer_->asg_consumers.size(), 1U);
    void* const restored_consumer = renderer_->asg_consumers[0].get();

    // The deferred retire of the old blob must not evict the restored one.
    GetGoldfishGpu().CloseAsg(old_blob);
    ASSERT_OK(GetGoldfishGpu().PostLoad("snap"));
    ASSERT_OK(GetGoldfishGpu().VerifySteadyState());
    ASSERT_EQ(renderer_->asg_consumers.size(), 1U);
    EXPECT_EQ(renderer_->asg_consumers[0].get(), restored_consumer);
    ASSERT_OK(GetGoldfishGpu().PingAsg(new_blob));

    GetGoldfishGpu().CloseAsg(new_blob);
    WaitForAsgDestroysForTesting();
    EXPECT_EQ(renderer_->DestroyCount(restored_consumer), 1);
    ASSERT_OK(GetGoldfishGpu().VerifySteadyState());
}

// Regression test for b/584581856: CloseAsg() runs on QEMU's call_rcu thread
// with the BQL held even during normal runtime (SnapshotPhase::kRunning).
// addressSpaceGraphicsConsumerDestroy() joins the consumer's RenderThread,
// which may itself wait on the BQL (via BAR 1 unmap, guest vCPU ring drain, or
// ProcessCleanupThread lock chains). CloseAsg() must therefore wake the
// consumer with kExit and return immediately without blocking on
// addressSpaceGraphicsConsumerDestroy(), and Quiesce()/PreLoad() must drain
// any in-flight async consumer destroy before snapshotting/reloading.
TEST_F(GoldfishGpuTest, CloseAsgWhileRunningDoesNotBlockCallerUnderBql) {
    GoldfishGpuConfig cfg;
    cfg.width = 2;
    cfg.height = 2;
    cfg.guest_api_level = 36;
    cfg.snapshot_directory = snap_dir_.path.string();
    ASSERT_OK(GetGoldfishGpu().Start(cfg));
    ASSERT_OK_AND_ASSIGN(
            const AsgBlob blob,
            GetGoldfishGpu().CreateAsgBlob(gfxstream::kAsgConsumerRingStorageSize + 65536));
    ASSERT_OK(GetGoldfishGpu().StartAsg(blob));
    ASSERT_EQ(renderer_->asg_consumers.size(), 1U);
    void* const consumer = renderer_->asg_consumers[0].get();
    auto on_unavailable_read = renderer_->asg_consumers[0]->info.callbacks.onUnavailableRead;

    absl::Notification render_thread_exited;
    std::thread render_thread([&]() {
        EXPECT_EQ(on_unavailable_read(), gfxstream::AsgOnUnavailableReadStatus::kExit);
        render_thread_exited.Notify();
    });

    BlockingHook destroy_gate([this](std::function<void()> cb) {
        renderer_->SetOnAsgConsumerDestroy(std::move(cb));
    });

    absl::Notification close_asg_returned;
    std::thread call_rcu([&]() {
        GetGoldfishGpu().CloseAsg(blob);
        close_asg_returned.Notify();
    });

    // CloseAsg() must return while `destroy_gate` is still blocked, and must
    // wake the consumer's onUnavailableRead() with kExit immediately.
    EXPECT_TRUE(close_asg_returned.WaitForNotificationWithTimeout(absl::Seconds(1)));
    EXPECT_TRUE(render_thread_exited.WaitForNotificationWithTimeout(absl::Seconds(1)));
    EXPECT_TRUE(destroy_gate.WaitUntilStarted(absl::Seconds(1)));

    // Release the simulated BQL while Quiesce() drains the in-flight destroy.
    std::thread releaser([&]() {
        absl::SleepFor(absl::Milliseconds(50));
        destroy_gate.AllowToFinish();
    });
    ASSERT_OK(GetGoldfishGpu().Quiesce("snap"));
    EXPECT_EQ(renderer_->DestroyCount(consumer), 1);
    EXPECT_TRUE(renderer_->asg_consumers.empty());
    GetGoldfishGpu().OnSnapshotOperationFinished();
    ASSERT_OK(GetGoldfishGpu().VerifySteadyState());

    call_rcu.join();
    render_thread.join();
    releaser.join();
}

// Runtime CloseAsg() consumer teardown must finish before Stop() calls
// renderer->stop(/*wait=*/true), never while/after the renderer is stopped.
TEST_F(GoldfishGpuTest, StopDrainsRuntimeClosedAsgBeforeStoppingRenderer) {
    GoldfishGpuConfig cfg;
    cfg.width = 2;
    cfg.height = 2;
    cfg.guest_api_level = 36;
    ASSERT_OK(GetGoldfishGpu().Start(cfg));
    ASSERT_OK_AND_ASSIGN(
            const AsgBlob blob,
            GetGoldfishGpu().CreateAsgBlob(gfxstream::kAsgConsumerRingStorageSize + 65536));
    ASSERT_OK(GetGoldfishGpu().StartAsg(blob));
    ASSERT_EQ(renderer_->asg_consumers.size(), 1U);
    void* const consumer = renderer_->asg_consumers[0].get();

    BlockingHook destroy_gate([this](std::function<void()> cb) {
        renderer_->SetOnAsgConsumerDestroy(std::move(cb));
    });

    GetGoldfishGpu().CloseAsg(blob);
    ASSERT_TRUE(destroy_gate.WaitUntilStarted(absl::Seconds(1)));

    absl::Notification stop_finished;
    std::thread stopper([&]() {
        GetGoldfishGpu().Stop();
        stop_finished.Notify();
    });

    // Stop() must block draining the runtime-closed ASG consumer BEFORE calling
    // renderer->stop(true).
    EXPECT_FALSE(stop_finished.WaitForNotificationWithTimeout(absl::Milliseconds(50)));
    EXPECT_FALSE(renderer_->stopped.load(std::memory_order_acquire));

    destroy_gate.AllowToFinish();
    EXPECT_TRUE(stop_finished.WaitForNotificationWithTimeout(absl::Seconds(1)));
    stopper.join();

    EXPECT_EQ(renderer_->DestroyCount(consumer), 1);
    EXPECT_TRUE(renderer_->stopped.load(std::memory_order_acquire));
    EXPECT_FALSE(renderer_->WasAnyAsgDestroyedAfterStop());
}

// Quiesce() must drain runtime-closed ASG consumer teardowns without blocking
// on a pending GLProcessPipe cleanup (which waits for guest render threads that
// cannot exit while vCPUs are halted for snapshot capture).
TEST_F(GoldfishGpuTest, QuiesceDrainsRuntimeAsgDestroyWithoutBlockingOnProcessCleanup) {
    GoldfishGpuConfig cfg;
    cfg.width = 2;
    cfg.height = 2;
    cfg.guest_api_level = 36;
    cfg.snapshot_directory = snap_dir_.path.string();
    ASSERT_OK(GetGoldfishGpu().Start(cfg));

    BlockingHook proc_cleanup_gate([this](std::function<void()> cb) {
        renderer_->SetOnCleanupProcGLObjects(std::move(cb));
    });

    const uint64_t puid = GetGoldfishGpu().CreateProcessContext();
    GetGoldfishGpu().DestroyProcessContext(puid);
    ASSERT_TRUE(proc_cleanup_gate.WaitUntilStarted(absl::Seconds(1)));

    ASSERT_OK_AND_ASSIGN(
            const AsgBlob blob,
            GetGoldfishGpu().CreateAsgBlob(gfxstream::kAsgConsumerRingStorageSize + 65536));
    ASSERT_OK(GetGoldfishGpu().StartAsg(blob));
    ASSERT_EQ(renderer_->asg_consumers.size(), 1U);
    void* const consumer = renderer_->asg_consumers[0].get();
    GetGoldfishGpu().CloseAsg(blob);

    // Quiesce() must complete promptly even while cleanupProcGLObjects(puid) is
    // blocked, and must still drain the runtime-closed ASG consumer teardown.
    absl::Notification quiesce_finished;
    std::thread quiescer([&]() {
        EXPECT_OK(GetGoldfishGpu().Quiesce("snap"));
        quiesce_finished.Notify();
    });
    EXPECT_TRUE(quiesce_finished.WaitForNotificationWithTimeout(absl::Seconds(1)));
    quiescer.join();
    EXPECT_EQ(renderer_->DestroyCount(consumer), 1);

    GetGoldfishGpu().OnSnapshotOperationFinished();
    proc_cleanup_gate.AllowToFinish();
    WaitForProcessCleanupsForTesting();
    {
        absl::MutexLock lock(&renderer_->proc_cleanup_mu);
        ASSERT_EQ(renderer_->cleaned_puids.size(), 1U);
        EXPECT_EQ(renderer_->cleaned_puids[0], puid);
    }
}

// PreLoad() must drain in-flight runtime CloseAsg() consumer teardowns before
// calling renderer->preLoad().
TEST_F(GoldfishGpuTest, PreLoadDrainsRuntimeClosedAsgBeforePreLoadingRenderer) {
    GoldfishGpuConfig cfg;
    cfg.width = 2;
    cfg.height = 2;
    cfg.guest_api_level = 36;
    ASSERT_OK(GetGoldfishGpu().Start(cfg));
    ASSERT_OK_AND_ASSIGN(
            const AsgBlob blob,
            GetGoldfishGpu().CreateAsgBlob(gfxstream::kAsgConsumerRingStorageSize + 65536));
    ASSERT_OK(GetGoldfishGpu().StartAsg(blob));
    ASSERT_EQ(renderer_->asg_consumers.size(), 1U);
    void* const consumer = renderer_->asg_consumers[0].get();

    BlockingHook destroy_gate([this](std::function<void()> cb) {
        renderer_->SetOnAsgConsumerDestroy(std::move(cb));
    });

    GetGoldfishGpu().CloseAsg(blob);
    ASSERT_TRUE(destroy_gate.WaitUntilStarted(absl::Seconds(1)));

    absl::Notification pre_load_finished;
    std::thread pre_loader([&]() {
        EXPECT_OK(GetGoldfishGpu().PreLoad("snap"));
        pre_load_finished.Notify();
    });

    EXPECT_FALSE(pre_load_finished.WaitForNotificationWithTimeout(absl::Milliseconds(50)));
    EXPECT_FALSE(renderer_->pre_loaded.load(std::memory_order_acquire));

    destroy_gate.AllowToFinish();
    EXPECT_TRUE(pre_load_finished.WaitForNotificationWithTimeout(absl::Seconds(1)));
    pre_loader.join();

    EXPECT_EQ(renderer_->DestroyCount(consumer), 1);
    EXPECT_TRUE(renderer_->pre_loaded.load(std::memory_order_acquire));
    GetGoldfishGpu().OnSnapshotOperationFinished();
    ASSERT_OK(GetGoldfishGpu().VerifySteadyState());
}

// If a concurrent call_rcu CloseAsg() runs after Quiesce() entered kQuiesced
// (for example, while Quiesce() is draining an earlier runtime ASG destroy)
// and before PauseAll()/WaitAllPaused(), the newly retired consumer's render
// thread is still live and must also be paused and waited-for before Quiesce()
// returns, without saving the retired blob into the snapshot.
TEST_F(GoldfishGpuTest, QuiescePausesAndWaitsForAsgClosedConcurrentlyWhileDraining) {
    GoldfishGpuConfig cfg;
    cfg.width = 2;
    cfg.height = 2;
    cfg.guest_api_level = 36;
    cfg.snapshot_directory = snap_dir_.path.string();
    ASSERT_OK(GetGoldfishGpu().Start(cfg));

    ASSERT_OK_AND_ASSIGN(
            const AsgBlob blob1,
            GetGoldfishGpu().CreateAsgBlob(gfxstream::kAsgConsumerRingStorageSize + 65536));
    ASSERT_OK(GetGoldfishGpu().StartAsg(blob1));
    ASSERT_OK_AND_ASSIGN(
            const AsgBlob blob2,
            GetGoldfishGpu().CreateAsgBlob(gfxstream::kAsgConsumerRingStorageSize + 65536));
    ASSERT_OK(GetGoldfishGpu().StartAsg(blob2));
    ASSERT_EQ(renderer_->asg_consumers.size(), 2U);
    void* const consumer1 = renderer_->asg_consumers[0].get();
    auto* const consumer2 = renderer_->asg_consumers[1].get();

    BlockingHook destroy1_gate([this](std::function<void()> cb) {
        renderer_->SetOnAsgConsumerDestroy(std::move(cb));
    });

    // Close blob1 while running so its destroy blocks on the worker loop.
    GetGoldfishGpu().CloseAsg(blob1);
    ASSERT_TRUE(destroy1_gate.WaitUntilStarted(absl::Seconds(1)));

    // Start Quiesce(): it transitions phase_ to kQuiesced and blocks waiting
    // for blob1's in-flight destroy before PauseAll()/WaitAllPaused().
    absl::Notification quiesce_finished;
    std::thread quiescer([&]() {
        EXPECT_OK(GetGoldfishGpu().Quiesce("snap"));
        quiesce_finished.Notify();
    });
    // Wait deterministically until Quiesce() has entered SnapshotPhase::kQuiesced
    // under mu_ (ReadColorBuffer flips from OK to UNAVAILABLE at the exact same
    // `!phase_.IsRunning()` transition that CloseAsg() checks), while Quiesce()
    // remains blocked in FlushAsgDestroyLoop() on blob1.
    const absl::Time deadline = absl::Now() + absl::Seconds(5);
    uint8_t probe_pixel[4] = {};
    while (GetGoldfishGpu().ReadColorBuffer(1, 1, 1, probe_pixel, sizeof(probe_pixel)).ok()) {
        ASSERT_LT(absl::Now(), deadline) << "Timed out waiting for Quiesce() to enter kQuiesced";
        std::this_thread::yield();
    }
    ASSERT_THAT(GetGoldfishGpu().ReadColorBuffer(1, 1, 1, probe_pixel, sizeof(probe_pixel)),
                StatusIs(absl::StatusCode::kUnavailable));
    EXPECT_FALSE(quiesce_finished.HasBeenNotified());

    // Concurrent call_rcu CloseAsg(blob2) sees !phase_.IsRunning() and retires
    // blob2 before PauseAll() runs.
    GetGoldfishGpu().CloseAsg(blob2);
    EXPECT_EQ(renderer_->DestroyCount(consumer2), 0);

    // Unblock blob1's destroy so Quiesce() proceeds through PauseAll/WaitAllPaused.
    destroy1_gate.Reset();
    destroy1_gate.AllowToFinish();
    EXPECT_TRUE(quiesce_finished.WaitForNotificationWithTimeout(absl::Seconds(1)));
    quiescer.join();

    EXPECT_EQ(renderer_->DestroyCount(consumer1), 1);
    // Retired blob2's consumer must have been paused AND waited-for in Quiesce().
    ASSERT_TRUE(consumer2->pre_saved);
    EXPECT_EQ(consumer2->save_calls, 1);
    EXPECT_EQ(consumer2->info.callbacks.onUnavailableRead(),
              gfxstream::AsgOnUnavailableReadStatus::kPauseForSnapshot);

    // PreSave/Save must NOT write retired blob2 a second time into the snapshot,
    // and PostSave must unpark and destroy consumer2 cleanly.
    ASSERT_OK(GetGoldfishGpu().PreSave("snap"));
    EXPECT_EQ(consumer2->save_calls, 1);
    ASSERT_OK_AND_ASSIGN(const std::vector<uint8_t> meta, GetGoldfishGpu().Save("snap"));
    ASSERT_OK(GetGoldfishGpu().PostSave("snap"));
    EXPECT_EQ(renderer_->DestroyCount(consumer2), 1);
    ASSERT_OK(GetGoldfishGpu().VerifySteadyState());

    ASSERT_OK(GetGoldfishGpu().PreLoad("snap"));
    ASSERT_OK(GetGoldfishGpu().Load("snap", meta.data(), meta.size()));
    ASSERT_OK(GetGoldfishGpu().PostLoad("snap"));
    EXPECT_TRUE(renderer_->asg_consumers.empty());
    ASSERT_OK(GetGoldfishGpu().VerifySteadyState());
}

// Regression test for CloseAsg() racing PostSave() / ResumeAll(): QEMU drops
// the BQL around PostSave(), so call_rcu can run CloseAsg() while ResumeAll()
// is calling addressSpaceGraphicsConsumerPostSave(consumer). CloseAsg() must
// stay in retire mode until ResumeAll() completes rather than destroying the
// consumer concurrently on `asg_destroy_loop_`.
TEST_F(GoldfishGpuTest, ConcurrentCloseAsgDuringPostSaveRetiresUntilResumeFinishes) {
    GoldfishGpuConfig cfg;
    cfg.width = 2;
    cfg.height = 2;
    cfg.guest_api_level = 36;
    cfg.snapshot_directory = snap_dir_.path.string();
    ASSERT_OK(GetGoldfishGpu().Start(cfg));
    ASSERT_OK_AND_ASSIGN(
            const AsgBlob blob,
            GetGoldfishGpu().CreateAsgBlob(gfxstream::kAsgConsumerRingStorageSize + 65536));
    ASSERT_OK(GetGoldfishGpu().StartAsg(blob));
    ASSERT_EQ(renderer_->asg_consumers.size(), 1U);
    void* const consumer = renderer_->asg_consumers[0].get();

    ASSERT_OK(GetGoldfishGpu().Quiesce("snap"));
    ASSERT_OK(GetGoldfishGpu().PreSave("snap"));
    ASSERT_OK_AND_ASSIGN(const std::vector<uint8_t> meta, GetGoldfishGpu().Save("snap"));
    (void)meta;

    BlockingHook post_save_gate([this](std::function<void()> cb) {
        renderer_->SetOnAsgConsumerPostSave(std::move(cb));
    });

    std::thread post_saver([&]() { EXPECT_OK(GetGoldfishGpu().PostSave("snap")); });
    absl::Cleanup join_post_saver = [&] {
        post_save_gate.Reset();
        post_save_gate.AllowToFinish();
        if (post_saver.joinable()) {
            post_saver.join();
        }
    };
    ASSERT_TRUE(post_save_gate.WaitUntilStarted(absl::Seconds(1)));

    // PostSave() is currently inside addressSpaceGraphicsConsumerPostSave(consumer).
    // A concurrent CloseAsg(blob) must retire `blob` instead of destroying
    // `consumer` concurrently on `asg_destroy_loop_`.
    GetGoldfishGpu().CloseAsg(blob);
    WaitForAsgDestroysForTesting();
    EXPECT_EQ(renderer_->DestroyCount(consumer), 0);

    std::move(join_post_saver).Invoke();

    EXPECT_FALSE(renderer_->WasAnyAsgUsedAfterDestroy());
    EXPECT_EQ(renderer_->DestroyCount(consumer), 1);
    ASSERT_OK(GetGoldfishGpu().VerifySteadyState());
}

// Regression test for CloseAsg() racing PostLoad() / ReloadRingConfigs(): QEMU
// drops the BQL around PostLoad(), so call_rcu can run CloseAsg() while
// ReloadRingConfigs() is calling addressSpaceGraphicsConsumerReloadRingConfig().
// CloseAsg() must stay in retire mode until ReloadRingConfigs() and resumeAll()
// complete rather than destroying the consumer concurrently on `asg_destroy_loop_`.
TEST_F(GoldfishGpuTest, ConcurrentCloseAsgDuringPostLoadRetiresUntilReloadFinishes) {
    GoldfishGpuConfig cfg;
    cfg.width = 2;
    cfg.height = 2;
    cfg.guest_api_level = 36;
    cfg.snapshot_directory = snap_dir_.path.string();
    ASSERT_OK(GetGoldfishGpu().Start(cfg));
    ASSERT_OK_AND_ASSIGN(
            const AsgBlob old_blob,
            GetGoldfishGpu().CreateAsgBlob(gfxstream::kAsgConsumerRingStorageSize + 65536));
    ASSERT_OK(GetGoldfishGpu().StartAsg(old_blob));

    ASSERT_OK(GetGoldfishGpu().Quiesce("snap"));
    ASSERT_OK(GetGoldfishGpu().PreSave("snap"));
    ASSERT_OK_AND_ASSIGN(const std::vector<uint8_t> meta, GetGoldfishGpu().Save("snap"));
    ASSERT_OK(GetGoldfishGpu().PostSave("snap"));

    ASSERT_OK(GetGoldfishGpu().PreLoad("snap"));
    ASSERT_OK_AND_ASSIGN(
            const AsgBlob restored_blob,
            GetGoldfishGpu().RestoreAsgBlob(old_blob.context_handle,
                                            gfxstream::kAsgConsumerRingStorageSize + 65536));
    GetGoldfishGpu().CloseAsg(old_blob);
    ASSERT_OK(GetGoldfishGpu().Load("snap", meta.data(), meta.size()));
    ASSERT_EQ(renderer_->asg_consumers.size(), 1U);
    void* const restored_consumer = renderer_->asg_consumers[0].get();

    BlockingHook reload_gate([this](std::function<void()> cb) {
        renderer_->SetOnAsgConsumerReloadRingConfig(std::move(cb));
    });

    std::thread post_loader([&]() { EXPECT_OK(GetGoldfishGpu().PostLoad("snap")); });
    absl::Cleanup join_post_loader = [&] {
        reload_gate.Reset();
        reload_gate.AllowToFinish();
        if (post_loader.joinable()) {
            post_loader.join();
        }
    };
    ASSERT_TRUE(reload_gate.WaitUntilStarted(absl::Seconds(1)));

    // PostLoad() is currently inside addressSpaceGraphicsConsumerReloadRingConfig().
    GetGoldfishGpu().CloseAsg(restored_blob);
    WaitForAsgDestroysForTesting();
    EXPECT_EQ(renderer_->DestroyCount(restored_consumer), 0);

    std::move(join_post_loader).Invoke();

    EXPECT_FALSE(renderer_->WasAnyAsgUsedAfterDestroy());
    EXPECT_EQ(renderer_->DestroyCount(restored_consumer), 1);
    ASSERT_OK(GetGoldfishGpu().VerifySteadyState());
}

// An RCU-deferred CloseAsg() (BQL held) racing a PreLoad() that dropped the
// BQL must destroy the consumer exactly once. Interleaving forced: PreLoad()
// snapshots the entry and is held inside addressSpaceGraphicsConsumerDestroy()
// when CloseAsg() unlinks the same entry. Fails without the entry->mu guard on
// `consumer`: CloseAsg() also saw the live pointer and destroyed it a second time.
TEST_F(GoldfishGpuTest, ConcurrentDestroyAsgAndPreLoadDestroyConsumerOnce) {
    GoldfishGpuConfig cfg;
    cfg.width = 2;
    cfg.height = 2;
    cfg.guest_api_level = 36;
    ASSERT_OK(GetGoldfishGpu().Start(cfg));
    ASSERT_OK_AND_ASSIGN(
            const AsgBlob blob,
            GetGoldfishGpu().CreateAsgBlob(gfxstream::kAsgConsumerRingStorageSize + 65536));
    ASSERT_OK(GetGoldfishGpu().StartAsg(blob));
    ASSERT_EQ(renderer_->asg_consumers.size(), 1U);
    void* const consumer = renderer_->asg_consumers[0].get();

    BlockingHook destroy_gate([this](std::function<void()> cb) {
        renderer_->SetOnAsgConsumerDestroy(std::move(cb));
    });

    std::thread pre_loader([&]() { EXPECT_OK(GetGoldfishGpu().PreLoad("snap")); });
    absl::Cleanup join_pre_loader = [&] {
        destroy_gate.Reset();
        destroy_gate.AllowToFinish();
        if (pre_loader.joinable()) {
            pre_loader.join();
        }
    };
    ASSERT_TRUE(destroy_gate.WaitUntilStarted(absl::Seconds(5)));
    // Disarm the hook before running CloseAsg() so a broken second destroy
    // increments DestroyCount without blocking on `destroy_gate`.
    destroy_gate.Reset();
    // PreLoad() is now blocked inside the (first) destroy of `consumer`.
    GetGoldfishGpu().CloseAsg(blob);
    std::move(join_pre_loader).Invoke();
    EXPECT_EQ(renderer_->DestroyCount(consumer), 1);
    EXPECT_TRUE(renderer_->asg_consumers.empty());

    // The blob was unlinked while PreLoad() was in progress, so its deferred
    // destroy (a no-op: the consumer is gone) drains when the load is abandoned.
    GetGoldfishGpu().OnSnapshotOperationFinished();
    EXPECT_EQ(renderer_->DestroyCount(consumer), 1);
    ASSERT_OK(GetGoldfishGpu().VerifySteadyState());
}

// While the GPU is quiesced the RCU-deferred CloseAsg() runs with the BQL
// held and must not wait for a parked render thread: the destroy is deferred
// to the end of the snapshot operation.
TEST_F(GoldfishGpuTest, DestroyAsgWhileQuiescedDefersConsumerDestroy) {
    GoldfishGpuConfig cfg;
    cfg.width = 2;
    cfg.height = 2;
    cfg.guest_api_level = 36;
    cfg.snapshot_directory = snap_dir_.path.string();
    ASSERT_OK(GetGoldfishGpu().Start(cfg));
    ASSERT_OK_AND_ASSIGN(
            const AsgBlob blob,
            GetGoldfishGpu().CreateAsgBlob(gfxstream::kAsgConsumerRingStorageSize + 65536));
    ASSERT_OK(GetGoldfishGpu().StartAsg(blob));
    void* const consumer = renderer_->asg_consumers[0].get();

    // Save side: guest closes the ASG during the save; PostSave drains it.
    ASSERT_TRUE(GoldfishGpuCoreQuiesce(nullptr));
    GetGoldfishGpu().CloseAsg(blob);
    EXPECT_EQ(renderer_->DestroyCount(consumer), 0);
    ASSERT_OK(GetGoldfishGpu().PreSave("snap"));
    ASSERT_OK_AND_ASSIGN(const std::vector<uint8_t> meta, GetGoldfishGpu().Save("snap"));
    ASSERT_OK(GetGoldfishGpu().PostSave("snap"));
    EXPECT_EQ(renderer_->DestroyCount(consumer), 1);
    ASSERT_OK(GetGoldfishGpu().VerifySteadyState());

    // Load side: qemu_system_reset retires the blob after vm_stop quiesced the
    // GPU; the quiesce section's PreLoad drains it before preLoad().
    ASSERT_OK_AND_ASSIGN(
            const AsgBlob blob2,
            GetGoldfishGpu().CreateAsgBlob(gfxstream::kAsgConsumerRingStorageSize + 65536));
    ASSERT_OK(GetGoldfishGpu().StartAsg(blob2));
    void* const consumer2 = renderer_->asg_consumers[0].get();
    ASSERT_TRUE(GoldfishGpuCoreQuiesce(nullptr));
    GetGoldfishGpu().CloseAsg(blob2);
    EXPECT_EQ(renderer_->DestroyCount(consumer2), 0);
    ASSERT_OK(GetGoldfishGpu().PreLoad("snap"));
    EXPECT_EQ(renderer_->DestroyCount(consumer2), 1);
    EXPECT_TRUE(renderer_->asg_consumers.empty());
    // The snapshot had no ASG consumers left (saved after the close).
    ASSERT_OK(GetGoldfishGpu().Load("snap", meta.data(), meta.size()));
    ASSERT_OK(GetGoldfishGpu().PostLoad("snap"));
    ASSERT_OK(GetGoldfishGpu().VerifySteadyState());
}

TEST_F(GoldfishGpuTest, VerifySteadyStateAndSnapshotPhasesInEnforceMode) {
    android::base::TestTempDir temp_dir("goldfish_gpu_verify");
    const std::filesystem::path snap_root = temp_dir.path / "verify_snap";

    GoldfishGpuConfig cfg;
    cfg.width = 2;
    cfg.height = 2;
    cfg.guest_api_level = 36;
    cfg.snapshot_directory = snap_root.string();
    cfg.verify_mode = GoldfishGpuVerifyMode::kEnforce;
    ASSERT_OK(GetGoldfishGpu().Start(cfg));
    ASSERT_OK(GetGoldfishGpu().VerifySteadyState());

    ASSERT_OK_AND_ASSIGN(AsgBlob blob, GetGoldfishGpu().CreateAsgBlob(
                                               gfxstream::kAsgConsumerRingStorageSize + 65536));
    ASSERT_OK(GetGoldfishGpu().StartAsg(blob));
    ASSERT_OK_AND_ASSIGN(const uint32_t pipe_id,
                         GetGoldfishGpu().CreateOpenglesPipe([](const uint8_t*, size_t) {},
                                                             /*on_writable=*/nullptr));
    GetGoldfishGpu().ColorBufferRef(5);
    std::vector<uint8_t> frame(2ULL * 2ULL * 4ULL, 0x22);
    renderer_->SimulatePostFrame(2, 2, frame.data());
    ASSERT_OK(GetGoldfishGpu().VerifySteadyState());

    // Save() is a pure read of the blob cached by PreSave(): without PreSave it
    // is rejected in every verify mode (not just kEnforce), never writes the
    // streams, and leaves the GPU running.
    EXPECT_THAT(GetGoldfishGpu().Save("snap"),
                StatusIs(absl::StatusCode::kFailedPrecondition, HasSubstr("PreSave must run")));
    EXPECT_FALSE(renderer_->paused_all);
    ASSERT_OK(GetGoldfishGpu().VerifySteadyState());

    GetGoldfishGpu().SetVerifyMode(GoldfishGpuVerifyMode::kLog);
    EXPECT_THAT(GetGoldfishGpu().Save("snap"),
                StatusIs(absl::StatusCode::kFailedPrecondition, HasSubstr("PreSave must run")));
    EXPECT_FALSE(renderer_->paused_all);
    GetGoldfishGpu().SetVerifyMode(GoldfishGpuVerifyMode::kEnforce);
    ASSERT_OK(GetGoldfishGpu().VerifySteadyState());

    // Quiesce alone (kQuiesced) is not enough either: PreSave must have cached the blob.
    ASSERT_OK(GetGoldfishGpu().Quiesce("snap"));
    EXPECT_THAT(GetGoldfishGpu().VerifySteadyState(),
                StatusIs(absl::StatusCode::kFailedPrecondition, HasSubstr("LIFE-SNAPSHOT-FLAGS")));
    EXPECT_THAT(GetGoldfishGpu().Save("snap"),
                StatusIs(absl::StatusCode::kFailedPrecondition, HasSubstr("PreSave must run")));
    EXPECT_TRUE(renderer_->paused_all);

    // Proper Quiesce -> PreSave -> Save -> PostSave passes all invariant checks in kEnforce mode.
    ASSERT_OK(GetGoldfishGpu().PreSave("snap"));
    ASSERT_OK_AND_ASSIGN(const std::vector<uint8_t> meta, GetGoldfishGpu().Save("snap"));
    ASSERT_OK(GetGoldfishGpu().PostSave("snap"));
    ASSERT_OK(GetGoldfishGpu().VerifySteadyState());

    // Calling Load() without PreLoad() violates PRE_LOAD invariants in kEnforce mode.
    EXPECT_THAT(GetGoldfishGpu().Load("snap", meta.data(), meta.size()),
                StatusIs(absl::StatusCode::kFailedPrecondition, HasSubstr("PRE_LOAD")));
    ASSERT_OK(GetGoldfishGpu().VerifySteadyState());

    // Proper PreLoad -> RestoreAsgBlob + ColorBufferRef + RestoreOpenglesPipe (MIG_PRI_DEFAULT) ->
    // Load -> PostLoad (MIG_PRI_LOW) passes all checks in kEnforce mode.
    ASSERT_OK(GetGoldfishGpu().PreLoad("snap"));
    ASSERT_OK_AND_ASSIGN(
            const AsgBlob restored_blob,
            GetGoldfishGpu().RestoreAsgBlob(blob.context_handle,
                                            gfxstream::kAsgConsumerRingStorageSize + 65536));
    GetGoldfishGpu().CloseAsg(blob);
    blob = restored_blob;
    GetGoldfishGpu().ColorBufferRef(5);
    ASSERT_OK(GetGoldfishGpu().RestoreOpenglesPipe(
            pipe_id, [](const uint8_t*, size_t) {}, /*on_writable=*/nullptr));
    ASSERT_OK(GetGoldfishGpu().Load("snap", meta.data(), meta.size()));
    ASSERT_OK(GetGoldfishGpu().PostLoad("snap"));
    ASSERT_OK(GetGoldfishGpu().VerifySteadyState());

    GetGoldfishGpu().CloseOpenglesPipe(pipe_id);
    GetGoldfishGpu().CloseAsg(blob);
    ASSERT_OK(GetGoldfishGpu().VerifySteadyState());
}

TEST_F(GoldfishGpuTest, DisplayConfigsCachedBeforeStartAndReappliedOnPostLoad) {
    EXPECT_EQ(GetGoldfishGpu().GetDisplayActiveConfig(), -1);
    GetGoldfishGpu().SetDisplayConfigs(0, 1080, 2400, 420, 420);
    GetGoldfishGpu().SetDisplayConfigs(1, 2208, 1840, 420, 420);
    GetGoldfishGpu().SetDisplayActiveConfig(1);
    EXPECT_EQ(GetGoldfishGpu().GetDisplayActiveConfig(), 1);

    int w = 0, h = 0, dpi_x = 0, dpi_y = 0;
    EXPECT_TRUE(GetGoldfishGpu().GetDisplayConfig(1, &w, &h, &dpi_x, &dpi_y));
    EXPECT_EQ(w, 2208);
    EXPECT_EQ(h, 1840);
    EXPECT_EQ(dpi_x, 420);
    EXPECT_EQ(dpi_y, 420);
    EXPECT_FALSE(GetGoldfishGpu().GetDisplayConfig(99, &w, &h, &dpi_x, &dpi_y));

    GoldfishGpuConfig cfg;
    cfg.width = 1080;
    cfg.height = 2400;
    cfg.guest_api_level = 36;
    cfg.snapshot_directory = snap_dir_.path.string();
    ASSERT_OK(GetGoldfishGpu().Start(cfg));

    ASSERT_EQ(renderer_->display_configs.size(), 2U);
    EXPECT_EQ(renderer_->display_configs[0].width, 1080);
    EXPECT_EQ(renderer_->display_configs[0].height, 2400);
    EXPECT_EQ(renderer_->display_configs[1].width, 2208);
    EXPECT_EQ(renderer_->display_configs[1].height, 1840);
    EXPECT_EQ(renderer_->active_display_config, 1);

    // Updating after Start() forwards immediately to renderer.
    GetGoldfishGpu().SetDisplayConfigs(2, 1800, 2560, 320, 320);
    GetGoldfishGpu().SetDisplayActiveConfig(2);
    EXPECT_EQ(renderer_->display_configs[2].width, 1800);
    EXPECT_EQ(renderer_->display_configs[2].height, 2560);
    EXPECT_EQ(renderer_->active_display_config, 2);

    // Snapshot save and load re-applies cached display configs on PostLoad.
    ASSERT_OK(GetGoldfishGpu().Quiesce("snap_display_cfg"));
    ASSERT_OK(GetGoldfishGpu().PreSave("snap_display_cfg"));
    ASSERT_OK_AND_ASSIGN(const std::vector<uint8_t> meta,
                         GetGoldfishGpu().Save("snap_display_cfg"));
    ASSERT_OK(GetGoldfishGpu().PostSave("snap_display_cfg"));

    renderer_->display_configs.clear();
    renderer_->active_display_config = -1;

    ASSERT_OK(GetGoldfishGpu().PreLoad("snap_display_cfg"));
    ASSERT_OK(GetGoldfishGpu().Load("snap_display_cfg", meta.data(), meta.size()));
    ASSERT_OK(GetGoldfishGpu().PostLoad("snap_display_cfg"));

    ASSERT_EQ(renderer_->display_configs.size(), 3U);
    EXPECT_EQ(renderer_->display_configs[2].width, 1800);
    EXPECT_EQ(renderer_->active_display_config, 2);
    EXPECT_EQ(GetGoldfishGpu().GetDisplayActiveConfig(), 2);

    // Stop() forgets the configs: the next AVD starts from scratch.
    GetGoldfishGpu().Stop();
    EXPECT_EQ(GetGoldfishGpu().GetDisplayActiveConfig(), -1);
    EXPECT_FALSE(GetGoldfishGpu().GetDisplayConfig(0, &w, &h, &dpi_x, &dpi_y));
}

TEST_F(GoldfishGpuTest, ReadColorBufferValidatesStateAndReadsLivePixels) {
    std::vector<uint8_t> out(2ULL * 2ULL * 4ULL, 0);

    // Before Start(): FAILED_PRECONDITION (e.g. API 37+ virtio-gpu guests).
    EXPECT_THAT(GetGoldfishGpu().ReadColorBuffer(42, 2, 2, out.data(), out.size()),
                StatusIs(absl::StatusCode::kFailedPrecondition));

    GoldfishGpuConfig cfg;
    cfg.width = 4;
    cfg.height = 4;
    cfg.guest_api_level = 36;
    cfg.snapshot_directory = snap_dir_.path.string();
    ASSERT_OK(GetGoldfishGpu().Start(cfg));

    // Invalid arguments are rejected without invoking the renderer.
    EXPECT_THAT(GetGoldfishGpu().ReadColorBuffer(0, 2, 2, out.data(), out.size()),
                StatusIs(absl::StatusCode::kInvalidArgument));
    EXPECT_THAT(GetGoldfishGpu().ReadColorBuffer(42, 0, 2, out.data(), out.size()),
                StatusIs(absl::StatusCode::kInvalidArgument));
    EXPECT_THAT(GetGoldfishGpu().ReadColorBuffer(42, 2, 0, out.data(), out.size()),
                StatusIs(absl::StatusCode::kInvalidArgument));
    EXPECT_THAT(GetGoldfishGpu().ReadColorBuffer(42, 2, 2, nullptr, out.size()),
                StatusIs(absl::StatusCode::kInvalidArgument));
    EXPECT_THAT(GetGoldfishGpu().ReadColorBuffer(42, 2, 2, out.data(), out.size() - 1),
                StatusIs(absl::StatusCode::kInvalidArgument));

    // Live readback on an active ColorBuffer, including subsequent frame updates
    // on the exact same handle (API <= 36 VirtualDisplay behavior).
    const std::vector<uint8_t> frame1 = {
        10, 20, 30, 255, 40, 50, 60, 255, 70, 80, 90, 255, 11, 22, 33, 255,
    };
    renderer_->SetColorBufferForTest(42, frame1);
    ASSERT_OK(GetGoldfishGpu().ReadColorBuffer(42, 2, 2, out.data(), out.size()));
    EXPECT_EQ(out, frame1);
    {
        absl::MutexLock lock(&renderer_->color_buffer_mu);
        EXPECT_EQ(renderer_->last_read_cb_handle, 42U);
        EXPECT_EQ(renderer_->last_read_cb_x, 0);
        EXPECT_EQ(renderer_->last_read_cb_y, 0);
        EXPECT_EQ(renderer_->last_read_cb_width, 2);
        EXPECT_EQ(renderer_->last_read_cb_height, 2);
        EXPECT_EQ(renderer_->last_read_cb_format, 0x1908U);  // GL_RGBA
        EXPECT_EQ(renderer_->last_read_cb_type, 0x1401U);    // GL_UNSIGNED_BYTE
        EXPECT_EQ(renderer_->read_color_buffer_calls, 1);
    }

    const std::vector<uint8_t> frame2(2ULL * 2ULL * 4ULL, 0x7E);
    renderer_->SetColorBufferForTest(42, frame2);
    ASSERT_OK(GetGoldfishGpu().ReadColorBuffer(42, 2, 2, out.data(), out.size()));
    EXPECT_EQ(out, frame2);

    // While quiesced or restoring a snapshot, ReadColorBuffer returns UNAVAILABLE
    // without touching the renderer, then resumes after PostSave / PostLoad.
    ASSERT_OK(GetGoldfishGpu().Quiesce("snap_cb"));
    EXPECT_THAT(GetGoldfishGpu().ReadColorBuffer(42, 2, 2, out.data(), out.size()),
                StatusIs(absl::StatusCode::kUnavailable));
    ASSERT_OK(GetGoldfishGpu().PreSave("snap_cb"));
    ASSERT_OK_AND_ASSIGN(const std::vector<uint8_t> meta, GetGoldfishGpu().Save("snap_cb"));
    ASSERT_OK(GetGoldfishGpu().PostSave("snap_cb"));
    ASSERT_OK(GetGoldfishGpu().ReadColorBuffer(42, 2, 2, out.data(), out.size()));

    ASSERT_OK(GetGoldfishGpu().PreLoad("snap_cb"));
    EXPECT_THAT(GetGoldfishGpu().ReadColorBuffer(42, 2, 2, out.data(), out.size()),
                StatusIs(absl::StatusCode::kUnavailable));
    ASSERT_OK(GetGoldfishGpu().Load("snap_cb", meta.data(), meta.size()));
    ASSERT_OK(GetGoldfishGpu().PostLoad("snap_cb"));
    ASSERT_OK(GetGoldfishGpu().ReadColorBuffer(42, 2, 2, out.data(), out.size()));

    // Missing virtio-gpu ops returns FAILED_PRECONDITION.
    renderer_->virtio_gpu_ops_enabled = false;
    EXPECT_THAT(GetGoldfishGpu().ReadColorBuffer(42, 2, 2, out.data(), out.size()),
                StatusIs(absl::StatusCode::kFailedPrecondition));
}

TEST_F(GoldfishGpuTest, UploadYuv420FrameForwardsToVirtioGpuOpsWithColorAspects) {
    constexpr uint32_t kW = 8;
    constexpr uint32_t kH = 4;
    std::vector<uint8_t> i420(kW * kH * 3 / 2);
    for (size_t i = 0; i < i420.size(); ++i) {
        i420[i] = static_cast<uint8_t>(i * 7);
    }
    const YuvColorAspects bt2020{.primaries = 6, .range = 2, .transfer = 3};

    // Before Start(): no renderer.
    EXPECT_THAT(GetGoldfishGpu().UploadYuv420Frame(7, kW, kH, i420.data(), i420.size(), bt2020),
                StatusIs(absl::StatusCode::kFailedPrecondition, HasSubstr("not started")));

    GoldfishGpuConfig cfg;
    cfg.width = 2;
    cfg.height = 2;
    cfg.guest_api_level = 36;
    cfg.snapshot_directory = snap_dir_.path.string();
    ASSERT_OK(GetGoldfishGpu().Start(cfg));

    // A renderer without the ops table (e.g. a stripped-down backend).
    EXPECT_THAT(GetGoldfishGpu().UploadYuv420Frame(7, kW, kH, i420.data(), i420.size(), bt2020),
                StatusIs(absl::StatusCode::kUnimplemented));
    renderer_->EnableVirtioGpuOps();

    // Argument validation happens before touching the renderer.
    EXPECT_THAT(GetGoldfishGpu().UploadYuv420Frame(0, kW, kH, i420.data(), i420.size(), bt2020),
                StatusIs(absl::StatusCode::kInvalidArgument, HasSubstr("handle 0")));
    EXPECT_THAT(GetGoldfishGpu().UploadYuv420Frame(7, kW, kH, i420.data(), i420.size() - 1, bt2020),
                StatusIs(absl::StatusCode::kInvalidArgument, HasSubstr("bytes")));
    EXPECT_THAT(GetGoldfishGpu().UploadYuv420Frame(7, kW, kH, nullptr, i420.size(), bt2020),
                StatusIs(absl::StatusCode::kInvalidArgument));
    EXPECT_THAT(GetGoldfishGpu().UploadYuv420Frame(7, 0, kH, i420.data(), 0, bt2020),
                StatusIs(absl::StatusCode::kInvalidArgument, HasSubstr("dimensions")));
    // Odd dimensions floor the chroma planes (7x3: 21 + 2 * 3 * 1 bytes), as
    // gfxstream reads YUV_420_888; 7 * 3 * 3 / 2 = 31 bytes is wrong.
    EXPECT_THAT(GetGoldfishGpu().UploadYuv420Frame(7, 7, 3, i420.data(), 31, bt2020),
                StatusIs(absl::StatusCode::kInvalidArgument, HasSubstr("needs 27 bytes")));
    EXPECT_TRUE(renderer_->YuvUpdates().empty());
    ASSERT_OK(GetGoldfishGpu().UploadYuv420Frame(7, 7, 3, i420.data(), 27, bt2020));
    ASSERT_EQ(renderer_->YuvUpdates().size(), 1U);
    EXPECT_EQ(renderer_->YuvUpdates()[0].width, 7);
    renderer_->ClearYuvUpdates();

    ASSERT_OK(GetGoldfishGpu().UploadYuv420Frame(7, kW, kH, i420.data(), i420.size(), bt2020));
    std::vector<MockRenderer::YuvUpdate> updates = renderer_->YuvUpdates();
    ASSERT_EQ(updates.size(), 1U);
    const MockRenderer::YuvUpdate& u = updates[0];
    EXPECT_EQ(u.handle, 7U);
    EXPECT_EQ(u.x, 0);
    EXPECT_EQ(u.y, 0);
    EXPECT_EQ(u.width, static_cast<int>(kW));
    EXPECT_EQ(u.height, static_cast<int>(kH));
    EXPECT_EQ(u.fwk_format, 2U);   // FRAMEWORK_FORMAT_YUV_420_888
    EXPECT_EQ(u.format, 0x1908U);  // GL_RGBA
    EXPECT_EQ(u.type, 0x1401U);    // GL_UNSIGNED_BYTE
    // gfxstream ignores the aspects, so a BT.2020 frame arrives re-encoded as
    // (and described as) limited-range BT.601.
    EXPECT_EQ(u.pixels.size(), i420.size());
    EXPECT_NE(u.pixels, i420);
    EXPECT_EQ(u.meta_type, 1U);
    EXPECT_EQ(u.meta_primaries, 4U);
    EXPECT_EQ(u.meta_range, 2U);
    EXPECT_EQ(u.meta_transfer, 3U);

    // Defaults are BT.601 limited range.
    ASSERT_OK(GetGoldfishGpu().UploadYuv420Frame(8, kW, kH, i420.data(), i420.size(),
                                                 YuvColorAspects{}));
    updates = renderer_->YuvUpdates();
    ASSERT_EQ(updates.size(), 2U);
    EXPECT_EQ(updates[1].handle, 8U);
    EXPECT_EQ(updates[1].pixels, i420);  // already BT.601 limited: passed through
    EXPECT_EQ(updates[1].meta_primaries, 4U);
    EXPECT_EQ(updates[1].meta_range, 2U);
    EXPECT_EQ(updates[1].meta_transfer, 3U);

    // While quiesced for a snapshot (render threads parked) the upload is
    // refused rather than queued behind a parked thread; it works again once
    // the snapshot operation is over.
    ASSERT_OK(GetGoldfishGpu().Quiesce("snap"));
    EXPECT_THAT(GetGoldfishGpu().UploadYuv420Frame(7, kW, kH, i420.data(), i420.size(), bt2020),
                StatusIs(absl::StatusCode::kFailedPrecondition, HasSubstr("renderer")));
    GetGoldfishGpu().OnSnapshotOperationFinished();
    ASSERT_OK(GetGoldfishGpu().UploadYuv420Frame(7, kW, kH, i420.data(), i420.size(), bt2020));

    // Same during a pre-load: the ColorBuffers are being replaced.
    ASSERT_OK(GetGoldfishGpu().PreLoad("snap"));
    EXPECT_THAT(GetGoldfishGpu().UploadYuv420Frame(7, kW, kH, i420.data(), i420.size(), bt2020),
                StatusIs(absl::StatusCode::kFailedPrecondition));
    GetGoldfishGpu().OnSnapshotOperationFinished();
    EXPECT_EQ(renderer_->YuvUpdates().size(), 3U);
    ASSERT_OK(GetGoldfishGpu().VerifySteadyState());
}

// The renderer always converts uploads as limited-range BT.601, so frames in
// another encoding are re-encoded first: decoding the uploaded bytes as
// limited-range BT.601 must give the colors the source encoding meant.
TEST_F(GoldfishGpuTest, UploadYuv420FrameReencodesToBt601Limited) {
    GoldfishGpuConfig cfg;
    cfg.width = 2;
    cfg.height = 2;
    cfg.guest_api_level = 36;
    cfg.snapshot_directory = snap_dir_.path.string();
    ASSERT_OK(GetGoldfishGpu().Start(cfg));
    renderer_->EnableVirtioGpuOps();

    struct Rgb {
        double r, g, b;
    };
    const auto decode = [](double y8, double u8, double v8, double kr, double kb, bool full) {
        const double y = full ? y8 / 255.0 : (y8 - 16.0) / 219.0;
        const double cb = (u8 - 128.0) / (full ? 255.0 : 224.0);
        const double cr = (v8 - 128.0) / (full ? 255.0 : 224.0);
        const double kg = 1.0 - kr - kb;
        const double r = y + 2.0 * (1.0 - kr) * cr;
        const double b = y + 2.0 * (1.0 - kb) * cb;
        return Rgb{r, (y - kr * r - kb * b) / kg, b};
    };
    struct Case {
        YuvColorAspects aspects;
        double kr, kb;
        bool full;
    };
    const Case cases[] = {
        {{.primaries = 4, .range = 1, .transfer = 3}, 0.299, 0.114, true},     // BT.601 full
        {{.primaries = 1, .range = 2, .transfer = 3}, 0.2126, 0.0722, false},  // BT.709 limited
        {{.primaries = 1, .range = 1, .transfer = 3}, 0.2126, 0.0722, true},   // BT.709 full
        {{.primaries = 6, .range = 2, .transfer = 3}, 0.2627, 0.0593, false},  // BT.2020 limited
    };
    // 4x2 luma with one chroma sample per 2x2 block; the odd 3x3 frame checks
    // that the last row and column reuse the nearest chroma sample.
    const std::vector<uint8_t> frame = {40, 90, 160, 220, 60, 120, 180, 235, 100, 170, 150, 90};
    for (const Case& c : cases) {
        SCOPED_TRACE(absl::StrCat("primaries ", c.aspects.primaries, " range ", c.aspects.range));
        renderer_->ClearYuvUpdates();
        ASSERT_OK(
                GetGoldfishGpu().UploadYuv420Frame(7, 4, 2, frame.data(), frame.size(), c.aspects));
        const std::vector<MockRenderer::YuvUpdate> updates = renderer_->YuvUpdates();
        ASSERT_EQ(updates.size(), 1U);
        const std::vector<uint8_t>& out = updates[0].pixels;
        ASSERT_EQ(out.size(), frame.size());
        EXPECT_EQ(updates[0].meta_primaries, 4U);
        EXPECT_EQ(updates[0].meta_range, 2U);
        for (int i = 0; i < 8; ++i) {
            const int chroma = (i % 4) / 2;
            const Rgb want =
                    decode(frame[i], frame[8 + chroma], frame[10 + chroma], c.kr, c.kb, c.full);
            const Rgb got = decode(out[i], out[8 + chroma], out[10 + chroma], 0.299, 0.114, false);
            // 8-bit rounding of three samples; values outside [0, 1] cannot be
            // represented and are not compared.
            if (want.r < 0.0 || want.r > 1.0 || want.g < 0.0 || want.g > 1.0 || want.b < 0.0 ||
                want.b > 1.0) {
                continue;
            }
            EXPECT_NEAR(got.r, want.r, 2.5 / 255.0) << "pixel " << i;
            EXPECT_NEAR(got.g, want.g, 2.5 / 255.0) << "pixel " << i;
            EXPECT_NEAR(got.b, want.b, 2.5 / 255.0) << "pixel " << i;
        }
    }

    // 3x3: 9 luma bytes and one chroma sample per plane.
    const std::vector<uint8_t> odd = {16, 50, 90, 120, 150, 180, 200, 220, 235, 128, 128};
    renderer_->ClearYuvUpdates();
    ASSERT_OK(GetGoldfishGpu().UploadYuv420Frame(7, 3, 3, odd.data(), odd.size(),
                                                 YuvColorAspects{.primaries = 1}));
    ASSERT_EQ(renderer_->YuvUpdates().size(), 1U);
    // Neutral chroma: grey stays grey, so the bytes are unchanged.
    EXPECT_EQ(renderer_->YuvUpdates()[0].pixels, odd);
    ASSERT_OK(GetGoldfishGpu().VerifySteadyState());
}

// Several vCPU threads upload at once while the QEMU main thread quiesces and
// resumes the GPU: the facade lock is only held for the renderer pointer copy,
// and each call sees either RUNNING (upload recorded) or a FAILED_PRECONDITION,
// never a torn state. Run under --config=tsan.
TEST_F(GoldfishGpuTest, UploadYuv420FrameConcurrentWithQuiesce) {
    constexpr uint32_t kW = 4;
    constexpr uint32_t kH = 2;
    const std::vector<uint8_t> i420(kW * kH * 3 / 2, 0x55);

    GoldfishGpuConfig cfg;
    cfg.width = 2;
    cfg.height = 2;
    cfg.guest_api_level = 36;
    cfg.snapshot_directory = snap_dir_.path.string();
    ASSERT_OK(GetGoldfishGpu().Start(cfg));
    renderer_->EnableVirtioGpuOps();

    constexpr int kThreads = 4;
    constexpr int kPerThread = 200;
    std::atomic<bool> go{false};
    std::atomic<int> ok_count{0};
    std::atomic<int> refused{0};
    std::atomic<int> other{0};
    std::vector<std::thread> threads;
    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([&, t]() {
            while (!go.load(std::memory_order_acquire)) {
            }
            for (int i = 0; i < kPerThread; ++i) {
                const absl::Status st = GetGoldfishGpu().UploadYuv420Frame(
                        static_cast<uint32_t>(100 + t), kW, kH, i420.data(), i420.size(),
                        YuvColorAspects{});
                if (st.ok()) {
                    ok_count.fetch_add(1, std::memory_order_relaxed);
                } else if (absl::IsFailedPrecondition(st)) {
                    refused.fetch_add(1, std::memory_order_relaxed);
                } else {
                    other.fetch_add(1, std::memory_order_relaxed);
                }
            }
        });
    }
    go.store(true, std::memory_order_release);
    for (int i = 0; i < 20; ++i) {
        ASSERT_OK(GetGoldfishGpu().Quiesce("snap"));
        GetGoldfishGpu().OnSnapshotOperationFinished();
    }
    for (std::thread& th : threads) {
        th.join();
    }
    EXPECT_EQ(other.load(), 0);
    EXPECT_EQ(ok_count.load() + refused.load(), kThreads * kPerThread);
    EXPECT_EQ(renderer_->YuvUpdates().size(), static_cast<size_t>(ok_count.load()));
    ASSERT_OK(GetGoldfishGpu().VerifySteadyState());
}

TEST_F(GoldfishGpuTest, Bar1AccessCallbacksForwardAndResetCleanly) {
    EXPECT_FALSE(GetGoldfishGpu().HasBar1Access());
    EXPECT_FALSE(GetGoldfishGpu().IsBar1MappingValid(0, 4));
    const uint8_t payload[4] = {1, 2, 3, 4};
    EXPECT_FALSE(GetGoldfishGpu().WriteBar1Mapping(0, payload, sizeof(payload)));

    std::vector<uint8_t> backing(16, 0);
    constexpr uint64_t kMappedOffset = 0x10000;
    GetGoldfishGpu().SetBar1AccessCallbacks(
            [&](uint64_t bar_offset, uint64_t size) {
                return bar_offset >= kMappedOffset && size <= backing.size() &&
                       (bar_offset - kMappedOffset) <= backing.size() - size;
            },
            [&](uint64_t bar_offset, const void* src, size_t size) {
                if (bar_offset < kMappedOffset || size > backing.size() ||
                    (bar_offset - kMappedOffset) > backing.size() - size) {
                    return false;
                }
                if (size > 0) {
                    std::memcpy(backing.data() + (bar_offset - kMappedOffset), src, size);
                }
                return true;
            });

    EXPECT_TRUE(GetGoldfishGpu().HasBar1Access());
    EXPECT_TRUE(GetGoldfishGpu().IsBar1MappingValid(kMappedOffset + 4, sizeof(payload)));
    EXPECT_FALSE(GetGoldfishGpu().IsBar1MappingValid(kMappedOffset + 14, sizeof(payload)));
    EXPECT_TRUE(GetGoldfishGpu().WriteBar1Mapping(kMappedOffset + 4, payload, sizeof(payload)));
    EXPECT_EQ(backing[4], 1);
    EXPECT_EQ(backing[5], 2);
    EXPECT_EQ(backing[6], 3);
    EXPECT_EQ(backing[7], 4);

    // Partial callback registration must report HasBar1Access() == false.
    GetGoldfishGpu().SetBar1AccessCallbacks([](uint64_t, uint64_t) { return true; }, nullptr);
    EXPECT_FALSE(GetGoldfishGpu().HasBar1Access());

    GetGoldfishGpu().SetBar1AccessCallbacks(nullptr, nullptr);
    EXPECT_FALSE(GetGoldfishGpu().HasBar1Access());
    EXPECT_FALSE(GetGoldfishGpu().IsBar1MappingValid(kMappedOffset, 4));
    EXPECT_FALSE(GetGoldfishGpu().WriteBar1Mapping(kMappedOffset, payload, sizeof(payload)));
}

TEST_F(GoldfishGpuTest, PreLoadDrainsProcessCleanupsFromSystemResetBeforeLoad) {
    GoldfishGpuConfig cfg;
    cfg.width = 2;
    cfg.height = 2;
    cfg.guest_api_level = 36;
    cfg.snapshot_directory = snap_dir_.path.string();
    ASSERT_OK(GetGoldfishGpu().Start(cfg));

    const uint64_t puid = GetGoldfishGpu().CreateProcessContext();
    ASSERT_OK(GetGoldfishGpu().Quiesce("snap_proc"));
    ASSERT_OK(GetGoldfishGpu().PreSave("snap_proc"));
    ASSERT_OK_AND_ASSIGN(const std::vector<uint8_t> meta, GetGoldfishGpu().Save("snap_proc"));
    ASSERT_OK(GetGoldfishGpu().PostSave("snap_proc"));

    // Simulate load_snapshot(): vm_stop quiesces the GPU, then qemu_system_reset
    // closes pre-load GLProcessPipes (enqueuing DestroyProcessContext) before PreLoad.
    ASSERT_TRUE(GoldfishGpuCoreQuiesce(nullptr));
    BlockingHook cleanup_gate([this](std::function<void()> cb) {
        renderer_->SetOnCleanupProcGLObjects(std::move(cb));
    });
    absl::Cleanup drain_cleanups = [&] {
        cleanup_gate.Reset();
        cleanup_gate.AllowToFinish();
        WaitForProcessCleanupsForTesting();
    };

    GetGoldfishGpu().DestroyProcessContext(puid);
    ASSERT_TRUE(cleanup_gate.WaitUntilStarted(absl::Seconds(5)));

    // PreLoad must block until the in-flight cleanup finishes so it cannot race Load().
    absl::Notification preload_finished;
    absl::Status preload_status;
    std::thread preload_thread([&]() {
        preload_status = GetGoldfishGpu().PreLoad("snap_proc");
        preload_finished.Notify();
    });
    EXPECT_FALSE(preload_finished.WaitForNotificationWithTimeout(absl::Milliseconds(25)));

    cleanup_gate.AllowToFinish();
    const bool preload_done = preload_finished.WaitForNotificationWithTimeout(absl::Seconds(5));
    preload_thread.join();
    ASSERT_TRUE(preload_done);
    ASSERT_OK(preload_status);
    {
        absl::MutexLock lock(renderer_->proc_cleanup_mu);
        ASSERT_EQ(renderer_->cleaned_puids.size(), 1U);
        EXPECT_EQ(renderer_->cleaned_puids[0], puid);
        renderer_->cleaned_puids.clear();
    }

    // DestroyProcessContext while in kPreLoaded is ignored (like ColorBufferLastRef).
    GetGoldfishGpu().DestroyProcessContext(puid + 100);
    WaitForProcessCleanupsForTesting();
    {
        absl::MutexLock lock(renderer_->proc_cleanup_mu);
        EXPECT_TRUE(renderer_->cleaned_puids.empty());
    }

    ASSERT_OK(GetGoldfishGpu().Load("snap_proc", meta.data(), meta.size()));
    ASSERT_OK(GetGoldfishGpu().PostLoad("snap_proc"));
    ASSERT_OK(GetGoldfishGpu().VerifySteadyState());
}

}  // namespace
}  // namespace goldfish::legacy
