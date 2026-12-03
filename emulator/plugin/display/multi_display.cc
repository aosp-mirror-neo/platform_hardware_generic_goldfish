// Copyright 2025 The Android Open Source Project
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

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "absl/log/log.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_format.h"
#include "absl/synchronization/mutex.h"
#include "absl/time/clock.h"
#include "absl/time/time.h"

#include "android/status/status_macros.h"
#include "goldfish/adb/adb_shell_runner.h"
#include "goldfish/avd/avd_info.h"
#include "goldfish/devices/multidisplay/multidisplay_device.h"
#include "goldfish/display/abstract_multi_display.h"
#include "goldfish/display/display.h"
#include "goldfish/display/multi_display_callbacks.h"
#include "goldfish/display/virtual_display.h"
#include "goldfish/legacy/goldfish_gpu/goldfish_gpu.h"
#include "goldfish/perfetto/perfetto_categories.h"
#include "goldfish/physics/rotation.h"
#include "goldfish/physics/skin_rotation.h"
#include "qemu_display.h"

extern "C" {
// clang-format off
// IWYU pragma: begin_keep
#include "qemu/osdep.h"
#include "ui/console.h"
#include "ui/surface.h"
#include "pixman.h"
#include "qapi/error.h"
// IWYU pragma: end_keep
// clang-format on
}

namespace goldfish::display {

using SharedDisplayImpl = std::shared_ptr<QemuDisplay>;
using WeakDisplayImpl = std::weak_ptr<QemuDisplay>;
using QemuDisplayMap = std::unordered_map<unsigned, SharedDisplayImpl>;

using SharedVirtualDisplayImpl = std::shared_ptr<VirtualDisplay>;
using WeakVirtualDisplayImpl = std::weak_ptr<VirtualDisplay>;
using VirtualDisplayMap = std::unordered_map<unsigned, SharedVirtualDisplayImpl>;

using sensors::PhysicalModel;

absl::StatusOr<SharedDisplay> IMultiDisplay::GetActiveDisplay(DisplayId display_id,
                                                              bool has_hinge) const {
    auto screen = GetDisplay(display_id);
    if (!screen.ok()) {
        return screen.status();
    }
    auto display = screen->lock();
    if (!display) {
        return absl::UnavailableError(absl::StrFormat(
                "Failed to acquire active display %u: display reference has expired. "
                "Verify that display %u has not been removed or select an active display.",
                display_id, display_id));
    }

    if (!IsActive(display_id) && display_id == 0 && has_hinge) {
        screen = GetDisplay(1);
        if (screen.ok()) {
            display = screen->lock();
            display_id = 1;
        }
    }

    if (!display) {
        return absl::UnavailableError(absl::StrFormat(
                "Failed to acquire active display %u: display reference has expired. "
                "Verify that display %u has not been removed or select an active display.",
                display_id, display_id));
    }
    if (!IsActive(display_id)) {
        return absl::UnavailableError(absl::StrFormat(
                "Failed to acquire active display %u: display is currently inactive. "
                "Activate the display via SetActive(%u, true) or unfold the device before "
                "accessing it.",
                display_id, display_id));
    }

    return display;
}

class MultiDisplayImpl : public IMultiDisplay {
  public:
    MultiDisplayImpl(EventLoop* loop, EventLoop* qemu_loop, bool has_hinge)
            : IMultiDisplay(loop), qemu_loop_(qemu_loop), has_hinge_(has_hinge) {}
    ~MultiDisplayImpl() override = default;

    absl::StatusOr<DisplayPtr> CreateDisplay(DisplayId display_id, uint32_t width, uint32_t height,
                                             uint32_t dpi, uint32_t flags) override {
        if (display_id == 0 || display_id >= kMaxDisplays) {
            return absl::InvalidArgumentError(absl::StrFormat(
                    "Failed to create virtual display %u: display ID must be in [1, %u] "
                    "(display 0 is reserved for the default display). Specify a valid virtual "
                    "display ID.",
                    display_id, kMaxDisplays - 1));
        }
        if (width == 0 || height == 0 || width > kMaxDisplayDimension ||
            height > kMaxDisplayDimension) {
            return absl::InvalidArgumentError(absl::StrFormat(
                    "Failed to create virtual display %u: dimensions %ux%u are out of range "
                    "(width and height must each be in [1, %u] pixels). Specify valid display "
                    "dimensions.",
                    display_id, width, height, kMaxDisplayDimension));
        }
        SharedVirtualDisplayImpl display;
        {
            const absl::MutexLock lock(display_access_);
            if (virtual_displays_.find(display_id) != virtual_displays_.end()) {
                return absl::AlreadyExistsError(absl::StrFormat(
                        "Failed to create virtual display %u: a virtual display with ID %u "
                        "already exists. Choose an unused display ID or call EraseDisplay(%u) "
                        "first.",
                        display_id, display_id, display_id));
            }
            ASSIGN_OR_RETURN(display, VirtualDisplay::Create(loop_, qemu_loop_, display_id, width,
                                                             height, dpi, flags));
            virtual_displays_.emplace(display_id, display);
            active_states_[display_id] = true;
        }
        SyncDisplayRotation(*display);

        VLOG(1) << "Created display: " << display_id;
        FireEvent(DisplayEvent{DisplayEvent::AddedEvent{display}});
        return display;
    }

    absl::StatusOr<DisplayPtr> CreateDisplayFromQemu(QemuConsole* console, DisplaySurface* ds,
                                                     uint8_t id) {
        SharedDisplayImpl display;
        {
            const absl::MutexLock lock(display_access_);
            if (qemu_displays_.find(id) != qemu_displays_.end()) {
                return absl::AlreadyExistsError(absl::StrFormat(
                        "Failed to create QEMU display %u: a QEMU display with ID %u already "
                        "exists. Remove the existing display with EraseQemuDisplay(%u) before "
                        "recreating it.",
                        id, id, id));
            }
            ASSIGN_OR_RETURN(display, QemuDisplay::Create(loop_, qemu_loop_, console, ds, id));
            qemu_displays_.emplace(id, display);

            VLOG(1) << "Created display: " << *display;

            if (active_states_.find(id) == active_states_.end()) {
                active_states_[id] = (id == 0);
            }
        }
        SyncDisplayRotation(*display);

        FireEvent(DisplayEvent{DisplayEvent::AddedEvent{display}});
        return display;
    }

    absl::StatusOr<DisplayPtr> GetDisplay(DisplayId display_id) const override {
        auto display = GetDisplayWeak(display_id);
        if (display.ok()) {
            return display;
        }
        return GetVirtualDisplayWeak(display_id);
    }

    bool IsActive(DisplayId display_id) const override {
        const absl::MutexLock lock(display_access_);
        auto it = active_states_.find(display_id);
        return it != active_states_.end() && it->second;
    }

    absl::Status SetActive(DisplayId display_id, bool active) override {
        const absl::MutexLock lock(display_access_);
        if (qemu_displays_.find(display_id) == qemu_displays_.end() &&
            virtual_displays_.find(display_id) == virtual_displays_.end()) {
            return absl::NotFoundError(absl::StrFormat(
                    "Failed to set active state for display %u to %s: display %u does not exist. "
                    "Create the display first or specify an existing display ID.",
                    display_id, active ? "true" : "false", display_id));
        }
        active_states_[display_id] = active;
        return absl::OkStatus();
    }

    absl::StatusOr<WeakVirtualDisplayImpl> GetVirtualDisplayWeak(DisplayId display_id) const {
        const absl::MutexLock lock(display_access_);
        return FindDisplayWeak(virtual_displays_, display_id);
    }

    absl::StatusOr<WeakDisplayImpl> GetDisplayWeak(DisplayId display_id) const {
        const absl::MutexLock lock(display_access_);
        return FindDisplayWeak(qemu_displays_, display_id);
    }

    absl::Status EraseDisplay(DisplayId display_id) override {
        auto result = EraseQemuDisplay(display_id);
        return result.ok() ? result : EraseVirtualDisplay(display_id);
    }

    absl::Status EraseQemuDisplay(DisplayId display_id) {
        SharedDisplayImpl display;
        {
            const absl::MutexLock lock(display_access_);
            ASSIGN_OR_RETURN(display, TakeDisplay(qemu_displays_, display_id));
        }
        NotifyDisplayRemoved(std::move(display), display_id);
        return absl::OkStatus();
    }

    absl::Status EraseVirtualDisplay(DisplayId display_id) {
        SharedVirtualDisplayImpl display;
        {
            const absl::MutexLock lock(display_access_);
            ASSIGN_OR_RETURN(display, TakeDisplay(virtual_displays_, display_id));
        }
        display->Disconnect();
        NotifyDisplayRemoved(std::move(display), display_id);
        return absl::OkStatus();
    }

    bool IsEnabled() const override { return true; }

    std::vector<DisplayPtr> Displays() const override {
        const absl::MutexLock lock(display_access_);
        std::vector<DisplayPtr> displays;
        AppendActiveDisplays(qemu_displays_, displays);
        AppendActiveDisplays(virtual_displays_, displays);
        return displays;
    }

    absl::Status Save(archive::IWriter& writer) const override {
        const absl::MutexLock lock(display_access_);

        writer << static_cast<uint32_t>(virtual_displays_.size());
        for (const auto& [id, display] : virtual_displays_) {
            writer << static_cast<uint32_t>(id);
            writer << static_cast<uint32_t>(display->GetDimensions().width);
            writer << static_cast<uint32_t>(display->GetDimensions().height);
            writer << static_cast<uint32_t>(display->Dpi());
            writer << static_cast<uint32_t>(display->Flags());
        }

        writer << static_cast<uint32_t>(active_states_.size());
        for (const auto& [id, active] : active_states_) {
            writer << static_cast<uint32_t>(id);
            writer << static_cast<bool>(active);
        }

        writer << static_cast<bool>(is_folded_);
        writer << static_cast<uint32_t>(display_mode_);

        return absl::OkStatus();
    }

    absl::Status Load(archive::IReader& reader) override {
        uint32_t num_virtual = 0;
        RETURN_IF_ERROR(ReadValue(reader, num_virtual));
        if (num_virtual >= kMaxDisplays) {
            return absl::InvalidArgumentError(absl::StrFormat(
                    "Failed to load multi-display snapshot: virtual display count %u exceeds "
                    "maximum %u. Verify that the snapshot is not corrupted or cold-boot the "
                    "AVD.",
                    num_virtual, kMaxDisplays - 1));
        }

        struct SavedVirtualDisplay {
            uint32_t id = 0;
            uint32_t width = 0;
            uint32_t height = 0;
            uint32_t dpi = 0;
            uint32_t flags = 0;
        };
        std::vector<SavedVirtualDisplay> saved_virtual;
        saved_virtual.reserve(num_virtual);
        for (uint32_t i = 0; i < num_virtual; ++i) {
            SavedVirtualDisplay entry;
            RETURN_IF_ERROR(
                    ReadValue(reader, entry.id, entry.width, entry.height, entry.dpi, entry.flags));
            if (entry.id == 0 || entry.id >= kMaxDisplays || entry.width == 0 ||
                entry.height == 0 || entry.width > kMaxDisplayDimension ||
                entry.height > kMaxDisplayDimension) {
                return absl::InvalidArgumentError(absl::StrFormat(
                        "Failed to load multi-display snapshot: virtual display entry %u has "
                        "out-of-range id=%u or dimensions=%ux%u (expected id in [1, %u] and "
                        "dimensions in [1, %u]). Verify that the snapshot is not corrupted or "
                        "cold-boot the AVD.",
                        i, entry.id, entry.width, entry.height, kMaxDisplays - 1,
                        kMaxDisplayDimension));
            }
            saved_virtual.push_back(entry);
        }

        uint32_t num_active_states = 0;
        RETURN_IF_ERROR(ReadValue(reader, num_active_states));
        if (num_active_states > kMaxDisplays) {
            return absl::InvalidArgumentError(absl::StrFormat(
                    "Failed to load multi-display snapshot: active display state count %u "
                    "exceeds maximum %u. Verify that the snapshot is not corrupted or cold-boot "
                    "the AVD.",
                    num_active_states, kMaxDisplays));
        }

        std::vector<std::pair<uint32_t, bool>> saved_active_states;
        saved_active_states.reserve(num_active_states);
        for (uint32_t i = 0; i < num_active_states; ++i) {
            uint32_t id = 0;
            bool active = false;
            RETURN_IF_ERROR(ReadValue(reader, id, active));
            if (id >= kMaxDisplays) {
                return absl::InvalidArgumentError(absl::StrFormat(
                        "Failed to load multi-display snapshot: active_states entry %u has "
                        "out-of-range display ID %u (expected [0, %u]). Verify that the snapshot "
                        "is not corrupted or cold-boot the AVD.",
                        i, id, kMaxDisplays - 1));
            }
            saved_active_states.emplace_back(id, active);
        }

        bool res_f = false;
        uint32_t res_m = 0;
        RETURN_IF_ERROR(ReadValue(reader, res_f, res_m));

        VirtualDisplayMap removed_virtual;
        std::vector<SharedVirtualDisplayImpl> restored_displays;
        restored_displays.reserve(saved_virtual.size());
        std::vector<devices::multidisplay::MultiDisplayDevice::RestoredDisplay> device_restored;
        device_restored.reserve(saved_virtual.size());
        const absl::MutexLock mode_lock(mode_switch_mutex_);
        {
            const absl::MutexLock lock(display_access_);
            removed_virtual = std::move(virtual_displays_);
            virtual_displays_.clear();
            for (auto it = active_states_.begin(); it != active_states_.end();) {
                if (qemu_displays_.find(it->first) == qemu_displays_.end()) {
                    it = active_states_.erase(it);
                } else {
                    ++it;
                }
            }

            for (const SavedVirtualDisplay& entry : saved_virtual) {
                auto disp = VirtualDisplay::Create(
                        loop_, qemu_loop_, static_cast<uint8_t>(entry.id), entry.width,
                        entry.height, entry.dpi, entry.flags, /*notify_guest=*/false);
                if (!disp.ok()) {
                    LOG(WARNING) << "Failed to recreate virtual display " << entry.id << " ("
                                 << entry.width << "x" << entry.height << ", dpi=" << entry.dpi
                                 << ") from snapshot: " << disp.status();
                    continue;
                }
                virtual_displays_.emplace(entry.id, *disp);
                active_states_[entry.id] = true;
                restored_displays.push_back(*std::move(disp));
                device_restored.push_back({
                    .display_id = entry.id,
                    .width = entry.width,
                    .height = entry.height,
                    .dpi = entry.dpi,
                    .flag = VirtualDisplay::ResolveGuestFlags(static_cast<uint8_t>(entry.id),
                                                              entry.flags),
                });
            }

            for (const auto& [id, active] : saved_active_states) {
                active_states_[id] = active;
            }
            display_mode_ = static_cast<PhysicalModel::DisplayMode>(res_m);
        }

        const auto restored_mode = static_cast<PhysicalModel::DisplayMode>(res_m);
        if (auto* avd = avd::GetNullableAvd()) {
            // Keep PhysicalModel::SetDisplayMode outside display_access_ because
            // SetDisplayMode acquires PhysicalModel::mutex_, while foldable posture
            // updates can notify MultiDisplayImpl::SetFolded() -> display_access_.
            avd->GetSensorsPhysicalModel().SetDisplayMode(restored_mode);
            if (auto device = avd->GetActiveMultiDisplayDevice()) {
                device->SyncRestoredDisplays(device_restored);
            }
        }

        // Tear down pre-load virtual displays without sending kCmdDel to the
        // restored guest. EventLoopDispatcher queues FireEvent onto `loop_` in
        // FIFO order without capturing `this`, so posting Remove() first keeps
        // ordering (Remove -> DeletedEvent -> AddedEvent) without UAF on `this`.
        for (auto& [old_id, old_display] : removed_virtual) {
            old_display->DisconnectHostOnly();
            if (loop_ != nullptr && !loop_->IsOnLoopThread()) {
                loop_->Post([old_display = std::move(old_display)] {
                         old_display->Remove();
                     }).IgnoreError();
            } else {
                old_display->Remove();
            }
            FireEvent(DisplayEvent{DisplayEvent::DeletedEvent{old_id}});
        }
        for (const auto& restored : restored_displays) {
            SyncDisplayRotation(*restored);
            FireEvent(DisplayEvent{DisplayEvent::AddedEvent{restored}});
        }

        bool restored_folded = res_f;
        if (auto* avd = avd::GetNullableAvd();
            avd != nullptr && !avd->GetSensorsPhysicalModel().IsFoldableActive()) {
            restored_folded = false;
        }
        SetFolded(restored_folded);
        ApplyResizableDisplayConfig(restored_mode, /*update_ui_info=*/!restored_folded);

        for (const auto& display : SnapshotQemuDisplays()) {
            display->OnDeviceReset();
        }
        return absl::OkStatus();
    }

    void Reset() override {
        const absl::MutexLock mode_lock(mode_switch_mutex_);
        VirtualDisplayMap removed_virtual;
        {
            const absl::MutexLock lock(display_access_);
            removed_virtual = std::move(virtual_displays_);
            virtual_displays_.clear();

            // Clear active states for virtual displays, and default QEMU displays to false (except
            // main)
            for (auto it = active_states_.begin(); it != active_states_.end();) {
                if (qemu_displays_.find(it->first) == qemu_displays_.end()) {
                    it = active_states_.erase(it);
                } else {
                    it->second = (it->first == 0);  // Display 0 active, others inactive
                    ++it;
                }
            }
            is_folded_ = false;
            display_mode_ = PhysicalModel::DisplayMode::kPhone;
        }

        if (auto* avd = avd::GetNullableAvd()) {
            auto& pm = avd->GetSensorsPhysicalModel();
            if (pm.IsFoldableActive()) {
                pm.SetTargetPosture(
                        static_cast<float>(::goldfish::sensors::FoldablePostures::kOpened),
                        PhysicalInterpolation::kStep);
            }
            pm.SetDisplayMode(PhysicalModel::DisplayMode::kPhone);
        }

        // The rebooting guest re-reads the active display config from the GPU: keep it (and
        // display 0's host dimensions) in sync with the reset display_mode_.
        ApplyResizableDisplayConfig(PhysicalModel::DisplayMode::kPhone, /*update_ui_info=*/true);

        for (const auto& display : SnapshotQemuDisplays()) {
            display->OnDeviceReset();
        }

        // When the AVD resets, we must clean up all virtual displays
        // as the guest OS will forget about them.
        for (auto& [id, display] : removed_virtual) {
            display->Disconnect();
            NotifyDisplayRemoved(std::move(display), id);
        }
    }

    void SetFolded(bool folded) override {
        if (has_hinge_) {
            const absl::MutexLock lock(display_access_);
            is_folded_ = folded;

            // Display 0: active when NOT closed
            active_states_[0] = !folded;

            // Other displays: active when closed
            for (const auto& pair : qemu_displays_) {
                if (pair.first != 0) {
                    active_states_[pair.first] = folded;
                }
            }
        }
    }

    bool IsFolded() const override {
        const absl::MutexLock lock(display_access_);
        return is_folded_;
    }

    void SetDisplayMode(PhysicalModel::DisplayMode mode, uint32_t width, uint32_t height,
                        uint32_t dpi, uint32_t guest_mode_id) override {
        const absl::MutexLock mode_lock(mode_switch_mutex_);
        bool leaving_foldable = false;
        bool should_wait_for_unfold = false;
        SharedDisplay d0;
        absl::Time deadline;
        IDisplay::ScopedFrameListener unfold_listener;
        FrameId after_id = 0;

        if (auto* avd = ::goldfish::avd::GetNullableAvd()) {
            auto& pm = avd->GetSensorsPhysicalModel();
            leaving_foldable = pm.IsFoldableActive() && !pm.IsFoldableDisplayMode(mode);
            if (leaving_foldable) {
                if (IsFolded()) {
                    should_wait_for_unfold = true;
                    if (auto s0 = GetDisplay(0); s0.ok()) {
                        d0 = s0->lock();
                    }
                    deadline = absl::Now() + absl::Milliseconds(2000);
                    if (d0) {
                        unfold_listener = d0->AddFrameListener([](const FrameEvent&) {});
                        (void)d0->WaitForFreshFrame(deadline);
                        after_id = d0->CurrentFrameId();
                    }
                }
                // Atomically deactivate folding and reset posture/hinge angles to kOpened under
                // PhysicalModel::mutex_ before waiting for display 0's unfold frame so no
                // concurrent fold or posture RPC can land during the wait window.
                pm.SetDisplayMode(mode);
                if (IsFolded()) {
                    SetFolded(false);
                }
            }
        }

        if (should_wait_for_unfold) {
            // Wait for display 0 to receive a non-blank frame after unfolding.
            bool received_frame = false;
            if (d0) {
                while (absl::Now() < deadline) {
                    auto frame = d0->WaitForFrame(deadline, after_id);
                    if (!frame.ok()) {
                        break;
                    }
                    after_id = (*frame)->event().frame_id;
                    if (!(*frame)->event().blank) {
                        received_frame = true;
                        break;
                    }
                }
            }

            if (!received_frame) {
                // TODO: maybe trigger a power down and power up to force a
                // update, but go ahead any way, as it is usually harmless
                LOG(INFO) << "Timeout while waiting for display 0 to receive a frame after "
                             "setting target posture to kOpened.";
            }
        }

        bool mode_changed = false;
        {
            const absl::MutexLock lock(display_access_);
            mode_changed = display_mode_ != mode;
            display_mode_ = mode;
        }
        if (!leaving_foldable) {
            if (auto* avd = ::goldfish::avd::GetNullableAvd()) {
                auto& pm = avd->GetSensorsPhysicalModel();
                pm.SetDisplayMode(mode);
                if (!pm.IsFoldableActive() && IsFolded()) {
                    SetFolded(false);
                }
            }
        }
        ::goldfish::legacy::GetGoldfishGpu().SetDisplayActiveConfig(static_cast<int>(mode));

        uint32_t flags = 0;
        if (auto screen = GetDisplay(0); screen.ok()) {
            if (auto display = screen->lock()) {
                if (dpi == 0) {
                    dpi = display->Dpi();
                }
                display->SetDimensions(width, height);
                if (auto con = display->GetConsole()) {
                    grpc_dpy_gfx_update_ui_info(con, width, height);
                }
                flags = display->Flags();
            }
        }

        // The guest is only told about a change once it is up: the initial mode (applied at
        // startup, before adbd exists) and a re-selected mode need nothing.
        auto* avd = ::goldfish::avd::GetNullableAvd();
        if (!mode_changed || avd == nullptr) {
            return;
        }
        auto* adb_shell = avd->GetAdbShell();
        const bool guest_up = avd->GetGuestStatus().IsBootCompleted();
        if (avd->Props().avd_api <= kLastApiUsingAdbDisplayModeSwitch) {
            // Select the SurfaceFlinger display config over ADB the way the classic emulator
            // does on these images (su is available on the google_apis images that ship them;
            // Play Store images are not supported here).
            if (adb_shell && guest_up) {
                ApplyGuestDisplayModeOverAdb(*adb_shell, guest_mode_id, dpi, mode);
            }
            return;
        }
        if (auto device = avd->GetActiveMultiDisplayDevice()) {
            device->SendSetDisplay(guest_mode_id, width, height, dpi, flags);
        } else {
            LOG(WARNING) << "Dropped multidisplay SetDisplay(mode=" << static_cast<uint32_t>(mode)
                         << ", guest_mode_id=" << guest_mode_id << ", " << width << "x" << height
                         << ", dpi=" << dpi << ") message: guest multidisplay device is not connected.";
        }
        // The guest's SET_DISPLAY handler only switches the SurfaceFlinger mode; density and
        // orientation follow over ADB as in the classic emulator.
        if (adb_shell && guest_up) {
            ApplyGuestDisplayModeOverAdb(*adb_shell, std::nullopt, dpi, mode);
        }
    }

    PhysicalModel::DisplayMode GetDisplayMode() const override {
        const absl::MutexLock lock(display_access_);
        return display_mode_;
    }

  private:
    // Last API level whose mode switches select the SurfaceFlinger config over ADB
    // (transaction 1035) instead of the SET_DISPLAY (0x10) pipe command, as in the classic
    // emulator: the API 34 MultiDisplayProvider rejects SET_DISPLAY ("unexpected event 16")
    // and the API 35 one is not relied on either; the pipe command is used from API 36 on.
    static constexpr int32_t kLastApiUsingAdbDisplayModeSwitch = 35;

    // Classic emulator's resizable mode switch over ADB: SurfaceFlinger transaction 1035
    // selects the display config (`sf_mode_id`, only on images without SET_DISPLAY), the
    // window density follows the mode's dpi, and large modes ignore app orientation requests.
    // The commands run in order on the AVD's ADB worker; a newer switch replaces a pending one
    // and stops a running one before its next (now stale) command, so only the latest mode is
    // applied when switches arrive faster than ADB serves them.
    static void ApplyGuestDisplayModeOverAdb(::goldfish::adb::AdbShellRunner& adb_shell,
                                             std::optional<uint32_t> sf_mode_id, uint32_t dpi,
                                             PhysicalModel::DisplayMode mode) {
        std::vector<std::string> commands;
        if (sf_mode_id) {
            commands.push_back(
                    absl::StrCat("su 0 service call SurfaceFlinger 1035 i32 ", *sf_mode_id));
        }
        commands.push_back(absl::StrCat("wm density ", dpi));
        const bool large_display = mode != PhysicalModel::DisplayMode::kPhone;
        commands.push_back(absl::StrCat("cmd window set-ignore-orientation-request ",
                                        large_display ? "true" : "false"));
        adb_shell.Run(std::move(commands), ::goldfish::adb::AdbShellRunner::kQuickRetry,
                      std::string(kAdbDisplayModeJob), [mode](const absl::Status& status) {
                          if (!status.ok() && !absl::IsCancelled(status)) {
                              LOG(WARNING) << "Failed to apply display mode "
                                           << static_cast<uint32_t>(mode)
                                           << " to the guest via ADB: " << status;
                          }
                      });
    }
    static constexpr std::string_view kAdbDisplayModeJob = "display_mode";

    // Makes the GPU's active display config and display 0's host dimensions follow `mode` when
    // the AVD is resizable (a no-op otherwise: GoldfishGpu then knows no config for `mode`).
    // `update_ui_info` also pushes the new size to the guest console; callers skip it while the
    // device is folded, where display 0 is inactive.
    void ApplyResizableDisplayConfig(PhysicalModel::DisplayMode mode, bool update_ui_info) {
        int cfg_w = 0, cfg_h = 0, cfg_dpi_x = 0, cfg_dpi_y = 0;
        auto& gpu = ::goldfish::legacy::GetGoldfishGpu();
        if (!gpu.GetDisplayConfig(static_cast<int>(mode), &cfg_w, &cfg_h, &cfg_dpi_x,
                                  &cfg_dpi_y)) {
            return;
        }
        gpu.SetDisplayActiveConfig(static_cast<int>(mode));
        if (cfg_w <= 0 || cfg_h <= 0) {
            return;
        }
        auto screen = GetDisplay(0);
        if (!screen.ok()) {
            return;
        }
        if (auto display = screen->lock()) {
            display->SetDimensions(static_cast<uint32_t>(cfg_w), static_cast<uint32_t>(cfg_h));
            if (update_ui_info) {
                if (auto con = display->GetConsole()) {
                    grpc_dpy_gfx_update_ui_info(con, cfg_w, cfg_h);
                }
            }
        }
    }

    template <typename Map>
    absl::StatusOr<std::weak_ptr<typename Map::mapped_type::element_type>> FindDisplayWeak(
            const Map& map, DisplayId display_id) const
            ABSL_EXCLUSIVE_LOCKS_REQUIRED(display_access_) {
        auto it = map.find(display_id);
        if (it == map.end()) {
            return absl::NotFoundError(
                    absl::StrFormat("Failed to find display %u: display %u does not exist. "
                                    "Create the display first or specify an existing display ID.",
                                    display_id, display_id));
        }
        return it->second;
    }

    template <typename Map>
    absl::StatusOr<typename Map::mapped_type> TakeDisplay(Map& map, DisplayId display_id)
            ABSL_EXCLUSIVE_LOCKS_REQUIRED(display_access_) {
        auto it = map.find(display_id);
        if (it == map.end()) {
            return absl::NotFoundError(absl::StrFormat(
                    "Failed to remove display %u: display %u does not exist or was already "
                    "removed. Verify the display ID before calling EraseDisplay.",
                    display_id, display_id));
        }
        auto display = std::move(it->second);
        map.erase(it);
        active_states_.erase(display_id);
        return display;
    }

    template <typename Map>
    void AppendActiveDisplays(const Map& map, std::vector<DisplayPtr>& displays) const
            ABSL_EXCLUSIVE_LOCKS_REQUIRED(display_access_) {
        for (const auto& [id, display] : map) {
            if (auto it = active_states_.find(id); it != active_states_.end() && it->second) {
                displays.push_back(display);
            }
        }
    }

    std::vector<SharedDisplayImpl> SnapshotQemuDisplays() const {
        const absl::MutexLock lock(display_access_);
        std::vector<SharedDisplayImpl> list;
        list.reserve(qemu_displays_.size());
        for (const auto& [id, display] : qemu_displays_) {
            list.push_back(display);
        }
        return list;
    }

    void NotifyDisplayRemoved(SharedDisplay display, DisplayId display_id) {
        if (loop_ != nullptr && !loop_->IsOnLoopThread()) {
            loop_->Post([display = std::move(display)] { display->Remove(); }).IgnoreError();
        } else {
            display->Remove();
        }
        // LoopBoundCallbackSource::FireEvent copies weak listeners immediately
        // and posts onto `loop_` (FIFO after Remove() above) without capturing `this`.
        FireEvent(DisplayEvent{DisplayEvent::DeletedEvent{display_id}});
    }

    EventLoop* const qemu_loop_;
    QemuDisplayMap qemu_displays_ ABSL_GUARDED_BY(display_access_);
    VirtualDisplayMap virtual_displays_ ABSL_GUARDED_BY(display_access_);
    std::unordered_map<DisplayId, bool> active_states_ ABSL_GUARDED_BY(display_access_);
    PhysicalModel::DisplayMode display_mode_ ABSL_GUARDED_BY(display_access_) =
            PhysicalModel::DisplayMode::kPhone;
    const bool has_hinge_;
    bool is_folded_ ABSL_GUARDED_BY(display_access_) = false;
    // Serializes display-mode transitions (SetDisplayMode/Load/Reset) so display_mode_
    // and PhysicalModel::foldable_active_ cannot diverge under concurrent calls.
    // Lock order: mode_switch_mutex_ -> PhysicalModel::mutex_ / display_access_.
    absl::Mutex mode_switch_mutex_;
    mutable absl::Mutex display_access_;
};

std::unique_ptr<IMultiDisplay> IMultiDisplay::Create(EventLoop* loop, EventLoop* qemu_loop,
                                                     const sensors::FoldableConfig* fc) {
    return std::make_unique<MultiDisplayImpl>(loop, qemu_loop, fc && (fc->num_hinges > 0));
}

extern "C" void grpc_dpy_gfx_update(struct DisplayChangeListener* dcl, int x, int y, int w, int h) {
    TRACE_EVENT("display", "grpc_dpy_gfx_update", "x", x, "y", y, "w", w, "h", h);
    // TODO(jansene): True multidisplay support should go over the qemu consoles, that are tied
    // to gpu0, head:%d
    auto& multi_display =
            static_cast<MultiDisplayImpl&>(::goldfish::avd::GetAvd().GetMultiDisplay());
    QemuConsole* con = dcl->con;
    if (con == nullptr) {
        con = qemu_console_lookup_default();
    }
    DisplaySurface* surface_of_console = qemu_console_surface(con);
    if (!surface_of_console) {
        LOG(ERROR) << "Failed to update display graphics for region (" << x << ", " << y << ", "
                   << w << "x" << h << "): QEMU console (" << con
                   << ") has no active DisplaySurface.";
        return;
    }

    const bool is_placeholder = surface_is_placeholder(surface_of_console);
    if (is_placeholder) {
        VLOG(1) << "ignore update of place holder surface";
        return;
    }
    auto index = qemu_console_get_index(con);
    auto device = multi_display.GetDisplayWeak(index);
    if (!device.ok()) {
        LOG(ERROR) << "Failed to update display graphics for QEMU console index " << index << " ("
                   << w << "x" << h << "): " << device.status();
        return;
    }

    if (auto display = device->lock()) {
        auto dims = display->GetDimensions();

        if (std::cmp_not_equal(w, dims.width) || std::cmp_not_equal(h, dims.height)) {
            if (index) {
                return;
            }
        }

        display->OnGuestFrame(surface_of_console);
    }
}

extern "C" void grpc_dpy_gfx_refresh(DisplayChangeListener* dcl) {
    // TODO(jansene): Qemu uses this to synchronize the clipboard.
}

extern "C" void grpc_dpy_gfx_switch(struct DisplayChangeListener* dcl,
                                    struct DisplaySurface* new_surface) {
    avd::AvdUniverse& avd = ::goldfish::avd::GetAvd();
    auto& multi_display = static_cast<MultiDisplayImpl&>(avd.GetMultiDisplay());
    QemuConsole* con = dcl->con;
    if (con == nullptr) {
        // TODO(whollins): maybe use qemu_console_lookup_by_device_name("gpu0", head, err);
        con = qemu_console_lookup_default();
    }
    const auto index = qemu_console_get_index(con);
    auto device = multi_display.GetDisplayWeak(index);
    if (absl::IsNotFound(device.status())) {
        DisplaySurface* surface = new_surface;
        bool created_surface = false;
        if (index == 1) {
            const auto& hw = avd.Props().hw_config;
            if (hw.hw_sensor_hinge) {
                surface = qemu_create_displaysurface(hw.hw_displayRegion_0_1_width,
                                                     hw.hw_displayRegion_0_1_height);
                created_surface = true;
            }
        }
        auto display = multi_display.CreateDisplayFromQemu(con, surface, index);
        if (!display.ok()) {
            LOG(QFATAL) << "Failed to create QEMU display for console index "
                        << static_cast<int>(index) << ": " << display.status();
        }
        if (created_surface) {
            static_cast<QemuDisplay*>(display->lock().get())->SetOwnedSurface(surface);
        }
        return;
    }

    if (auto display = device->lock()) {
        if (new_surface && !surface_is_placeholder(new_surface)) {
            auto dims = display->GetDimensions();
            if (std::cmp_not_equal(surface_width(new_surface), dims.width) ||
                std::cmp_not_equal(surface_height(new_surface), dims.height)) {
                if (index) {
                    return;
                }
            }
            display->SetOwnedSurface(nullptr);
        }
        display->OnSurfaceSwitch(new_surface);
    }
}

extern "C" void grpc_dpy_gfx_update_ui_info(QemuConsole* con, int w, int h) {
    QemuUIInfo info = {
        .width = static_cast<uint32_t>(w),
        .height = static_cast<uint32_t>(h),
    };

    auto index = qemu_console_get_index(con);
    if (w == 0 || h == 0) {
        if (index == 1) {
            const auto& hw = ::goldfish::avd::GetAvd().Props().hw_config;
            if (hw.hw_sensor_hinge) {
                info.width = static_cast<uint32_t>(hw.hw_displayRegion_0_1_width);
                info.height = static_cast<uint32_t>(hw.hw_displayRegion_0_1_height);
            }
        }
    }

    if (info.width != 0 && info.height != 0) {
        dpy_set_ui_info(con, &info, false);
    }
}

}  // namespace goldfish::display
