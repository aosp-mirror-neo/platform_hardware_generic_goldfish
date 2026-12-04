// Copyright (C) 2020 The Android Open Source Project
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
#include <grpcpp/grpcpp.h>

#include <chrono>
#include <cstdint>

#include "absl/base/thread_annotations.h"
#include "absl/synchronization/mutex.h"
#include "absl/time/clock_interface.h"
#include "absl/time/time.h"

#include "goldfish/async/event_loop.h"

namespace android::control::interceptor {

class IdleInterceptorFactory;

// An IdleInterceptor can be installed if you wish to terminate the emulator
// when there is no gRPC activity within the given timeout.
class IdleInterceptor : public ::grpc::experimental::Interceptor {
  public:
    explicit IdleInterceptor(IdleInterceptorFactory& factory);
    ~IdleInterceptor() override;
    void Intercept(::grpc::experimental::InterceptorBatchMethods* methods) override;

  private:
    IdleInterceptorFactory& factory_;
};

// The factory class that needs to be registered with the gRPC server/client.
//
// The interceptor schedules a repeating check every timeout seconds to see if
// any gRPC activity took place. After two consecutive idle checks past the
// deadline, the emulator process terminates immediately with
// kExitCodeTerminatedByRpc.
class IdleInterceptorFactory : public ::grpc::experimental::ServerInterceptorFactoryInterface {
  public:
    IdleInterceptorFactory(std::chrono::seconds timeout, ::goldfish::async::EventLoop* event_loop,
                           absl::Clock& clock = absl::Clock::GetRealClock());
    ~IdleInterceptorFactory() override = default;
    ::grpc::experimental::Interceptor* CreateServerInterceptor(
            ::grpc::experimental::ServerRpcInfo* info) override;
    bool CheckIdleTimeout();
    void OnRpcFinished();

  private:
    absl::Duration timeout_;
    absl::Clock& clock_;
    absl::Mutex mutex_;
    int shutdown_attempt_ ABSL_GUARDED_BY(mutex_) = 0;
    absl::Time termination_deadline_ ABSL_GUARDED_BY(mutex_);
    int64_t active_requests_ ABSL_GUARDED_BY(mutex_) = 0;
    ::goldfish::async::EventLoop::ScopedTimer timeout_checker_;
};

}  // namespace android::control::interceptor
