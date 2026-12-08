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

#include <cstdint>
#include <filesystem>
#include <memory>
#include <ostream>
#include <string_view>
#include <utility>

#include "absl/base/thread_annotations.h"
#include "absl/strings/str_format.h"
#include "absl/synchronization/mutex.h"

#include "goldfish/archive/reader.h"
#include "goldfish/archive/writer.h"
#include "goldfish/async/event_loop.h"
#include "goldfish/devices/connector_registry.h"
#include "goldfish/devices/internal/hal_plug.h"

namespace goldfish::legacy {

/**
 * @brief Thread-safe sink for guest logcat bytes received over `pipe:logcat`.
 *
 * Legacy Android guests (API 24-30) run `/system/bin/logcat -Q` configured with
 * `androidboot.consolepipe=qemu_pipe,pipe:logcat` and stream raw logcat lines
 * over the `pipe:logcat` goldfish pipe. A single `LogcatPipeSink` instance is
 * shared across all `LogcatPipePlug` connections (including reconnects and
 * snapshot restores) so sequential sessions append cleanly to the same host
 * output file (`-logcat-output <path>`).
 *
 * When constructed with an empty path (or null stream), incoming bytes are
 * discarded without opening any file. When a file path is provided, the file is
 * opened lazily in binary append mode on the first non-empty `Write()` call; if
 * opening or writing fails, a warning is logged once and subsequent writes are
 * discarded cleanly.
 */
class LogcatPipeSink final {
  public:
    /** @brief Constructs a discard sink that drops all incoming logcat bytes. */
    LogcatPipeSink();

    /**
     * @brief Constructs a file-backed sink that appends logcat bytes to @p output_path.
     *
     * Passing an empty path produces a discard sink that opens no file.
     *
     * @param output_path Host destination path from `-logcat-output`, or empty to discard.
     */
    explicit LogcatPipeSink(std::filesystem::path output_path);

    /**
     * @brief Constructs a sink writing into a caller-owned output stream.
     *
     * Passing nullptr produces a discard sink.
     *
     * @param stream Pre-opened output stream to write into, or nullptr to discard.
     */
    explicit LogcatPipeSink(std::unique_ptr<std::ostream> stream);

    /** @brief Flushes any buffered output and closes the backing stream. */
    ~LogcatPipeSink();

    LogcatPipeSink(const LogcatPipeSink&) = delete;
    LogcatPipeSink& operator=(const LogcatPipeSink&) = delete;

    /**
     * @brief Appends @p data to the backing file or stream, or discards it.
     *
     * Thread-safe. Empty chunks are ignored without opening the output file.
     * Each non-empty write is flushed immediately so log watchers and crash
     * artifacts observe recent logcat lines without waiting for buffer fill.
     *
     * @param data Raw logcat bytes sent by the guest.
     */
    void Write(std::string_view data) ABSL_LOCKS_EXCLUDED(mu_);

    /**
     * @brief Flushes the backing stream if open.
     *
     * Thread-safe and no-op when discarding or before the first write.
     */
    void Flush() ABSL_LOCKS_EXCLUDED(mu_);

    /**
     * @brief Returns the configured host output file path, or empty when discarding.
     *
     * @return Const reference to the configured output path.
     */
    const std::filesystem::path& OutputPath() const { return output_path_; }

    /**
     * @brief Returns total non-empty bytes delivered to `Write()`, including discarded bytes.
     *
     * @return Cumulative count of bytes received.
     */
    uint64_t BytesReceived() const ABSL_LOCKS_EXCLUDED(mu_);

    /**
     * @brief Returns total bytes successfully written to the backing file or stream.
     *
     * Remains zero in discard mode or after an open error, and stops advancing
     * after a write error.
     *
     * @return Cumulative count of bytes written to the active output.
     */
    uint64_t BytesWritten() const ABSL_LOCKS_EXCLUDED(mu_);

  private:
    bool EnsureOpenLocked() ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);

    const std::filesystem::path output_path_;  ///< Destination path (empty if none).
    mutable absl::Mutex mu_;                   ///< Guards stream and counters.
    std::unique_ptr<std::ostream> stream_ ABSL_GUARDED_BY(mu_);  ///< Active output stream.
    uint64_t bytes_received_ ABSL_GUARDED_BY(mu_) = 0;  ///< Total bytes delivered to Write.
    uint64_t bytes_written_ ABSL_GUARDED_BY(mu_) = 0;   ///< Total bytes written to stream.
    bool open_failed_ ABSL_GUARDED_BY(mu_) = false;     ///< True after an open failure.
    bool write_failed_ ABSL_GUARDED_BY(mu_) = false;    ///< True after a write failure.
};

/**
 * @brief Unidirectional `HalPlug` bridging guest `pipe:logcat` writes to a `LogcatPipeSink`.
 *
 * Implements the legacy `pipe:logcat` service consumed by Android API 24-30
 * `/system/bin/logcat -Q`. Because `goldfish-logcat` is a `oneshot` init
 * service on API 24-30, this plug opts in to `HalPlug` snapshot save/restore
 * so the open pipe survives quickboot snapshot loads without terminating the
 * guest logcat daemon.
 */
class LogcatPipePlug final : public devices::HalPlug {
  public:
    /** @brief Service name registered with `IConnectorRegistry::RegisterHalDevice`. */
    static constexpr std::string_view kServiceName = "logcat";

    /**
     * @brief Constructs a `LogcatPipePlug` forwarding guest bytes into @p sink.
     *
     * @param sink Shared sink receiving logcat bytes (nullptr discards safely).
     */
    explicit LogcatPipePlug(std::shared_ptr<LogcatPipeSink> sink);

    ~LogcatPipePlug() override = default;

    LogcatPipePlug(const LogcatPipePlug&) = delete;
    LogcatPipePlug& operator=(const LogcatPipePlug&) = delete;

    /** @brief Handles connection establishment on the client event loop. */
    void OnConnect() override;

    /**
     * @brief Forwards incoming guest logcat bytes to the shared sink.
     *
     * Safe to invoke before `OnConnect()` per the `HalPlug` contract because
     * `LogcatPipePlug` never writes back to `Socket()`.
     *
     * @param data Raw logcat bytes from the guest.
     */
    void OnReceive(std::string_view data) override;

    /** @brief Flushes the shared sink when the guest closes the pipe. */
    void OnClose() override;

    /**
     * @brief Opts in to snapshot save/restore so `oneshot` guest `logcat -Q` survives `loadvm`.
     *
     * @return Always true.
     */
    bool SupportsSnapshot() const override { return true; }

    /**
     * @brief Flushes the shared sink and writes the plug snapshot version tag.
     *
     * @param writer Destination snapshot archive writer.
     * @return Always true.
     */
    bool SaveToSnapshot(archive::IWriter& writer) const override;

    /**
     * @brief Validates the plug snapshot version tag during snapshot restore.
     *
     * @param reader Source snapshot archive reader.
     * @return True when the version tag is valid; false to close the restored pipe.
     */
    bool LoadFromSnapshot(archive::IReader& reader) override;

    /** @brief Completes snapshot restore on the client event loop. */
    void OnRestore() override;

  protected:
    /**
     * @brief Formats a diagnostic description for `absl::StrFormat` and logging.
     *
     * @param s Format sink receiving the diagnostic string.
     */
    void AbslStringifyImpl(absl::FormatSink& s) const override;

  private:
    std::shared_ptr<LogcatPipeSink> sink_;  ///< Shared destination sink across connections.
};

/**
 * @brief Registers the legacy `pipe:logcat` HAL service with @p registry.
 *
 * Guest processes opening `/dev/qemu_pipe` with handshake `"pipe:logcat"` are
 * routed to a new `LogcatPipePlug` sharing @p sink.
 *
 * @param registry Non-null connector registry that routes `"pipe:logcat"` connections.
 * @param sink Non-null shared sink receiving logcat bytes from all connections.
 * @param client_loop Non-null event loop on which `LogcatPipePlug` callbacks run.
 * @param qemu_loop Non-null QEMU event loop used for `HalPlug` marshalling.
 */
void RegisterLogcatPipeService(devices::IConnectorRegistry* registry,
                               std::shared_ptr<LogcatPipeSink> sink, async::EventLoop* client_loop,
                               async::EventLoop* qemu_loop);

/**
 * @brief Convenience reference overload of `RegisterLogcatPipeService`.
 *
 * @param registry Connector registry that routes `"pipe:logcat"` connections.
 * @param sink Non-null shared sink receiving logcat bytes from all connections.
 * @param client_loop Non-null event loop on which `LogcatPipePlug` callbacks run.
 * @param qemu_loop Non-null QEMU event loop used for `HalPlug` marshalling.
 */
inline void RegisterLogcatPipeService(devices::IConnectorRegistry& registry,
                                      std::shared_ptr<LogcatPipeSink> sink,
                                      async::EventLoop* client_loop, async::EventLoop* qemu_loop) {
    RegisterLogcatPipeService(&registry, std::move(sink), client_loop, qemu_loop);
}

}  // namespace goldfish::legacy
