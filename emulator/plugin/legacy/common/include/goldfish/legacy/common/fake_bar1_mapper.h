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

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <thread>
#include <utility>
#include <vector>

#include "absl/base/thread_annotations.h"
#include "absl/container/flat_hash_map.h"
#include "absl/synchronization/mutex.h"

#include "goldfish/legacy/common/i_bar1_mapper.h"

namespace goldfish::legacy {

class FakeBar1State {
  public:
    struct Mapping {
        void* hva = nullptr;
        uint64_t size = 0;
    };

    absl::flat_hash_map<uint64_t, Mapping> mappings;
    std::vector<IBar1Mapper::OnRetiredCallback> deferred_retire_cbs;
    uint64_t bar1_size = 1ULL << 30;  // 1 GiB
    uint64_t host_page_size = 4096ULL;
    uint64_t guest_phys_base = 0x100000000ULL;
    bool defer_rcu = false;
    absl::Mutex bql_mu;
    std::atomic<std::thread::id> bql_owner{std::thread::id{}};

    bool IsBqlLockedByCurrentThread() const {
        return bql_owner.load(std::memory_order_acquire) == std::this_thread::get_id();
    }

    void RunUnderBql(const std::function<void()>& fn) ABSL_NO_THREAD_SAFETY_ANALYSIS {
        const std::thread::id self = std::this_thread::get_id();
        const bool need_bql = (bql_owner.load(std::memory_order_acquire) != self);
        if (need_bql) {
            bql_mu.Lock();
            bql_owner.store(self, std::memory_order_release);
        }
        fn();
        if (need_bql) {
            bql_owner.store(std::thread::id{}, std::memory_order_release);
            bql_mu.Unlock();
        }
    }

    void RunWithoutBql(const std::function<void()>& fn) ABSL_NO_THREAD_SAFETY_ANALYSIS {
        const std::thread::id self = std::this_thread::get_id();
        const bool unlock_bql = (bql_owner.load(std::memory_order_acquire) == self);
        if (unlock_bql) {
            bql_owner.store(std::thread::id{}, std::memory_order_release);
            bql_mu.Unlock();
        }
        fn();
        if (unlock_bql) {
            bql_mu.Lock();
            bql_owner.store(self, std::memory_order_release);
        }
    }

    void FlushRcu() {
        std::vector<IBar1Mapper::OnRetiredCallback> cbs;
        cbs.swap(deferred_retire_cbs);
        for (auto& cb : cbs) {
            if (cb) {
                cb();
            }
        }
    }
};

class FakeBar1Mapper : public IBar1Mapper {
  public:
    using BqlCallback = std::function<void()>;

    explicit FakeBar1Mapper(std::shared_ptr<FakeBar1State> state) : state_(std::move(state)) {}

    uint64_t Size() const override { return state_->bar1_size; }
    uint64_t HostPageSize() const override { return state_->host_page_size; }
    uint64_t GuestPhysBase() const override { return state_->guest_phys_base; }

    bool Map(uint64_t offset, void* host_ptr, uint64_t size) override {
        const uint64_t host_page = state_->host_page_size;
        if (host_ptr == nullptr || size == 0ULL || host_page == 0ULL ||
            (offset % host_page) != 0ULL || (size % host_page) != 0ULL ||
            (reinterpret_cast<uintptr_t>(host_ptr) % static_cast<uintptr_t>(host_page)) != 0U ||
            offset > state_->bar1_size || size > state_->bar1_size - offset) {
            return false;
        }
        // The real mapper refuses a sub-region that overlaps a live one.
        for (const auto& [off, m] : state_->mappings) {
            if (offset < off + m.size && off < offset + size) {
                return false;
            }
        }
        state_->mappings[offset] = FakeBar1State::Mapping{.hva = host_ptr, .size = size};
        return true;
    }

    void Unmap(uint64_t offset) override { state_->mappings.erase(offset); }

    void UnmapAndRetire(uint64_t offset, OnRetiredCallback on_retired) override {
        state_->mappings.erase(offset);
        if (on_retired) {
            if (state_->defer_rcu) {
                state_->deferred_retire_cbs.push_back(std::move(on_retired));
            } else {
                on_retired();
            }
        }
    }

    void RunUnderBql(const BqlCallback& fn) override { state_->RunUnderBql(fn); }

    void RunWithoutBql(const BqlCallback& fn) override { state_->RunWithoutBql(fn); }

  private:
    const std::shared_ptr<FakeBar1State> state_;
};

}  // namespace goldfish::legacy
