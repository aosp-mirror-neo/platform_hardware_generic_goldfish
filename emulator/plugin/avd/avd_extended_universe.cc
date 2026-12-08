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

#include "avd_extended_universe.h"

#include <algorithm>
#include <chrono>
#include <string>
#include <string_view>

#include "absl/container/flat_hash_map.h"
#include "absl/log/check.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/ascii.h"
#include "absl/strings/str_cat.h"
#include "absl/time/clock.h"
#include "absl/time/time.h"

#include "android/base/system.h"
#include "android/crashreport/crash_annotations.h"
#include "android/crashreport/crash_reporter.h"
#include "android/emulation/control/keyboard/key_code_resolver.h"
#include "android/goldfish/constants.h"
#include "android/goldfish/qemu_vm_operations.h"
#include "android/goldfish/vm_interface.h"
#include "emulator/plugin/vminterface/vm_lock.h"
#include "goldfish/adb/adb_shell_runner.h"
#include "goldfish/archive/collections/string.h"
#include "goldfish/archive/reader.h"
#include "goldfish/archive/writer.h"
#include "goldfish/async/qemu_event_loop.h"
#include "goldfish/avd/global_event_loop.h"
#include "goldfish/avd/gralloc_impl.h"
#include "goldfish/avd/multidisplay_config.h"
#include "goldfish/devices/media/media_device.h"
#include "goldfish/devices/media/virtio_gpu_image_transfer.h"
#include "goldfish/devices/vehicle/vehicle_device.h"
#include "goldfish/devices/xr/xr_device.h"
#include "goldfish/display/abstract_multi_display.h"
#include "goldfish/legacy/adb_qemud_pipe_plug.h"
#include "goldfish/legacy/adb_qemud_service.h"
#include "goldfish/legacy/logcat_pipe_plug.h"
#include "goldfish/media/media_codec_core.h"
#include "goldfish/media/media_codec_options.h"
#include "goldfish/sensors/foldable.h"
#include "goldfish/snapshot/snapshot_store.h"
#include "goldfish/system/qemu_virtual_clock.h"
#include "goldfish/tools/aemu_version.h"
#include "goldfish/vsock/clear.h"
#include "hw_config_snapshot_props.h"

// clang-format off
// IWYU pragma: begin_keep
#include "qemu/osdep.h"
extern "C" {
#include "hw/core/qdev.h"
#include "qemu/main-loop.h"
#include "qemu/notify.h"
#include "system/reset.h"
#include "system/runstate.h"
#include "ui/console.h"
}
#undef listen
#undef shutdown
// IWYU pragma: end_keep
// clang-format on

namespace goldfish::avd {

using devices::boot::EventLoop;
using namespace goldfish::archive;

namespace {

void SetExitCrashAnnotations() {
    auto& crash_reporter = android::crashreport::CrashReporter::Get();
    crash_reporter.SetAnnotation(android::crashreport::kAnnotationSessionPhase, "EXIT_GENERAL");
    crash_reporter.SetAnnotation(android::crashreport::kAnnotationExitStarted, "true");
}

void OnQemuShutdown(Notifier* /*notifier*/, void* /*data*/) {
    SetExitCrashAnnotations();
}

void BqlSafeUnregisterEmulatorReset(QEMUResetHandler* func, void* opaque) {
    if (bql_locked()) {
        qemu_unregister_reset(func, opaque);
    } else {
        LOG(QFATAL) << "Attempted to call qemu_unregister_reset without BQL held.";
    }
}

std::vector<VCpuEventLoop> createVCpuEventLoops() {
    int cpus_count = VCpuEventLoop::cpus_count();
    std::vector<VCpuEventLoop> loops;
    loops.reserve(cpus_count);
    for (int i = 0; i < cpus_count; ++i) {
        loops.emplace_back(i);
    }
    return loops;
}

std::string GetCurrentVkIcd() {
    std::string vk_icd = android::base::System::Get()->GetEnvironmentVariable("ANDROID_EMU_VK_ICD");
    return vk_icd;
}

}  // namespace

absl::StatusOr<std::unique_ptr<AvdExtendedUniverse>> AvdExtendedUniverse::Create(
        std::unique_ptr<AvdProperties> props) {
    auto universe = std::make_unique<AvdExtendedUniverse>(Private(), std::move(props));
    if (auto s = universe->Initialize(); !s.ok()) {
        return s;
    }
    return universe;
}

std::unique_ptr<AvdExtendedUniverse> AvdExtendedUniverse::CreateForTesting(
        std::unique_ptr<AvdProperties> props, std::unique_ptr<display::IMultiDisplay> multi_display,
        std::unique_ptr<async::EventLoop> qemu_loop) {
    return CreateForTesting(std::move(props), std::move(multi_display), std::move(qemu_loop),
                            /*adb_shell=*/nullptr);
}

std::unique_ptr<AvdExtendedUniverse> AvdExtendedUniverse::CreateForTesting(
        std::unique_ptr<AvdProperties> props, std::unique_ptr<display::IMultiDisplay> multi_display,
        std::unique_ptr<async::EventLoop> qemu_loop,
        std::unique_ptr<adb::AdbShellRunner> adb_shell) {
    const bool has_injected_adb = adb_shell != nullptr;
    auto universe =
            has_injected_adb
                    ? std::make_unique<AvdExtendedUniverse>(Private(), std::move(props),
                                                            std::move(adb_shell))
                    : std::make_unique<AvdExtendedUniverse>(Private(), std::move(props));
    universe->metrics_reporter = std::make_unique<::goldfish::metrics::MetricsReporter>(
            universe->Props().metrics_session_id);
    universe->qemu_event_loop = std::move(qemu_loop);
    universe->multi_display = std::move(multi_display);
    if (universe->qemu_event_loop && universe->multi_display) {
        universe->touch_devices_ = std::make_unique<::goldfish::grpc::v2::MultiDisplayTouchDevices>(
                *universe->multi_display, universe->Props().hw_config.hw_sensor_hinge);
        universe->input_dispatcher_ = std::make_shared<::goldfish::grpc::v2::InputDispatcher>(
                *universe->qemu_event_loop, *universe->touch_devices_, /*keyboard=*/nullptr,
                android::emulation::control::keyboard::ResolveEvdevKeyCode);
    }
    if (has_injected_adb) {
        universe->RegisterBootCompletedSubscription();
    }
    universe->RegisterShutdownNotifier();
    universe->UpdateSnapshotsCrashAnnotation("", std::nullopt, std::nullopt);
    return universe;
}

// static
int32_t AvdExtendedUniverse::ResolveAdbSerialNumber(const AvdProperties& props) {
    // The host ADB server registers `host:emulator:<adb_port>` under
    // `emulator-<adb_port - 1>`, even when `-ports <console>,<adb>` sets a
    // console port (`serial_number`) that is not `adb_port - 1`.
    return props.adb_port > 1 ? props.adb_port - 1 : props.serial_number;
}

AvdExtendedUniverse::AvdExtendedUniverse(Private, std::unique_ptr<AvdProperties> props)
        : AvdExtendedUniverse(Private(), std::move(props), nullptr) {}

AvdExtendedUniverse::AvdExtendedUniverse(Private, std::unique_ptr<AvdProperties> props,
                                         std::unique_ptr<adb::AdbShellRunner> adb_shell)
        : AvdUniverse(std::move(props), ::goldfish::system::GetQemuVirtualClock())
        , adb_shell_(adb_shell ? std::move(adb_shell)
                               : std::make_unique<adb::AdbShellRunner>(
                                         ResolveAdbSerialNumber(*props_))) {}

template <>
void AvdExtendedUniverse::OnVmStateChanged(void* opaque, bool running, RunState /*state*/) {
    auto* self = static_cast<AvdExtendedUniverse*>(opaque);
    if (running && self->snapshot_loaded_) {
        self->snapshot_loaded_ = false;
        self->input_dispatcher_->OnSnapshotLoaded();
    }
}

absl::Status AvdExtendedUniverse::Initialize() {
    auto& avd_universe = *this;
    const AvdProperties& avd_props = avd_universe.Props();

    LOG(INFO) << "Loaded avd directory: " << avd_props.avd_content_path;
    auto* client_loop = globalEventLoop();

    avd_universe.metrics_reporter =
            std::make_unique<::goldfish::metrics::MetricsReporter>(avd_props.metrics_session_id);
    ::goldfish::metrics::ConfigureMetricsWriter(*avd_universe.metrics_reporter,
                                                avd_props.metrics_writer_config, *client_loop);
    UpdateSnapshotsCrashAnnotation("", std::nullopt, std::nullopt);
    // PING every 5 minutes.
    avd_universe.metrics_ping_timer = client_loop->ScheduleRepeating(
            [metrics_reporter = avd_universe.metrics_reporter.get()] {
                metrics_reporter->Report([](android_studio::AndroidStudioEvent& event) {});
                return true;
            },
            absl::ZeroDuration(), absl::Seconds(300));
    avd_universe.GetGuestStatus().SetMetricsReporter(avd_universe.metrics_reporter.get());

    avd_universe.qemu_event_loop = goldfish::async::QemuEventLoop::Create();
    auto& qemu_loop = avd_universe.qemu_event_loop;

    avd_universe.vm_operations = android::goldfish::CreateQemuVmOperations(
            /*event_loop=*/client_loop, /*qemu_loop=*/qemu_loop.get(),
            android::goldfish::QemuSnapshotConfig{
                .store = std::make_unique<::goldfish::snapshot::FileSnapshotStore>(
                        avd_props.avd_content_path, avd_props.snapshot_version),
                .enabled = avd_props.snapshots_enabled,
            },
            /*hang_detector=*/&android::crashreport::CrashReporter::GetCrashingHangDetector());
    auto is_active = [vm = avd_universe.vm_operations.get()]() { return vm->IsRunning(); };

    avd_universe.registered_with_hang_detector_ = true;
    android::crashreport::CrashReporter::GetCrashingHangDetector().AddWatchedLooper(
            "QemuEventLoop", *qemu_loop, absl::Seconds(15), is_active);

    avd_universe.qemu_cpu_loops = createVCpuEventLoops();
    std::vector<goldfish::async::EventLoop*> vcpu_loop_ptrs;
    vcpu_loop_ptrs.reserve(avd_universe.qemu_cpu_loops.size());
    for (auto& loop : avd_universe.qemu_cpu_loops) {
        android::crashreport::CrashReporter::GetCrashingHangDetector().AddWatchedLooper(
                absl::StrCat("QemuCpuLoop:", loop.getCpuIndex()), loop, absl::Seconds(15),
                is_active);
        vcpu_loop_ptrs.push_back(&loop);
    }
    avd_universe.perf_stat_reporter = std::make_unique<goldfish::metrics::PerfStatReporter>(
            client_loop, vcpu_loop_ptrs, avd_props.hw_config, avd_props.dump_perf_stat_path);
    // One-shot task to send perf metrics report after 60s.
    avd_universe.perf_stat_reporter_task = client_loop->ScheduleDelayed(
            [&avd_universe] {
                avd_universe.metrics_reporter->Report(
                        [&avd_universe](android_studio::AndroidStudioEvent& event) {
                            VLOG(1) << "Reporting perf stat metric";
                            event.set_kind(
                                    android_studio::AndroidStudioEvent::EMULATOR_PERFORMANCE_STATS);
                            avd_universe.perf_stat_reporter->FillEvent(event);
                        });
            },
            /*initial_delay=*/absl::Seconds(60));

    auto* registry = &avd_universe.GetConnectorRegistry();

    namespace DEVS = ::goldfish::devices;

    avd_universe.RegisterBootCompletedSubscription();
    avd_universe.GetXrChannel().SetGrpcNotificationChannel(
            &avd_universe.GetGrpcNotificationChannel());

    DEVS::sensor::ISensorDevice::RegisterDevice(
            &avd_universe.GetSensorsPhysicalModel(), registry, avd_props.avd_type,
            avd_props.avd_api, avd_props.hw_config, client_loop, qemu_loop.get(),
            ::goldfish::system::GetQemuVirtualClock());
    DEVS::clipboard::IClipboardDevice::RegisterDevice(&avd_universe.GetClipboardChannel(), registry,
                                                      client_loop, qemu_loop.get());
    DEVS::vehicle::IVehicleDevice::RegisterDevice(&avd_universe.GetVehicleChannel(), registry,
                                                  client_loop, qemu_loop.get());
    DEVS::xr::IXrDevice::RegisterDevice(&avd_universe.GetXrChannel(), registry, client_loop,
                                        qemu_loop.get());
    DEVS::xr::IXrLightsDevice::RegisterDevice(&avd_universe.GetXrChannel(), registry, client_loop,
                                              qemu_loop.get());
    DEVS::guest_status::IGuestStatusDevice::RegisterDevice(
            &avd_universe.GetGuestStatus(), registry,
            {qemu_register_reset, BqlSafeUnregisterEmulatorReset},
            [vm = avd_universe.vm_operations.get()] {
                vm->SystemShutdownRequest(android::goldfish::QemuShutdownCause::GuestShutdown);
            },
            client_loop, qemu_loop.get(), avd_props.quit_after_boot_timeout_seconds);
    DEVS::fingerprint::IFingerprintDevice::RegisterDevice(&avd_universe.GetFingerprintSensor(),
                                                          registry, client_loop, qemu_loop.get());
    DEVS::gps::IGpsDevice::RegisterDevice(&avd_universe.GetLocation(), registry, qemu_loop.get());
    // Host video decoders: the API >= 37 guests reach them over the "media"
    // pipe (older guests never open it), the API <= 36 ones through the
    // goldfish_address_space media subdevice, which is created on a guest
    // ping inside the device model and takes the process-wide defaults.
    const ::goldfish::media::MediaCodecOptions media_options{
        .allow_hw_decode = avd_props.hw_video_decode,
        .hw_device = avd_props.vaapi_device,
    };
    ::goldfish::media::MediaCodecCore::SetDefaultOptions(media_options);
    DEVS::media::IMediaDevice::RegisterDevice(registry, client_loop, qemu_loop.get(),
                                              DEVS::media::MakeVirtioGpuImageTransfer(),
                                              media_options);

    auto multi_display_device =
            std::make_shared<DEVS::multidisplay::MultiDisplayDevice>(client_loop, qemu_loop.get());
    avd_universe.SetActiveMultiDisplayDevice(multi_display_device);
    DEVS::multidisplay::MultiDisplayDevice::RegisterDevice(multi_display_device, registry,
                                                           client_loop, qemu_loop.get());

    std::string emulatedCameraProp;
    DEVS::camera::RegisterDevice(&avd_universe.GetSensorsPhysicalModel(), registry,
                                 &emulatedCameraProp, avd_props.hw_config,
                                 avd_props.avd_content_path, avd_props.avd_api,
                                 []() { return GetGrallocImpl(); });

    auto props = devices::boot::IBootPropertiesDevice::MakeProperties(
            BuildBootPropertiesMap(avd_props, emulatedCameraProp));
    if (!props.ok()) {
        return props.status();
    }
    DEVS::boot::IBootPropertiesDevice::RegisterDevice(registry, *std::move(props), client_loop,
                                                      qemu_loop.get());

    DEVS::unix_pipe::IUnixPipe::RegisterDevice(&avd_universe.test_tools_connector_registry,
                                               client_loop, qemu_loop.get());

    if (avd_props.avd_api > 0 && avd_props.avd_api < android::goldfish::kVirtioVsockMinApiLevel &&
        avd_props.adb_port > 0) {
        avd_universe.adb_qemud_service_ = legacy::AdbQemudService::Create(
                client_loop, static_cast<uint16_t>(avd_props.adb_port), avd_props.serial_number,
                avd_props.monitor_adb);
        legacy::RegisterAdbQemudService(registry, client_loop, qemu_loop.get(),
                                        avd_universe.adb_qemud_service_);
    }

    if (android::goldfish::UseLegacyLogcatPipe(avd_props.avd_api)) {
        avd_universe.logcat_pipe_sink_ =
                std::make_shared<legacy::LogcatPipeSink>(avd_props.logcat_output);
        legacy::RegisterLogcatPipeService(registry, avd_universe.logcat_pipe_sink_, client_loop,
                                          qemu_loop.get());
    }

    avd_universe.multi_display = display::IMultiDisplay::Create(
            client_loop, qemu_loop.get(),
            avd_universe.GetSensorsPhysicalModel().GetFoldableConfig());
    avd_universe.display_rotation_subscription = avd_universe.multi_display->RegisterPhysicalModel(
            avd_universe.GetSensorsPhysicalModel());

    // Without a keyboard until InstallKeyboard(): QEMU has no consoles yet.
    avd_universe.touch_devices_ = std::make_unique<::goldfish::grpc::v2::MultiDisplayTouchDevices>(
            *avd_universe.multi_display, avd_props.hw_config.hw_sensor_hinge);
    avd_universe.input_dispatcher_ = std::make_shared<::goldfish::grpc::v2::InputDispatcher>(
            *qemu_loop, *avd_universe.touch_devices_, /*keyboard=*/nullptr,
            android::emulation::control::keyboard::ResolveEvdevKeyCode);
    avd_universe.input_display_subscription_ = android::base::eventing::MakeScopedCallback(
            *avd_universe.multi_display,
            [dispatcher = avd_universe.input_dispatcher_](const display::DisplayEvent& event) {
                if (event.IsAddedEvent()) {
                    if (auto display = event.Display().lock()) {
                        dispatcher->OnDisplayAdded(display->Id());
                    }
                } else if (event.IsDeletedEvent()) {
                    dispatcher->OnDisplayRemoved(event.DisplayId());
                }
            });
    avd_universe.vm_state_entry_ = qemu_add_vm_change_state_handler(OnVmStateChanged, this);
    avd_universe.RegisterShutdownNotifier();

    // Initialize the battery to a default state and register it.
    avd_universe.battery_subscription = DEVS::battery::RegisterBattery(
            &avd_universe.GetBattery(), avd_props.hw_config.hw_battery, qemu_loop.get());

    return absl::OkStatus();
}

void AvdExtendedUniverse::RegisterBootCompletedSubscription() {
    GetGuestStatus().SetGrpcNotificationChannel(&GetGrpcNotificationChannel());
    boot_completed_subscription_ = MakeScopedCallback(
            static_cast<android::base::eventing::CallbackEventSource<
                    avd_universe::grpc::GrpcNotification>&>(GetGrpcNotificationChannel()),
            [this](const avd_universe::grpc::GrpcNotification& notification) {
                if (notification.has_booted()) {
                    StartGuestMultiDisplayService();
                    EnableDeviceSkinOverlay();
                    PublishFoldableDisplayFeatures();
                }
            });
}

void AvdExtendedUniverse::RegisterShutdownNotifier() {
    auto shutdown_notifier = std::make_unique<Notifier>();
    shutdown_notifier->notify = OnQemuShutdown;
    qemu_register_shutdown_notifier(shutdown_notifier.get());
    shutdown_notifier_.reset(shutdown_notifier.release());
}

void AvdExtendedUniverse::ShutdownNotifierDeleter::operator()(Notifier* notifier) const {
    if (notifier != nullptr) {
        notifier_remove(notifier);
        delete notifier;
    }
}

AvdExtendedUniverse::~AvdExtendedUniverse() {
    SetExitCrashAnnotations();

    metrics_ping_timer.reset();
    perf_stat_reporter_task.reset();

    if (adb_qemud_service_) {
        adb_qemud_service_->Shutdown();
        adb_qemud_service_.reset();
    }

    goldfish::vsock::clear();

    if (registered_with_hang_detector_) {
        auto& hd = android::crashreport::CrashReporter::GetCrashingHangDetector();

        for (auto& loop : qemu_cpu_loops) {
            hd.RemoveWatchedLooper(loop);
        }

        if (qemu_event_loop) {
            hd.RemoveWatchedLooper(*qemu_event_loop);
        }
    }

    if (vm_state_entry_ != nullptr) {
        qemu_del_vm_change_state_handler(vm_state_entry_);
    }
    shutdown_notifier_.reset();
    input_display_subscription_.reset();

    if (qemu_event_loop) {
        WaitUntilEventLoopsIdle();
        ShutdownQemuLoop();
    }

    if (logcat_pipe_sink_) {
        logcat_pipe_sink_->Flush();
        logcat_pipe_sink_.reset();
    }

    // Input clients that outlive the universe may still hold the dispatcher.
    if (input_dispatcher_) {
        input_dispatcher_->Shutdown();
    }
    if (metrics_reporter) {
        metrics_reporter->Shutdown();
    }
}

void AvdExtendedUniverse::WaitUntilEventLoopsIdle() {
    const auto wait_event_loops_idle = [](size_t n, size_t* c, EventLoop** l) -> bool {
        bool updated = false;
        for (; n > 0; --n, ++c, ++l) {
            const size_t nc = (*l)->Flush();
            if (nc != *c) {
                *c = nc;
                updated = true;
            }
        }
        return updated;
    };

    EventLoop* loops[] = {globalEventLoop(), qemu_event_loop.get()};
    size_t counters[std::size(loops)];
    std::transform(std::begin(loops), std::end(loops), std::begin(counters), [](EventLoop* l) {
        l->ShutdownTimers();
        return l->Flush();
    });

    while (wait_event_loops_idle(std::size(loops), counters, loops)) {
    }
}

void AvdExtendedUniverse::ShutdownQemuLoop() {
    switch (qemu_event_loop->GetState()) {
    case async::LooperStatusEvent::State::kShuttingDown:
    case async::LooperStatusEvent::State::kFinished:
        return;
    case async::LooperStatusEvent::State::kNotStarted:
    case async::LooperStatusEvent::State::kRunning:
    case async::LooperStatusEvent::State::kPaused:
        break;
    }
    auto f = qemu_event_loop->Shutdown();
    // In the current Qemu implementation, we are already running on the Qemu main thread and so
    // shutdown will have run serially.
    if (f.wait_for(std::chrono::seconds(15)) != std::future_status::ready) {
        LOG(QFATAL) << "Qemu loop shutdown failed to complete within 15s";
    }
    auto s = f.get();
    LOG_IF(QFATAL, !s.ok()) << "Qemu loop shutdown failed: " << s;
}

void AvdExtendedUniverse::OnPreGrpcShutdown() {
    SetExitCrashAnnotations();
    DCHECK(bql_locked()) << "OnPreGrpcShutdown() needs the BQL to run the tasks still queued on "
                            "the QEMU loop; call it from a QEMU main loop exit notifier";
    // Runs the queued tasks and fails later posts, so RPCs waiting on the loop return instead of
    // blocking the gRPC server shutdown.
    ShutdownQemuLoop();

    // Without the BQL, as it runs completion callbacks.
    android::goldfish::ScopedVmUnlock unlock;
    input_dispatcher_->Shutdown();
}

async::EventLoop& AvdExtendedUniverse::GetQemuEventLoop() {
    return *qemu_event_loop;
}

goldfish::metrics::MetricsReporter& AvdExtendedUniverse::GetMetricsReporter() {
    return *metrics_reporter;
}

android::goldfish::VmOperations& AvdExtendedUniverse::GetVmOperations() {
    return *vm_operations;
}

display::IMultiDisplay& AvdExtendedUniverse::GetMultiDisplay() const {
    return *multi_display;
}

std::shared_ptr<::goldfish::grpc::v2::IInputDispatcher> AvdExtendedUniverse::GetInputDispatcher() {
    return input_dispatcher_;
}

void AvdExtendedUniverse::InstallKeyboard() {
    DCHECK(keyboard_sink_ == nullptr) << "Keyboard is already installed";
    keyboard_sink_ = std::make_unique<android::emulation::control::keyboard::QemuKeyboardSink>(
            qemu_console_lookup_by_index(0), *qemu_event_loop);
    input_dispatcher_->InstallKeyboardSink(*keyboard_sink_);
}

void AvdExtendedUniverse::CreateConfiguredSecondaryDisplays() {
    for (const ConfiguredSecondaryDisplay& cfg : ConfiguredSecondaryDisplays(Props())) {
        if (absl::Status s =
                    GetMultiDisplay()
                            .CreateDisplay(cfg.id, cfg.width, cfg.height, cfg.dpi, cfg.flags)
                            .status();
            !s.ok()) {
            LOG(WARNING) << "Failed to create configured secondary display " << cfg.id << " ("
                         << cfg.width << "x" << cfg.height << " @" << cfg.dpi
                         << "dpi, flags=" << cfg.flags << "): " << s;
        }
    }
}

void AvdExtendedUniverse::OnUniverseBuildComplete() {
    GetConnectorRegistry().Listen(5000);
    test_tools_connector_registry.Listen(5002);
    // `avdend` is realized after the display devices, so console 0 exists.
    InstallKeyboard();
    CreateConfiguredSecondaryDisplays();

    android::crashreport::CrashReporter::Get().SetAnnotation(
            android::crashreport::kAnnotationSessionPhase, "RUNNING_GENERAL");
}

void AvdExtendedUniverse::OnPreSave() {
    quickboot_metrics_.op_start_time = absl::Now();
}

absl::Status AvdExtendedUniverse::OnSave(archive::IWriter& writer) const {
    auto do_save = [&]() -> absl::Status {
        OnSaveProps(writer);
        OnSavePhysicalState(writer);

        if (auto s = GetMultiDisplay().Save(writer); !s.ok()) {
            LOG(WARNING) << "Failed to save multidisplay state: " << s;
            return absl::UnknownError("-1");
        }
        return absl::OkStatus();
    };
    absl::Status s = do_save();
    UpdateSnapshotsCrashAnnotation("save", s.ok(), std::nullopt);
    if (!IsGenericSnapshotInProgress()) {
        metrics::ReportQuickbootSave(*metrics_reporter, props_->snapshot_name,
                                     /*success=*/s.ok(), quickboot_metrics_);
    }
    return s;
}

void AvdExtendedUniverse::OnSaveProps(archive::IWriter& writer) const {
    const auto& p = Props();
    const std::string_view platform = ::goldfish::version::GetPlatformString();
    const std::string_view full_version = ::goldfish::version::GetEmulatorFullVersion();
    const std::string_view version = ::goldfish::version::GetEmulatorVersion();
    const std::string_view build_id = ::goldfish::version::GetEmulatorBuildId();
    std::string vk_icd = GetCurrentVkIcd();
    LOG(INFO) << "Saving AvdProperties: "
              << "avd_abi=" << p.avd_abi << ", "
              << "avd_api=" << p.avd_api << ", "
              << "build_sdk=" << p.build_sdk << ", "
              << "build_id=" << p.build_id << ", "
              << "build_flavor=" << p.build_flavor << ", "
              << "emulator_full_version=" << full_version << ", "
              << "emulator_version=" << version << ", "
              << "emulator_build_id=" << build_id << ", "
              << "emulator_platform=" << platform << ", "
              << "emulator_vk_icd=" << vk_icd;

    writer << p.avd_abi;
    writer << p.avd_api;
    writer << p.build_sdk;
    writer << p.build_id;
    writer << p.build_flavor;
    writer << full_version;
    writer << version;
    writer << build_id;
    writer << platform;
    writer << vk_icd;

    SaveHwConfigProps(writer, p.hw_config);
}

void AvdExtendedUniverse::OnSavePhysicalState(archive::IWriter& writer) const {
    writer << battery_ << guest_status_ << location_ << sensors_physical_model_;
}

void AvdExtendedUniverse::OnPreLoad() {
    snapshot_loaded_ = false;
    quickboot_metrics_.op_start_time = absl::Now();
}

absl::Status AvdExtendedUniverse::OnLoad(archive::IReader& reader) {
    // Note: Hooking into AvdExtendedUniverse's VMState callbacks only measures the duration of the
    // avd_info device's VMState section rather than the full snapshot load/save duration (RAM,
    // block devices, and all QEMU devices), and does not observe failures that occur before QEMU
    // reaches the avd_info section.
    // TODO: Move to a more comprehensive solution that orchestrates or hooks full quickboot
    // snapshot load/save operations.
    bool config_mismatch = false;
    auto do_load = [&]() -> absl::Status {
        if (absl::Status s = OnLoadProps(reader); !s.ok()) {
            config_mismatch = absl::IsFailedPrecondition(s);
            return s;
        }
        if (absl::Status s = OnLoadPhysicalState(reader); !s.ok()) {
            return s;
        }
        if (absl::Status s = GetMultiDisplay().Load(reader); !s.ok()) {
            LOG(WARNING) << "Failed to load multidisplay state: " << s;
            return s;
        }
        return absl::OkStatus();
    };
    absl::Status s = do_load();
    if (!s.ok()) {
        UpdateSnapshotsCrashAnnotation("load", /*last_op_ok=*/false, config_mismatch);
    }
    if (!s.ok() && !IsGenericSnapshotInProgress()) {
        if (config_mismatch) {
            metrics::ReportQuickbootLoad(
                    *metrics_reporter, props_->snapshot_name, /*success=*/false, quickboot_metrics_,
                    android_studio::EMULATOR_SNAPSHOT_FAILURE_REASON_CONFIG_MISMATCH_AVD);
        } else {
            metrics::ReportQuickbootLoad(*metrics_reporter, props_->snapshot_name,
                                         /*success=*/false, quickboot_metrics_);
        }
    }
    return s;
}

absl::Status AvdExtendedUniverse::OnLoadProps(archive::IReader& reader) {
    const auto& p = Props();
    bool ok = true;
    bool stream_ok = true;

    auto check_int32 = [&](const char* name, int32_t val) {
        if (!stream_ok) return;
        int32_t loaded = 0;
        if (const absl::Status s = ReadValue(reader, loaded); s.ok()) {
            if (loaded != val) {
                LOG(WARNING) << "Property mismatch: " << name << " (loaded: " << loaded
                             << ", expected: " << val << ")";
                ok = false;
            }
        } else {
            LOG(WARNING) << "Could not load the '" << name << "' property: " << s;
            ok = false;
            stream_ok = false;
        }
    };
    auto check_str = [&](const char* name, std::string_view val) {
        if (!stream_ok) return;
        std::string loaded;
        if (const absl::Status s = ReadValue(reader, loaded); s.ok()) {
            if (loaded != val) {
                LOG(WARNING) << "Property mismatch: " << name << " (loaded: " << loaded
                             << ", expected: " << val << ")";
                ok = false;
            }
        } else {
            LOG(WARNING) << "Could not load the '" << name << "' property: " << s;
            ok = false;
            stream_ok = false;
        }
    };

    const std::string_view platform = ::goldfish::version::GetPlatformString();
    check_str("avd_abi", p.avd_abi);
    check_int32("avd_api", p.avd_api);
    check_str("build_sdk", p.build_sdk);
    check_str("build_id", p.build_id);
    check_str("build_flavor", p.build_flavor);
    check_str("emulator_full_version", ::goldfish::version::GetEmulatorFullVersion());
    check_str("emulator_version", ::goldfish::version::GetEmulatorVersion());
    check_str("emulator_build_id", ::goldfish::version::GetEmulatorBuildId());
    check_str("emulator_platform", platform);

    if (stream_ok) {
        std::string current_vk_icd = GetCurrentVkIcd();
        std::string loaded_vk_icd;
        if (const absl::Status s = ReadValue(reader, loaded_vk_icd); s.ok()) {
            if (loaded_vk_icd != current_vk_icd) {
                LOG(WARNING) << "Property mismatch: emulator_vk_icd (loaded: " << loaded_vk_icd
                             << ", expected: " << current_vk_icd << ")";
                ok = false;
            }
        } else {
            LOG(WARNING) << "Could not load the 'emulator_vk_icd' property: " << s;
            ok = false;
            stream_ok = false;
        }
    }

    if (stream_ok) {
        if (const absl::Status s = VerifyHwConfigProps(reader, p.hw_config); !s.ok()) {
            ok = false;
            stream_ok = !absl::IsDataLoss(s);
        }
    }

    if (!stream_ok) {
        return absl::DataLossError("Failed to read AVD properties from snapshot stream");
    }
    if (!ok) {
        return absl::FailedPreconditionError("AVD configuration mismatch in snapshot");
    }
    return absl::OkStatus();
}

absl::Status AvdExtendedUniverse::OnLoadPhysicalState(archive::IReader& reader) {
    return ReadValue(reader, battery_, guest_status_, location_, sensors_physical_model_);
}

void AvdExtendedUniverse::SyncGuestTimeToHost() {
    // We use 'cmd alarm set-time <epoch_ms>' because:
    // 1. Android's shell user (UID 2000) holds android.permission.SET_TIME,
    //    allowing it to work on production user/Play Store images without root
    //    (unlike 'date' or 'hwclock' which fail with EPERM).
    // 2. It immediately updates CLOCK_REALTIME without disabling automatic
    //    time detection (autoDetectionEnabled), so subsequent network (NTP)
    //    or telephony (NITZ) updates continue to work seamlessly.
    // 3. It only requires target epoch milliseconds, without needing to coordinate
    //    with guest elapsedRealtime.
    //
    // Why 'cmd time_detector' commands do not work for us:
    // - 'cmd time_detector suggest_manual_time' is ignored when auto-detection is
    //   enabled unless 'cmd time_detector set_auto_detection_enabled false' is run
    //   first, which permanently disables automatic time detection.
    // - 'suggest_manual_time' and 'suggest_external_time' both require coordinating
    //   guest elapsedRealtime with epoch time over ADB.
    // - External time suggestions ('suggest_external_time') are often lower priority
    //   than network/telephony or disabled by default in device configuration.
    //
    // The time is taken right before each attempt, so retries while adbd comes
    // back after the snapshot load do not set a stale time.
    adb_shell_->RunDeferred(
            std::vector<adb::AdbShellRunner::CommandFn>{[]() {
                return absl::StrCat("cmd alarm set-time ", absl::ToUnixMillis(absl::Now()));
            }},
            adb::AdbShellRunner::kBootRetry, "",
            [serial = ResolveAdbSerialNumber(*props_)](const absl::Status& s) {
                if (s.ok()) {
                    LOG(INFO) << "Updated guest system time via ADB after snapshot restore.";
                } else if (absl::IsUnauthenticated(s)) {
                    LOG(WARNING) << "Aborting guest time sync for emulator-" << serial
                                 << ": ADB authentication mismatch (device is unauthorized).";
                } else {
                    LOG(WARNING) << "Failed to update guest system time via ADB after snapshot "
                                    "restore: "
                                 << s;
                }
            });
}

void AvdExtendedUniverse::StartGuestMultiDisplayService() {
    const std::optional<std::string> cmd = GuestMultiDisplayStartCommand(Props());
    if (!cmd.has_value()) {
        return;
    }
    // The receiver only starts the service if it is not running yet, so
    // repeating this after a snapshot load is harmless. ADB only reports that
    // adbd accepted the command, not the broadcast's result.
    adb_shell_->Run({*cmd}, adb::AdbShellRunner::kBootRetry, "", [](const absl::Status& s) {
        if (s.ok()) {
            LOG(INFO) << "Requested the guest MultiDisplayService start via ADB.";
        } else {
            LOG(WARNING) << "Failed to request the guest MultiDisplayService start "
                            "via ADB; display mode switches and virtual displays "
                            "will not reach the guest: "
                         << s;
        }
    });
}

void AvdExtendedUniverse::EnableDeviceSkinOverlay() {
    const std::string& overlay = Props().device_skin_overlay;
    if (overlay.empty()) {
        return;
    }
    const bool valid = std::all_of(overlay.begin(), overlay.end(), [](unsigned char c) {
        return absl::ascii_isalnum(c) || c == '_';
    });
    if (!valid) {
        LOG(WARNING) << "Ignoring invalid device_skin_overlay '" << overlay
                     << "': expected only ASCII letters, digits, and underscores.";
        return;
    }
    // Mirrors classic QEMU's miscPipeSetAndroidOverlay(): discover installed
    // `com.*.<overlay>` RRO packages in the guest and enable each exclusively
    // for both the current user and user 0.
    const std::string cmd = absl::StrCat(
            "cmd overlay list | while read -r line; do "
            "pkg=${line##* }; "
            "case \"$pkg\" in com.*.",
            overlay,
            ") cmd overlay enable-exclusive --user current --category \"$pkg\"; "
            "cmd overlay enable-exclusive --user 0 --category \"$pkg\";; "
            "esac; done");
    adb_shell_->Run({cmd}, adb::AdbShellRunner::kBootRetry, "device_skin_overlay",
                    [overlay](const absl::Status& s) {
                        if (s.ok()) {
                            LOG(INFO) << "Requested device skin overlay '" << overlay
                                      << "' via ADB.";
                        } else if (!absl::IsCancelled(s)) {
                            LOG(WARNING) << "Failed to enable device skin overlay '" << overlay
                                         << "' via ADB; device cutouts and display features from "
                                            "RRO overlays may be unavailable in the guest: "
                                         << s;
                        }
                    });
}

void AvdExtendedUniverse::PublishFoldableDisplayFeatures() {
    const absl::StatusOr<std::optional<std::string>> features =
            sensors::FormatFoldableDisplayFeatures(Props().hw_config);
    if (!features.ok()) {
        LOG(WARNING) << "Failed to format foldable display_features from AVD config: "
                     << features.status();
        return;
    }
    if (!features->has_value()) {
        return;
    }
    const std::string& value = **features;
    const std::string cmd = absl::StrCat("settings put global display_features '", value, "'");
    adb_shell_->Run({cmd}, adb::AdbShellRunner::kBootRetry, "display_features",
                    [value](const absl::Status& s) {
                        if (s.ok()) {
                            LOG(INFO) << "Published foldable display_features='" << value
                                      << "' via ADB.";
                        } else if (!absl::IsCancelled(s)) {
                            LOG(WARNING) << "Failed to publish foldable display_features='" << value
                                         << "' via ADB; FoldingFeature will be unavailable in the "
                                            "guest: "
                                         << s;
                        }
                    });
}

void AvdExtendedUniverse::UpdateSnapshotsCrashAnnotation(
        std::string_view last_op, std::optional<bool> last_op_ok,
        std::optional<bool> config_mismatch) const {
    android::crashreport::CrashReporter::Get().SetAnnotation(
            android::crashreport::kAnnotationSnapshots,
            android::crashreport::FormatSnapshotsForCrashAnnotation({
                .enabled = props_->snapshots_enabled,
                .snapshot_version = props_->snapshot_version,
                .last_op = last_op,
                .last_op_ok = last_op_ok,
                .config_mismatch = config_mismatch,
            }));
}

absl::Status AvdExtendedUniverse::OnPostLoad() {
    snapshot_loaded_ = true;
    guest_status_.OnPostLoad();
    UpdateSnapshotsCrashAnnotation("load", /*last_op_ok=*/true, std::nullopt);

    if (props_->snapshot_update_time) {
        SyncGuestTimeToHost();
    }

    if (!IsGenericSnapshotInProgress()) {
        metrics::ReportQuickbootLoad(*metrics_reporter, props_->snapshot_name, /*success=*/true,
                                     quickboot_metrics_);
    }

    return absl::OkStatus();
}

void AvdExtendedUniverse::Reset() {
    GetMultiDisplay().Reset();
}

}  // namespace goldfish::avd
