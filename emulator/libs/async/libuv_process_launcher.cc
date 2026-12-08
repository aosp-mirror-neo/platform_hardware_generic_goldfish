// Copyright (C) 2025 The Android Open Source Project
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
// http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS);
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include "goldfish/async/libuv_process_launcher.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <optional>
#include <ostream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#ifdef __APPLE__
#include <mach/mach.h>
#include <mach/task.h>
#endif

#include "absl/cleanup/cleanup.h"
#ifdef _WIN32
#include "absl/container/flat_hash_set.h"
#endif
#include "absl/functional/any_invocable.h"
#include "absl/log/check.h"
#include "absl/log/log.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#ifdef _WIN32
#include "absl/strings/ascii.h"
#endif
#include "absl/strings/str_cat.h"
#include "absl/time/time.h"

#include "android/base/fd_util.h"
#include "goldfish/async/event_loop.h"
#include "goldfish/async/launch_config.h"
#include "goldfish/async/libuv_event_loop.h"
#include "goldfish/async/process_launcher.h"
#include "goldfish/async/uv_to_absl.h"
#include "uv.h"

namespace goldfish::async {
namespace {

constexpr absl::Duration kPipeDrainTimeout = absl::Milliseconds(200);
using PipeSink = absl::AnyInvocable<void(std::string_view)>;

template <typename HandleT>
uv_handle_t* AsUvHandle(HandleT* handle) {
    return reinterpret_cast<uv_handle_t*>(handle);
}

template <typename HandleT>
struct UvHandleDeleter {
    void operator()(HandleT* handle) const {
        handle->data = nullptr;
        uv_handle_t* uv_handle = AsUvHandle(handle);
        if (uv_handle_get_loop(uv_handle) == nullptr || uv_is_closing(uv_handle)) {
            delete handle;
            return;
        }
        uv_close(uv_handle, [](uv_handle_t* h) { delete reinterpret_cast<HandleT*>(h); });
    }
};

PipeSink MakePipeSink(std::ostream& default_os, const std::filesystem::path& file_path,
                      const LaunchConfig::OutputCallback& output_cb) {
    if (!file_path.empty()) {
        return [file = std::ofstream(file_path, std::ios::binary | std::ios::app)](
                       std::string_view chunk) mutable {
            file.write(chunk.data(), static_cast<std::streamsize>(chunk.size()));
            file.flush();
        };
    }
    if (output_cb) {
        return output_cb;
    }
    return [&default_os](std::string_view chunk) {
        default_os.write(chunk.data(), static_cast<std::streamsize>(chunk.size()));
        default_os.flush();
    };
}

class UvManagedProcess : public ManagedProcess {
  public:
    UvManagedProcess(LibuvEventLoop& event_loop, ProcessLauncher::ExitCallback exit_cb)
            : event_loop_(event_loop), exit_cb_(std::move(exit_cb)), handle_(new uv_process_t{}) {
        handle_->data = this;
    }

    // Reverse member destruction order cancels `drain_timer_`, stops/closes
    // `pipes_`, and then closes `handle_` (safe even after `event_loop_` has
    // shut down and been destroyed).
    ~UvManagedProcess() override = default;

    UvManagedProcess(const UvManagedProcess&) = delete;
    UvManagedProcess& operator=(const UvManagedProcess&) = delete;
    UvManagedProcess(UvManagedProcess&&) = delete;
    UvManagedProcess& operator=(UvManagedProcess&&) = delete;

    int GetPid() const override { return handle_->pid; }

    void Kill(int signum) override {
        DCHECK(event_loop_.IsOnLoopThread());
        if (!exit_info_.has_value()) {
            uv_process_kill(handle_.get(), signum);
        }
    }

    uv_stream_t* AddPipe(PipeSink sink) {
        auto* uv_loop = static_cast<uv_loop_t*>(event_loop_.GetRawLoop());
        pipes_.push_back(std::make_unique<ChildPipe>(*this, uv_loop, std::move(sink)));
        return pipes_.back()->Stream();
    }

    void StartReadingPipes() {
        std::erase_if(pipes_, [](const auto& pipe) { return !pipe->StartReading(); });
    }

    // Clears libuv's loop-keepalive flag (`UV_HANDLE_REF`) on active handles so
    // a detached daemon (`ForgetProcess()`) does not block `uv_run()` from
    // returning; object lifetimes remain single-owner.
    void DetachFromLoop() const {
        for (const auto& pipe : pipes_) {
            pipe->DetachFromLoop();
        }
        uv_unref(AsUvHandle(handle_.get()));
    }

    void OnExit(int64_t exit_status, int term_signal) {
        if (exit_info_.has_value()) {
            return;
        }
        exit_info_ = ExitInfo{.status = exit_status, .signal = term_signal};
        if (pipes_.empty()) {
            DeliverExit();
            return;
        }
        drain_timer_ = event_loop_.ScheduleDelayed([this] { DeliverExit(); }, kPipeDrainTimeout);
    }

    uv_process_t* Handle() const { return handle_.get(); }

  private:
    class ChildPipe {
      public:
        ChildPipe(UvManagedProcess& owner, uv_loop_t* uv_loop, PipeSink sink)
                : owner_(owner), sink_(std::move(sink)), pipe_(new uv_pipe_t{}) {
            const int err = uv_pipe_init(uv_loop, pipe_.get(), /*ipc=*/0);
            CHECK_EQ(err, 0) << "uv_pipe_init failed: " << uv_strerror(err);
            pipe_->data = this;
        }

        ~ChildPipe() {
            if (!uv_is_closing(AsUvHandle(pipe_.get()))) {
                uv_read_stop(Stream());
            }
        }

        ChildPipe(const ChildPipe&) = delete;
        ChildPipe& operator=(const ChildPipe&) = delete;
        ChildPipe(ChildPipe&&) = delete;
        ChildPipe& operator=(ChildPipe&&) = delete;

        bool StartReading() {
            if (const int err = uv_read_start(Stream(), OnAlloc, OnRead)) {
                LOG(DFATAL) << "uv_read_start failed with: " << uv_strerror(err);
                return false;
            }
            return true;
        }

        void DetachFromLoop() const { uv_unref(AsUvHandle(pipe_.get())); }

        uv_stream_t* Stream() const { return reinterpret_cast<uv_stream_t*>(pipe_.get()); }

      private:
        static constexpr size_t kReadBufferSize = 65535;

        static void OnAlloc(uv_handle_t* handle, size_t /*suggested_size*/, uv_buf_t* buf) {
            auto* child_pipe = static_cast<ChildPipe*>(handle->data);
            if (child_pipe == nullptr) {
                buf->base = nullptr;
                buf->len = 0;
                return;
            }
            buf->base = child_pipe->read_buffer_.data();
            buf->len = child_pipe->read_buffer_.size();
        }

        static void OnRead(uv_stream_t* stream, ssize_t nread, const uv_buf_t* buf) {
            auto* child_pipe = static_cast<ChildPipe*>(stream->data);
            if (child_pipe == nullptr) {
                return;
            }
            if (nread > 0) {
                child_pipe->sink_(std::string_view(buf->base, static_cast<size_t>(nread)));
            } else if (nread < 0) {
                VLOG(1) << "ChildPipe reading finished";
                child_pipe->owner_.OnPipeEof(child_pipe);
            }
        }

        UvManagedProcess& owner_;
        std::array<char, kReadBufferSize> read_buffer_;
        PipeSink sink_;
        const std::unique_ptr<uv_pipe_t, UvHandleDeleter<uv_pipe_t>> pipe_;
    };

    struct ExitInfo {
        int64_t status = 0;
        int signal = 0;
    };

    void OnPipeEof(ChildPipe* pipe) {
        std::erase_if(pipes_, [pipe](const auto& p) { return p.get() == pipe; });
        if (exit_info_.has_value() && pipes_.empty()) {
            DeliverExit();
        }
    }

    void DeliverExit() {
        drain_timer_.reset();
        pipes_.clear();
        if (auto cb = std::move(exit_cb_)) {
            const ExitInfo info = *exit_info_;
            // `cb` may destroy `this`; do not access any members afterwards.
            cb(info.status, info.signal);
        }
    }

    LibuvEventLoop& event_loop_;
    ProcessLauncher::ExitCallback exit_cb_;
    std::optional<ExitInfo> exit_info_;
    const std::unique_ptr<uv_process_t, UvHandleDeleter<uv_process_t>> handle_;
    std::vector<std::unique_ptr<ChildPipe>> pipes_;
    EventLoop::ScopedTimer drain_timer_;
};

void UvInternalExitCb(uv_process_t* req, int64_t exit_status, int term_signal) {
    if (auto* process = static_cast<UvManagedProcess*>(req->data)) {
        process->OnExit(exit_status, term_signal);
    }
}

absl::StatusOr<std::vector<std::string>> BuildProcessEnvironment(const LaunchConfig& config,
                                                                 std::string_view exe) {
    std::vector<std::string> env_strings;
    if (config.environment.empty()) {
        return env_strings;
    }

    if (!config.inherit_environment) {
        env_strings.reserve(config.environment.size());
        for (const auto& [k, v] : config.environment) {
            env_strings.push_back(absl::StrCat(k, "=", v));
        }
        return env_strings;
    }

    uv_env_item_t* env_items = nullptr;
    int env_count = 0;
    if (const int err = uv_os_environ(&env_items, &env_count); err < 0) {
        const absl::Status status = UvErrToAbslStatus(err);
        return absl::Status(
                status.code(),
                absl::StrCat("Failed to read parent process environment before launching '", exe,
                             "': ", status.message(),
                             ". Verify system environment limits and retry."));
    }
    const absl::Cleanup free_env = [env_items, env_count]() {
        uv_os_free_environ(env_items, env_count);
    };

#ifdef _WIN32
    // Windows environment variable names are case-insensitive, so deduplicate
    // inherited entries against overrides using ASCII upper-casing.
    absl::flat_hash_set<std::string> overridden_keys;
    overridden_keys.reserve(config.environment.size());
    for (const auto& [k, v] : config.environment) {
        overridden_keys.insert(absl::AsciiStrToUpper(k));
    }
#endif

    env_strings.reserve(static_cast<size_t>(env_count) + config.environment.size());
    for (int i = 0; i < env_count; ++i) {
        const std::string_view name = env_items[i].name ? env_items[i].name : "";
        if (name.empty()) {
            continue;
        }
        const std::string_view value = env_items[i].value ? env_items[i].value : "";
#ifdef _WIN32
        if (overridden_keys.contains(absl::AsciiStrToUpper(name))) {
            continue;
        }
#else
        if (config.environment.contains(name)) {
            continue;
        }
#endif
        env_strings.push_back(absl::StrCat(name, "=", value));
    }
    for (const auto& [k, v] : config.environment) {
        env_strings.push_back(absl::StrCat(k, "=", v));
    }
    return env_strings;
}

#ifdef __APPLE__
class ScopedDisableExceptionPorts {
  public:
    ScopedDisableExceptionPorts() {
        // Load current state..
        const kern_return_t kr = task_get_exception_ports(mach_task_self(), EXC_MASK_ALL, masks_,
                                                          &count_, ports_, behaviors_, flavors_);
        if (kr == KERN_SUCCESS) {
            // Disable all exception ports, crashpad will not be able to detect if a crash happens
            // after this point.
            if (task_set_exception_ports(mach_task_self(), EXC_MASK_ALL, MACH_PORT_NULL, 0, 0) ==
                KERN_SUCCESS) {
                active_ = true;
            }
        }
    }

    ~ScopedDisableExceptionPorts() {
        if (active_) {
            // Reactivate the ports, crash handling is back!
            for (unsigned int i = 0; i < count_; ++i) {
                task_set_exception_ports(mach_task_self(), masks_[i], ports_[i], behaviors_[i],
                                         flavors_[i]);
            }
        }
    }

  private:
    bool active_ = false;
    static constexpr unsigned int kMaxExceptionPorts = 32;
    mach_msg_type_number_t count_ = kMaxExceptionPorts;
    exception_mask_t masks_[kMaxExceptionPorts];
    mach_port_t ports_[kMaxExceptionPorts];
    exception_behavior_t behaviors_[kMaxExceptionPorts];
    thread_state_flavor_t flavors_[kMaxExceptionPorts];
};
#endif

}  // namespace

UvProcessLauncher::UvProcessLauncher(LibuvEventLoop& event_loop) : event_loop_(event_loop) {}

absl::StatusOr<std::unique_ptr<ManagedProcess>> UvProcessLauncher::Launch(
        const LaunchConfig& config, ExitCallback exit_cb) {
    DCHECK(event_loop_.IsOnLoopThread());
    // Try not to pass any FDs to children.
    // Note that this can race with other threads creating FDs (without CLOEXEC).
    android::base::SetAllFdsCloexec();

    const std::string exe = config.exe_path.string();
    auto env_strings = BuildProcessEnvironment(config, exe);
    if (!env_strings.ok()) {
        return env_strings.status();
    }

    auto managed_process = std::make_unique<UvManagedProcess>(event_loop_, std::move(exit_cb));

    LaunchConfig::StdioMode stdio_mode = config.stdio_mode;
#ifdef _WIN32
    // On Windows, processes in a new process group can't inherit access to the terminal as they are
    // detached.
    if (config.new_process_group && stdio_mode == LaunchConfig::StdioMode::kInherit) {
        stdio_mode = LaunchConfig::StdioMode::kPipe;
    }
#endif

    uv_stdio_container_t stdio[3]{};
    // By default (UV_IGNORE), stdio will be connected to /dev/null.
    switch (stdio_mode) {
        using enum LaunchConfig::StdioMode;
    case kInherit: {
        stdio[0].flags = UV_IGNORE;  // The default.
        stdio[1].flags = UV_INHERIT_FD;
        stdio[1].data.fd = 1;
        stdio[2].flags = UV_INHERIT_FD;
        stdio[2].data.fd = config.redirect_stderr_to_stdout ? 1 : 2;
    } break;
    case kPipe: {
        auto add_pipe = [&](int fd, std::ostream& default_os,
                            const std::filesystem::path& file_path,
                            const LaunchConfig::OutputCallback& cb) {
            stdio[fd].flags = static_cast<uv_stdio_flags>(UV_CREATE_PIPE | UV_WRITABLE_PIPE);
            stdio[fd].data.stream =
                    managed_process->AddPipe(MakePipeSink(default_os, file_path, cb));
        };
        add_pipe(1, std::cout, config.pipe_stdout_path, config.pipe_stdout_callback);
        if (config.redirect_stderr_to_stdout) {
            add_pipe(2, std::cout, config.pipe_stdout_path,
                     config.pipe_stderr_callback ? config.pipe_stderr_callback
                                                 : config.pipe_stdout_callback);
        } else {
            add_pipe(2, std::cerr, config.pipe_stderr_path, config.pipe_stderr_callback);
        }
    } break;
    case kNone:
    default:
        break;
    }

    VLOG(1) << "Launching " << exe;
    // Flush the streams to try to reduce interleaved logs from the different processes.
    std::cout << std::flush;
    std::cerr << std::flush;

    std::vector<char*> args;
    args.reserve(config.args.size() + 2);
    args.push_back(const_cast<char*>(exe.c_str()));
    for (const auto& arg : config.args) {
        args.push_back(const_cast<char*>(arg.c_str()));
    }
    args.push_back(nullptr);

    std::vector<char*> env;
    if (!env_strings->empty()) {
        env.reserve(env_strings->size() + 1);
        for (std::string& entry : *env_strings) {
            env.push_back(entry.data());
        }
        env.push_back(nullptr);
    }

    unsigned int flags = 0;
    if (config.daemon || config.new_process_group) {
        flags |= UV_PROCESS_DETACHED;
    }

    const uv_process_options_t options{
        // const char* cwd;
        .exit_cb = UvInternalExitCb,
        .file = exe.c_str(),
        .args = args.data(),
        .env = env.empty() ? nullptr : env.data(),
        .flags = flags,
        .stdio_count = 3,
        .stdio = stdio,
    };

#ifdef __APPLE__
    // uv_spawn will automatically inherit our exception ports, which means that crashpad
    // will start tracking the child, which can result in some odd corner cases we want
    // to avoid like b/333628462
    // Note: we will not detect crashes until disable_ports leaves the scope.
    const ScopedDisableExceptionPorts disable_ports;
#endif
    if (const int res = uv_spawn(static_cast<uv_loop_t*>(event_loop_.GetRawLoop()),
                                 managed_process->Handle(), &options);
        res < 0) {
        return goldfish::async::UvErrToAbslStatus(res);
    }

    managed_process->StartReadingPipes();
    return managed_process;
}

void UvProcessLauncher::ForgetProcess(const ManagedProcess& process) {
    DCHECK(event_loop_.IsOnLoopThread());
    // Let launcher exit and leave daemon processes running.
    static_cast<const UvManagedProcess&>(process).DetachFromLoop();
}

}  // namespace goldfish::async
