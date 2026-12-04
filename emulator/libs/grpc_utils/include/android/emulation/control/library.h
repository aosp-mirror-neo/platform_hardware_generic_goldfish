// Copyright (C) 2023 The Android Open Source Project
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
#include <chrono>
#include <functional>
#include <memory>
#include <unordered_set>
#include <utility>

#include "absl/base/thread_annotations.h"
#include "absl/functional/function_ref.h"
#include "absl/synchronization/mutex.h"
#include "absl/time/time.h"

namespace android::emulation::control {

/**
 * @brief A library class for managing borrowed objects with thread safety.
 *
 * The `Library` class provides a mechanism for borrowing and returning objects
 * of type `T` while ensuring thread safety using a mutex. Borrowed objects are
 * managed in an `std::unordered_set` to allow for efficient lookup and removal.
 * You can iterate over the objects with the thread safe forEach method.
 *
 * @tparam T The type of objects to be borrowed and managed.
 */
template <typename T>
class Library {
  public:
    /**
     * @brief Borrow an object of type `T` with optional constructor arguments.
     *
     * This method creates a new shared pointer to an object of type `T` and
     * adds it to the library's borrowed objects collection. The shared
     * pointer's custom deleter automatically removes the object from the
     * collection when its reference count reaches 0.
     *
     * You can provide optional constructor arguments for the object of type
     * `T`, and these arguments will be forwarded to the object's constructor.
     *
     * Example usage:
     * ```cpp
     * Library<MyClass> myLibrary;
     * auto ptr = myLibrary.acquire(arg1, arg2, ...);
     * arguments
     * ```
     *
     * @tparam Args Parameter pack for the constructor arguments of type `T`.
     * @param args Constructor arguments for the object of type `T`.
     * @return A shared pointer to the borrowed object.
     */
    template <typename... Args>
    std::shared_ptr<T> Acquire(Args&&... args) ABSL_LOCKS_EXCLUDED(mutex_) {
        return Acquire(std::make_unique<T>(std::forward<Args>(args)...));
    }

    /**
     * @brief Takes ownership of an existing `std::unique_ptr<T>` and tracks it in the library.
     *
     * The returned `std::shared_ptr<T>` registers the object in the borrowed set and
     * automatically removes and deletes it when the last shared reference is released.
     *
     * @param existing Unique pointer to the object to track (returns `nullptr` if null).
     * @return A shared pointer to the tracked object.
     */
    std::shared_ptr<T> Acquire(std::unique_ptr<T> existing) ABSL_LOCKS_EXCLUDED(mutex_) {
        if (!existing) {
            return nullptr;
        }
        std::shared_ptr<T> shared(existing.release(), [this](T* ptr) {
            RemoveBorrowedObject(ptr);
            delete ptr;
        });
        const absl::MutexLock lock(mutex_);
        borrowed_.insert(shared.get());
        return shared;
    }

    /**
     * @brief Apply the function fun to each borrowed object.
     *
     * @param fun The function to apply to each borrowed object's pointer.
     */
    void ForEach(absl::FunctionRef<void(T*)> fun) ABSL_LOCKS_EXCLUDED(mutex_) {
        const absl::MutexLock lock(mutex_);
        for (auto* ptr : borrowed_) {
            fun(ptr);
        }
    }

    // Wait until the library's borrowed objects are all returned, or until a
    // timeout occurs. returns `true` if the library is empty within the
    // timeout, `false` otherwise.
    bool WaitUntilLibraryIsClear(const std::chrono::milliseconds timeout)
            ABSL_LOCKS_EXCLUDED(mutex_) {
        const absl::MutexLock lock(mutex_);
        return mutex_.AwaitWithTimeout(
                absl::Condition(
                        +[](const std::unordered_set<T*>* borrowed) { return borrowed->empty(); },
                        &borrowed_),
                absl::FromChrono(timeout));
    }

  private:
    // Safely removes a borrowed object, called upon destruction of object.
    void RemoveBorrowedObject(T* object) ABSL_LOCKS_EXCLUDED(mutex_) {
        const absl::MutexLock lock(mutex_);
        borrowed_.erase(object);
    }

    std::unordered_set<T*> borrowed_ ABSL_GUARDED_BY(mutex_);
    absl::Mutex mutex_;
};
}  // namespace android::emulation::control
