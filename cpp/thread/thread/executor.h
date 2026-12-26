/*
 * Copyright 2026 The Action Engine Authors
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

#ifndef THREAD_EXECUTOR_H_
#define THREAD_EXECUTOR_H_

#include <memory>
#include <utility>

#include <absl/functional/any_invocable.h>
#include <absl/time/clock.h>
#include <absl/time/time.h>

namespace thread {

namespace internal {
struct TimerEntry;
}  // namespace internal

// RAII handle for a stackless timer scheduled on Thread's shared worker pool
// (zero fiber allocated). Cancel() or destruction immediately destroys the
// pending callback (releasing captured state before the deadline) and prevents
// it from running if it has not yet fired.
class [[nodiscard]] Timer final {
 public:
  Timer() noexcept = default;
  Timer(Timer&& other) noexcept;
  Timer& operator=(Timer&& other) noexcept;

  ~Timer() { Cancel(); }

  Timer(const Timer&) = delete;
  Timer& operator=(const Timer&) = delete;

  // Cancels the timer if still pending, immediately destroying the captured
  // callback. Idempotent and safe to call concurrently with firing.
  void Cancel() noexcept;

  // Releases ownership so the timer fires even after this handle is destroyed.
  void Detach() noexcept;

  // Returns true if this handle still owns a pending, uncancelled timer.
  [[nodiscard]] bool Active() const noexcept;

 private:
  friend Timer ScheduleAt(absl::Time deadline,
                          absl::AnyInvocable<void() &&> work);

  explicit Timer(std::shared_ptr<internal::TimerEntry> entry) noexcept;

  std::shared_ptr<internal::TimerEntry> entry_;
};

// Runs a short, non-blocking callback on Thread's shared worker pool without
// allocating a fiber stack. Callbacks may start asynchronous work and register
// continuations, but must not wait synchronously for that work to finish.
void Post(absl::AnyInvocable<void() &&> work);

// Like Post(), but makes the callback runnable at or after `deadline`.
void PostAt(absl::Time deadline, absl::AnyInvocable<void() &&> work);

inline void PostAfter(absl::Duration delay,
                      absl::AnyInvocable<void() &&> work) {
  PostAt(absl::Now() + delay, std::move(work));
}

// Like PostAt()/PostAfter(), but returns a cancellable RAII Timer handle.
[[nodiscard]] Timer ScheduleAt(absl::Time deadline,
                               absl::AnyInvocable<void() &&> work);

[[nodiscard]] inline Timer ScheduleAfter(absl::Duration delay,
                                         absl::AnyInvocable<void() &&> work) {
  return ScheduleAt(absl::Now() + delay, std::move(work));
}

/**
 * @brief A lock a parking scheduler drops for the duration of the park.
 *
 * A thread that has run a fiber carries a scheduler, which parks the thread
 * when no fiber is runnable. A host runtime uses this guard to release a global
 * lock around that park.
 *
 * `acquire` runs after `release` returns, on the same thread, whether the park
 * ended in a wake or a timeout. Both must tolerate being called on a thread
 * without the host lock; the CPython pair reads `PyGILState_Check()`. Install
 * the callbacks once, before fibers run. The callback interface keeps `thread`
 * independent of the host runtime.
 */
struct SchedulerParkGuard {
  /// Drops the host lock and returns what `acquire` needs to restore it.
  absl::AnyInvocable<void*() const> release;
  /// Restores the host lock from what `release` returned.
  absl::AnyInvocable<void(void*) const> acquire;
};

/// Installs the pair the fiber schedulers drop around a park. A default-built
/// guard removes it.
void SetSchedulerParkGuard(SchedulerParkGuard guard);

}  // namespace thread

#endif  // THREAD_EXECUTOR_H_
