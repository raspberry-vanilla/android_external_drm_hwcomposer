/*
 * Copyright (C) 2026 The Android Open Source Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#pragma once

#include <android-base/thread_annotations.h>

#include <condition_variable>
#include <functional>
#include <mutex>
#include <shared_mutex>
#include <thread>
#include <utility>
#include <vector>

namespace android::drm_hwcomposer::internal {

// Wraps the reference to a resource together with a lock that shares the
// same scope.
// Note: This class should serve as the base class of other helpers, e.g., see
//       SharedScopeLockedResource & UniqueScopeLockedResource below, and is not
//       intended to be used directly.
template <class Lock, class T>
class ScopeLockedResourceRef {
 public:
  ScopeLockedResourceRef(T& data, Lock&& lock)
      : data_(data), lock_(std::move(lock)) {
  }
  ~ScopeLockedResourceRef() = default;

  ScopeLockedResourceRef() = delete;
  ScopeLockedResourceRef(const ScopeLockedResourceRef&) = delete;
  ScopeLockedResourceRef(ScopeLockedResourceRef&&) = delete;
  ScopeLockedResourceRef& operator=(const ScopeLockedResourceRef&) = delete;
  ScopeLockedResourceRef& operator=(ScopeLockedResourceRef&&) = delete;

  T& Get() const& {
    return data_;
  }
  void Get() const&& = delete;

 private:
  T& data_;
  Lock lock_;
};

}  // namespace android::drm_hwcomposer::internal

namespace android::drm_hwcomposer {

// Partial specializations for read/write locks of std::shared_mutex.
template <class T>
using SharedScopeLockedResource = internal::ScopeLockedResourceRef<
    std::shared_lock<std::shared_mutex>, const T>;

template <class T>
using UniqueScopeLockedResource = internal::ScopeLockedResourceRef<
    std::unique_lock<std::shared_mutex>, T>;

// A std::scoped_lock-like helper class to lock a shared mutex for read-only
// accesses, annotated for Clang's thread safety analysis.
template <class Mutex>
class SCOPED_CAPABILITY AnnotatedSharedScopedLock {
 public:
  explicit AnnotatedSharedScopedLock(Mutex& m) ACQUIRE_SHARED(m) : lock_(m) {
  }

  // Clang thread safety analysis requires a non-trivial destructor.
  // NOLINTNEXTLINE(modernize-use-equals-default)
  ~AnnotatedSharedScopedLock() RELEASE() {
  }

 private:
  std::shared_lock<Mutex> lock_;
};

/* clang-format-19 misparses SCOPED_CAPABILITY, ACQUIRE_SHARED, and RELEASE on
 * empty inline methods and mangles the class declarations. Turned off
 * specifically for SharedScopedLockAssertion and UniqueScopedLockAssertion.
 */
// clang-format off

// A variant of ScopedLockAssertion that takes a std::shared_mutex and annotates
// a read-only lock.
class SCOPED_CAPABILITY SharedScopedLockAssertion {
 public:
  explicit SharedScopedLockAssertion(std::shared_mutex& mutex)
      ACQUIRE_SHARED(mutex) {
  }

  // Clang thread safety analysis requires a non-trivial destructor.
  // NOLINTNEXTLINE(modernize-use-equals-default)
  ~SharedScopedLockAssertion() RELEASE() {
  }
};

// A variant of ScopedLockAssertion that takes a std::shared_mutex and annotates
// a write lock.
class SCOPED_CAPABILITY UniqueScopedLockAssertion {
 public:
  explicit UniqueScopedLockAssertion(std::shared_mutex& mutex) ACQUIRE(mutex) {
  }

  // Clang thread safety analysis requires a non-trivial destructor.
  // NOLINTNEXTLINE(modernize-use-equals-default)
  ~UniqueScopedLockAssertion() RELEASE() {
  }
};

// clang-format on

// Creates a dedicated thread for running tasks queued via Add(). Upon
// destruction, all unexecuted tasks in the queue are dropped.
class ThreadedTaskQueue {
 public:
  using Task = std::function<void(void)>;

  ThreadedTaskQueue() : thread_(Run, std::ref(*this)) {
  }
  ~ThreadedTaskQueue() {
    {
      std::scoped_lock lock(mutex_);
      stop_ = true;
    }
    cv_.notify_one();
    thread_.join();
  }
  ThreadedTaskQueue(const ThreadedTaskQueue&) = delete;
  ThreadedTaskQueue(ThreadedTaskQueue&&) = delete;
  ThreadedTaskQueue& operator=(const ThreadedTaskQueue&) = delete;
  ThreadedTaskQueue& operator=(ThreadedTaskQueue&&) = delete;

  void Add(Task task) {
    {
      std::scoped_lock lock(mutex_);
      tasks_.push_back(std::move(task));
    }
    cv_.notify_one();
  }

  static void Run(ThreadedTaskQueue& queue) {
    while (true) {
      std::vector<Task> tasks;
      {
        std::unique_lock lock(queue.mutex_);
        ::android::base::ScopedLockAssertion lock_assertion(queue.mutex_);

        queue.cv_.wait(lock, [&queue] {
          ::android::base::ScopedLockAssertion lock_assertion(queue.mutex_);
          return !queue.tasks_.empty() || queue.stop_;
        });

        if (queue.stop_) {
          return;
        }
        if (!queue.tasks_.empty()) {
          std::swap(tasks, queue.tasks_);
        }
      }
      for (const auto& task : tasks) {
        task();
      }
    }
  }

 private:
  std::condition_variable cv_;
  std::mutex mutex_;
  bool stop_ GUARDED_BY(mutex_) = false;
  std::vector<Task> tasks_ GUARDED_BY(mutex_);

  // Must be declared last so all members above are initialized before the
  // worker thread starts running.
  std::thread thread_;
};

}  // namespace android::drm_hwcomposer
