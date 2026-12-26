// Copyright 2026 The A11 Authors
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include "a11/concurrency/wait_group.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <utility>
#include <vector>

#include <absl/log/check.h>
#include <absl/status/status.h>
#include <absl/time/time.h>

#include "a11/concurrency/future.h"
#include "thread/boost_primitives.h"

namespace a11 {

WaitGroup::WaitGroup(size_t initial) noexcept : count_(initial) {}

WaitGroup::~WaitGroup() {
  std::vector<SharedPromise<Unit>> leftover;
  {
    // Synchronize with any in-flight Done() finishing cv_.SignalAll() and
    // unlocking mu_ before WaitGroup's members are destroyed.
    const thread::MutexLock lock(&mu_);
    DCHECK_EQ(count_.load(std::memory_order_relaxed), 0U)
        << "WaitGroup destroyed with non-zero active count.";
    leftover.swap(async_waiters_);
  }
  for (const SharedPromise<Unit>& waiter : leftover) {
    waiter.Abandon(
        absl::CancelledError("WaitGroup destroyed before reaching zero"));
  }
}

void WaitGroup::Add(size_t delta) noexcept {
  if (delta == 0) {
    return;
  }
  const thread::MutexLock lock(&mu_);
  const size_t current = count_.load(std::memory_order_relaxed);
  CHECK_LE(delta, std::numeric_limits<size_t>::max() - current)
      << "WaitGroup::Add(" << delta << ") overflows count " << current;
  count_.store(current + delta, std::memory_order_release);
}

void WaitGroup::Done(size_t delta) noexcept {
  if (delta == 0) {
    return;
  }
  std::vector<SharedPromise<Unit>> waiters;
  {
    const thread::MutexLock lock(&mu_);
    const size_t current = count_.load(std::memory_order_relaxed);
    CHECK_GE(current, delta)
        << "WaitGroup::Done(" << delta << ") underflows count " << current;
    const size_t next = current - delta;
    count_.store(next, std::memory_order_release);
    if (next == 0) {
      ++generation_;
      waiters.swap(async_waiters_);
      cv_.SignalAll();
    }
  }
  for (const SharedPromise<Unit>& waiter : waiters) {
    waiter.SetValue(Unit{}).IgnoreError();
  }
}

WaitGroup::Guard WaitGroup::Enter() noexcept {
  Add(1);
  return Guard(this);
}

bool WaitGroup::Wait(absl::Time deadline) const {
  if (count_.load(std::memory_order_acquire) == 0) {
    return true;
  }
  const thread::MutexLock lock(&mu_);
  if (count_.load(std::memory_order_relaxed) == 0) {
    return true;
  }
  const uint64_t start_generation = generation_;
  while (count_.load(std::memory_order_relaxed) != 0 &&
         generation_ == start_generation) {
    if (cv_.WaitWithDeadline(&mu_, deadline) &&
        count_.load(std::memory_order_relaxed) != 0 &&
        generation_ == start_generation) {
      return false;
    }
  }
  return true;
}

Task WaitGroup::WaitAsync() {
  if (count_.load(std::memory_order_acquire) == 0) {
    return ReadyTask();
  }
  const thread::MutexLock lock(&mu_);
  if (count_.load(std::memory_order_relaxed) == 0) {
    return ReadyTask();
  }
  SharedPromise<Unit> promise;
  Task task = promise.future();
  async_waiters_.push_back(std::move(promise));
  return task;
}

}  // namespace a11
