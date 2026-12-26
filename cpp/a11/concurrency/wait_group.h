/*
 * Copyright 2026 The A11 Authors
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

/**
 * @file
 * @brief Reference-counted quiescence barrier with stackless async waiting.
 *
 * WaitGroup unifies Go's `sync.WaitGroup`, C++20's `std::latch`, RAII scope
 * tracking (`Enter()`), and stackless async quiescence (`WaitAsync()`).
 */

#ifndef A11_CONCURRENCY_WAIT_GROUP_H_
#define A11_CONCURRENCY_WAIT_GROUP_H_

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

#include <absl/base/nullability.h>
#include <absl/base/thread_annotations.h>
#include <absl/time/time.h>

#include "a11/concurrency/future.h"
#include "thread/boost_primitives.h"

namespace a11 {

/**
 * @brief Reference-counted quiescence barrier for fibers and OS threads.
 *
 * Tracks in-flight operations via `Add()`/`Done()` or RAII `Enter()` guards.
 * Waiters can block uninterruptibly with `Wait()` (safe in destructors and
 * cleanups) or observe quiescence without spawning a fiber via `WaitAsync()`.
 *
 * Reusable across `0 -> >0 -> 0` cycles. Must reach `Count() == 0` before
 * destruction.
 */
class WaitGroup final {
 public:
  explicit WaitGroup(size_t initial = 0) noexcept;
  ~WaitGroup();

  WaitGroup(const WaitGroup&) = delete;
  WaitGroup& operator=(const WaitGroup&) = delete;
  WaitGroup(WaitGroup&&) = delete;
  WaitGroup& operator=(WaitGroup&&) = delete;

  /**
   * @brief Move-only RAII guard representing one unit of active count.
   *
   * Obtained from `WaitGroup::Enter()`. Calls `Done(1)` automatically on
   * destruction unless moved from or explicitly released via `Release()`.
   */
  class [[nodiscard]] Guard final {
   public:
    Guard() noexcept = default;

    Guard(Guard&& other) noexcept : wg_(std::exchange(other.wg_, nullptr)) {}

    Guard& operator=(Guard&& other) noexcept {
      if (this != &other) {
        Release();
        wg_ = std::exchange(other.wg_, nullptr);
      }
      return *this;
    }

    Guard(const Guard&) = delete;
    Guard& operator=(const Guard&) = delete;

    ~Guard() { Release(); }

    /// Releases this guard idempotently, decrementing the WaitGroup by 1.
    void Release() noexcept {
      if (WaitGroup* const wg = std::exchange(wg_, nullptr); wg != nullptr) {
        wg->Done();
      }
    }

    [[nodiscard]] bool held() const noexcept { return wg_ != nullptr; }

    explicit operator bool() const noexcept { return held(); }

   private:
    friend class WaitGroup;

    explicit Guard(WaitGroup* absl_nonnull wg) noexcept : wg_(wg) {}

    WaitGroup* absl_nullable wg_ = nullptr;
  };

  /// Adds @p delta to the active count. A @p delta of 0 is a no-op.
  void Add(size_t delta = 1) noexcept ABSL_LOCKS_EXCLUDED(mu_);

  /// Subtracts @p delta from the active count. CHECKs that `Count() >= delta`.
  /// When the count reaches 0, wakes all `Wait()` callers and resolves all
  /// pending `WaitAsync()` tasks outside the internal mutex.
  void Done(size_t delta = 1) noexcept ABSL_LOCKS_EXCLUDED(mu_);

  /// Increments the active count by 1 and returns an RAII `Guard` that calls
  /// `Done(1)` on destruction or `Release()`.
  [[nodiscard]] Guard Enter() noexcept ABSL_LOCKS_EXCLUDED(mu_);

  /// Lock-free snapshot of the current active count.
  [[nodiscard]] size_t Count() const noexcept {
    return count_.load(std::memory_order_acquire);
  }

  /// Uninterruptibly waits until `Count()` reaches 0 (or @p deadline expires),
  /// ignoring `thread::OnCancel()` of the calling fiber. Safe for destructors
  /// and cleanup paths. Returns `true` if quiescence was observed, or `false`
  /// if @p deadline expired first.
  bool Wait(absl::Time deadline = absl::InfiniteFuture()) const
      ABSL_LOCKS_EXCLUDED(mu_);

  /// Stackless async wait that resolves when `Count()` reaches 0. Returns
  /// `ReadyTask()` immediately if `Count() == 0`; otherwise appends a
  /// `SharedPromise<Unit>` without spawning any waiter fiber.
  [[nodiscard]] Task WaitAsync() ABSL_LOCKS_EXCLUDED(mu_);

 private:
  std::atomic<size_t> count_{0};
  mutable thread::Mutex mu_;
  mutable thread::CondVar cv_;
  uint64_t generation_ ABSL_GUARDED_BY(mu_) = 0;
  std::vector<SharedPromise<Unit>> async_waiters_ ABSL_GUARDED_BY(mu_);
};

}  // namespace a11

#endif  // A11_CONCURRENCY_WAIT_GROUP_H_
