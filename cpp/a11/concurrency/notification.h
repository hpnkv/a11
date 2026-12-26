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
 * @brief Thread- and fiber-safe, idempotent, multi-waiter one-shot event.
 *
 * Notification mirrors `absl::Notification` while integrating cooperatively
 * with A11 fibers, plain OS threads, `thread::OnCancel()`, and
 * `CancellationToken` with zero heap allocations on `Wait()`.
 */

#ifndef A11_CONCURRENCY_NOTIFICATION_H_
#define A11_CONCURRENCY_NOTIFICATION_H_

#include <atomic>

#include <absl/base/thread_annotations.h>
#include <absl/status/status.h>
#include <absl/time/time.h>

#include "a11/concurrency/cancellation.h"
#include "thread/boost_primitives.h"

namespace a11 {

/**
 * @brief Idempotent, multi-waiter one-shot synchronization event.
 *
 * Safe to signal and await concurrently from A11 fibers and plain OS threads.
 * `HasBeenNotified()` provides a lock-free acquire load fast path, and `Wait()`
 * suspends cooperatively with zero heap allocations.
 */
class Notification final {
 public:
  Notification() = default;
  ~Notification();

  Notification(const Notification&) = delete;
  Notification& operator=(const Notification&) = delete;
  Notification(Notification&&) = delete;
  Notification& operator=(Notification&&) = delete;

  /// Transitions the notification to the notified state idempotently and wakes
  /// all waiting fibers and threads. Returns `true` only on the first call.
  bool Notify() noexcept ABSL_LOCKS_EXCLUDED(mu_);

  /// Lock-free check for whether `Notify()` has been called.
  [[nodiscard]] bool HasBeenNotified() const noexcept {
    return notified_.load(std::memory_order_acquire);
  }

  /// Cooperatively waits until `Notify()` is called, @p deadline expires, the
  /// calling fiber is cancelled (`thread::OnCancel()`), or @p cancel is
  /// triggered. Returns `absl::OkStatus()` if notified, `cancel.Status()` if
  /// cancelled via @p cancel, `absl::CancelledError` if the calling fiber was
  /// cancelled, or `absl::DeadlineExceededError` on timeout.
  absl::Status Wait(absl::Time deadline = absl::InfiniteFuture(),
                    CancellationToken cancel = {}) const
      ABSL_LOCKS_EXCLUDED(mu_);

  /// Uninterruptibly waits until `Notify()` is called or @p deadline expires,
  /// ignoring `thread::OnCancel()` of the calling fiber. Safe for destructors
  /// and cleanup paths. Returns `true` if notified, or `false` if @p deadline
  /// expired first.
  bool Join(absl::Time deadline = absl::InfiniteFuture()) const
      ABSL_LOCKS_EXCLUDED(mu_);

 private:
  std::atomic<bool> notified_{false};
  mutable thread::Mutex mu_;
  mutable thread::CondVar cv_;
};

}  // namespace a11

#endif  // A11_CONCURRENCY_NOTIFICATION_H_
