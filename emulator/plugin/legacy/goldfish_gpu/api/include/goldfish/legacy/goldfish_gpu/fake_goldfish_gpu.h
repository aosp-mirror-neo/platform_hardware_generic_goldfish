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
#include <string_view>
#include <vector>

#include "absl/status/status.h"
#include "absl/status/statusor.h"

#include "goldfish/legacy/goldfish_gpu/goldfish_gpu.h"

namespace goldfish::legacy {

class FakeGoldfishGpu : public IGoldfishGpu {
  public:
    absl::Status Start(GoldfishGpuConfig /*config*/) override { return absl::OkStatus(); }
    void Stop() override {}
    void StopForProcessExit() override { Stop(); }
    void FlushReadPixelPipeline() override {}
    void SetVerifyMode(GoldfishGpuVerifyMode /*mode*/) override {}
    GoldfishGpuVerifyMode GetVerifyMode() const override { return GoldfishGpuVerifyMode::kLog; }
    absl::Status VerifySteadyState() override { return absl::OkStatus(); }

    absl::Status Quiesce(std::string_view /*snapshot_name*/) override { return absl::OkStatus(); }
    absl::Status PreSave(std::string_view /*snapshot_name*/) override { return absl::OkStatus(); }
    absl::StatusOr<std::vector<uint8_t>> Save(std::string_view /*snapshot_name*/) override {
        return std::vector<uint8_t>{};
    }
    absl::Status PostSave(std::string_view /*snapshot_name*/) override { return absl::OkStatus(); }
    absl::Status PreLoad(std::string_view /*snapshot_name*/) override { return absl::OkStatus(); }
    absl::Status Load(std::string_view /*snapshot_name*/, const uint8_t* /*meta_data*/,
                      size_t /*meta_size*/) override {
        return absl::OkStatus();
    }
    absl::Status PostLoad(std::string_view /*snapshot_name*/) override { return absl::OkStatus(); }
    void OnSnapshotOperationFinished() override {}

    void SetMemoryMappingCallbacks(MapUserMemoryCallback /*map_cb*/,
                                   UnmapUserMemoryCallback /*unmap_cb*/,
                                   ResolveDmaHostAddrCallback /*resolve_dma_cb*/) override {}
    void SetBar1AccessCallbacks(IsBar1MappingValidCallback /*is_valid_cb*/,
                                WriteBar1MappingCallback /*write_cb*/) override {}
    bool HasBar1Access() const override { return false; }
    bool IsBar1MappingValid(uint64_t /*bar_offset*/, uint64_t /*size*/) const override {
        return false;
    }
    bool WriteBar1Mapping(uint64_t /*bar_offset*/, const void* /*src*/, size_t /*size*/) override {
        return false;
    }
    absl::StatusOr<AsgBlob> CreateAsgBlob(uint64_t /*size*/) override {
        return absl::UnimplementedError("unused");
    }
    absl::StatusOr<AsgBlob> RestoreAsgBlob(uint32_t /*context_handle*/, uint64_t size) override {
        return CreateAsgBlob(size);
    }
    absl::Status StartAsg(const AsgBlob& /*blob*/) override {
        return absl::UnimplementedError("unused");
    }
    absl::Status PingAsg(const AsgBlob& /*blob*/) override {
        return absl::UnimplementedError("unused");
    }
    void CloseAsg(const AsgBlob& /*blob*/) override {}
    void SetTimelineIncCallback(TimelineIncCallback /*callback*/) override {}
    void TriggerHostWait(uint64_t /*glsync_handle*/, uint64_t /*thread_handle*/,
                         uint64_t /*guest_timeline_handle*/) override {}
    uint64_t CreateProcessContext() override { return 0; }
    void DestroyProcessContext(uint64_t /*puid*/) override {}
    void ColorBufferRef(uint32_t /*handle*/) override {}
    void ColorBufferLastRef(uint32_t /*handle*/) override {}
    absl::Status ReadColorBuffer(uint32_t /*handle*/, uint32_t /*width*/, uint32_t /*height*/,
                                 void* /*rgba_pixels*/, size_t /*pixels_size*/) override {
        return absl::FailedPreconditionError("unused");
    }
    void SetDisplayConfigs(int /*config_id*/, int /*w*/, int /*h*/, int /*dpi_x*/,
                           int /*dpi_y*/) override {}
    void SetDisplayActiveConfig(int /*config_id*/) override {}
    bool GetDisplayConfig(int /*config_id*/, int* /*w*/, int* /*h*/, int* /*dpi_x*/,
                          int* /*dpi_y*/) const override {
        return false;
    }
    int GetDisplayActiveConfig() const override { return -1; }
    absl::Status UploadYuv420Frame(uint32_t handle, uint32_t width, uint32_t height,
                                   const uint8_t* i420, size_t size,
                                   const YuvColorAspects& aspects) override {
        const size_t expected = static_cast<size_t>(width) * height +
                                2 * static_cast<size_t>(width / 2) * (height / 2);
        if (i420 == nullptr || size != expected) {
            return absl::InvalidArgumentError("UploadYuv420Frame: size does not match I420 frame");
        }
        // FNV-1a over the frame so tests can compare it with the CPU path.
        uint64_t hash = 0xcbf29ce484222325ULL;
        for (size_t i = 0; i < size; ++i) {
            hash ^= i420[i];
            hash *= 0x100000001b3ULL;
        }
        yuv_uploads.push_back(YuvUpload{handle, width, height, aspects, hash});
        return yuv_upload_status;
    }
    absl::StatusOr<uint32_t> CreateOpenglesPipe(OpenglesReadCallback /*on_host_data*/,
                                                OpenglesWritableCallback /*on_writable*/) override {
        return absl::UnimplementedError("unused");
    }
    absl::Status RestoreOpenglesPipe(uint32_t /*id*/, OpenglesReadCallback /*on_host_data*/,
                                     OpenglesWritableCallback /*on_writable*/) override {
        return absl::UnimplementedError("unused");
    }
    absl::Status WriteOpenglesPipe(uint32_t /*id*/, const uint8_t* /*data*/,
                                   size_t /*size*/) override {
        return absl::UnimplementedError("unused");
    }
    void CloseOpenglesPipe(uint32_t /*id*/) override {}

    // Every UploadYuv420Frame() call with a well-formed frame, in order.
    struct YuvUpload {
        uint32_t handle = 0;
        uint32_t width = 0;
        uint32_t height = 0;
        YuvColorAspects aspects;
        uint64_t checksum = 0;  // FNV-1a of the I420 bytes
    };
    std::vector<YuvUpload> yuv_uploads;
    // What UploadYuv420Frame() returns after recording (tests simulate -gpu off).
    absl::Status yuv_upload_status = absl::OkStatus();
};

}  // namespace goldfish::legacy
