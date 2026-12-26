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

#include "a11/concurrency/notification.h"

#include <atomic>
#include <optional>
#include <utility>

#include <absl/base/nullability.h>
#include <absl/status/status.h>
#include <absl/time/time.h>

#include "a11/concurrency/cancellation.h"
#include "thread/boost_primitives.h"

namespace a11 {
namespace {

struct CancelHookState {
  CancellationToken token;
  std::optional<CancellationCallback> callback;

  static bool IsCancelled(void* absl_nonnull raw) noexcept {
    const auto* self = static_cast<const CancelHookState*>(raw);
    return self->token.IsCancelled();
  }

  static bool Arm(void* absl_nonnull raw,
                  thread::ExternalCancelHook::WakeFn wake,
                  void* absl_nonnull wake_ctx) noexcept {
    auto* self = static_cast<CancelHookState*>(raw);
    if (self->token.IsCancelled()) {
      return false;
    }
    self->callback.emplace(self->token,
                           [wake, wake_ctx]() noexcept { wake(wake_ctx); });
    if (!self->callback->IsArmed()) {
      // The token cancelled between IsCancelled() and emplace(); the callback
      // ran inline and was not linked into the token. Clear it and report
      // already-cancelled so WaitCancelable aborts without parking.
      self->callback.reset();
      return false;
    }
    return true;
  }

  static void Disarm(void* absl_nonnull raw) noexcept {
    auto* self = static_cast<CancelHookState*>(raw);
    self->callback.reset();
  }
};

}  // namespace

Notification::~Notification() {
  // Synchronize with any in-flight Notify() so its cv_.SignalAll() and unlock
  // complete before Notification's members are destroyed (e.g., when a waiter
  // observes HasBeenNotified() on the fast path and immediately destroys the
  // Notification).
  const thread::MutexLock lock(&mu_);
}

bool Notification::Notify() noexcept {
  if (notified_.load(std::memory_order_acquire)) {
    return false;
  }
  const thread::MutexLock lock(&mu_);
  if (notified_.load(std::memory_order_relaxed)) {
    return false;
  }
  notified_.store(true, std::memory_order_release);
  cv_.SignalAll();
  return true;
}

absl::Status Notification::Wait(absl::Time deadline,
                                CancellationToken cancel) const {
  if (HasBeenNotified()) {
    return absl::OkStatus();
  }

  CancelHookState hook_state{.token = std::move(cancel),
                             .callback = std::nullopt};
  thread::WaitResult wait_result = thread::WaitResult::kSignaled;
  {
    const thread::MutexLock lock(&mu_);
    if (hook_state.token.CanBeCancelled()) {
      const thread::ExternalCancelHook hook{
          .state = &hook_state,
          .arm = &CancelHookState::Arm,
          .disarm = &CancelHookState::Disarm,
          .is_cancelled = &CancelHookState::IsCancelled,
      };
      wait_result = cv_.WaitUntil(
          &mu_, [this]() { return notified_.load(std::memory_order_relaxed); },
          deadline, hook);
    } else {
      wait_result = cv_.WaitUntil(
          &mu_, [this]() { return notified_.load(std::memory_order_relaxed); },
          deadline);
    }
  }

  if (wait_result == thread::WaitResult::kSignaled) {
    return absl::OkStatus();
  }
  if (wait_result == thread::WaitResult::kCancelled) {
    if (hook_state.token.IsCancelled()) {
      return hook_state.token.Status();
    }
    return absl::CancelledError("Notification wait cancelled");
  }
  return absl::DeadlineExceededError(
      "Notification was not notified before deadline");
}

bool Notification::Join(absl::Time deadline) const {
  if (HasBeenNotified()) {
    return true;
  }
  const thread::MutexLock lock(&mu_);
  while (!notified_.load(std::memory_order_relaxed)) {
    if (cv_.WaitWithDeadline(&mu_, deadline) &&
        !notified_.load(std::memory_order_relaxed)) {
      return false;
    }
  }
  return true;
}

}  // namespace a11
