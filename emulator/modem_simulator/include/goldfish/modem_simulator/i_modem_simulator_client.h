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

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/functional/any_invocable.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"

namespace goldfish::modem_simulator {

struct IModemSimulatorClient {
    static constexpr int32_t kMinAsuRssi = 0;
    static constexpr int32_t kMaxAsuRssi = 31;
    static constexpr int32_t kUnknownAsuRssi = 99;

    enum class SignalStrength : uint8_t {
        NONE_OR_UNKNOWN = 0,
        POOR,
        MODERATE,
        GOOD,
        GREAT,
    };

    static constexpr SignalStrength RssiToSignalStrength(const int32_t rssi) {
        if (rssi <= 0 || rssi > kMaxAsuRssi) {
            return SignalStrength::NONE_OR_UNKNOWN;
        }
        if (rssi <= 7) {
            return SignalStrength::POOR;
        }
        if (rssi <= 12) {
            return SignalStrength::MODERATE;
        }
        if (rssi <= 17) {
            return SignalStrength::GOOD;
        }
        return SignalStrength::GREAT;
    }

    struct CellIdentity {
        std::optional<std::string> operatorLong;
        std::optional<std::string> operatorShort;

        bool operator==(const CellIdentity&) const = default;
    };

    enum class CellStandard : uint8_t {
        UNKNOWN = 0,
        GSM = 1,
        HSCSD = 2,
        GPRS = 3,
        EDGE = 4,
        UMTS = 5,
        HSDPA = 6,
        LTE = 7,
        FULL = 8,
        NR_5G = 9,
    };

    enum class CellStatus : uint8_t {
        UNKNOWN = 0,
        HOME = 1,
        ROAMING = 2,
        SEARCHING = 3,
        DENIED = 4,
        UNREGISTERED = 5,
    };

    enum class MeterStatus : uint8_t {
        UNKNOWN = 0,
        METERED = 1,
        TEMPORARILY_NOT_METERED = 2,
    };

    enum class SimStatus : uint8_t {
        UNKNOWN = 0,
        NOT_PRESENT = 1,
        PRESENT = 2,
    };

    enum class CallStatus : uint8_t {
        OK = 0,
        NUMBER_NOT_FOUND = 1,
        EXCEED_MAX_NUM = 2,
        RADIO_OFF = 3,
    };

    enum class CallState : uint8_t {
        UNSPECIFIED = 0,
        ACTIVE = 1,
        HELD = 2,
        DIALING = 3,
        ALERTING = 4,
        INCOMING = 5,
        WAITING = 6,
    };

    enum class CallDirection : uint8_t {
        UNSPECIFIED = 0,
        OUTBOUND = 1,
        INBOUND = 2,
    };

    struct CellInfo {
        CellIdentity identity;
        CellStandard standard = CellStandard::UNKNOWN;
        CellStatus voiceStatus = CellStatus::UNKNOWN;
        CellStatus dataStatus = CellStatus::UNKNOWN;
        std::optional<SignalStrength> signalStrength;
        std::optional<int32_t> rssi;
        MeterStatus meterStatus = MeterStatus::UNKNOWN;
        SimStatus simStatus = SimStatus::UNKNOWN;

        void MergeFrom(const CellInfo& update) {
            if (update.identity.operatorLong.has_value()) {
                identity.operatorLong = update.identity.operatorLong;
            }
            if (update.identity.operatorShort.has_value()) {
                identity.operatorShort = update.identity.operatorShort;
            }
            if (update.standard != CellStandard::UNKNOWN) {
                standard = update.standard;
            }
            if (update.voiceStatus != CellStatus::UNKNOWN) {
                voiceStatus = update.voiceStatus;
            }
            if (update.dataStatus != CellStatus::UNKNOWN) {
                dataStatus = update.dataStatus;
            }
            if (update.signalStrength.has_value()) {
                signalStrength = update.signalStrength;
                rssi = update.rssi;
            } else if (update.rssi.has_value()) {
                signalStrength = RssiToSignalStrength(*update.rssi);
                rssi = update.rssi;
            }
            if (update.meterStatus != MeterStatus::UNKNOWN) {
                meterStatus = update.meterStatus;
            }
            if (update.simStatus != SimStatus::UNKNOWN) {
                simStatus = update.simStatus;
            }
        }

        bool operator==(const CellInfo&) const = default;
    };

    struct Call {
        std::string number;
        CallDirection direction = CallDirection::UNSPECIFIED;
        CallState state = CallState::UNSPECIFIED;

        bool operator==(const Call&) const = default;
    };

    /**
     * @brief Completion callback of `ListCallsAsync()`.
     *
     * Receives the active calls, or the error that prevented listing them.
     */
    using ListCallsCallback = absl::AnyInvocable<void(absl::StatusOr<std::vector<Call>>) &&>;

    virtual ~IModemSimulatorClient() = default;

    virtual absl::StatusOr<CellInfo> SetCellInfo(const CellInfo&) = 0;
    virtual absl::StatusOr<CellInfo> GetCellInfo() = 0;
    virtual absl::StatusOr<Call> CreateCall(const Call&) = 0;
    virtual absl::StatusOr<Call> UpdateCall(const Call&) = 0;
    virtual absl::Status DeleteCall(const Call&) = 0;
    virtual absl::StatusOr<std::vector<Call>> ListCalls() = 0;

    /**
     * @brief Lists the active calls and passes them to `callback`.
     *
     * An implementation whose backend can be slow returns without waiting for it and invokes
     * `callback` later. The default implementation calls `ListCalls()` and invokes `callback`
     * before it returns.
     *
     * Every implementation honors this contract. `ModemServiceImpl` relies on it, because its
     * destructor waits for `callback`:
     * - `callback` is invoked exactly once on every path, including errors and cancellation by
     *   `CancelPendingCalls()`. It is never dropped.
     * - `callback` runs either on the calling thread before this method returns, or on another
     *   thread (for example a gRPC callback thread), possibly before this method returns. Do not
     *   assume that it runs on the caller's event loop, and do not call this method while holding
     *   a lock that `callback` acquires.
     * - The implementation holds none of its own locks while it invokes `callback`, so
     *   `callback` may call other methods of this client. It must not destroy the client.
     *
     * @param callback Invoked exactly once with the active calls or an error.
     */
    virtual void ListCallsAsync(ListCallsCallback callback) {
        std::move(callback)(ListCalls());
    }

    /**
     * @brief Cancels asynchronous calls so that the owner of this client can shut down.
     *
     * Every `ListCallsAsync()` that is still pending completes promptly instead of waiting for
     * the backend, with `absl::StatusCode::kCancelled` unless it already has a result or another
     * error to report. Each `callback` is still invoked exactly once, possibly before this
     * method returns, so do not call it while holding a lock that a pending `callback` acquires.
     *
     * Cancellation is permanent. Do not expect results from a `ListCallsAsync()` issued
     * afterwards: an implementation may complete it with `absl::StatusCode::kCancelled` without
     * contacting the backend. The synchronous methods are not affected.
     *
     * Thread-safe, and safe to call more than once. Does not wait for callbacks that run on
     * other threads.
     *
     * The default implementation does nothing, which is correct for an implementation whose
     * `ListCallsAsync()` invokes `callback` before it returns: it never has a pending call.
     */
    virtual void CancelPendingCalls() {}
    virtual absl::Status ReceiveSmsUtf8(std::string_view sender, std::string_view message) = 0;
    virtual absl::Status ReceiveSmsEncoded(std::vector<uint8_t> binary) = 0;
    virtual absl::Status UpdateClock() = 0;
};

}  // namespace goldfish::modem_simulator
