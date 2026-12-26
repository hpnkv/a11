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

#include "a11/concurrency/cancellation.h"

#include <atomic>
#include <cstddef>
#include <memory>
#include <optional>
#include <thread>
#include <utility>

#include <absl/base/nullability.h>
#include <absl/base/thread_annotations.h>
#include <absl/functional/any_invocable.h>
#include <absl/log/check.h>
#include <absl/status/status.h>

#include "thread/boost_primitives.h"
#include "thread/cases.h"
#include "thread/selectables.h"
#include "thread/thread_pool.h"

namespace a11 {
namespace {

struct ExecutionIdentity {
  const thread::Fiber* absl_nullable fiber = nullptr;
  std::thread::id os_thread_id;

  bool operator==(const ExecutionIdentity&) const noexcept = default;
};

ExecutionIdentity CurrentExecutionIdentity() noexcept {
  if (const thread::Fiber* fiber = thread::internal::GetScheduledFiberPtr();
      fiber != nullptr) {
    return ExecutionIdentity{.fiber = fiber, .os_thread_id = {}};
  }
  return ExecutionIdentity{.fiber = nullptr,
                           .os_thread_id = std::this_thread::get_id()};
}

}  // namespace

namespace internal {

struct CancellationState final {
  std::atomic<bool> cancelled{false};
  mutable thread::Mutex mu;
  thread::CondVar callback_done_cv;
  absl::Status status ABSL_GUARDED_BY(mu);
  std::optional<thread::PermanentEvent> event ABSL_GUARDED_BY(mu);
  CancellationCallback* absl_nullable head ABSL_GUARDED_BY(mu) = nullptr;
  CancellationCallback* absl_nullable tail ABSL_GUARDED_BY(mu) = nullptr;
  CancellationCallback* absl_nullable running_callback ABSL_GUARDED_BY(mu) =
      nullptr;
  ExecutionIdentity running_executor ABSL_GUARDED_BY(mu);
  size_t callback_waiter_count ABSL_GUARDED_BY(mu) = 0;

  // Declared last so ~CancellationState() destroys it first, unregistering
  // from any parent token while all other state members remain valid.
  std::optional<CancellationCallback> parent_link;

  void LinkLocked(CancellationCallback* absl_nonnull node) noexcept
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu) {
    DCHECK(!node->linked_);
    node->prev_ = tail;
    node->next_ = nullptr;
    if (tail != nullptr) {
      tail->next_ = node;
    } else {
      head = node;
    }
    tail = node;
    node->linked_ = true;
  }

  void UnlinkLocked(CancellationCallback* absl_nonnull node) noexcept
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu) {
    DCHECK(node->linked_);
    if (node->prev_ != nullptr) {
      node->prev_->next_ = node->next_;
    } else {
      head = node->next_;
    }
    if (node->next_ != nullptr) {
      node->next_->prev_ = node->prev_;
    } else {
      tail = node->prev_;
    }
    node->prev_ = nullptr;
    node->next_ = nullptr;
    node->linked_ = false;
  }

  bool RequestCancel(absl::Status reason) ABSL_LOCKS_EXCLUDED(mu) {
    if (cancelled.load(std::memory_order_acquire)) {
      return false;
    }

    thread::PermanentEvent* absl_nullable event_to_notify = nullptr;
    {
      thread::MutexLock lock(&mu);
      if (cancelled.load(std::memory_order_relaxed)) {
        return false;
      }
      if (reason.ok()) {
        reason = absl::CancelledError("Cancelled");
      }
      status = std::move(reason);
      cancelled.store(true, std::memory_order_release);
      if (event.has_value()) {
        event_to_notify = &*event;
      }
    }

    if (event_to_notify != nullptr) {
      event_to_notify->Notify();
    }

    // Pop one callback at a time so that if callback A destroys a still-pending
    // callback B on the same token, B unlinks cleanly before its turn.
    const ExecutionIdentity self = CurrentExecutionIdentity();
    while (true) {
      absl::AnyInvocable<void() &&> fn;
      {
        thread::MutexLock lock(&mu);
        CancellationCallback* absl_nullable node = head;
        if (node == nullptr) {
          break;
        }
        UnlinkLocked(node);
        fn = std::move(node->callback_);
        running_callback = node;
        running_executor = self;
      }

      if (fn != nullptr) {
        std::move(fn)();
      }
      // Destroy captures before signalling completion so another thread or
      // fiber waiting in ~CancellationCallback() never unwinds captured stack
      // state prematurely.
      fn = nullptr;

      bool notify_waiters = false;
      {
        thread::MutexLock lock(&mu);
        running_callback = nullptr;
        running_executor = {};
        notify_waiters = callback_waiter_count > 0;
      }
      if (notify_waiters) {
        callback_done_cv.SignalAll();
      }
    }

    return true;
  }

  absl::Status Status() const ABSL_LOCKS_EXCLUDED(mu) {
    if (!cancelled.load(std::memory_order_acquire)) {
      return absl::OkStatus();
    }
    thread::MutexLock lock(&mu);
    return status;
  }

  thread::Case OnCancel() noexcept ABSL_LOCKS_EXCLUDED(mu) {
    if (cancelled.load(std::memory_order_acquire)) {
      return thread::AlwaysSelectableCase();
    }
    thread::MutexLock lock(&mu);
    if (cancelled.load(std::memory_order_relaxed)) {
      return thread::AlwaysSelectableCase();
    }
    if (!event.has_value()) {
      event.emplace();
    }
    return event->OnEvent();
  }
};

}  // namespace internal

CancellationToken::CancellationToken(
    std::shared_ptr<internal::CancellationState> state) noexcept
    : state_(std::move(state)) {}

bool CancellationToken::IsCancelled() const noexcept {
  return state_ != nullptr && state_->cancelled.load(std::memory_order_acquire);
}

absl::Status CancellationToken::Status() const {
  if (state_ == nullptr) {
    return absl::OkStatus();
  }
  return state_->Status();
}

thread::Case CancellationToken::OnCancel() const noexcept {
  if (state_ == nullptr) {
    return thread::NonSelectableCase();
  }
  return state_->OnCancel();
}

CancellationCallback::CancellationCallback(
    CancellationToken token, absl::AnyInvocable<void() &&> callback) {
  if (token.state_ == nullptr || callback == nullptr) {
    return;
  }

  std::shared_ptr<internal::CancellationState> state = std::move(token.state_);
  if (state->cancelled.load(std::memory_order_acquire)) {
    std::move(callback)();
    return;
  }

  {
    thread::MutexLock lock(&state->mu);
    if (!state->cancelled.load(std::memory_order_relaxed)) {
      state_ = std::move(state);
      callback_ = std::move(callback);
      state_->LinkLocked(this);
      return;
    }
  }

  std::move(callback)();
}

CancellationCallback::~CancellationCallback() {
  if (state_ == nullptr) {
    return;
  }

  thread::MutexLock lock(&state_->mu);
  if (linked_) {
    state_->UnlinkLocked(this);
    return;
  }

  if (state_->running_callback == this) {
    if (state_->running_executor == CurrentExecutionIdentity()) {
      // Destroyed from inside our own callback: do not self-deadlock.
      return;
    }
    ++state_->callback_waiter_count;
    while (state_->running_callback == this) {
      state_->callback_done_cv.Wait(&state_->mu);
    }
    --state_->callback_waiter_count;
  }
}

CancellationSource::CancellationSource()
    : state_(std::make_shared<internal::CancellationState>()) {}

CancellationSource CancellationSource::CreateLinked(CancellationToken parent) {
  CancellationSource child;
  if (!parent.CanBeCancelled()) {
    return child;
  }
  if (parent.IsCancelled()) {
    child.RequestCancel(parent.Status());
    return child;
  }

  std::weak_ptr<internal::CancellationState> weak_child = child.state_;
  std::shared_ptr<internal::CancellationState> parent_state = parent.state_;
  child.state_->parent_link.emplace(
      std::move(parent), [weak_child = std::move(weak_child),
                          parent_state = std::move(parent_state)]() mutable {
        if (std::shared_ptr<internal::CancellationState> child_state =
                weak_child.lock();
            child_state != nullptr) {
          child_state->RequestCancel(parent_state->Status());
        }
      });
  return child;
}

bool CancellationSource::RequestCancel(absl::Status reason) {
  std::shared_ptr<internal::CancellationState> state = state_;
  if (state == nullptr) {
    return false;
  }
  return state->RequestCancel(std::move(reason));
}

CancellationToken CancellationSource::Token() const noexcept {
  return CancellationToken(state_);
}

bool CancellationSource::IsCancelled() const noexcept {
  return state_ != nullptr && state_->cancelled.load(std::memory_order_acquire);
}

}  // namespace a11
