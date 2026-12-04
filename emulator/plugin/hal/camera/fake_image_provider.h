/* Copyright 2026 The Android Open Source Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 * http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

#include "android/camera/camera_image_provider_api.h"
#include "image_format.h"

namespace goldfish::devices::camera {

/**
 * @brief Configurable fake `CameraImageProviderVtbl` implementation for camera client unit tests.
 */
struct FakeImageProvider {
    const char* GetId() const { return "fake_camera_provider"; }

    int Start(const CameraImageProviderStreamConfig* const streams, const unsigned count) {
        ++start_calls;
        if (fail_next_start) {
            return -1;
        }
        active_streams.assign(streams, streams + count);
        return 0;
    }

    int Capture(const CameraImageProviderCaptureOpts& opts,
                const CameraImageProviderStreamCaptureSink sink, void* const sink_opaque,
                const CameraImageProviderStreamCaptureInfo* const scis, const unsigned scin) {
        ++capture_calls;
        last_opts = opts;
        last_captured_stream_ids.clear();
        for (unsigned i = 0; i < scin; ++i) {
            last_captured_stream_ids.push_back(scis[i].cfg->id);
        }
        if (fail_next_capture) {
            return -1;
        }

        for (unsigned step = 0; step < scin; ++step) {
            const unsigned i = reverse_capture_order ? (scin - 1U - step) : step;
            const CameraImageProviderStreamConfig& cfg = *scis[i].cfg;
            if (skip_stream_id.has_value() && cfg.id == *skip_stream_id) {
                continue;
            }
            const auto it = std::find_if(
                    active_streams.begin(), active_streams.end(),
                    [&cfg](const CameraImageProviderStreamConfig& s) { return s.id == cfg.id; });
            if (it == active_streams.end()) {
                continue;
            }

            if (send_null_buffer) {
                const int err = sink(sink_opaque, &scis[i], nullptr, 0U);
                if (err != 0) {
                    return err;
                }
                continue;
            }

            if (cfg.id == 0 && custom_video_payload.has_value()) {
                const int err = sink(sink_opaque, &scis[i], custom_video_payload->data(),
                                     custom_video_payload->size());
                if (err != 0) {
                    return err;
                }
                continue;
            }
            if (cfg.id == 1 && custom_preview_payload.has_value()) {
                const int err = sink(sink_opaque, &scis[i], custom_preview_payload->data(),
                                     custom_preview_payload->size());
                if (err != 0) {
                    return err;
                }
                continue;
            }
            if (custom_payload.has_value()) {
                const int err =
                        sink(sink_opaque, &scis[i], custom_payload->data(), custom_payload->size());
                if (err != 0) {
                    return err;
                }
                continue;
            }

            const size_t w = cfg.size.width;
            const size_t h = cfg.size.height;
            std::vector<uint8_t> buf;
            if (static_cast<imaging::ImageFormat>(cfg.format) == imaging::ImageFormat::kRgba8888) {
                buf.resize(w * h * 4U);
                for (size_t idx = 0; idx < buf.size(); ++idx) {
                    buf[idx] = static_cast<uint8_t>((idx + 17U) & 0xFFU);
                }
            } else {
                // Packed I420 (or NV12): w * h * 3 / 2.
                const size_t y_size = w * h;
                const size_t chroma_size = (w / 2U) * (h / 2U);
                buf.resize(y_size + 2U * chroma_size);
                for (size_t idx = 0; idx < y_size; ++idx) {
                    buf[idx] = static_cast<uint8_t>(0x10U + (idx % 200U));
                }
                for (size_t idx = 0; idx < chroma_size; ++idx) {
                    buf[y_size + idx] = static_cast<uint8_t>(0x80U + (idx % 60U));
                    buf[y_size + chroma_size + idx] = static_cast<uint8_t>(0xC0U + (idx % 50U));
                }
            }
            if (short_buffer_bytes > 0U && buf.size() > short_buffer_bytes) {
                buf.resize(short_buffer_bytes);
            }
            const int err = sink(sink_opaque, &scis[i], buf.data(), buf.size());
            if (err != 0) {
                return err;
            }
        }
        return 0;
    }

    void Stop() {
        ++stop_calls;
        active_streams.clear();
    }

    void Destroy() { ++dctor_calls; }

    static const CameraImageProviderVtbl* Vtbl() {
        static const CameraImageProviderVtbl kVtbl = {
            .getId =
                    [](const void* const that) {
                        return static_cast<const FakeImageProvider*>(that)->GetId();
                    },
            .start =
                    [](void* const that, const CameraImageProviderStreamConfig* const s,
                       const unsigned n) {
                        return static_cast<FakeImageProvider*>(that)->Start(s, n);
                    },
            .capture =
                    [](void* const that, const CameraImageProviderCaptureOpts* const opts,
                       const CameraImageProviderStreamCaptureSink sink, void* const sink_opaque,
                       const CameraImageProviderStreamCaptureInfo* const sci, const unsigned scin) {
                        return static_cast<FakeImageProvider*>(that)->Capture(
                                *opts, sink, sink_opaque, sci, scin);
                    },
            .stop = [](void* const that) { static_cast<FakeImageProvider*>(that)->Stop(); },
            .dctor = [](void* const that) { static_cast<FakeImageProvider*>(that)->Destroy(); },
        };
        return &kVtbl;
    }

    std::vector<CameraImageProviderStreamConfig> active_streams;  ///< Configured streams.
    std::vector<int32_t> last_captured_stream_ids;  ///< Stream IDs passed to last `Capture`.
    CameraImageProviderCaptureOpts last_opts = {};  ///< Capture options passed to last `Capture`.
    std::optional<std::vector<uint8_t>> custom_payload;        ///< Override payload for any stream.
    std::optional<std::vector<uint8_t>> custom_video_payload;  ///< Override payload for stream 0.
    std::optional<std::vector<uint8_t>> custom_preview_payload;  ///< Override payload for stream 1.
    std::optional<int32_t> skip_stream_id;  ///< Stream ID to omit from sink delivery.
    size_t short_buffer_bytes = 0;          ///< Truncate generated buffers when non-zero.
    int start_calls = 0;                    ///< Number of `Start` invocations.
    int capture_calls = 0;                  ///< Number of `Capture` invocations.
    int stop_calls = 0;                     ///< Number of `Stop` invocations.
    int dctor_calls = 0;                    ///< Number of `Destroy` invocations.
    bool fail_next_start = false;           ///< Return -1 from `Start` when true.
    bool fail_next_capture = false;         ///< Return -1 from `Capture` when true.
    bool send_null_buffer = false;          ///< Deliver `(nullptr, 0)` to sink when true.
    bool reverse_capture_order = false;     ///< Deliver streams in reverse order when true.
};

}  // namespace goldfish::devices::camera
