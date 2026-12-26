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
 * @brief Cooperative, status-carrying cancellation primitives.
 *
 * CancellationSource owns the ability to signal cancellation with an
 * `absl::Status` reason. CancellationToken is a cheap, copyable read-only view
 * that integrates with lock-free polling (`IsCancelled`), `thread::Select`
 * (`OnCancel`), and zero-allocation stack-allocated callbacks
 * (`CancellationCallback`).
 */

#ifndef A11_CONCURRENCY_CANCELLATION_H_
#define A11_CONCURRENCY_CANCELLATION_H_

#include <memory>
#include <optional>
#include <utility>

#include <absl/base/nullability.h>
#include <absl/base/thread_annotations.h>
#include <absl/functional/any_invocable.h>
#include <absl/status/status.h>
#include <absl/time/time.h>

#include "thread/boost_primitives.h"
#include "thread/cases.h"

namespace a11 {

class CancellationCallback;
class CancellationSource;
class CancellationToken;

namespace internal {
struct CancellationState;
}  // namespace internal

/**
 * @brief Cheap, copyable read-only handle for observing cancellation.
 *
 * A default-constructed token (or `CancellationToken::None()`) is a
 * zero-allocation never-cancelled sentinel.
 */
class CancellationToken final {
 public:
  CancellationToken() noexcept = default;
  CancellationToken(const CancellationToken&) noexcept = default;
  CancellationToken& operator=(const CancellationToken&) noexcept = default;
  CancellationToken(CancellationToken&&) noexcept = default;
  CancellationToken& operator=(CancellationToken&&) noexcept = default;
  ~CancellationToken() = default;

  [[nodiscard]] static CancellationToken None() noexcept { return {}; }

  [[nodiscard]] bool CanBeCancelled() const noexcept {
    return state_ != nullptr;
  }

  /// Lock-free atomic check for whether cancellation has been requested.
  [[nodiscard]] bool IsCancelled() const noexcept;

  /// Returns `absl::OkStatus()` if not cancelled, or the stored non-OK reason.
  [[nodiscard]] absl::Status Status() const;

  /// Returns a `thread::Case` for `thread::Select` that becomes ready when
  /// cancellation is requested, or `thread::NonSelectableCase()` if
  /// `!CanBeCancelled()`. Callers must keep this token (or its source) alive
  /// for the duration of the `Select` call.
  [[nodiscard]] thread::Case OnCancel() const noexcept;

  friend bool operator==(const CancellationToken& lhs,
                         const CancellationToken& rhs) noexcept = default;

 private:
  friend class CancellationCallback;
  friend class CancellationSource;

  explicit CancellationToken(
      std::shared_ptr<internal::CancellationState> state) noexcept;

  std::shared_ptr<internal::CancellationState> state_;
};

/**
 * @brief Intrusive, stack-allocated RAII guard for cancellation callbacks.
 *
 * Mirrors C++20 `std::stop_callback` with zero heap allocation for the node
 * itself. If the token is already cancelled at construction, `callback` runs
 * inline immediately before the constructor returns, closing
 * registration-after-cancel races.
 *
 * Destruction unregisters the callback if it has not started. If a concurrent
 * `RequestCancel()` on another fiber or OS thread is currently invoking the
 * callback, `~CancellationCallback()` blocks cooperatively (uninterruptibly)
 * until that invocation and its capture teardown complete. Destroying a
 * `CancellationCallback` from inside its own callback returns immediately
 * without self-deadlock.
 */
class [[nodiscard]] CancellationCallback final {
 public:
  [[nodiscard]] CancellationCallback(CancellationToken token,
                                     absl::AnyInvocable<void() &&> callback);
  ~CancellationCallback();

  CancellationCallback(const CancellationCallback&) = delete;
  CancellationCallback& operator=(const CancellationCallback&) = delete;
  CancellationCallback(CancellationCallback&&) = delete;
  CancellationCallback& operator=(CancellationCallback&&) = delete;

  /// Returns `true` if this callback was linked into the token's state (and
  /// therefore requires destruction to unregister/synchronize). Returns `false`
  /// for a no-op registration (`None()` or null callback) or when the token was
  /// already cancelled and the callback ran inline during construction.
  [[nodiscard]] bool IsArmed() const noexcept { return state_ != nullptr; }

 private:
  friend struct internal::CancellationState;

  std::shared_ptr<internal::CancellationState> state_;
  absl::AnyInvocable<void() &&> callback_;
  CancellationCallback* absl_nullable prev_ = nullptr;
  CancellationCallback* absl_nullable next_ = nullptr;
  bool linked_ = false;
};

/**
 * @brief Move-only owner of a cancellation signal.
 *
 * Destroying a `CancellationSource` does not automatically request
 * cancellation; callers invoke `RequestCancel()` explicitly.
 */
class CancellationSource final {
 public:
  CancellationSource();

  /// Creates a child source that cancels automatically (propagating `parent`'s
  /// status) when `parent` cancels. The child unregisters cleanly from `parent`
  /// when the child state is destroyed so long-lived parents do not leak links.
  static CancellationSource CreateLinked(CancellationToken parent);

  CancellationSource(CancellationSource&&) noexcept = default;
  CancellationSource& operator=(CancellationSource&&) noexcept = default;
  CancellationSource(const CancellationSource&) = delete;
  CancellationSource& operator=(const CancellationSource&) = delete;
  ~CancellationSource() = default;

  /// Requests cancellation idempotently. Returns `true` only on the first
  /// transition. An `OkStatus()` reason is normalized to
  /// `absl::CancelledError("Cancelled")`. Invokes all registered
  /// `CancellationCallback`s outside the internal mutex.
  bool RequestCancel(absl::Status reason = absl::CancelledError("Cancelled"));

  [[nodiscard]] CancellationToken Token() const noexcept;
  [[nodiscard]] bool IsCancelled() const noexcept;

 private:
  std::shared_ptr<internal::CancellationState> state_;
};

namespace internal {

struct CondVarCancelHookState final {
  CancellationToken token;
  std::optional<CancellationCallback> cb;

  static bool Arm(void* absl_nonnull raw_state,
                  thread::ExternalCancelHook::WakeFn absl_nonnull wake,
                  void* absl_nonnull wake_ctx) noexcept {
    auto* hook_state = static_cast<CondVarCancelHookState*>(raw_state);
    if (hook_state->token.IsCancelled()) {
      return false;
    }
    hook_state->cb.emplace(hook_state->token,
                           [wake, wake_ctx]() noexcept { wake(wake_ctx); });
    if (!hook_state->cb->IsArmed()) {
      hook_state->cb.reset();
      return false;
    }
    return true;
  }

  static void Disarm(void* absl_nonnull raw_state) noexcept {
    auto* hook_state = static_cast<CondVarCancelHookState*>(raw_state);
    hook_state->cb.reset();
  }

  static bool IsCancelled(void* absl_nonnull raw_state) noexcept {
    const auto* hook_state =
        static_cast<const CondVarCancelHookState*>(raw_state);
    return hook_state->token.IsCancelled();
  }

  [[nodiscard]] thread::ExternalCancelHook MakeHook() noexcept {
    return thread::ExternalCancelHook{
        .state = this,
        .arm = &Arm,
        .disarm = &Disarm,
        .is_cancelled = &IsCancelled,
    };
  }
};

inline absl::Status MapCondVarWaitResult(thread::WaitResult result,
                                         const CancellationToken& cancel) {
  switch (result) {
    case thread::WaitResult::kSignaled:
      return absl::OkStatus();
    case thread::WaitResult::kCancelled:
      if (cancel.IsCancelled()) {
        return cancel.Status();
      }
      return absl::CancelledError("CondVar wait cancelled");
    case thread::WaitResult::kTimedOut:
      return absl::DeadlineExceededError(
          "CondVar wait timed out before deadline");
  }
  return absl::DeadlineExceededError("CondVar wait timed out before deadline");
}

}  // namespace internal

/**
 * @brief Zero-allocation cancelable CondVar wait bridging
 *   `thread::CondVar::WaitCancelable` and `a11::CancellationToken`.
 *
 * Returns `OkStatus()` on signal, `cancel.Status()` when `cancel` triggered
 * cancellation (preserving its exact error reason), `CancelledError` when the
 * calling fiber was cancelled, or `DeadlineExceededError` on timeout.
 */
inline absl::Status WaitCancelable(thread::CondVar* absl_nonnull cv,
                                   thread::Mutex* absl_nonnull mu,
                                   absl::Time deadline = absl::InfiniteFuture(),
                                   CancellationToken cancel = {})
    ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu) {
  if (!cancel.CanBeCancelled()) {
    return internal::MapCondVarWaitResult(cv->WaitCancelable(mu, deadline),
                                          cancel);
  }
  internal::CondVarCancelHookState hook_state{.token = std::move(cancel),
                                              .cb = std::nullopt};
  const thread::ExternalCancelHook hook = hook_state.MakeHook();
  const thread::WaitResult result = cv->WaitCancelable(mu, deadline, hook);
  return internal::MapCondVarWaitResult(result, hook_state.token);
}

/**
 * @brief Zero-allocation predicate CondVar wait bridging
 *   `thread::CondVar::WaitUntil` and `a11::CancellationToken`.
 *
 * Loops until `pred()` is true or the wait is cancelled or times out. Returns
 * `OkStatus()` once `pred()` holds, `cancel.Status()` when `cancel` triggered
 * cancellation, `CancelledError` on fiber cancellation, or
 * `DeadlineExceededError` on timeout.
 */
template <typename Pred>
absl::Status WaitUntil(thread::CondVar* absl_nonnull cv,
                       thread::Mutex* absl_nonnull mu, Pred&& pred,
                       absl::Time deadline = absl::InfiniteFuture(),
                       CancellationToken cancel = {})
    ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu) {
  if (!cancel.CanBeCancelled()) {
    return internal::MapCondVarWaitResult(
        cv->WaitUntil(mu, std::forward<Pred>(pred), deadline), cancel);
  }
  internal::CondVarCancelHookState hook_state{.token = std::move(cancel),
                                              .cb = std::nullopt};
  const thread::ExternalCancelHook hook = hook_state.MakeHook();
  const thread::WaitResult result =
      cv->WaitUntil(mu, std::forward<Pred>(pred), deadline, hook);
  return internal::MapCondVarWaitResult(result, hook_state.token);
}

}  // namespace a11

#endif  // A11_CONCURRENCY_CANCELLATION_H_
