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
 * @brief Small `thread::Channel` `Select` helpers and minimal `BoundedQueue`.
 *
 * `TryRead`, `TryWrite`, `ReadUntil`, and `WriteUntil` layer non-blocking and
 * deadline/cancellation-aware operations on top of `thread::Channel<T>` via
 * `thread::SelectUntil` while leaving `thread::Channel<T>` and all of its
 * strict ownership `CHECK` invariants completely untouched.
 *
 * `BoundedQueue<T>` is a minimal bounded MPMC queue built on `thread::Mutex`
 * and cancel-aware `thread::CondVar` for subsystems that need receiver-initiated
 * or idempotent `Close(status)` waking both blocked producers and blocked
 * consumers.
 */

#ifndef A11_CONCURRENCY_QUEUE_H_
#define A11_CONCURRENCY_QUEUE_H_

#include <cstddef>
#include <deque>
#include <optional>
#include <type_traits>
#include <utility>

#include <absl/base/nullability.h>
#include <absl/base/thread_annotations.h>
#include <absl/log/check.h>
#include <absl/status/status.h>
#include <absl/status/statusor.h>
#include <absl/time/time.h>

#include "a11/concurrency/cancellation.h"
#include "thread/boost_primitives.h"
#include "thread/channel.h"
#include "thread/fiber.h"
#include "thread/select.h"

namespace a11 {

// ---------------------------------------------------------------------------
// Part A: Small `thread::Channel` `Select` helpers.
// ---------------------------------------------------------------------------

/// Non-blocking channel read via `thread::SelectUntil(absl::InfinitePast())`.
///
/// Returns `true` and moves an item into `*out` if one was immediately
/// available (setting `*closed = false` if non-null). Returns `false` if no
/// item was read; `*closed` is set to `true` iff the channel is closed and
/// drained, and `false` if the channel is still open and merely empty.
template <typename T>
bool TryRead(thread::Reader<T>* absl_nonnull reader, T* absl_nonnull out,
             bool* absl_nullable closed = nullptr) {
  bool ok = false;
  const int selected =
      thread::SelectUntil(absl::InfinitePast(), {reader->OnRead(out, &ok)});
  if (selected == 0 && ok) {
    if (closed != nullptr) {
      *closed = false;
    }
    return true;
  }
  if (closed != nullptr) {
    *closed = (selected == 0);
  }
  return false;
}

/// Non-blocking move write via `thread::SelectUntil(absl::InfinitePast())`.
/// Preserves `value` untouched when returning `false`.
template <typename T>
bool TryWrite(thread::Writer<T>* absl_nonnull writer,
              std::type_identity_t<T>&& value) {
  return thread::SelectUntil(absl::InfinitePast(),
                             {writer->OnWrite(std::move(value))}) == 0;
}

/// Non-blocking copy write via `thread::SelectUntil(absl::InfinitePast())`.
template <typename T>
bool TryWrite(thread::Writer<T>* absl_nonnull writer,
              const std::type_identity_t<T>& value) {
  return thread::SelectUntil(absl::InfinitePast(), {writer->OnWrite(value)}) ==
         0;
}

/// Cooperative channel read honoring `deadline`, `cancel`, and
/// `thread::OnCancel()`.
///
/// Returns the read item on success, `std::nullopt` on clean channel close,
/// `cancel.Status()` / `absl::CancelledError` on cancellation, or
/// `absl::DeadlineExceededError` on timeout.
template <typename T>
absl::StatusOr<std::optional<T>> ReadUntil(
    thread::Reader<T>* absl_nonnull reader,
    absl::Time deadline = absl::InfiniteFuture(),
    CancellationToken cancel = {}) {
  if (cancel.IsCancelled()) {
    return cancel.Status();
  }
  if (thread::Cancelled()) {
    return absl::CancelledError("Cancelled");
  }
  T value{};
  bool ok = false;
  const int selected = thread::SelectUntil(
      deadline,
      {thread::OnCancel(), cancel.OnCancel(), reader->OnRead(&value, &ok)});
  if (selected == 0) {
    return absl::CancelledError("Cancelled");
  }
  if (selected == 1) {
    return cancel.Status();
  }
  if (selected == 2) {
    if (!ok) {
      return std::optional<T>(std::nullopt);
    }
    return std::optional<T>(std::move(value));
  }
  return absl::DeadlineExceededError("Timed out reading from channel");
}

/// Cooperative channel write honoring `deadline`, `cancel`, and
/// `thread::OnCancel()`.
///
/// Returns `absl::OkStatus()` on success, `cancel.Status()` /
/// `absl::CancelledError` on cancellation, or `absl::DeadlineExceededError` on
/// timeout.
template <typename T>
absl::Status WriteUntil(thread::Writer<T>* absl_nonnull writer,
                        std::type_identity_t<T> value,
                        absl::Time deadline = absl::InfiniteFuture(),
                        CancellationToken cancel = {}) {
  if (cancel.IsCancelled()) {
    return cancel.Status();
  }
  if (thread::Cancelled()) {
    return absl::CancelledError("Cancelled");
  }
  const int selected =
      thread::SelectUntil(deadline, {thread::OnCancel(), cancel.OnCancel(),
                                     writer->OnWrite(std::move(value))});
  if (selected == 0) {
    return absl::CancelledError("Cancelled");
  }
  if (selected == 1) {
    return cancel.Status();
  }
  if (selected == 2) {
    return absl::OkStatus();
  }
  return absl::DeadlineExceededError("Timed out writing to channel");
}

// ---------------------------------------------------------------------------
// Part B: Minimal bounded MPMC queue with idempotent Close(status).
// ---------------------------------------------------------------------------

/// Minimal bounded FIFO MPMC queue built on `thread::Mutex` and cancel-aware
/// `thread::CondVar`.
///
/// Unlike `thread::Channel<T>`, `Close(status)` is idempotent, may be called
/// from either producers or consumers while writers are blocked, wakes both
/// blocked producers and blocked consumers, and propagates an optional non-OK
/// close status after buffered items drain.
template <typename T>
class BoundedQueue final {
 public:
  explicit BoundedQueue(size_t capacity) : capacity_(capacity) {
    CHECK_GT(capacity_, 0U) << "BoundedQueue capacity must be positive";
  }

  BoundedQueue(const BoundedQueue&) = delete;
  BoundedQueue& operator=(const BoundedQueue&) = delete;
  ~BoundedQueue() = default;

  /// Non-blocking push. Returns `absl::UnavailableError("Queue is full")` if at
  /// capacity, or the close status (`absl::CancelledError("Queue is closed")`
  /// for a clean close) if closed.
  absl::Status TryPush(T item) ABSL_LOCKS_EXCLUDED(mu_) {
    {
      thread::MutexLock lock(&mu_);
      if (closed_) {
        return ClosedPushStatusLocked();
      }
      if (queue_.size() >= capacity_) {
        return absl::UnavailableError("Queue is full");
      }
      queue_.push_back(std::move(item));
    }
    not_empty_.Signal();
    return absl::OkStatus();
  }

  /// Cooperative blocking push honoring `deadline`, `cancel`, and
  /// `thread::OnCancel()`. Wakes immediately if `Close()` is called.
  absl::Status Push(T item, absl::Time deadline = absl::InfiniteFuture(),
                    CancellationToken cancel = {}) ABSL_LOCKS_EXCLUDED(mu_) {
    {
      thread::MutexLock lock(&mu_);
      absl::Status wait_status = WaitUntil(
          &not_full_, &mu_,
          [this]() {
            mu_.AssertHeld();
            return closed_ || queue_.size() < capacity_;
          },
          deadline, std::move(cancel));
      if (!wait_status.ok()) {
        return wait_status;
      }
      if (closed_) {
        return ClosedPushStatusLocked();
      }
      queue_.push_back(std::move(item));
    }
    not_empty_.Signal();
    return absl::OkStatus();
  }

  /// Non-blocking pop. Returns `std::nullopt` if the queue is currently empty
  /// (whether open or closed).
  std::optional<T> TryPop() ABSL_LOCKS_EXCLUDED(mu_) {
    std::optional<T> item;
    {
      thread::MutexLock lock(&mu_);
      if (queue_.empty()) {
        return std::nullopt;
      }
      item.emplace(std::move(queue_.front()));
      queue_.pop_front();
    }
    not_full_.Signal();
    return item;
  }

  /// Cooperative blocking pop honoring `deadline`, `cancel`, and
  /// `thread::OnCancel()`.
  ///
  /// Drains any remaining buffered items before reporting closure. Once empty
  /// and closed, returns `std::nullopt` if closed with `OkStatus()`, or the
  /// non-OK close status otherwise.
  absl::StatusOr<std::optional<T>> Pop(
      absl::Time deadline = absl::InfiniteFuture(),
      CancellationToken cancel = {}) ABSL_LOCKS_EXCLUDED(mu_) {
    std::optional<T> item;
    {
      thread::MutexLock lock(&mu_);
      absl::Status wait_status = WaitUntil(
          &not_empty_, &mu_,
          [this]() {
            mu_.AssertHeld();
            return !queue_.empty() || closed_;
          },
          deadline, std::move(cancel));
      if (!wait_status.ok()) {
        return wait_status;
      }
      if (queue_.empty()) {
        if (close_status_.ok()) {
          return std::optional<T>(std::nullopt);
        }
        return close_status_;
      }
      item.emplace(std::move(queue_.front()));
      queue_.pop_front();
    }
    not_full_.Signal();
    return item;
  }

  /// Idempotently closes the queue with `status` (first call wins) and wakes
  /// all blocked consumers and producers outside the lock.
  void Close(absl::Status status = absl::OkStatus()) ABSL_LOCKS_EXCLUDED(mu_) {
    {
      thread::MutexLock lock(&mu_);
      if (closed_) {
        return;
      }
      closed_ = true;
      close_status_ = std::move(status);
    }
    not_empty_.SignalAll();
    not_full_.SignalAll();
  }

  [[nodiscard]] bool Closed() const ABSL_LOCKS_EXCLUDED(mu_) {
    thread::MutexLock lock(&mu_);
    return closed_;
  }

  [[nodiscard]] size_t Size() const ABSL_LOCKS_EXCLUDED(mu_) {
    thread::MutexLock lock(&mu_);
    return queue_.size();
  }

  [[nodiscard]] size_t Capacity() const noexcept { return capacity_; }

 private:
  absl::Status ClosedPushStatusLocked() const
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
    if (close_status_.ok()) {
      return absl::CancelledError("Queue is closed");
    }
    return close_status_;
  }

  const size_t capacity_;
  mutable thread::Mutex mu_;
  thread::CondVar not_empty_;
  thread::CondVar not_full_;
  std::deque<T> queue_ ABSL_GUARDED_BY(mu_);
  bool closed_ ABSL_GUARDED_BY(mu_) = false;
  absl::Status close_status_ ABSL_GUARDED_BY(mu_);
};

}  // namespace a11

#endif  // A11_CONCURRENCY_QUEUE_H_
