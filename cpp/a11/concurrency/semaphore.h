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
 * @brief Fair (FIFO), cancellation- and deadline-aware counting semaphore.
 *
 * Supports non-blocking `TryAcquire()`, zero-allocation cooperative blocking
 * `Acquire()` (honoring `thread::OnCancel()`, `CancellationToken`, and
 * deadlines with per-waiter wakeup and zero thundering herd), and stackless
 * `AcquireAsync()` returning `Future<SharedPermit>` without spawning a fiber.
 */

#ifndef A11_CONCURRENCY_SEMAPHORE_H_
#define A11_CONCURRENCY_SEMAPHORE_H_

#include <cstddef>
#include <memory>
#include <optional>
#include <utility>

#include <absl/base/nullability.h>
#include <absl/base/thread_annotations.h>
#include <absl/status/statusor.h>
#include <absl/time/time.h>

#include "a11/concurrency/cancellation.h"
#include "a11/concurrency/future.h"
#include "thread/boost_primitives.h"

namespace a11 {

/**
 * @brief Fair (FIFO), cancellation- and deadline-aware counting semaphore.
 *
 * Deliberately NOT annotated `ABSL_LOCKABLE`: a counting semaphore with
 * capacity > 1 allows concurrent holders and does not guarantee mutual
 * exclusion.
 *
 * Callers must ensure that all live `Permit` and `SharedPermit` handles (and
 * any active `Acquire()` calls) finish before the `Semaphore` is destroyed.
 */
class Semaphore final {
 public:
  explicit Semaphore(size_t capacity);
  ~Semaphore();

  Semaphore(const Semaphore&) = delete;
  Semaphore& operator=(const Semaphore&) = delete;

  /**
   * @brief Move-only RAII permit returned by `TryAcquire()`, `Acquire()`, and
   *   `SharedPermit::Take()`.
   *
   * Zero heap allocation. Releases its permits back to the owning `Semaphore`
   * on destruction or explicit `Release()`.
   */
  class [[nodiscard]] Permit final {
   public:
    Permit() noexcept = default;

    Permit(Permit&& other) noexcept
        : sem_(std::exchange(other.sem_, nullptr)),
          count_(std::exchange(other.count_, 0)) {}

    Permit& operator=(Permit&& other) noexcept {
      if (this != &other) {
        Release();
        sem_ = std::exchange(other.sem_, nullptr);
        count_ = std::exchange(other.count_, 0);
      }
      return *this;
    }

    Permit(const Permit&) = delete;
    Permit& operator=(const Permit&) = delete;

    ~Permit() { Release(); }

    void Release() noexcept;

    [[nodiscard]] bool held() const noexcept { return sem_ != nullptr; }

    [[nodiscard]] size_t count() const noexcept { return count_; }

    explicit operator bool() const noexcept { return held(); }

   private:
    friend class Semaphore;

    Permit(Semaphore* absl_nonnull sem, size_t count) noexcept
        : sem_(sem), count_(count) {}

    Semaphore* absl_nullable sem_ = nullptr;
    size_t count_ = 0;
  };

  /**
   * @brief Copyable RAII permit handle returned by `AcquireAsync()`.
   *
   * Because `a11::Future<T>` is a shared multi-observer future that copies its
   * value on `Await()` and passes `const absl::StatusOr<T>&` to `OnReady()`,
   * `SharedPermit` wraps atomically claimable ownership of the acquired
   * permits:
   * - `Take()` atomically transfers ownership into a move-only `Permit` (safe
   *   from `const absl::StatusOr<SharedPermit>&` inside `Future::OnReady()`
   *   without waiting for the `Future` to be destroyed).
   * - `Release()` releases the permits immediately even if copies remain.
   * - Destroying the last copy (e.g., dropping the `Future` without calling
   *   `Take()`) automatically releases the permits with zero leak.
   */
  class [[nodiscard]] SharedPermit final {
   public:
    SharedPermit() noexcept = default;
    SharedPermit(const SharedPermit&) noexcept = default;
    SharedPermit& operator=(const SharedPermit&) noexcept = default;
    SharedPermit(SharedPermit&&) noexcept = default;
    SharedPermit& operator=(SharedPermit&&) noexcept = default;
    ~SharedPermit() = default;

    /// Atomically claims ownership into a move-only RAII `Permit`. Returns an
    /// empty `Permit` if already taken, released, or zero-count.
    [[nodiscard]] Permit Take() const noexcept;

    /// Releases the permits immediately even if another copy still exists.
    void Release() const noexcept;

    [[nodiscard]] bool held() const noexcept;
    [[nodiscard]] size_t count() const noexcept;

    explicit operator bool() const noexcept { return held(); }

   private:
    friend class Semaphore;
    struct State;

    explicit SharedPermit(std::shared_ptr<State> state) noexcept;

    std::shared_ptr<State> state_;
  };

  /**
   * @brief Non-blocking fair acquire.
   *
   * Succeeds immediately with an empty `Permit` when @p count == 0. Otherwise
   * succeeds only when no earlier waiters are queued and `Available() >= count`
   * (strict FIFO fairness; never barges ahead of parked waiters).
   */
  [[nodiscard]] std::optional<Permit> TryAcquire(size_t count = 1)
      ABSL_LOCKS_EXCLUDED(mu_);

  /**
   * @brief Cooperative blocking fair acquire.
   *
   * Fails with `InvalidArgumentError` if @p count > `Capacity()`. Succeeds
   * immediately with an empty `Permit` if @p count == 0. When contended, parks
   * cooperatively on a stack-allocated per-waiter `CondVar` (zero heap
   * allocation, zero thundering herd), honoring `thread::OnCancel()`,
   * @p cancel (preserving its status reason), and @p deadline.
   */
  absl::StatusOr<Permit> Acquire(absl::Time deadline = absl::InfiniteFuture(),
                                 CancellationToken cancel = {},
                                 size_t count = 1) ABSL_LOCKS_EXCLUDED(mu_);

  /**
   * @brief Stackless asynchronous fair acquire (zero fibers spawned).
   *
   * Fails immediately with `InvalidArgumentError` if @p count > `Capacity()`.
   * Returns a `ReadyFuture` immediately without allocating a waiter node when
   * @p count == 0 or when no earlier waiters are queued and permits are
   * immediately available. Calling `Future::Cancel()` while queued unlinks the
   * waiter, pumps any smaller waiters unblocked behind it, and completes the
   * `Future` with `CancelledError`.
   */
  [[nodiscard]] Future<SharedPermit> AcquireAsync(size_t count = 1)
      ABSL_LOCKS_EXCLUDED(mu_);

  [[nodiscard]] size_t Capacity() const noexcept { return capacity_; }

  [[nodiscard]] size_t Available() const noexcept ABSL_LOCKS_EXCLUDED(mu_);

 private:
  struct Waiter;

  void Release(size_t count) noexcept ABSL_LOCKS_EXCLUDED(mu_);

  void PushBackLocked(Waiter* absl_nonnull waiter) noexcept
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);

  void UnlinkLocked(Waiter* absl_nonnull waiter) noexcept
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);

  // Grants permits FIFO from the head of the waiter queue while
  // `head_->count <= available_`. Signals granted sync waiters under `mu_`
  // (their stack CondVars are guaranteed alive until they re-acquire `mu_`),
  // and returns an intrusive FIFO list of granted async waiters to be settled
  // outside `mu_`.
  std::shared_ptr<Waiter> PumpWaitersLocked() noexcept
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);

  void SettleGrantedAsync(std::shared_ptr<Waiter> head) noexcept
      ABSL_LOCKS_EXCLUDED(mu_);

  void CancelAsyncWaiter(const std::weak_ptr<Waiter>& weak_waiter)
      ABSL_LOCKS_EXCLUDED(mu_);

  const size_t capacity_;
  mutable thread::Mutex mu_;
  size_t available_ ABSL_GUARDED_BY(mu_);
  Waiter* absl_nullable head_ ABSL_GUARDED_BY(mu_) = nullptr;
  Waiter* absl_nullable tail_ ABSL_GUARDED_BY(mu_) = nullptr;
};

}  // namespace a11

#endif  // A11_CONCURRENCY_SEMAPHORE_H_
