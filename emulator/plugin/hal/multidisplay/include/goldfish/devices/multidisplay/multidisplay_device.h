// Copyright (C) 2026 The Android Open Source Project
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

#include <atomic>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "absl/synchronization/mutex.h"
#include "absl/types/span.h"

#include "goldfish/devices/connector_registry.h"
#include "goldfish/devices/internal/hal_plug.h"

namespace goldfish::devices::multidisplay {

class MultiDisplayDevice : public HalPlug, public std::enable_shared_from_this<MultiDisplayDevice> {
  public:
    explicit MultiDisplayDevice(async::EventLoop* client_loop, async::EventLoop* qemu_loop);
    ~MultiDisplayDevice() override;

    // HalPlug overrides
    void OnConnect() override;
    void OnClose() override;
    void OnReceive(std::string_view data) override;

    // Snapshot opt-in: the guest MultiDisplayService keeps its one pipe for the
    // lifetime of the boot and (before API 37) never reopens it, so the
    // connection must survive a snapshot load or every later SET_DISPLAY /
    // ADD / DEL would be lost. Saves any partial frame being received and the
    // active `display_buffers_` (including bound `cb_handle`s, which API <= 36
    // guests do not re-send after restore).
    bool SupportsSnapshot() const override { return true; }
    bool SaveToSnapshot(archive::IWriter& writer) const override;
    bool LoadFromSnapshot(archive::IReader& reader) override;
    void OnRestore() override;

    // True while a guest MultiDisplayService pipe/vsock connection is open.
    bool IsConnected() const { return is_connected_.load(std::memory_order_acquire); }

    struct RestoredDisplay {
        uint32_t display_id = 0;
        uint32_t width = 0;
        uint32_t height = 0;
        uint32_t dpi = 0;
        uint32_t flag = 0;
    };

    // Synchronizes `display_buffers_` with displays recreated by
    // `MultiDisplayImpl::Load` without sending guest packets or clobbering
    // `cb_handle`s already loaded from a device snapshot.
    void SyncRestoredDisplays(absl::Span<const RestoredDisplay> displays);

    // Returns the color buffer handle for the given display, or 0 if not bound.
    // Thread-safe.
    uint32_t GetDisplayColorBuffer(uint32_t display_id);
    void ReadDisplayColorBuffer(uint32_t colorbuffer, uint8_t* outptr);
    void SendToGuest(std::string message);
    void SendAddDisplay(uint32_t display_id, uint32_t width, uint32_t height, uint32_t dpi,
                        uint32_t flag);
    void SendDelDisplay(uint32_t display_id);
    void SendSetDisplay(uint32_t mode_id, uint32_t width, uint32_t height, uint32_t dpi,
                        uint32_t flag);

    // Static registration function
    static void RegisterDevice(const std::shared_ptr<MultiDisplayDevice>& device,
                               IConnectorRegistry* registry, async::EventLoop* client_loop,
                               async::EventLoop* qemu_loop);

    struct DisplayInfo {
        uint32_t width;
        uint32_t height;
        uint32_t dpi;
        uint32_t flag;
        uint32_t cb_handle = 0;
    };

    // Command constants matching the guest JNI bridge
    static constexpr uint8_t kCmdAdd = 1;
    static constexpr uint8_t kCmdDel = 2;
    static constexpr uint8_t kCmdQuery = 3;
    static constexpr uint8_t kCmdBind = 4;
    static constexpr uint8_t kCmdSetDisplay = 0x10;

  private:
    void SendAddDisplayPacket(uint32_t display_id, uint32_t width, uint32_t height, uint32_t dpi,
                              uint32_t flag);
    void RemoveColorBufferInternal(uint32_t display_id) ABSL_LOCKS_EXCLUDED(color_buffer_mutex_);
    void AddDisplayInternal(uint32_t display_id, uint32_t width, uint32_t height, uint32_t dpi,
                            uint32_t flag) ABSL_LOCKS_EXCLUDED(color_buffer_mutex_);
    void ScheduleVirtioGpuReadback(uint32_t display_id, uint32_t cb_handle, uint32_t width,
                                   uint32_t height);

    async::EventLoop* client_loop_;
    std::atomic<async::EventLoop*> qemu_loop_{nullptr};
    std::atomic<bool> is_connected_{false};
    std::vector<uint8_t> receive_buffer_;

    // Protects the map since OnReceive (IO thread) writes and GetDisplayColorBuffer (Render thread)
    // reads.
    mutable absl::Mutex color_buffer_mutex_;

    // Map: Display ID -> Display Info (including Color Buffer Handle)
    std::unordered_map<uint32_t, DisplayInfo> display_buffers_ ABSL_GUARDED_BY(color_buffer_mutex_);

    // Map: Color Buffer Handle -> Framebuffer data
    std::unordered_map<uint32_t, std::vector<uint8_t>> frame_buffers_
            ABSL_GUARDED_BY(color_buffer_mutex_);

    // Helper to frame messages (4-byte length prefix)
    void SendFramed(std::string msg);
};

}  // namespace goldfish::devices::multidisplay
