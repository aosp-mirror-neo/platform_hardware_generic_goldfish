// Copyright (C) 2019 The Android Open Source Project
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
#include "android/control/interceptor/idle_interceptor.h"

#include "absl/log/log.h"
#include "absl/time/time.h"

#include "android/process/terminate_self.h"
#include "goldfish/async/event_loop.h"

namespace android::control::interceptor {

using goldfish::async::EventLoop;
using grpc::experimental::Interceptor;
using grpc::experimental::InterceptorBatchMethods;
using grpc::experimental::ServerRpcInfo;

IdleInterceptor::IdleInterceptor(IdleInterceptorFactory& factory) : factory_(factory) {}

IdleInterceptor::~IdleInterceptor() {
    factory_.OnRpcFinished();
}

void IdleInterceptor::Intercept(InterceptorBatchMethods* methods) {
    methods->Proceed();
}

IdleInterceptorFactory::IdleInterceptorFactory(std::chrono::seconds timeout, EventLoop* event_loop,
                                               absl::Clock& clock)
        : timeout_(absl::FromChrono(timeout))
        , clock_(clock)
        , termination_deadline_(clock_.TimeNow() + timeout_) {
    timeout_checker_ = event_loop->ScheduleRepeating(
            [this]() {
                CheckIdleTimeout();
                return true;
            },
            timeout_, timeout_);
}

Interceptor* IdleInterceptorFactory::CreateServerInterceptor(ServerRpcInfo* /* info */) {
    absl::MutexLock lock(mutex_);
    ++active_requests_;
    shutdown_attempt_ = 0;
    return new IdleInterceptor(*this);
}

void IdleInterceptorFactory::OnRpcFinished() {
    absl::MutexLock lock(mutex_);
    termination_deadline_ = clock_.TimeNow() + timeout_;
    --active_requests_;
}

bool IdleInterceptorFactory::CheckIdleTimeout() {
    absl::MutexLock lock(mutex_);
    if (active_requests_ > 0) {
        shutdown_attempt_ = 0;
        return true;
    }
    const absl::Time now = clock_.TimeNow();
    if (now < termination_deadline_) {
        shutdown_attempt_ = 0;
        return true;
    }

    LOG(WARNING) << "gRPC idle timeout (" << timeout_ << ") exceeded (" << now
                 << " >= " << termination_deadline_ << "); shutting down.";
    if (shutdown_attempt_++ == 0) {
        LOG(WARNING) << "Trying nicely is not yet implemented..";
    } else {
        LOG(INFO) << "Terminating the emulator.";
        android::base::TerminateCurrentProcessImmediate(android::base::kExitCodeTerminatedByRpc);
    }

    return true;
}

}  // namespace android::control::interceptor
