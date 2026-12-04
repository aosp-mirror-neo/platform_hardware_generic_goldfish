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

#include "goldfish/legacy/logcat_pipe_plug.h"

#include <cstdint>
#include <filesystem>
#include <ios>
#include <memory>
#include <ostream>
#include <string>
#include <string_view>
#include <utility>

#include "absl/log/check.h"
#include "absl/log/log.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_format.h"
#include "absl/synchronization/mutex.h"

#include "goldfish/archive/reader.h"
#include "goldfish/archive/writer.h"
#include "goldfish/async/event_loop.h"
#include "goldfish/devices/connector_registry.h"
#include "goldfish/file/file.h"

namespace goldfish::legacy {
namespace {

constexpr uint32_t kSnapshotVersion = 1U;

}  // namespace

LogcatPipeSink::LogcatPipeSink() = default;

LogcatPipeSink::LogcatPipeSink(std::filesystem::path output_path)
        : output_path_(std::move(output_path)) {}

LogcatPipeSink::LogcatPipeSink(std::unique_ptr<std::ostream> stream) : stream_(std::move(stream)) {}

LogcatPipeSink::~LogcatPipeSink() {
    Flush();
}

bool LogcatPipeSink::EnsureOpenLocked() {
    if (stream_ != nullptr) {
        return true;
    }
    if (output_path_.empty() || open_failed_ || write_failed_) {
        return false;
    }

    absl::StatusOr<std::unique_ptr<std::ostream>> opened =
            android::base::file::open_append(output_path_, /*binary=*/true);
    if (!opened.ok()) {
        open_failed_ = true;
        LOG(WARNING) << "LogcatPipeSink: " << opened.status()
                     << ". Ensure the parent directory exists and is writable; "
                        "discarding subsequent logcat output.";
        return false;
    }

    stream_ = *std::move(opened);
    return true;
}

void LogcatPipeSink::Write(std::string_view data) {
    if (data.empty()) {
        return;
    }

    absl::MutexLock lock(mu_);
    bytes_received_ += data.size();
    if (!EnsureOpenLocked()) {
        return;
    }

    stream_->write(data.data(), static_cast<std::streamsize>(data.size()));
    stream_->flush();
    if (!*stream_) {
        write_failed_ = true;
        stream_.reset();
        if (!output_path_.empty()) {
            LOG(WARNING) << "LogcatPipeSink: failed to write " << data.size()
                         << " bytes to logcat output file '" << output_path_.string()
                         << "'. Check available disk space and file permissions; "
                            "discarding subsequent logcat output.";
        } else {
            LOG(WARNING) << "LogcatPipeSink: failed to write " << data.size()
                         << " bytes to logcat output stream; "
                            "discarding subsequent logcat output.";
        }
        return;
    }

    bytes_written_ += data.size();
}

void LogcatPipeSink::Flush() {
    absl::MutexLock lock(mu_);
    if (stream_ != nullptr) {
        stream_->flush();
    }
}

uint64_t LogcatPipeSink::BytesReceived() const {
    absl::MutexLock lock(mu_);
    return bytes_received_;
}

uint64_t LogcatPipeSink::BytesWritten() const {
    absl::MutexLock lock(mu_);
    return bytes_written_;
}

LogcatPipePlug::LogcatPipePlug(std::shared_ptr<LogcatPipeSink> sink) : sink_(std::move(sink)) {}

void LogcatPipePlug::OnConnect() {
    VLOG(1) << "LogcatPipePlug connected: " << *this;
}

void LogcatPipePlug::OnReceive(std::string_view data) {
    if (sink_ != nullptr && !data.empty()) {
        sink_->Write(data);
    }
}

void LogcatPipePlug::OnClose() {
    VLOG(1) << "LogcatPipePlug closed: " << *this;
    if (sink_ != nullptr) {
        sink_->Flush();
    }
}

bool LogcatPipePlug::SaveToSnapshot(archive::IWriter& writer) const {
    if (sink_ != nullptr) {
        sink_->Flush();
    }
    writer << kSnapshotVersion;
    return true;
}

bool LogcatPipePlug::LoadFromSnapshot(archive::IReader& reader) {
    uint32_t version = 0;
    const absl::Status status = archive::ReadValue(reader, version);
    if (!status.ok()) {
        LOG(WARNING) << "LogcatPipePlug: failed to read snapshot version from snapshot stream: "
                     << status.message() << "; closing restored logcat pipe.";
        return false;
    }
    if (version != kSnapshotVersion) {
        LOG(WARNING) << "LogcatPipePlug: unsupported snapshot version " << version << " (expected "
                     << kSnapshotVersion << "); closing restored logcat pipe.";
        return false;
    }
    return true;
}

void LogcatPipePlug::OnRestore() {
    VLOG(1) << "LogcatPipePlug restored from snapshot: " << *this;
}

void LogcatPipePlug::AbslStringifyImpl(absl::FormatSink& s) const {
    if (sink_ == nullptr || sink_->OutputPath().empty()) {
        absl::Format(&s, "[LogcatPipePlug discard]");
    } else {
        absl::Format(&s, "[LogcatPipePlug output=%s]", sink_->OutputPath().string());
    }
}

void RegisterLogcatPipeService(devices::IConnectorRegistry* registry,
                               std::shared_ptr<LogcatPipeSink> sink, async::EventLoop* client_loop,
                               async::EventLoop* qemu_loop) {
    DCHECK(registry != nullptr);
    DCHECK(sink != nullptr);
    DCHECK(client_loop != nullptr);
    DCHECK(qemu_loop != nullptr);

    registry->RegisterHalDevice(std::string(LogcatPipePlug::kServiceName), client_loop, qemu_loop,
                                [sink = std::move(sink)](std::string_view /*args*/)
                                        -> std::shared_ptr<devices::HalPlug> {
                                    return std::make_shared<LogcatPipePlug>(sink);
                                });
}

}  // namespace goldfish::legacy
