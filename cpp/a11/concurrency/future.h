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

#include "a11/exception_guard.h"
#include "thread/boost_primitives.h"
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

namespace internal {

template <typename T>
struct FutureState {
  mutable thread::Mutex mu;
  std::optional<thread::CondVar> cv ABSL_GUARDED_BY(mu);
  std::optional<absl::StatusOr<T>> result ABSL_GUARDED_BY(mu);
  std::function<void()> cancel ABSL_GUARDED_BY(mu);
  std::optional<thread::PermanentEvent> event ABSL_GUARDED_BY(mu);
  std::vector<absl::AnyInvocable<void(const absl::StatusOr<T>&)>> callbacks
      ABSL_GUARDED_BY(mu);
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

  /// Whether the producer has published either a value or an error.
  [[nodiscard]] bool IsReady() const {
    if (state_.index() == kReady) {
      return true;
    }
    const auto* state = std::get_if<kPending>(&state_);
    if (state == nullptr || *state == nullptr) {
      return false;
    }
    thread::MutexLock lock(&(*state)->mu);
    return (*state)->result.has_value();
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
    std::function<void()> cancel;
    {
      thread::MutexLock lock(&(*state)->mu);
      if ((*state)->result.has_value()) {
        return absl::OkStatus();
      }
      cancel = (*state)->cancel;
    }

    if (cancel == nullptr) {
      return absl::UnimplementedError(
          "This Future does not have a cancellation source");
    }

    return exception_guard::Attempt([&] { cancel(); }, "Future cancellation");
  }

  /**
   * @brief Wait for and return the result up to an absolute deadline.
   *
   * A timeout or cancellation of the waiting fiber does not itself overwrite
   * the producer's result; another observer may continue waiting.
   * Wait failures remain outer errors when T is absl::Status; a producer uses
   * SetValue() to publish a Status as data.
   */
  absl::StatusOr<T> Await(absl::Time deadline = absl::InfiniteFuture()) const {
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
    {
      thread::MutexLock lock(&shared.mu);
      if (shared.result.has_value()) {
        return *shared.result;
      }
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
  template <typename U>
  friend Future<U> CompletedFuture(absl::StatusOr<U> result);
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

  /// Install the operation invoked when a consumer calls Future::Cancel().
  absl::Status SetCancellationCallback(std::function<void()> cancel) {
    if (state_ == nullptr) {
      return absl::FailedPreconditionError("Promise is not valid");
    }
    thread::MutexLock lock(&state_->mu);
    if (state_->result.has_value()) {
      return absl::FailedPreconditionError("Promise is already complete");
    }
    state_->cancel = std::move(cancel);
    return absl::OkStatus();
  }

  /// Complete successfully with @p value.
  absl::Status SetValue(T value) {
    return SetResult(absl::StatusOr<T>(std::move(value)));
  }

  /// Complete with a non-OK status.
  absl::Status SetStatus(absl::Status status) {
    if (status.ok()) {
      return absl::InvalidArgumentError(
          "SetStatus requires a non-OK status; use SetValue for success");
    }
    absl::StatusOr<T> result;
    result.AssignStatus(std::move(status));
    return SetResult(std::move(result));
  }

  /// Complete with either a value or an error, waking every observer.
  absl::Status SetResult(absl::StatusOr<T> result) {
    if (state_ == nullptr) {
      return absl::FailedPreconditionError("Promise is not valid");
    }
    std::vector<absl::AnyInvocable<void(const absl::StatusOr<T>&)>> callbacks;
    const absl::StatusOr<T>* absl_nullable published = nullptr;
    thread::PermanentEvent* event = nullptr;
    thread::CondVar* cv = nullptr;
    {
      thread::MutexLock lock(&state_->mu);
      if (state_->result.has_value()) {
        return absl::AlreadyExistsError("Promise has already been completed");
      }
      state_->result.emplace(std::move(result));
      state_->cancel = {};
      published = &*state_->result;
      event = state_->event.has_value() ? &*state_->event : nullptr;
      cv = state_->cv.has_value() ? &*state_->cv : nullptr;
      callbacks.swap(state_->callbacks);
    }
    if (event != nullptr) {
      event->Notify();
    }
    if (cv != nullptr) {
      cv->SignalAll();
    }
    for (auto& callback : callbacks) {
      internal::InvokeFutureCallback<T>(std::move(callback), *published);
    }
    return absl::OkStatus();
  }

 private:
  void Abandon() {
    if (state_ == nullptr) {
      return;
    }
    bool complete = false;
    {
      thread::MutexLock lock(&state_->mu);
      complete = state_->result.has_value();
    }
    // Never release the last state owner while its embedded mutex is locked.
    if (complete) {
      state_.reset();
      return;
    }
    SetStatus(absl::CancelledError("Promise was abandoned")).IgnoreError();
    state_.reset();
  }

  std::shared_ptr<internal::FutureState<T>> state_;
};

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

}  // namespace a11

#endif  // A11_CONCURRENCY_FUTURE_H_
