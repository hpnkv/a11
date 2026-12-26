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
 * @brief Structured concurrency owner for A11 fibers and Tasks.
 *
 * TaskGroup bounds the lifetime of spawned and externally tracked `a11::Task`
 * operations to its own scope. Destruction cancels every active task and
 * uninterruptibly joins them before returning, preventing use-after-free of
 * stack captures even when the calling fiber has been cancelled.
 */

#ifndef A11_CONCURRENCY_TASK_GROUP_H_
#define A11_CONCURRENCY_TASK_GROUP_H_

#include <cstddef>
#include <memory>

#include <absl/functional/any_invocable.h>
#include <absl/status/status.h>
#include <absl/status/statusor.h>
#include <absl/time/time.h>

#include "a11/concurrency/future.h"
#include "thread/fiber.h"

namespace a11 {

/// Failure-handling policy for tasks owned by a TaskGroup.
enum class TaskGroupPolicy {
  /// Join every task even after an error; return the first observed error.
  kRunToCompletion,
  /// First non-OK task seals the group and cancels all running siblings.
  kFailFast,
};

/**
 * @brief Structured concurrency scope for fibers and external `a11::Task`s.
 *
 * Completed tasks unlink themselves in O(1) via `Task::OnReady()` without
 * polling or linear scans. `Join()` and `~TaskGroup()` wait uninterruptibly
 * (ignoring `thread::OnCancel()` of the calling fiber) so child tasks can
 * never outlive stack variables declared before the `TaskGroup`.
 */
class TaskGroup final {
 public:
  explicit TaskGroup(TaskGroupPolicy policy = TaskGroupPolicy::kRunToCompletion,
                     thread::TreeOptions default_tree_options = {});
  /// Cancels all active tasks and uninterruptibly joins until none remain.
  ~TaskGroup();

  TaskGroup(const TaskGroup&) = delete;
  TaskGroup& operator=(const TaskGroup&) = delete;
  TaskGroup(TaskGroup&&) = delete;
  TaskGroup& operator=(TaskGroup&&) = delete;

  /// Spawns a tracked task on A11's fiber pool, merging non-default fields of
  /// @p overrides onto the group's default `TreeOptions`. Rejects with
  /// `CancelledError` after `Seal()`, `CancelAll()`, or a `kFailFast` failure.
  absl::StatusOr<Task> Spawn(absl::AnyInvocable<absl::Status() &&> work,
                             thread::TreeOptions overrides = {});

  /// Adopts an externally-created `Task` into the group's uninterruptible join
  /// barrier. Already-ready tasks record any error (and trigger `kFailFast` if
  /// configured) without entering the active map. Rejects with `CancelledError`
  /// after `Seal()`, `CancelAll()`, or a `kFailFast` failure.
  absl::Status Track(Task task);

  /// Stops admitting new tasks while letting currently active tasks complete.
  void Seal();

  /// Seals the group and requests cancellation on every currently active task
  /// outside the internal lock.
  void CancelAll();

  /// Uninterruptibly waits until all active tasks finish or @p deadline
  /// expires. Returns the first observed non-OK task status (or `OkStatus()`
  /// when all tasks succeeded), or `DeadlineExceededError` if @p deadline
  /// expires while tasks are still running.
  absl::Status Join(absl::Time deadline = absl::InfiniteFuture());

  /// Returns a stackless quiescence `Task` that settles once no tasks remain
  /// active (zero waiter fiber spawned). Returns an immediately ready `Task`
  /// when already idle.
  [[nodiscard]] Task DrainAsync();

  /// Returns the current number of active tracked tasks.
  [[nodiscard]] size_t ActiveCount() const;

 private:
  struct State;
  std::shared_ptr<State> state_;
};

}  // namespace a11

#endif  // A11_CONCURRENCY_TASK_GROUP_H_
