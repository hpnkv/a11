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
 * @brief Completion values used by every asynchronous A11 operation.
 *
 * Future and Promise carry an `absl::StatusOr<T>` between producers and
 * consumers without exposing the fiber scheduler. Runtime code can await a
 * Future from an A11 fiber or an ordinary OS thread, attach a non-blocking
 * callback, or request cooperative cancellation.
 */

#ifndef A11_CONCURRENCY_FUTURE_H_
#define A11_CONCURRENCY_FUTURE_H_

#include <atomic>
#include <concepts>
#include <cstddef>
#include <exception>
#include <functional>
#include <memory>
#include <optional>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include <absl/base/nullability.h>
#include <absl/functional/any_invocable.h>
#include <absl/log/check.h>
#include <absl/log/log.h>
#include <absl/status/status.h>
#include <absl/status/statusor.h>
#include <absl/time/clock.h>
#include <absl/time/time.h>

#include "a11/concurrency/cancellation.h"
#include "a11/exception_guard.h"
#include "thread/boost_primitives.h"
#include "thread/executor.h"
#include "thread/fiber.h"
#include "thread/select.h"
#include "thread/selectables.h"

namespace a11 {

/// Empty success value used by Future<Unit> operations that return no data.
struct Unit {
  friend bool operator==(Unit, Unit) = default;
};

template <typename T>
class Future;

template <typename T>
class Promise;

template <typename T>
class SharedPromise;

namespace internal {

template <typename T>
struct FutureValueType;

template <typename T>
struct FutureValueType<Future<T>> {
  using type = T;
};

template <typename T>
void InvokeFutureCallback(
    absl::AnyInvocable<void(const absl::StatusOr<T>&)> callback,
    const absl::StatusOr<T>& result) {
  // A completion callback belongs to whoever called OnReady, and so does this
  // instantiation: if their callback can throw, their translation unit has
  // exceptions and Attempt catches there.
  const absl::Status raised = exception_guard::Attempt(
      [&] { callback(result); }, "Future completion callback");
  if (!raised.ok()) {
    LOG(ERROR) << raised.message();
  }
}

template <typename T>
struct FutureState {
  mutable thread::Mutex mu;
  std::atomic<bool> ready{false};
  std::optional<thread::CondVar> cv ABSL_GUARDED_BY(mu);
  std::optional<absl::StatusOr<T>> result ABSL_GUARDED_BY(mu);
  std::function<void()> cancel ABSL_GUARDED_BY(mu);
  std::optional<thread::PermanentEvent> event ABSL_GUARDED_BY(mu);
  std::vector<absl::AnyInvocable<void(const absl::StatusOr<T>&)>> callbacks
      ABSL_GUARDED_BY(mu);

  /// Lock-free read of the published result once `ready` is observed true.
  /// Safe because `result` is written once before `ready.store(true, release)`
  /// and is immutable thereafter for the lifetime of `FutureState`.
  [[nodiscard]] const absl::StatusOr<T>* absl_nullable TryGetPublished()
      const noexcept ABSL_NO_THREAD_SAFETY_ANALYSIS {
    if (!ready.load(std::memory_order_acquire)) {
      return nullptr;
    }
    return &*result;
  }

  /// Move the published result out when the caller is the sole remaining owner
  /// of `FutureState` after `ready` has been observed true; otherwise copy it.
  [[nodiscard]] absl::StatusOr<T> TakeOrCopyPublished(bool unique_owner)
      ABSL_NO_THREAD_SAFETY_ANALYSIS {
    if (unique_owner) {
      std::atomic_thread_fence(std::memory_order_acquire);
      return std::move(*result);
    }
    return *result;
  }

  absl::Status SetCancellationCallback(std::function<void()> on_cancel) {
    thread::MutexLock lock(&mu);
    if (result.has_value()) {
      return absl::FailedPreconditionError("Promise is already complete");
    }
    cancel = std::move(on_cancel);
    return absl::OkStatus();
  }

  absl::Status SetValue(T value) {
    return SetResult(absl::StatusOr<T>(std::move(value)));
  }

  absl::Status SetStatus(absl::Status status) {
    if (status.ok()) {
      return absl::InvalidArgumentError(
          "SetStatus requires a non-OK status; use SetValue for success");
    }
    absl::StatusOr<T> failed;
    failed.AssignStatus(std::move(status));
    return SetResult(std::move(failed));
  }

  absl::Status SetResult(absl::StatusOr<T> value) {
    std::vector<absl::AnyInvocable<void(const absl::StatusOr<T>&)>>
        pending_callbacks;
    const absl::StatusOr<T>* absl_nullable published = nullptr;
    thread::PermanentEvent* absl_nullable wake_event = nullptr;
    thread::CondVar* absl_nullable wake_cv = nullptr;
    {
      thread::MutexLock lock(&mu);
      if (result.has_value()) {
        return absl::AlreadyExistsError("Promise has already been completed");
      }
      result.emplace(std::move(value));
      ready.store(true, std::memory_order_release);
      cancel = {};
      published = &*result;
      wake_event = event.has_value() ? &*event : nullptr;
      wake_cv = cv.has_value() ? &*cv : nullptr;
      pending_callbacks.swap(callbacks);
    }
    if (wake_event != nullptr) {
      wake_event->Notify();
    }
    if (wake_cv != nullptr) {
      wake_cv->SignalAll();
    }
    for (auto& callback : pending_callbacks) {
      InvokeFutureCallback<T>(std::move(callback), *published);
    }
    return absl::OkStatus();
  }

  absl::Status Cancel() {
    std::function<void()> on_cancel;
    {
      thread::MutexLock lock(&mu);
      if (result.has_value()) {
        return absl::OkStatus();
      }
      on_cancel = cancel;
    }
    if (on_cancel == nullptr) {
      return absl::UnimplementedError(
          "This Future does not have a cancellation source");
    }
    return exception_guard::Attempt([&] { on_cancel(); },
                                    "Future cancellation");
  }
};

}  // namespace internal

/**
 * @brief Run work on A11's fiber pool with application-specific cancellation.
 *
 * The returned Future requests both @p cancellation_hook and cancellation of
 * the scheduled fiber when Future::Cancel() is called. Use this for operations
 * that must also interrupt an external SDK or transport; ordinary cooperative
 * A11 work can use Submit(). Cancellation remains a request, so consumers must
 * still observe the Future's eventual result.
 */
template <typename T>
Future<T> SubmitWithCancellationHook(
    absl::AnyInvocable<absl::StatusOr<T>() &&> work,
    std::function<void()> cancellation_hook,
    thread::TreeOptions tree_options = {});

template <typename T>
Future<T> Submit(absl::AnyInvocable<absl::StatusOr<T>() &&> work,
                 thread::TreeOptions tree_options = {});

Future<Unit> SubmitTask(absl::AnyInvocable<absl::Status() &&> work,
                        thread::TreeOptions tree_options = {});

template <typename T>
Future<T> CompletedFuture(absl::StatusOr<T> result);

template <typename T>
absl::StatusOr<T> Await(const Future<T>& future, CancellationToken cancel = {},
                        absl::Time deadline = absl::InfiniteFuture(),
                        bool cancel_future_on_abort = true);

/**
 * @brief Shared handle to one asynchronous result.
 *
 * Futures are cheap to copy and may have several waiters. Await() integrates
 * with A11 fibers when called inside the runtime and parks an ordinary thread
 * otherwise. OnReady() is the callback-oriented path used by high-cardinality
 * pumps and language bindings.
 *
 * Cancellation is a request to the producing operation; callers must still
 * observe the future to learn its eventual result.
 */
template <typename T>
class Future {
 public:
  using value_type = T;

  Future() = default;
  Future(const Future&) = default;
  Future& operator=(const Future&) = default;

  Future(Future&& other) noexcept(
      std::is_nothrow_move_constructible_v<
          std::variant<std::monostate, absl::StatusOr<T>,
                       std::shared_ptr<internal::FutureState<T>>>>)
      : state_(std::move(other.state_)) {
    other.state_.template emplace<kEmpty>();
  }

  Future& operator=(Future&& other) noexcept(
      std::is_nothrow_move_assignable_v<
          std::variant<std::monostate, absl::StatusOr<T>,
                       std::shared_ptr<internal::FutureState<T>>>>) {
    if (this != &other) {
      state_ = std::move(other.state_);
      other.state_.template emplace<kEmpty>();
    }
    return *this;
  }

  ~Future() = default;

  /// Whether this handle refers to completion state or an inline ready result.
  [[nodiscard]] bool valid() const {
    return !std::holds_alternative<std::monostate>(state_);
  }

  /// Return a pointer to the inline ready result if this Future holds one
  /// directly (e.g., from ReadyFuture / CompletedFuture / FailedFuture),
  /// without acquiring any mutex, touching atomics, or entering the fiber
  /// scheduler.
  [[nodiscard]] const absl::StatusOr<T>* absl_nullable TryGetInlineReady()
      const noexcept {
    return std::get_if<kReady>(&state_);
  }

  /// Return a pointer to the published result if this Future is already ready
  /// (either inline-ready or already resolved on its shared state), without
  /// acquiring any mutex or entering the fiber scheduler. The returned pointer
  /// remains valid while this Future handle lives.
  [[nodiscard]] const absl::StatusOr<T>* absl_nullable TryGetReady()
      const noexcept {
    if (const auto* ready = std::get_if<kReady>(&state_); ready != nullptr) {
      return ready;
    }
    const auto* state = std::get_if<kPending>(&state_);
    if (state == nullptr || *state == nullptr) {
      return nullptr;
    }
    return (*state)->TryGetPublished();
  }

  /// Whether the producer has published either a value or an error.
  [[nodiscard]] bool IsReady() const noexcept {
    if (state_.index() == kReady) {
      return true;
    }
    const auto* state = std::get_if<kPending>(&state_);
    if (state == nullptr || *state == nullptr) {
      return false;
    }
    return (*state)->ready.load(std::memory_order_acquire);
  }

  /// Borrow a level-triggered Thread selection case for completion. This Future
  /// must be valid and a copy must retain its state until selection returns.
  /// The same lazy event serves all selectors and Await calls. The case can
  /// compose readiness with caller-owned cancellation events without a fiber
  /// or callback per wait. Read the published result with Await after selection.
  thread::Case OnReadyCase() const {
    if (state_.index() == kReady) {
      return thread::AlwaysSelectableCase();
    }
    const auto* state = std::get_if<kPending>(&state_);
    CHECK(state != nullptr && *state != nullptr);
    thread::MutexLock lock(&(*state)->mu);
    if (!(*state)->event.has_value()) {
      (*state)->event.emplace();
      if ((*state)->result.has_value()) {
        (*state)->event->Notify();
      }
    }
    return (*state)->event->OnEvent();
  }

  /// Returns the shared pending state when this Future is backed by one, or
  /// nullptr when inline-ready or empty.
  [[nodiscard]] std::shared_ptr<internal::FutureState<T>> PendingState()
      const noexcept {
    const auto* state = std::get_if<kPending>(&state_);
    return state != nullptr ? *state : nullptr;
  }

  /**
   * @brief Request cancellation from the operation producing this result.
   * @return OK when the request was delivered, or Unimplemented when the
   *   producer did not install a cancellation source.
   */
  absl::Status Cancel() const {
    if (state_.index() == kReady) {
      return absl::OkStatus();
    }
    const auto* state = std::get_if<kPending>(&state_);
    if (state == nullptr || *state == nullptr) {
      return absl::FailedPreconditionError("Future is not valid");
    }
    return (*state)->Cancel();
  }

  /**
   * @brief Wait for and return the result up to an absolute deadline.
   *
   * A timeout or cancellation of the waiting fiber does not itself overwrite
   * the producer's result; another observer may continue waiting.
   * Wait failures remain outer errors when T is absl::Status; a producer uses
   * SetValue() to publish a Status as data.
   */
  absl::StatusOr<T> Await(absl::Time deadline = absl::InfiniteFuture()) const& {
    if (const auto* ready = std::get_if<kReady>(&state_); ready != nullptr) {
      return *ready;
    }
    const auto failed = [](absl::Status status) {
      // The StatusOr<Status> value constructor would turn this into data.
      absl::StatusOr<T> result;
      result.AssignStatus(std::move(status));
      return result;
    };
    const auto* state = std::get_if<kPending>(&state_);
    if (state == nullptr || *state == nullptr) {
      return failed(absl::FailedPreconditionError("Future is not valid"));
    }
    internal::FutureState<T>& shared = **state;
    if (const auto* published = shared.TryGetPublished();
        published != nullptr) {
      return *published;
    }

    // A dynamic A11 fiber must yield its worker instead of blocking it. Plain
    // external threads use a cv variable and do not need a fiber
    // scheduler installed merely to wait for an A11 operation.
    if (thread::GetPerThreadFiberPtr() != nullptr) {
      thread::PermanentEvent* event = nullptr;
      {
        thread::MutexLock lock(&shared.mu);
        if (shared.result.has_value()) {
          return *shared.result;
        }
        if (!shared.event.has_value()) {
          shared.event.emplace();
        }
        event = &*shared.event;
      }
      const int selected =
          thread::SelectUntil(deadline, {thread::OnCancel(), event->OnEvent()});
      if (selected == 0) {
        return failed(absl::CancelledError("Future wait cancelled"));
      }
      if (selected < 0) {
        return failed(absl::DeadlineExceededError(
            "Future was not ready before deadline"));
      }
    } else {
      thread::MutexLock lock(&shared.mu);
      while (!shared.result.has_value()) {
        if (!shared.cv.has_value()) {
          shared.cv.emplace();
        }
        if (shared.cv->WaitWithDeadline(&shared.mu, deadline) &&
            !shared.result.has_value()) {
          return failed(absl::DeadlineExceededError(
              "Future was not ready before deadline"));
        }
      }
      return *shared.result;
    }

    thread::MutexLock lock(&shared.mu);
    if (!shared.result.has_value()) {
      return failed(
          absl::InternalError("Future wake-up did not publish a result"));
    }
    return *shared.result;
  }

  /// Move-enabled overload for temporary/rvalue Futures: avoids copying T when
  /// the Future holds an inline result or is the sole remaining owner of the
  /// completed FutureState.
  absl::StatusOr<T> Await(absl::Time deadline = absl::InfiniteFuture()) && {
    if (auto* ready = std::get_if<kReady>(&state_); ready != nullptr) {
      absl::StatusOr<T> out = std::move(*ready);
      state_.template emplace<kEmpty>();
      return out;
    }
    auto* state = std::get_if<kPending>(&state_);
    if (state == nullptr || *state == nullptr) {
      absl::StatusOr<T> result;
      result.AssignStatus(absl::FailedPreconditionError("Future is not valid"));
      return result;
    }
    internal::FutureState<T>& shared = **state;
    const auto take_or_copy = [&]() -> absl::StatusOr<T> {
      std::shared_ptr<internal::FutureState<T>> owned = std::move(*state);
      state_.template emplace<kEmpty>();
      return owned->TakeOrCopyPublished(owned.use_count() == 1);
    };
    if (shared.ready.load(std::memory_order_acquire)) {
      return take_or_copy();
    }
    const auto failed = [](absl::Status status) {
      absl::StatusOr<T> result;
      result.AssignStatus(std::move(status));
      return result;
    };
    if (thread::GetPerThreadFiberPtr() != nullptr) {
      thread::PermanentEvent* event = nullptr;
      {
        thread::MutexLock lock(&shared.mu);
        if (shared.result.has_value()) {
          // Drop lock before moving out.
        } else {
          if (!shared.event.has_value()) {
            shared.event.emplace();
          }
          event = &*shared.event;
        }
      }
      if (event == nullptr) {
        return take_or_copy();
      }
      const int selected =
          thread::SelectUntil(deadline, {thread::OnCancel(), event->OnEvent()});
      if (selected == 0) {
        return failed(absl::CancelledError("Future wait cancelled"));
      }
      if (selected < 0) {
        return failed(absl::DeadlineExceededError(
            "Future was not ready before deadline"));
      }
      if (shared.ready.load(std::memory_order_acquire)) {
        return take_or_copy();
      }
      thread::MutexLock lock(&shared.mu);
      if (!shared.result.has_value()) {
        return failed(
            absl::InternalError("Future wake-up did not publish a result"));
      }
      return *shared.result;
    }
    {
      thread::MutexLock lock(&shared.mu);
      while (!shared.result.has_value()) {
        if (!shared.cv.has_value()) {
          shared.cv.emplace();
        }
        if (shared.cv->WaitWithDeadline(&shared.mu, deadline) &&
            !shared.result.has_value()) {
          return failed(absl::DeadlineExceededError(
              "Future was not ready before deadline"));
        }
      }
    }
    return take_or_copy();
  }

  /**
   * @brief Wait until this Future reaches a terminal state, ignoring
   *   `thread::OnCancel()` of the calling fiber.
   *
   * Safe for destructors and cleanups that must wait for a producer to finish
   * touching stack captures even when the calling fiber has been cancelled.
   *
   * @return true if the future reached a terminal state (value or error), or
   *   false if the future is invalid or @p deadline expired first.
   */
  bool Join(absl::Time deadline = absl::InfiniteFuture()) const {
    if (state_.index() == kReady) {
      return true;
    }
    const auto* state = std::get_if<kPending>(&state_);
    if (state == nullptr || *state == nullptr) {
      return false;
    }
    internal::FutureState<T>& shared = **state;
    if (shared.ready.load(std::memory_order_acquire)) {
      return true;
    }

    if (thread::GetPerThreadFiberPtr() != nullptr) {
      const int selected = thread::SelectUntil(deadline, {OnReadyCase()});
      if (selected == 0) {
        return true;
      }
      thread::MutexLock lock(&shared.mu);
      return shared.result.has_value();
    }

    thread::MutexLock lock(&shared.mu);
    while (!shared.result.has_value()) {
      if (!shared.cv.has_value()) {
        shared.cv.emplace();
      }
      if (shared.cv->WaitWithDeadline(&shared.mu, deadline) &&
          !shared.result.has_value()) {
        return false;
      }
    }
    return true;
  }

  /**
   * @brief Run @p callback once when the result becomes available.
   *
   * The callback runs immediately when the future is already ready. It must
   * not retain the referenced StatusOr beyond the callback invocation.
   */
  void OnReady(
      absl::AnyInvocable<void(const absl::StatusOr<T>&)> callback) const {
    if (callback == nullptr) {
      return;
    }
    if (const auto* ready = std::get_if<kReady>(&state_); ready != nullptr) {
      internal::InvokeFutureCallback<T>(std::move(callback), *ready);
      return;
    }
    const auto* state = std::get_if<kPending>(&state_);
    if (state == nullptr || *state == nullptr) {
      absl::StatusOr<T> invalid;
      invalid.AssignStatus(
          absl::FailedPreconditionError("Future is not valid"));
      internal::InvokeFutureCallback<T>(std::move(callback), invalid);
      return;
    }
    if (const auto* published = (*state)->TryGetPublished();
        published != nullptr) {
      internal::InvokeFutureCallback<T>(std::move(callback), *published);
      return;
    }
    const absl::StatusOr<T>* absl_nullable ready_result = nullptr;
    {
      thread::MutexLock lock(&(*state)->mu);
      if (!(*state)->result.has_value()) {
        (*state)->callbacks.push_back(std::move(callback));
        return;
      }
      ready_result = &*(*state)->result;
    }
    internal::InvokeFutureCallback<T>(std::move(callback), *ready_result);
  }

 private:
  static constexpr size_t kEmpty = 0;
  static constexpr size_t kReady = 1;
  static constexpr size_t kPending = 2;

  struct InlineReadyTag {};

  void SetCancellationCallbackForExecutor(std::function<void()> cancel) {
    const auto* state = std::get_if<kPending>(&state_);
    if (state == nullptr || *state == nullptr) {
      return;
    }
    thread::MutexLock lock(&(*state)->mu);
    if (!(*state)->result.has_value()) {
      (*state)->cancel = std::move(cancel);
    }
  }

  explicit Future(std::shared_ptr<internal::FutureState<T>> state) {
    if (state != nullptr) {
      state_.template emplace<kPending>(std::move(state));
    }
  }

  explicit Future(InlineReadyTag, absl::StatusOr<T> result)
      : state_(std::in_place_index<kReady>, std::move(result)) {}

  std::variant<std::monostate, absl::StatusOr<T>,
               std::shared_ptr<internal::FutureState<T>>>
      state_;

  friend class Promise<T>;
  friend class SharedPromise<T>;
  template <typename U>
  friend Future<U> CompletedFuture(absl::StatusOr<U> result);
  template <typename U>
  friend absl::StatusOr<U> Await(const Future<U>& future,
                                 CancellationToken cancel, absl::Time deadline,
                                 bool cancel_future_on_abort);
  template <typename U>
  friend Future<U> Submit(absl::AnyInvocable<absl::StatusOr<U>() &&> work,
                          thread::TreeOptions tree_options);
  template <typename U>
  friend Future<U> SubmitWithCancellationHook(
      absl::AnyInvocable<absl::StatusOr<U>() &&> work,
      std::function<void()> cancellation_hook,
      thread::TreeOptions tree_options);
  friend Future<Unit> SubmitTask(absl::AnyInvocable<absl::Status() &&> work,
                                 thread::TreeOptions tree_options);
};

/**
 * @brief Move-only producer for a Future result.
 *
 * Obtain the consumer handle with future(), then complete the promise exactly
 * once with SetValue(), SetStatus(), or SetResult(). Destroying an incomplete
 * promise publishes a Cancelled status so agent pipelines cannot wait forever
 * on an abandoned operation.
 */
template <typename T>
class Promise {
 public:
  Promise() : state_(std::make_shared<internal::FutureState<T>>()) {}

  Promise(const Promise&) = delete;
  Promise& operator=(const Promise&) = delete;

  /// Transfer responsibility for completing or abandoning the shared state.
  Promise(Promise&& other) noexcept : state_(std::move(other.state_)) {}

  /// Abandon this state, then take responsibility for @p other's state.
  Promise& operator=(Promise&& other) noexcept {
    if (this != &other) {
      Abandon();
      state_ = std::move(other.state_);
    }
    return *this;
  }

  ~Promise() { Abandon(); }

  /// Return a consumer handle sharing this promise's completion state.
  [[nodiscard]] Future<T> future() const { return Future<T>(state_); }

  /// Transfer ownership of this promise's completion state into a copyable
  /// SharedPromise without adding another heap allocation. After Share(),
  /// destroying this Promise will not abandon the state.
  [[nodiscard]] SharedPromise<T> Share() noexcept;

  /// Install the operation invoked when a consumer calls Future::Cancel().
  absl::Status SetCancellationCallback(std::function<void()> cancel) {
    const std::shared_ptr<internal::FutureState<T>> state = state_;
    if (state == nullptr) {
      return absl::FailedPreconditionError("Promise is not valid");
    }
    return state->SetCancellationCallback(std::move(cancel));
  }

  /// Complete successfully with @p value.
  absl::Status SetValue(T value) {
    const std::shared_ptr<internal::FutureState<T>> state = state_;
    if (state == nullptr) {
      return absl::FailedPreconditionError("Promise is not valid");
    }
    return state->SetValue(std::move(value));
  }

  /// Complete with a non-OK status.
  absl::Status SetStatus(absl::Status status) {
    const std::shared_ptr<internal::FutureState<T>> state = state_;
    if (state == nullptr) {
      return absl::FailedPreconditionError("Promise is not valid");
    }
    return state->SetStatus(std::move(status));
  }

  /// Complete with either a value or an error, waking every observer.
  absl::Status SetResult(absl::StatusOr<T> result) {
    const std::shared_ptr<internal::FutureState<T>> state = state_;
    if (state == nullptr) {
      return absl::FailedPreconditionError("Promise is not valid");
    }
    return state->SetResult(std::move(result));
  }

 private:
  void Abandon() {
    const std::shared_ptr<internal::FutureState<T>> state = std::move(state_);
    if (state == nullptr) {
      return;
    }
    bool complete = false;
    {
      thread::MutexLock lock(&state->mu);
      complete = state->result.has_value();
    }
    // Never release the last state owner while its embedded mutex is locked.
    if (complete) {
      return;
    }
    state->SetStatus(absl::CancelledError("Promise was abandoned"))
        .IgnoreError();
  }

  std::shared_ptr<internal::FutureState<T>> state_;
};

/**
 * @brief Copyable single-allocation producer handle for a Future result.
 *
 * Wraps the shared `FutureState<T>` directly without a second heap allocation
 * around `Promise<T>`. Destroying a copy does not auto-abandon; call Abandon()
 * explicitly when tearing down an incomplete shared producer.
 */
template <typename T>
class SharedPromise {
 public:
  SharedPromise() : state_(std::make_shared<internal::FutureState<T>>()) {}

  SharedPromise(const SharedPromise&) = default;
  SharedPromise& operator=(const SharedPromise&) = default;
  SharedPromise(SharedPromise&&) noexcept = default;
  SharedPromise& operator=(SharedPromise&&) noexcept = default;
  ~SharedPromise() = default;

  /// Whether this handle owns a shared completion state.
  [[nodiscard]] bool valid() const noexcept { return state_ != nullptr; }

  /// Return a consumer handle sharing this promise's completion state.
  [[nodiscard]] Future<T> future() const { return Future<T>(state_); }

  /// Install the operation invoked when a consumer calls Future::Cancel().
  absl::Status SetCancellationCallback(std::function<void()> cancel) const {
    const std::shared_ptr<internal::FutureState<T>> state = state_;
    if (state == nullptr) {
      return absl::FailedPreconditionError("Promise is not valid");
    }
    return state->SetCancellationCallback(std::move(cancel));
  }

  /// Complete successfully with @p value.
  absl::Status SetValue(T value) const {
    const std::shared_ptr<internal::FutureState<T>> state = state_;
    if (state == nullptr) {
      return absl::FailedPreconditionError("Promise is not valid");
    }
    return state->SetValue(std::move(value));
  }

  /// Complete with a non-OK status.
  absl::Status SetStatus(absl::Status status) const {
    const std::shared_ptr<internal::FutureState<T>> state = state_;
    if (state == nullptr) {
      return absl::FailedPreconditionError("Promise is not valid");
    }
    return state->SetStatus(std::move(status));
  }

  /// Complete with either a value or an error, waking every observer.
  absl::Status SetResult(absl::StatusOr<T> result) const {
    const std::shared_ptr<internal::FutureState<T>> state = state_;
    if (state == nullptr) {
      return absl::FailedPreconditionError("Promise is not valid");
    }
    return state->SetResult(std::move(result));
  }

  /// Complete a Unit promise from @p status: OK publishes Unit{}, non-OK fails.
  absl::Status SetUnitStatus(
      absl::Status status) const requires std::same_as<T, Unit> {
    if (status.ok()) {
      return SetValue(Unit{});
    }
    return SetStatus(std::move(status));
  }

  /// Explicitly abandon an incomplete shared promise with a failure status.
  void Abandon(absl::Status status =
                   absl::CancelledError("Promise was abandoned")) const {
    const std::shared_ptr<internal::FutureState<T>> state = state_;
    if (state == nullptr) {
      return;
    }
    if (status.ok()) {
      status = absl::CancelledError("Promise was abandoned");
    }
    state->SetStatus(std::move(status)).IgnoreError();
  }

 private:
  explicit SharedPromise(
      std::shared_ptr<internal::FutureState<T>> state) noexcept
      : state_(std::move(state)) {}

  std::shared_ptr<internal::FutureState<T>> state_;

  friend class Promise<T>;
};

template <typename T>
SharedPromise<T> Promise<T>::Share() noexcept {
  return SharedPromise<T>(std::move(state_));
}

/// Complete a Promise<Unit> from @p status: OK publishes Unit{}, non-OK fails.
inline absl::Status ResolveTask(Promise<Unit>* absl_nonnull promise,
                                absl::Status status) {
  if (status.ok()) {
    return promise->SetValue(Unit{});
  }
  return promise->SetStatus(std::move(status));
}

/// Complete a SharedPromise<Unit> from @p status: OK publishes Unit{}, non-OK
/// fails.
inline absl::Status ResolveTask(const SharedPromise<Unit>* absl_nonnull promise,
                                absl::Status status) {
  return promise->SetUnitStatus(std::move(status));
}

/// Return an already-completed future containing @p result.
template <typename T>
Future<T> CompletedFuture(absl::StatusOr<T> result) {
  return Future<T>(typename Future<T>::InlineReadyTag{}, std::move(result));
}

/// Return an already-successful future containing @p value.
template <typename T>
Future<T> ReadyFuture(T value) {
  return CompletedFuture<T>(absl::StatusOr<T>(std::move(value)));
}

/// Return an already-failed future containing @p status.
template <typename T>
Future<T> FailedFuture(absl::Status status) {
  if (status.ok()) {
    status = absl::InternalError("FailedFuture requires a non-OK status");
  }
  absl::StatusOr<T> result;
  result.AssignStatus(std::move(status));
  return CompletedFuture<T>(std::move(result));
}

/// Asynchronous operation whose only successful result is completion itself.
using Task = Future<Unit>;

/// Return an already-successful Task.
inline Task ReadyTask() {
  return ReadyFuture(Unit{});
}

/// Return an already-failed Task.
inline Task FailedTask(absl::Status status) {
  return FailedFuture<Unit>(std::move(status));
}

/**
 * @brief
 *   Continue with @p transform once @p future completes, without a fiber.
 *
 * `Submit([f]{ return g(f.Await()); })` needs a worker only because Await()
 * blocks; @p transform does not. This runs it on whichever thread completes
 * @p future, or immediately on this one when @p future is already complete, so
 * the continuation costs no handoff to the worker pool, which is otherwise the
 * dominant cost of the layers built out of it.
 *
 * Two obligations come with that. @p transform must not block: it may run on a
 * pooled fiber with a small stack or on a transport's own thread, and it runs
 * before the completing side gets on with its work. And it must not assume a
 * thread; see a11/concurrency/inline_pump.h for why.
 *
 * @param future
 *   The operation to continue from.
 * @param transform
 *   Called with @p future's result, returning the continued result.
 * @return
 *   A Future for @p transform's result, cancellable through to @p future.
 */
template <typename T, typename Fn>
auto Then(const Future<T>& future, Fn transform) -> Future<
    typename std::invoke_result_t<Fn, const absl::StatusOr<T>&>::value_type> {
  using Result = std::invoke_result_t<Fn, const absl::StatusOr<T>&>;
  using U = typename Result::value_type;

  if (future.IsReady()) {
    return CompletedFuture<U>(transform(future.Await()));
  }

  Promise<U> promise;
  Future<U> continued = promise.future();
  promise.SetCancellationCallback([future]() mutable { (void)future.Cancel(); })
      .IgnoreError();
  future.OnReady(
      [promise = std::move(promise), transform = std::move(transform)](
          const absl::StatusOr<T>& result) mutable {
        promise.SetResult(transform(result)).IgnoreError();
      });
  return continued;
}

/**
 * @brief Continue asynchronously with a Future-returning @p next without
 *   allocating a fiber.
 *
 * Runs @p next inline when @p future settles and adopts the returned Future<U>
 * into the outer returned Future<U>. Cancellation forwards to whichever stage
 * (outer @p future or inner returned Future<U>) is currently live, including
 * when Cancel() races with the transition between stages.
 */
template <typename T, typename Fn>
auto ThenAsync(const Future<T>& future, Fn next)
    -> std::invoke_result_t<Fn, const absl::StatusOr<T>&> {
  using InnerFuture = std::invoke_result_t<Fn, const absl::StatusOr<T>&>;
  using U = typename internal::FutureValueType<InnerFuture>::type;

  if (future.IsReady()) {
    InnerFuture inner;
    const absl::Status raised = exception_guard::Attempt(
        [&] { inner = std::move(next)(future.Await()); },
        "ThenAsync continuation");
    if (!raised.ok()) {
      return FailedFuture<U>(raised);
    }
    return inner;
  }

  struct CancelState {
    explicit CancelState(Future<T> first_future)
        : first(std::move(first_future)) {}

    thread::Mutex mu;
    bool cancelled ABSL_GUARDED_BY(mu) = false;
    Future<T> first ABSL_GUARDED_BY(mu);
    Future<U> second ABSL_GUARDED_BY(mu);
  };

  SharedPromise<U> promise;
  Future<U> continued = promise.future();
  auto cancel_state = std::make_shared<CancelState>(future);
  promise
      .SetCancellationCallback([cancel_state]() {
        Future<T> first_to_cancel;
        Future<U> second_to_cancel;
        {
          thread::MutexLock lock(&cancel_state->mu);
          cancel_state->cancelled = true;
          first_to_cancel = cancel_state->first;
          second_to_cancel = cancel_state->second;
        }
        if (first_to_cancel.valid()) {
          first_to_cancel.Cancel().IgnoreError();
        }
        if (second_to_cancel.valid()) {
          second_to_cancel.Cancel().IgnoreError();
        }
      })
      .IgnoreError();

  future.OnReady([promise, cancel_state, next = std::move(next)](
                     const absl::StatusOr<T>& result) mutable {
    {
      thread::MutexLock lock(&cancel_state->mu);
      cancel_state->first = Future<T>{};
    }

    InnerFuture inner;
    const absl::Status raised = exception_guard::Attempt(
        [&] {
          Fn continuation = std::move(next);
          inner = std::move(continuation)(result);
        },
        "ThenAsync continuation");
    if (!raised.ok()) {
      promise.SetStatus(raised).IgnoreError();
      return;
    }
    if (!inner.valid()) {
      promise
          .SetStatus(absl::FailedPreconditionError(
              "ThenAsync continuation returned an invalid Future"))
          .IgnoreError();
      return;
    }
    if (inner.IsReady()) {
      promise.SetResult(inner.Await()).IgnoreError();
      return;
    }

    bool already_cancelled = false;
    {
      thread::MutexLock lock(&cancel_state->mu);
      already_cancelled = cancel_state->cancelled;
      if (!already_cancelled) {
        cancel_state->second = inner;
      }
    }
    if (already_cancelled) {
      inner.Cancel().IgnoreError();
    }

    inner.OnReady(
        [promise, cancel_state](const absl::StatusOr<U>& inner_result) {
          {
            thread::MutexLock lock(&cancel_state->mu);
            cancel_state->second = Future<U>{};
          }
          promise.SetResult(inner_result).IgnoreError();
        });
  });

  return continued;
}

/**
 * @brief Stackless join over @p tasks (zero fibers allocated).
 *
 * Waits until every task in @p tasks settles and resolves with the first
 * observed error status (or Unit{} if all succeed). Cancel() forwards to all
 * tasks.
 */
inline Task WhenAll(std::vector<Task> tasks) {
  if (tasks.empty()) {
    return ReadyTask();
  }
  if (tasks.size() == 1) {
    return std::move(tasks.front());
  }

  struct WhenAllState {
    explicit WhenAllState(size_t count) : remaining(count) {}

    std::atomic<size_t> remaining;
    thread::Mutex mu;
    absl::Status first_error ABSL_GUARDED_BY(mu);
    SharedPromise<Unit> promise;
  };

  auto state = std::make_shared<WhenAllState>(tasks.size());
  Task all = state->promise.future();
  for (const Task& task : tasks) {
    task.OnReady([state](const absl::StatusOr<Unit>& result) {
      if (!result.ok()) {
        thread::MutexLock lock(&state->mu);
        if (state->first_error.ok()) {
          state->first_error = result.status();
        }
      }
      if (state->remaining.fetch_sub(1, std::memory_order_acq_rel) == 1) {
        absl::Status final_status;
        {
          thread::MutexLock lock(&state->mu);
          final_status = std::move(state->first_error);
        }
        ResolveTask(&state->promise, std::move(final_status)).IgnoreError();
      }
    });
  }
  state->promise
      .SetCancellationCallback([tasks = std::move(tasks)]() {
        for (const Task& task : tasks) {
          task.Cancel().IgnoreError();
        }
      })
      .IgnoreError();
  return all;
}

/**
 * @brief Stackless join collecting every settled result in exact input order.
 *
 * Waits until all futures in @p futures settle (whether value or error) and
 * resolves with a vector of their results at the corresponding indices.
 * Cancel() forwards to all futures. Zero fibers allocated.
 */
template <typename T>
Future<std::vector<absl::StatusOr<T>>> WhenAllSettled(
    std::vector<Future<T>> futures) {
  if (futures.empty()) {
    return ReadyFuture(std::vector<absl::StatusOr<T>>{});
  }

  struct WhenAllSettledState {
    explicit WhenAllSettledState(size_t count)
        : remaining(count), results(count) {}

    std::atomic<size_t> remaining;
    std::vector<absl::StatusOr<T>> results;
    SharedPromise<std::vector<absl::StatusOr<T>>> promise;
  };

  auto state = std::make_shared<WhenAllSettledState>(futures.size());
  Future<std::vector<absl::StatusOr<T>>> all = state->promise.future();
  for (size_t index = 0; index < futures.size(); ++index) {
    futures[index].OnReady([state, index](const absl::StatusOr<T>& result) {
      state->results[index] = result;
      if (state->remaining.fetch_sub(1, std::memory_order_acq_rel) == 1) {
        state->promise.SetValue(std::move(state->results)).IgnoreError();
      }
    });
  }
  state->promise
      .SetCancellationCallback([futures = std::move(futures)]() {
        for (const Future<T>& future : futures) {
          future.Cancel().IgnoreError();
        }
      })
      .IgnoreError();
  return all;
}

/**
 * @brief Stackless race resolving with the first future in @p futures to
 *   settle.
 *
 * Returns FailedFuture(InvalidArgumentError) if @p futures is empty. Otherwise
 * resolves with `{winning_index, winning_result}`. If @p cancel_others is true,
 * cancels every other future outside any lock before settling the returned
 * future. Outer Cancel() cancels all futures. Zero fibers allocated.
 */
template <typename T>
Future<std::pair<size_t, absl::StatusOr<T>>> WhenAny(
    std::vector<Future<T>> futures, bool cancel_others = false) {
  using Winner = std::pair<size_t, absl::StatusOr<T>>;

  if (futures.empty()) {
    return FailedFuture<Winner>(
        absl::InvalidArgumentError("WhenAny requires at least one Future"));
  }

  for (size_t index = 0; index < futures.size(); ++index) {
    if (futures[index].IsReady()) {
      absl::StatusOr<T> winner = futures[index].Await();
      if (cancel_others) {
        for (size_t other = 0; other < futures.size(); ++other) {
          if (other != index) {
            futures[other].Cancel().IgnoreError();
          }
        }
      }
      return ReadyFuture(Winner(index, std::move(winner)));
    }
  }

  struct WhenAnyState {
    WhenAnyState(std::vector<Future<T>> input, bool cancel_others_on_win,
                 SharedPromise<Winner> out)
        : cancel_others(cancel_others_on_win),
          futures(std::move(input)),
          promise(std::move(out)) {}

    const bool cancel_others;
    std::atomic<bool> settled{false};
    thread::Mutex mu;
    std::vector<Future<T>> futures ABSL_GUARDED_BY(mu);
    SharedPromise<Winner> promise ABSL_GUARDED_BY(mu);
  };

  SharedPromise<Winner> promise;
  Future<Winner> any = promise.future();
  auto state = std::make_shared<WhenAnyState>(futures, cancel_others, promise);
  std::weak_ptr<WhenAnyState> weak_state = state;
  promise
      .SetCancellationCallback([weak_state = std::move(weak_state)]() {
        const std::shared_ptr<WhenAnyState> locked = weak_state.lock();
        if (locked == nullptr) {
          return;
        }
        std::vector<Future<T>> to_cancel;
        {
          thread::MutexLock lock(&locked->mu);
          to_cancel = locked->futures;
        }
        for (const Future<T>& future : to_cancel) {
          future.Cancel().IgnoreError();
        }
      })
      .IgnoreError();

  for (size_t index = 0; index < futures.size(); ++index) {
    if (state->settled.load(std::memory_order_acquire)) {
      break;
    }
    futures[index].OnReady([state, index](const absl::StatusOr<T>& result) {
      if (state->settled.exchange(true, std::memory_order_acq_rel)) {
        return;
      }
      std::vector<Future<T>> to_cancel;
      SharedPromise<Winner> out;
      {
        thread::MutexLock lock(&state->mu);
        out = std::move(state->promise);
        if (state->cancel_others) {
          to_cancel.swap(state->futures);
        } else {
          state->futures.clear();
        }
      }
      for (size_t other = 0; other < to_cancel.size(); ++other) {
        if (other != index) {
          to_cancel[other].Cancel().IgnoreError();
        }
      }
      to_cancel.clear();
      out.SetValue(Winner(index, result)).IgnoreError();
    });
  }
  return any;
}

/**
 * @brief Wait for @p future with cooperative `CancellationToken` and deadline
 *   support on both fibers and plain OS threads (zero fibers, zero polling).
 *
 * When the wait aborts due to @p cancel, calling-fiber cancellation, or
 * @p deadline expiry, optionally forwards `future.Cancel()` if
 * @p cancel_future_on_abort is true and returns the abort reason as the outer
 * `StatusOr` error (even when `T` is `absl::Status`).
 */
template <typename T>
absl::StatusOr<T> Await(const Future<T>& future, CancellationToken cancel,
                        absl::Time deadline, bool cancel_future_on_abort) {
  if (const auto* ready = std::get_if<Future<T>::kReady>(&future.state_);
      ready != nullptr) {
    return *ready;
  }
  const auto failed = [](absl::Status status) {
    // The StatusOr<Status> value constructor would turn this into data.
    absl::StatusOr<T> result;
    result.AssignStatus(std::move(status));
    return result;
  };
  const auto* state = std::get_if<Future<T>::kPending>(&future.state_);
  if (state == nullptr || *state == nullptr) {
    return failed(absl::FailedPreconditionError("Future is not valid"));
  }
  const std::shared_ptr<internal::FutureState<T>> state_ref = *state;
  internal::FutureState<T>& shared = *state_ref;
  {
    thread::MutexLock lock(&shared.mu);
    if (shared.result.has_value()) {
      return *shared.result;
    }
  }

  if (!cancel.CanBeCancelled()) {
    absl::StatusOr<T> result = future.Await(deadline);
    if (cancel_future_on_abort && !result.ok() && !future.IsReady()) {
      future.Cancel().IgnoreError();
    }
    return result;
  }

  if (cancel.IsCancelled()) {
    if (cancel_future_on_abort) {
      future.Cancel().IgnoreError();
    }
    return failed(cancel.Status());
  }

  if (thread::GetPerThreadFiberPtr() != nullptr) {
    const int selected = thread::SelectUntil(
        deadline,
        {thread::OnCancel(), cancel.OnCancel(), future.OnReadyCase()});
    if (selected == 2) {
      return future.Await();
    }
    if (cancel_future_on_abort) {
      future.Cancel().IgnoreError();
    }
    if (selected == 1) {
      return failed(cancel.Status());
    }
    if (selected == 0) {
      return failed(absl::CancelledError("Future wait cancelled"));
    }
    return failed(
        absl::DeadlineExceededError("Future was not ready before deadline"));
  }

  absl::Status wait_status;
  {
    thread::MutexLock lock(&shared.mu);
    while (!shared.result.has_value()) {
      if (!shared.cv.has_value()) {
        shared.cv.emplace();
      }
      wait_status = WaitCancelable(&*shared.cv, &shared.mu, deadline, cancel);
      if (!wait_status.ok()) {
        if (shared.result.has_value()) {
          return *shared.result;
        }
        break;
      }
    }
    if (shared.result.has_value()) {
      return *shared.result;
    }
  }
  if (cancel_future_on_abort) {
    future.Cancel().IgnoreError();
  }
  return failed(std::move(wait_status));
}

/**
 * @brief Stackless timer Task completing at @p deadline (zero fibers
 *   allocated).
 *
 * Cancels immediately if @p cancel fires (preserving `cancel.Status()`) or if
 * `Task::Cancel()` is invoked (resolving with `CancelledError`).
 */
inline Task DelayUntil(absl::Time deadline, CancellationToken cancel = {}) {
  if (cancel.IsCancelled()) {
    return FailedTask(cancel.Status());
  }
  if (deadline <= absl::Now()) {
    return ReadyTask();
  }

  struct DelayState final {
    std::atomic<bool> settled{false};
    thread::Mutex mu;
    thread::Timer timer ABSL_GUARDED_BY(mu);
    std::unique_ptr<CancellationCallback> cancel_cb ABSL_GUARDED_BY(mu);
    SharedPromise<Unit> promise ABSL_GUARDED_BY(mu);

    void Finish(absl::Status status) {
      if (settled.exchange(true, std::memory_order_acq_rel)) {
        return;
      }
      thread::Timer timer_to_cancel;
      std::unique_ptr<CancellationCallback> cb_to_destroy;
      SharedPromise<Unit> out;
      {
        thread::MutexLock lock(&mu);
        timer_to_cancel = std::move(timer);
        cb_to_destroy = std::move(cancel_cb);
        out = std::move(promise);
      }
      timer_to_cancel.Cancel();
      cb_to_destroy.reset();
      ResolveTask(&out, std::move(status)).IgnoreError();
    }
  };

  auto state = std::make_shared<DelayState>();
  SharedPromise<Unit> promise_handle;
  {
    thread::MutexLock lock(&state->mu);
    promise_handle = state->promise;
  }
  Task task = promise_handle.future();
  std::weak_ptr<DelayState> weak_state = state;

  if (deadline == absl::InfiniteFuture()) {
    // No timer owns `state`; retain `state` in the cancellation callback until
    // settlement clears `FutureState::cancel` and `state->promise`.
    promise_handle
        .SetCancellationCallback([state]() {
          state->Finish(absl::CancelledError("Delay cancelled"));
        })
        .IgnoreError();
  } else {
    promise_handle
        .SetCancellationCallback([weak_state]() {
          if (const std::shared_ptr<DelayState> locked = weak_state.lock();
              locked != nullptr) {
            locked->Finish(absl::CancelledError("Delay cancelled"));
          }
        })
        .IgnoreError();

    thread::Timer timer = thread::ScheduleAt(
        deadline, [state]() { state->Finish(absl::OkStatus()); });
    {
      thread::MutexLock lock(&state->mu);
      if (!state->settled.load(std::memory_order_acquire)) {
        state->timer = std::move(timer);
      }
    }
  }

  if (cancel.CanBeCancelled() &&
      !state->settled.load(std::memory_order_acquire)) {
    auto cb =
        std::make_unique<CancellationCallback>(cancel, [weak_state, cancel]() {
          if (const std::shared_ptr<DelayState> locked = weak_state.lock();
              locked != nullptr) {
            locked->Finish(cancel.Status());
          }
        });
    if (cb->IsArmed()) {
      bool already_settled = false;
      {
        thread::MutexLock lock(&state->mu);
        if (state->settled.load(std::memory_order_acquire)) {
          already_settled = true;
        } else {
          state->cancel_cb = std::move(cb);
        }
      }
      if (already_settled) {
        cb.reset();
      }
    }
  }

  return task;
}

/**
 * @brief Stackless timer Task completing after @p duration (zero fibers
 *   allocated).
 */
inline Task Delay(absl::Duration duration, CancellationToken cancel = {}) {
  if (cancel.IsCancelled()) {
    return FailedTask(cancel.Status());
  }
  if (duration <= absl::ZeroDuration()) {
    return ReadyTask();
  }
  if (duration == absl::InfiniteDuration()) {
    return DelayUntil(absl::InfiniteFuture(), std::move(cancel));
  }
  return DelayUntil(absl::Now() + duration, std::move(cancel));
}

/**
 * @brief Stackless timeout combinator racing @p future against @p timeout
 *   (zero fibers allocated).
 *
 * Returns @p future directly if it is invalid, already ready, or if
 * @p timeout is infinite. Otherwise races `future.OnReady` against a
 * stackless `thread::ScheduleAfter(timeout, ...)` timer:
 * - If @p future settles first, cancels the timer immediately and forwards
 *   @p future's result.
 * - If the timer fires first, optionally cancels @p future when
 *   @p cancel_on_timeout is true and fails with `DeadlineExceededError`.
 * - Outer `Cancel()` cancels both the timer and @p future.
 */
template <typename T>
Future<T> WithTimeout(Future<T> future, absl::Duration timeout,
                      bool cancel_on_timeout = true) {
  if (!future.valid() || future.IsReady() ||
      timeout == absl::InfiniteDuration()) {
    return future;
  }
  if (timeout <= absl::ZeroDuration()) {
    if (cancel_on_timeout) {
      future.Cancel().IgnoreError();
    }
    return FailedFuture<T>(absl::DeadlineExceededError("Future timed out"));
  }

  struct WithTimeoutState final {
    WithTimeoutState(Future<T> inner_future, bool cancel_inner_on_timeout)
        : cancel_on_timeout(cancel_inner_on_timeout),
          inner(std::move(inner_future)) {}

    const bool cancel_on_timeout;
    std::atomic<bool> settled{false};
    thread::Mutex mu;
    Future<T> inner ABSL_GUARDED_BY(mu);
    thread::Timer timer ABSL_GUARDED_BY(mu);
    SharedPromise<T> promise ABSL_GUARDED_BY(mu);

    void OnFutureReady(const absl::StatusOr<T>& result) {
      if (settled.exchange(true, std::memory_order_acq_rel)) {
        return;
      }
      thread::Timer timer_to_cancel;
      SharedPromise<T> out;
      {
        thread::MutexLock lock(&mu);
        timer_to_cancel = std::move(timer);
        inner = Future<T>{};
        out = std::move(promise);
      }
      timer_to_cancel.Cancel();
      out.SetResult(result).IgnoreError();
    }

    void OnTimeout() {
      if (settled.exchange(true, std::memory_order_acq_rel)) {
        return;
      }
      Future<T> inner_to_cancel;
      thread::Timer timer_to_release;
      SharedPromise<T> out;
      {
        thread::MutexLock lock(&mu);
        timer_to_release = std::move(timer);
        if (cancel_on_timeout) {
          inner_to_cancel = std::move(inner);
        } else {
          inner = Future<T>{};
        }
        out = std::move(promise);
      }
      timer_to_release.Cancel();
      if (inner_to_cancel.valid()) {
        inner_to_cancel.Cancel().IgnoreError();
      }
      out.SetStatus(absl::DeadlineExceededError("Future timed out"))
          .IgnoreError();
    }

    void OnOuterCancel() {
      Future<T> inner_to_cancel;
      thread::Timer timer_to_cancel;
      {
        thread::MutexLock lock(&mu);
        inner_to_cancel = inner;
        timer_to_cancel = std::move(timer);
      }
      timer_to_cancel.Cancel();
      if (inner_to_cancel.valid()) {
        inner_to_cancel.Cancel().IgnoreError();
      }
    }
  };

  auto state = std::make_shared<WithTimeoutState>(future, cancel_on_timeout);
  SharedPromise<T> promise_handle;
  {
    thread::MutexLock lock(&state->mu);
    promise_handle = state->promise;
  }
  Future<T> result_future = promise_handle.future();
  std::weak_ptr<WithTimeoutState> weak_state = state;

  promise_handle
      .SetCancellationCallback([weak_state]() {
        if (const std::shared_ptr<WithTimeoutState> locked = weak_state.lock();
            locked != nullptr) {
          locked->OnOuterCancel();
        }
      })
      .IgnoreError();

  future.OnReady([state](const absl::StatusOr<T>& result) {
    state->OnFutureReady(result);
  });

  if (!state->settled.load(std::memory_order_acquire)) {
    thread::Timer timer = thread::ScheduleAfter(timeout, [weak_state]() {
      if (const std::shared_ptr<WithTimeoutState> locked = weak_state.lock();
          locked != nullptr) {
        locked->OnTimeout();
      }
    });
    {
      thread::MutexLock lock(&state->mu);
      if (!state->settled.load(std::memory_order_acquire)) {
        state->timer = std::move(timer);
      }
    }
  }

  return result_future;
}

}  // namespace a11

#endif  // A11_CONCURRENCY_FUTURE_H_
