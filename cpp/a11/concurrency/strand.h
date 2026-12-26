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
 * @brief Minimal stackless FIFO serial executor with static strand-affinity
 *   annotations.
 *
 * Strand serializes posted work strictly one item at a time in FIFO order
 * without dedicating a fiber stack when idle. Marked `ABSL_LOCKABLE` so callers
 * can annotate strand-owned fields with `ABSL_GUARDED_BY(strand_)` and call
 * `strand_.AssertOnStrand()` inside posted callbacks for compile-time and
 * debug-runtime strand-affinity verification.
 */

#ifndef A11_CONCURRENCY_STRAND_H_
#define A11_CONCURRENCY_STRAND_H_

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <utility>

#include <absl/base/nullability.h>
#include <absl/base/thread_annotations.h>
#include <absl/functional/any_invocable.h>
#include <absl/status/status.h>
#include <absl/status/statusor.h>

#include "a11/concurrency/future.h"
#include "a11/exception_guard.h"

namespace a11 {

namespace internal {
struct StrandState;
}  // namespace internal

/**
 * @brief Stackless FIFO serializer guaranteeing at-most-one active turn at a
 *   time with zero fiber stack when idle.
 *
 * By default, turns are dispatched onto `thread::Post`. An optional custom
 * `DispatchFn` allows host loops (such as a UI main thread) to drive turns
 * without baking host-specific policies into `a11/concurrency/`.
 */
class ABSL_LOCKABLE Strand final {
 public:
  using DispatchFn = absl::AnyInvocable<void(absl::AnyInvocable<void() &&>)>;

  explicit Strand(DispatchFn dispatch = nullptr,
                  size_t max_batch_per_turn = 64);
  ~Strand();

  Strand(const Strand&) = delete;
  Strand& operator=(const Strand&) = delete;

  /// Static and debug-runtime proof that the caller is currently executing
  /// inside a turn of this Strand (analogous to `thread::Mutex::AssertHeld()`).
  void AssertOnStrand() const noexcept ABSL_ASSERT_EXCLUSIVE_LOCK();

  /// Queue work to run strictly after all previously posted items.
  /// Rejects immediately if `Close()` or `DrainAsync()` has been called.
  /// Calling `Future::Cancel()` before the item starts prevents `work` from
  /// running and settles the Future with `absl::CancelledError`.
  template <typename T>
  Future<T> Post(absl::AnyInvocable<absl::StatusOr<T>() &&> work);

  /// Queue status-only work to run strictly after all previously posted items.
  Task PostTask(absl::AnyInvocable<absl::Status() &&> work);

  /// Rejects new posts and settles once already-queued items (and any currently
  /// running item) finish. Spawns zero waiter fibers.
  Task DrainAsync();

  /// Rejects new posts and fails all unstarted queued items outside the
  /// internal lock. Idempotent. An `OkStatus()` reason is normalized to
  /// `absl::CancelledError("Strand closed")`.
  void Close(absl::Status reason = absl::CancelledError("Strand closed"));

  [[nodiscard]] bool IsClosed() const noexcept;

 private:
  using QueuedItem =
      absl::AnyInvocable<void(const absl::Status* absl_nullable) &&>;

  static constexpr uint8_t kItemPending = 0;
  static constexpr uint8_t kItemStarted = 1;
  static constexpr uint8_t kItemCancelled = 2;

  absl::Status RejectionStatusIfClosedOrDraining() const;
  absl::Status Enqueue(QueuedItem item);

  std::shared_ptr<internal::StrandState> state_;
};

template <typename T>
Future<T> Strand::Post(absl::AnyInvocable<absl::StatusOr<T>() &&> work) {
  if (work == nullptr) {
    return FailedFuture<T>(absl::InvalidArgumentError(
        "Strand::Post requires a non-null work callable"));
  }
  if (const absl::Status rejected = RejectionStatusIfClosedOrDraining();
      !rejected.ok()) {
    return FailedFuture<T>(rejected);
  }

  SharedPromise<T> promise;
  Future<T> future = promise.future();
  auto item_state = std::make_shared<std::atomic<uint8_t>>(kItemPending);
  promise
      .SetCancellationCallback([promise, item_state]() {
        uint8_t expected = kItemPending;
        if (item_state->compare_exchange_strong(expected, kItemCancelled,
                                                std::memory_order_acq_rel)) {
          promise.SetStatus(absl::CancelledError("Strand task cancelled"))
              .IgnoreError();
        }
      })
      .IgnoreError();

  const absl::Status enqueued = Enqueue(
      [promise, item_state = std::move(item_state), work = std::move(work)](
          const absl::Status* absl_nullable close_reason) mutable {
        if (close_reason != nullptr) {
          work = nullptr;
          uint8_t expected = kItemPending;
          if (item_state->compare_exchange_strong(expected, kItemCancelled,
                                                  std::memory_order_acq_rel)) {
            promise.SetStatus(*close_reason).IgnoreError();
          }
          return;
        }

        uint8_t expected = kItemPending;
        if (!item_state->compare_exchange_strong(expected, kItemStarted,
                                                 std::memory_order_acq_rel)) {
          work = nullptr;
          return;
        }

        absl::StatusOr<T> result;
        const absl::Status raised = exception_guard::Attempt(
            [&] { result = std::move(work)(); }, "Strand task");
        if (!raised.ok()) {
          result.AssignStatus(raised);
        }
        // Release callable captures before completion becomes observable.
        work = nullptr;
        promise.SetResult(std::move(result)).IgnoreError();
      });

  if (!enqueued.ok()) {
    // Break the cancellation callback cycle on the unused FutureState.
    promise.SetStatus(enqueued).IgnoreError();
    return FailedFuture<T>(enqueued);
  }
  return future;
}

inline Task Strand::PostTask(absl::AnyInvocable<absl::Status() &&> work) {
  if (work == nullptr) {
    return FailedTask(absl::InvalidArgumentError(
        "Strand::PostTask requires a non-null work callable"));
  }
  if (const absl::Status rejected = RejectionStatusIfClosedOrDraining();
      !rejected.ok()) {
    return FailedTask(rejected);
  }

  SharedPromise<Unit> promise;
  Task future = promise.future();
  auto item_state = std::make_shared<std::atomic<uint8_t>>(kItemPending);
  promise
      .SetCancellationCallback([promise, item_state]() {
        uint8_t expected = kItemPending;
        if (item_state->compare_exchange_strong(expected, kItemCancelled,
                                                std::memory_order_acq_rel)) {
          promise.SetStatus(absl::CancelledError("Strand task cancelled"))
              .IgnoreError();
        }
      })
      .IgnoreError();

  const absl::Status enqueued = Enqueue(
      [promise, item_state = std::move(item_state), work = std::move(work)](
          const absl::Status* absl_nullable close_reason) mutable {
        if (close_reason != nullptr) {
          work = nullptr;
          uint8_t expected = kItemPending;
          if (item_state->compare_exchange_strong(expected, kItemCancelled,
                                                  std::memory_order_acq_rel)) {
            promise.SetStatus(*close_reason).IgnoreError();
          }
          return;
        }

        uint8_t expected = kItemPending;
        if (!item_state->compare_exchange_strong(expected, kItemStarted,
                                                 std::memory_order_acq_rel)) {
          work = nullptr;
          return;
        }

        absl::Status status;
        const absl::Status raised = exception_guard::Attempt(
            [&] { status = std::move(work)(); }, "Strand task");
        if (!raised.ok()) {
          status = raised;
        }
        // Release callable captures before completion becomes observable.
        work = nullptr;
        ResolveTask(&promise, std::move(status)).IgnoreError();
      });

  if (!enqueued.ok()) {
    // Break the cancellation callback cycle on the unused FutureState.
    promise.SetStatus(enqueued).IgnoreError();
    return FailedTask(enqueued);
  }
  return future;
}

}  // namespace a11

#endif  // A11_CONCURRENCY_STRAND_H_
