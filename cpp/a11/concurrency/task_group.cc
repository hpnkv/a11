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

#include "a11/concurrency/task_group.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <absl/base/thread_annotations.h>
#include <absl/container/flat_hash_map.h>
#include <absl/functional/any_invocable.h>
#include <absl/log/check.h>
#include <absl/status/status.h>
#include <absl/status/statusor.h>
#include <absl/time/time.h>

#include "a11/concurrency/executor.h"
#include "a11/concurrency/future.h"
#include "thread/boost_primitives.h"
#include "thread/fiber.h"

namespace a11 {

struct TaskGroup::State final {
  State(TaskGroupPolicy policy_in, thread::TreeOptions default_options)
      : policy(policy_in),
        default_stack_size(default_options.stack_size),
        default_stack_type(default_options.stack_type),
        default_name(default_options.name) {}

  const TaskGroupPolicy policy;
  const size_t default_stack_size;
  const thread::StackType default_stack_type;
  const std::string default_name;

  mutable thread::Mutex mu;
  thread::CondVar cv;
  bool sealed ABSL_GUARDED_BY(mu) = false;
  bool cancelling ABSL_GUARDED_BY(mu) = false;
  uint64_t next_id ABSL_GUARDED_BY(mu) = 1;
  absl::flat_hash_map<uint64_t, Task> active ABSL_GUARDED_BY(mu);
  absl::Status first_error ABSL_GUARDED_BY(mu);
  std::vector<SharedPromise<Unit>> drain_waiters ABSL_GUARDED_BY(mu);

  std::vector<Task> CollectActiveTasksLocked() const
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu) {
    std::vector<Task> tasks;
    tasks.reserve(active.size());
    for (const auto& entry : active) {
      if (entry.second.valid()) {
        tasks.push_back(entry.second);
      }
    }
    return tasks;
  }

  static void CancelTasksOutsideLock(const std::vector<Task>& tasks) {
    for (const Task& task : tasks) {
      task.Cancel().IgnoreError();
    }
  }

  static void SettleDrainWaitersOutsideLock(
      const std::vector<SharedPromise<Unit>>& waiters,
      const absl::Status& status) {
    for (const SharedPromise<Unit>& waiter : waiters) {
      ResolveTask(&waiter, status).IgnoreError();
    }
  }

  void OnTaskCompleted(uint64_t id, const absl::StatusOr<Unit>& result)
      ABSL_LOCKS_EXCLUDED(mu) {
    Task completed_task;
    std::vector<Task> to_cancel;
    std::vector<SharedPromise<Unit>> waiters_to_settle;
    absl::Status drain_status;
    bool became_empty = false;

    {
      thread::MutexLock lock(&mu);
      const auto it = active.find(id);
      if (it != active.end()) {
        completed_task = std::move(it->second);
        active.erase(it);
      }

      if (!result.ok()) {
        if (first_error.ok()) {
          first_error = result.status();
        }
        if (policy == TaskGroupPolicy::kFailFast && !cancelling) {
          sealed = true;
          cancelling = true;
          to_cancel = CollectActiveTasksLocked();
        }
      }

      if (active.empty()) {
        became_empty = true;
        drain_status = first_error;
        waiters_to_settle.swap(drain_waiters);
      }
    }

    // Release completed task handle, cancel siblings, wake Join() waiters,
    // and settle DrainAsync() promises strictly outside `mu`.
    completed_task = Task{};
    CancelTasksOutsideLock(to_cancel);
    if (became_empty) {
      cv.SignalAll();
      SettleDrainWaitersOutsideLock(waiters_to_settle, drain_status);
    }
  }

  static void AttachOnReady(const std::shared_ptr<State>& self, uint64_t id,
                            const Task& task) {
    std::weak_ptr<State> weak_state = self;
    task.OnReady([weak_state = std::move(weak_state),
                  id](const absl::StatusOr<Unit>& result) {
      const std::shared_ptr<State> state = weak_state.lock();
      if (state == nullptr) {
        return;
      }
      state->OnTaskCompleted(id, result);
    });
  }

  absl::StatusOr<Task> Spawn(const std::shared_ptr<State>& self,
                             absl::AnyInvocable<absl::Status() &&> work,
                             thread::TreeOptions overrides)
      ABSL_LOCKS_EXCLUDED(mu) {
    if (work == nullptr) {
      return absl::InvalidArgumentError(
          "TaskGroup::Spawn requires non-null work");
    }

    uint64_t id = 0;
    {
      thread::MutexLock lock(&mu);
      if (sealed || cancelling) {
        return absl::CancelledError("TaskGroup is sealed");
      }
      id = next_id++;
      active.emplace(id, Task{});
    }

    thread::TreeOptions merged;
    merged.stack_size =
        overrides.stack_size != 0 ? overrides.stack_size : default_stack_size;
    merged.stack_type = overrides.stack_type != thread::StackType::kFixedSize
                            ? overrides.stack_type
                            : default_stack_type;
    merged.name = !overrides.name.empty() ? overrides.name
                                          : std::string_view(default_name);

    Task task = SubmitTask(std::move(work), merged);

    bool cancel_immediately = false;
    {
      thread::MutexLock lock(&mu);
      const auto it = active.find(id);
      DCHECK(it != active.end());
      it->second = task;
      cancel_immediately = cancelling;
    }

    if (cancel_immediately) {
      task.Cancel().IgnoreError();
    }

    AttachOnReady(self, id, task);
    return task;
  }

  absl::Status Track(const std::shared_ptr<State>& self, Task task)
      ABSL_LOCKS_EXCLUDED(mu) {
    if (!task.valid()) {
      return absl::InvalidArgumentError(
          "TaskGroup::Track requires a valid Task");
    }

    if (task.IsReady()) {
      const absl::Status status = task.Await().status();
      std::vector<Task> to_cancel;
      {
        thread::MutexLock lock(&mu);
        if (sealed || cancelling) {
          return absl::CancelledError("TaskGroup is sealed");
        }
        if (!status.ok()) {
          if (first_error.ok()) {
            first_error = status;
          }
          if (policy == TaskGroupPolicy::kFailFast && !cancelling) {
            sealed = true;
            cancelling = true;
            to_cancel = CollectActiveTasksLocked();
          }
        }
      }
      CancelTasksOutsideLock(to_cancel);
      return absl::OkStatus();
    }

    uint64_t id = 0;
    {
      thread::MutexLock lock(&mu);
      if (sealed || cancelling) {
        return absl::CancelledError("TaskGroup is sealed");
      }
      id = next_id++;
      active.emplace(id, task);
    }

    AttachOnReady(self, id, task);
    return absl::OkStatus();
  }

  void Seal() ABSL_LOCKS_EXCLUDED(mu) {
    thread::MutexLock lock(&mu);
    sealed = true;
  }

  void CancelAll() ABSL_LOCKS_EXCLUDED(mu) {
    std::vector<Task> to_cancel;
    {
      thread::MutexLock lock(&mu);
      sealed = true;
      cancelling = true;
      to_cancel = CollectActiveTasksLocked();
    }
    CancelTasksOutsideLock(to_cancel);
  }

  absl::Status Join(absl::Time deadline) ABSL_LOCKS_EXCLUDED(mu) {
    thread::MutexLock lock(&mu);
    while (!active.empty()) {
      if (cv.WaitWithDeadline(&mu, deadline) && !active.empty()) {
        return absl::DeadlineExceededError(
            "TaskGroup::Join timed out waiting for active tasks");
      }
    }
    return first_error;
  }

  Task DrainAsync() ABSL_LOCKS_EXCLUDED(mu) {
    thread::MutexLock lock(&mu);
    if (active.empty()) {
      return first_error.ok() ? ReadyTask() : FailedTask(first_error);
    }
    SharedPromise<Unit> waiter;
    Task drained = waiter.future();
    drain_waiters.push_back(std::move(waiter));
    return drained;
  }

  size_t ActiveCount() const ABSL_LOCKS_EXCLUDED(mu) {
    thread::MutexLock lock(&mu);
    return active.size();
  }
};

TaskGroup::TaskGroup(TaskGroupPolicy policy,
                     thread::TreeOptions default_tree_options)
    : state_(std::make_shared<State>(policy, default_tree_options)) {}

TaskGroup::~TaskGroup() {
  CancelAll();
  Join(absl::InfiniteFuture()).IgnoreError();
}

absl::StatusOr<Task> TaskGroup::Spawn(
    absl::AnyInvocable<absl::Status() &&> work, thread::TreeOptions overrides) {
  return state_->Spawn(state_, std::move(work), overrides);
}

absl::Status TaskGroup::Track(Task task) {
  return state_->Track(state_, std::move(task));
}

void TaskGroup::Seal() {
  state_->Seal();
}

void TaskGroup::CancelAll() {
  state_->CancelAll();
}

absl::Status TaskGroup::Join(absl::Time deadline) {
  return state_->Join(deadline);
}

Task TaskGroup::DrainAsync() {
  return state_->DrainAsync();
}

size_t TaskGroup::ActiveCount() const {
  return state_->ActiveCount();
}

}  // namespace a11
