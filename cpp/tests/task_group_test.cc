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

#include <atomic>
#include <cstddef>
#include <string>
#include <utility>
#include <vector>

#include <absl/cleanup/cleanup.h>
#include <absl/status/status.h>
#include <absl/status/statusor.h>
#include <absl/time/clock.h>
#include <absl/time/time.h>
#include <gtest/gtest.h>

#include "a11/concurrency/executor.h"
#include "a11/concurrency/future.h"
#include "thread/boost_primitives.h"
#include "thread/fiber.h"
#include "thread/select.h"
#include "thread/selectables.h"

namespace a11 {
namespace {

TEST(TaskGroupTest, IdleGroupJoinDrainAndActiveCount) {
  TaskGroup group;
  EXPECT_EQ(group.ActiveCount(), 0U);
  EXPECT_TRUE(group.Join().ok());

  const size_t fibers_before = thread::internal::CreatedFiberCountForTesting();
  const Task drained = group.DrainAsync();
  EXPECT_TRUE(drained.IsReady());
  EXPECT_TRUE(drained.Await().ok());
  EXPECT_EQ(thread::internal::CreatedFiberCountForTesting(), fibers_before);
}

TEST(TaskGroupTest, RunToCompletionAllSucceed) {
  TaskGroup group(TaskGroupPolicy::kRunToCompletion);
  std::atomic<int> completed{0};

  constexpr int kTaskCount = 8;
  for (int i = 0; i < kTaskCount; ++i) {
    const absl::StatusOr<Task> spawned = group.Spawn([&completed]() {
      completed.fetch_add(1, std::memory_order_relaxed);
      return absl::OkStatus();
    });
    ASSERT_TRUE(spawned.ok());
  }

  EXPECT_TRUE(group.Join().ok());
  EXPECT_EQ(group.ActiveCount(), 0U);
  EXPECT_EQ(completed.load(std::memory_order_acquire), kTaskCount);
}

TEST(TaskGroupTest, RunToCompletionSiblingsFinishAfterErrorReturnsFirstError) {
  TaskGroup group(TaskGroupPolicy::kRunToCompletion);
  thread::PermanentEvent release_siblings;
  SharedPromise<Unit> sibling_started;
  SharedPromise<Unit> second_error_started;
  std::atomic<bool> sibling_observed_cancel{false};
  std::atomic<bool> sibling_completed{false};

  const absl::Cleanup cleanup = [&] {
    if (!release_siblings.HasBeenNotified()) {
      release_siblings.Notify();
    }
  };

  ASSERT_TRUE(group
                  .Spawn([&]() -> absl::Status {
                    sibling_started.SetValue(Unit{}).IgnoreError();
                    const int selected = thread::Select(
                        {thread::OnCancel(), release_siblings.OnEvent()});
                    if (selected == 0) {
                      sibling_observed_cancel.store(true,
                                                    std::memory_order_release);
                      return absl::CancelledError("sibling cancelled");
                    }
                    sibling_completed.store(true, std::memory_order_release);
                    return absl::OkStatus();
                  })
                  .ok());

  ASSERT_TRUE(group
                  .Spawn([&]() -> absl::Status {
                    second_error_started.SetValue(Unit{}).IgnoreError();
                    thread::Select({release_siblings.OnEvent()});
                    return absl::InternalError("second error");
                  })
                  .ok());

  ASSERT_TRUE(
      sibling_started.future().Await(absl::Now() + absl::Seconds(5)).ok());
  ASSERT_TRUE(
      second_error_started.future().Await(absl::Now() + absl::Seconds(5)).ok());

  const absl::StatusOr<Task> failing = group.Spawn(
      []() -> absl::Status { return absl::DataLossError("first"); });
  ASSERT_TRUE(failing.ok());
  ASSERT_TRUE(failing->Join(absl::Now() + absl::Seconds(5)));

  // Under kRunToCompletion, siblings are NOT cancelled when one task fails.
  thread::SleepFor(absl::Milliseconds(20));
  EXPECT_FALSE(sibling_observed_cancel.load(std::memory_order_acquire));
  EXPECT_EQ(group.ActiveCount(), 2U);

  release_siblings.Notify();
  const absl::Status status = group.Join(absl::Now() + absl::Seconds(5));
  EXPECT_EQ(status.code(), absl::StatusCode::kDataLoss);
  EXPECT_EQ(status.message(), "first");
  EXPECT_EQ(group.ActiveCount(), 0U);
  EXPECT_FALSE(sibling_observed_cancel.load(std::memory_order_acquire));
  EXPECT_TRUE(sibling_completed.load(std::memory_order_acquire));
}

TEST(TaskGroupTest, FailFastCancelsRunningSiblingsAndReturnsFirstError) {
  TaskGroup group(TaskGroupPolicy::kFailFast);
  constexpr int kSiblingCount = 4;
  std::atomic<int> started_count{0};
  std::atomic<int> cancelled_count{0};
  std::atomic<int> cleaned_up_count{0};
  SharedPromise<Unit> all_started;

  for (int i = 0; i < kSiblingCount; ++i) {
    ASSERT_TRUE(
        group
            .Spawn([&]() -> absl::Status {
              if (started_count.fetch_add(1, std::memory_order_acq_rel) + 1 ==
                  kSiblingCount) {
                all_started.SetValue(Unit{}).IgnoreError();
              }
              thread::Select({thread::OnCancel()});
              cancelled_count.fetch_add(1, std::memory_order_acq_rel);
              thread::SleepFor(absl::Milliseconds(10));
              cleaned_up_count.fetch_add(1, std::memory_order_acq_rel);
              return absl::CancelledError("sibling cancelled");
            })
            .ok());
  }

  ASSERT_TRUE(all_started.future().Await(absl::Now() + absl::Seconds(5)).ok());
  EXPECT_EQ(group.ActiveCount(), static_cast<size_t>(kSiblingCount));

  ASSERT_TRUE(group
                  .Spawn([]() -> absl::Status {
                    return absl::PermissionDeniedError("boom");
                  })
                  .ok());

  const absl::Status status = group.Join(absl::Now() + absl::Seconds(5));
  EXPECT_EQ(status.code(), absl::StatusCode::kPermissionDenied);
  EXPECT_EQ(status.message(), "boom");
  EXPECT_EQ(group.ActiveCount(), 0U);
  EXPECT_EQ(cancelled_count.load(std::memory_order_acquire), kSiblingCount);
  EXPECT_EQ(cleaned_up_count.load(std::memory_order_acquire), kSiblingCount);

  // Subsequent admissions are rejected after a kFailFast failure.
  const absl::StatusOr<Task> rejected_spawn =
      group.Spawn([]() { return absl::OkStatus(); });
  EXPECT_EQ(rejected_spawn.status().code(), absl::StatusCode::kCancelled);
  EXPECT_EQ(group.Track(ReadyTask()).code(), absl::StatusCode::kCancelled);
}

TEST(TaskGroupTest, TrackExternalTasksPendingAndAlreadyReady) {
  // Invalid task and null spawn work are rejected.
  {
    TaskGroup group;
    EXPECT_EQ(group.Track(Task{}).code(), absl::StatusCode::kInvalidArgument);
    EXPECT_EQ(group.Spawn(nullptr).status().code(),
              absl::StatusCode::kInvalidArgument);
  }

  // Already-ready success does not enter active map.
  {
    TaskGroup group;
    ASSERT_TRUE(group.Track(ReadyTask()).ok());
    EXPECT_EQ(group.ActiveCount(), 0U);
    EXPECT_TRUE(group.Join().ok());
  }

  // Already-ready failure records error without entering active map.
  {
    TaskGroup group(TaskGroupPolicy::kRunToCompletion);
    ASSERT_TRUE(
        group.Track(FailedTask(absl::FailedPreconditionError("bad"))).ok());
    EXPECT_EQ(group.ActiveCount(), 0U);
    const absl::Status status = group.Join();
    EXPECT_EQ(status.code(), absl::StatusCode::kFailedPrecondition);
    EXPECT_EQ(status.message(), "bad");
  }

  // Already-ready failure under kFailFast immediately cancels running siblings.
  {
    TaskGroup group(TaskGroupPolicy::kFailFast);
    SharedPromise<Unit> sibling_started;
    std::atomic<bool> sibling_cancelled{false};

    ASSERT_TRUE(group
                    .Spawn([&]() -> absl::Status {
                      sibling_started.SetValue(Unit{}).IgnoreError();
                      thread::Select({thread::OnCancel()});
                      sibling_cancelled.store(true, std::memory_order_release);
                      return absl::CancelledError("cancelled");
                    })
                    .ok());

    ASSERT_TRUE(
        sibling_started.future().Await(absl::Now() + absl::Seconds(5)).ok());
    ASSERT_TRUE(group.Track(FailedTask(absl::AbortedError("ready fail"))).ok());

    const absl::Status status = group.Join(absl::Now() + absl::Seconds(5));
    EXPECT_EQ(status.code(), absl::StatusCode::kAborted);
    EXPECT_EQ(status.message(), "ready fail");
    EXPECT_TRUE(sibling_cancelled.load(std::memory_order_acquire));
  }

  // Pending external task: success and failure.
  {
    TaskGroup group;
    Promise<Unit> ok_promise;
    Promise<Unit> err_promise;
    ASSERT_TRUE(group.Track(ok_promise.future()).ok());
    ASSERT_TRUE(group.Track(err_promise.future()).ok());
    EXPECT_EQ(group.ActiveCount(), 2U);

    ASSERT_TRUE(ok_promise.SetValue(Unit{}).ok());
    EXPECT_EQ(group.ActiveCount(), 1U);

    ASSERT_TRUE(err_promise.SetStatus(absl::NotFoundError("gone")).ok());
    EXPECT_EQ(group.ActiveCount(), 0U);

    const absl::Status status = group.Join();
    EXPECT_EQ(status.code(), absl::StatusCode::kNotFound);
    EXPECT_EQ(status.message(), "gone");
  }
}

TEST(TaskGroupTest, SealRejectsAdmissionsWhileRunningTasksComplete) {
  TaskGroup group;
  SharedPromise<Unit> started;
  thread::PermanentEvent release;
  std::atomic<bool> cancelled{false};

  const absl::Cleanup cleanup = [&] {
    if (!release.HasBeenNotified()) {
      release.Notify();
    }
  };

  ASSERT_TRUE(group
                  .Spawn([&]() -> absl::Status {
                    started.SetValue(Unit{}).IgnoreError();
                    const int selected =
                        thread::Select({thread::OnCancel(), release.OnEvent()});
                    if (selected == 0) {
                      cancelled.store(true, std::memory_order_release);
                      return absl::CancelledError("cancelled");
                    }
                    return absl::OkStatus();
                  })
                  .ok());

  ASSERT_TRUE(started.future().Await(absl::Now() + absl::Seconds(5)).ok());
  group.Seal();

  EXPECT_EQ(group.Spawn([]() { return absl::OkStatus(); }).status().code(),
            absl::StatusCode::kCancelled);
  EXPECT_EQ(group.Track(ReadyTask()).code(), absl::StatusCode::kCancelled);
  Promise<Unit> extra;
  EXPECT_EQ(group.Track(extra.future()).code(), absl::StatusCode::kCancelled);

  // Seal() does not cancel running tasks.
  thread::SleepFor(absl::Milliseconds(20));
  EXPECT_FALSE(cancelled.load(std::memory_order_acquire));
  EXPECT_EQ(group.ActiveCount(), 1U);

  release.Notify();
  EXPECT_TRUE(group.Join(absl::Now() + absl::Seconds(5)).ok());
  EXPECT_FALSE(cancelled.load(std::memory_order_acquire));
  EXPECT_EQ(group.ActiveCount(), 0U);
}

TEST(TaskGroupTest, CancelAllCancelsTasksOutsideLockWithoutDeadlock) {
  TaskGroup group;
  SharedPromise<Unit> fiber_started;
  std::atomic<bool> fiber_cancelled{false};

  ASSERT_TRUE(group
                  .Spawn([&]() -> absl::Status {
                    fiber_started.SetValue(Unit{}).IgnoreError();
                    thread::Select({thread::OnCancel()});
                    fiber_cancelled.store(true, std::memory_order_release);
                    return absl::CancelledError("fiber cancelled");
                  })
                  .ok());

  // External task whose Cancel() synchronously settles itself (re-entering
  // TaskGroup's OnReady callback on the same thread). This would deadlock if
  // CancelAll() held the internal mutex across Task::Cancel().
  SharedPromise<Unit> sync_cancel_promise;
  ASSERT_TRUE(sync_cancel_promise
                  .SetCancellationCallback([sync_cancel_promise]() {
                    sync_cancel_promise
                        .SetStatus(absl::CancelledError("sync cancel"))
                        .IgnoreError();
                  })
                  .ok());
  ASSERT_TRUE(group.Track(sync_cancel_promise.future()).ok());

  ASSERT_TRUE(
      fiber_started.future().Await(absl::Now() + absl::Seconds(5)).ok());
  EXPECT_EQ(group.ActiveCount(), 2U);

  group.CancelAll();

  EXPECT_EQ(group.Spawn([]() { return absl::OkStatus(); }).status().code(),
            absl::StatusCode::kCancelled);
  EXPECT_EQ(group.Track(ReadyTask()).code(), absl::StatusCode::kCancelled);

  const absl::Status status = group.Join(absl::Now() + absl::Seconds(5));
  EXPECT_EQ(status.code(), absl::StatusCode::kCancelled);
  EXPECT_EQ(group.ActiveCount(), 0U);
  EXPECT_TRUE(fiber_cancelled.load(std::memory_order_acquire));
}

TEST(TaskGroupTest, DestructorUninterruptiblyJoinsEvenWhenParentCancelled) {
  SharedPromise<Unit> child_observed_cancel;
  thread::PermanentEvent release_child;
  std::atomic<bool> child_finished{false};
  std::atomic<bool> destructor_returned{false};
  std::atomic<bool> stack_safe{false};

  Task parent = SubmitTask([&]() -> absl::Status {
    // Declared BEFORE TaskGroup so it remains alive while ~TaskGroup() joins.
    int stack_value = 41;
    {
      TaskGroup group;
      SharedPromise<Unit> child_started;
      const absl::StatusOr<Task> spawned = group.Spawn([&]() -> absl::Status {
        child_started.SetValue(Unit{}).IgnoreError();
        // Wait for ~TaskGroup() -> CancelAll() to cancel this child.
        thread::Select({thread::OnCancel()});
        child_observed_cancel.SetValue(Unit{}).IgnoreError();
        // Simulate cleanup work that still touches stack_value after cancel.
        thread::Select({release_child.OnEvent()});
        stack_value += 1;
        child_finished.store(true, std::memory_order_release);
        return absl::CancelledError("child cancelled");
      });
      if (!spawned.ok()) {
        return spawned.status();
      }
      const absl::Status wait_start = child_started.future().Await().status();
      if (!wait_start.ok()) {
        return wait_start;
      }
      // Leaving scope invokes ~TaskGroup(): CancelAll() + uninterruptible Join.
    }
    stack_safe.store(
        child_finished.load(std::memory_order_acquire) && stack_value == 42,
        std::memory_order_release);
    destructor_returned.store(true, std::memory_order_release);
    return absl::OkStatus();
  });

  const absl::Cleanup cleanup = [&] {
    if (!release_child.HasBeenNotified()) {
      release_child.Notify();
    }
    parent.Join(absl::Now() + absl::Seconds(5));
  };

  // Wait until ~TaskGroup() has called CancelAll() and entered Join().
  ASSERT_TRUE(child_observed_cancel.future()
                  .Await(absl::Now() + absl::Seconds(5))
                  .ok());

  // Cancel the parent fiber while it is blocked in ~TaskGroup()'s Join().
  ASSERT_TRUE(parent.Cancel().ok());

  // Give the scheduler time to deliver cancellation to parent; ~TaskGroup()
  // must NOT return early while child still references stack_value.
  thread::SleepFor(absl::Milliseconds(40));
  EXPECT_FALSE(destructor_returned.load(std::memory_order_acquire));
  EXPECT_FALSE(parent.IsReady());

  release_child.Notify();
  ASSERT_TRUE(parent.Join(absl::Now() + absl::Seconds(5)));
  EXPECT_TRUE(parent.Await().ok());
  EXPECT_TRUE(destructor_returned.load(std::memory_order_acquire));
  EXPECT_TRUE(child_finished.load(std::memory_order_acquire));
  EXPECT_TRUE(stack_safe.load(std::memory_order_acquire));
}

TEST(TaskGroupTest,
     DrainAsyncWhenActiveSpawnsZeroWaiterFibersAndPropagatesStatus) {
  for (const bool fail_task : {false, true}) {
    TaskGroup group;
    Promise<Unit> promise;
    ASSERT_TRUE(group.Track(promise.future()).ok());
    EXPECT_EQ(group.ActiveCount(), 1U);

    const size_t fibers_before =
        thread::internal::CreatedFiberCountForTesting();
    const Task drain_a = group.DrainAsync();
    const Task drain_b = group.DrainAsync();
    EXPECT_EQ(thread::internal::CreatedFiberCountForTesting(), fibers_before);
    EXPECT_FALSE(drain_a.IsReady());
    EXPECT_FALSE(drain_b.IsReady());

    // Callback re-entering ActiveCount() proves waiters settle outside `mu`.
    std::atomic<size_t> observed_active{99};
    drain_a.OnReady([&group, &observed_active](const absl::StatusOr<Unit>&) {
      observed_active.store(group.ActiveCount(), std::memory_order_release);
    });

    if (fail_task) {
      ASSERT_TRUE(promise.SetStatus(absl::ResourceExhaustedError("full")).ok());
    } else {
      ASSERT_TRUE(promise.SetValue(Unit{}).ok());
    }

    EXPECT_EQ(thread::internal::CreatedFiberCountForTesting(), fibers_before);
    EXPECT_TRUE(drain_a.IsReady());
    EXPECT_TRUE(drain_b.IsReady());
    EXPECT_EQ(observed_active.load(std::memory_order_acquire), 0U);

    const absl::Status status_a = drain_a.Await().status();
    const absl::Status status_b = drain_b.Await().status();
    if (fail_task) {
      EXPECT_EQ(status_a.code(), absl::StatusCode::kResourceExhausted);
      EXPECT_EQ(status_b.code(), absl::StatusCode::kResourceExhausted);
      // Post-error idle DrainAsync() also returns the recorded error inline.
      const Task drain_after = group.DrainAsync();
      EXPECT_TRUE(drain_after.IsReady());
      EXPECT_EQ(drain_after.Await().status().code(),
                absl::StatusCode::kResourceExhausted);
    } else {
      EXPECT_TRUE(status_a.ok());
      EXPECT_TRUE(status_b.ok());
      const Task drain_after = group.DrainAsync();
      EXPECT_TRUE(drain_after.IsReady());
      EXPECT_TRUE(drain_after.Await().ok());
    }
    EXPECT_EQ(thread::internal::CreatedFiberCountForTesting(), fibers_before);
  }
}

TEST(TaskGroupTest, JoinDeadlineExceededReturnsWithoutCancellingTasks) {
  TaskGroup group;
  SharedPromise<Unit> started;
  thread::PermanentEvent release;
  std::atomic<bool> cancelled{false};

  const absl::Cleanup cleanup = [&] {
    if (!release.HasBeenNotified()) {
      release.Notify();
    }
  };

  ASSERT_TRUE(group
                  .Spawn([&]() -> absl::Status {
                    started.SetValue(Unit{}).IgnoreError();
                    const int selected =
                        thread::Select({thread::OnCancel(), release.OnEvent()});
                    if (selected == 0) {
                      cancelled.store(true, std::memory_order_release);
                      return absl::CancelledError("cancelled");
                    }
                    return absl::OkStatus();
                  })
                  .ok());

  ASSERT_TRUE(started.future().Await(absl::Now() + absl::Seconds(5)).ok());

  const absl::Status timed_out =
      group.Join(absl::Now() + absl::Milliseconds(30));
  EXPECT_EQ(timed_out.code(), absl::StatusCode::kDeadlineExceeded);
  EXPECT_EQ(group.ActiveCount(), 1U);
  EXPECT_FALSE(cancelled.load(std::memory_order_acquire));

  release.Notify();
  EXPECT_TRUE(group.Join(absl::Now() + absl::Seconds(5)).ok());
  EXPECT_EQ(group.ActiveCount(), 0U);
  EXPECT_FALSE(cancelled.load(std::memory_order_acquire));
}

TEST(TaskGroupTest, SpawnMergesTreeOptionsDefaultsAndOverrides) {
  // Construct default name in a temporary string that dies before Spawn() to
  // verify TaskGroup copies default_tree_options.name safely.
  std::string default_name = "tg_default";
  thread::TreeOptions defaults;
  defaults.stack_size = 128U * 1024U;
  defaults.name = default_name;

  TaskGroup group(TaskGroupPolicy::kRunToCompletion, defaults);
  default_name.assign(default_name.size(), 'X');

  std::string observed_default_name;
  std::string observed_override_name;

  ASSERT_TRUE(group
                  .Spawn([&observed_default_name]() -> absl::Status {
                    observed_default_name =
                        thread::Fiber::Current()->Diagnostics().name;
                    return absl::OkStatus();
                  })
                  .ok());

  thread::TreeOptions overrides;
  overrides.name = "tg_override";
  ASSERT_TRUE(group
                  .Spawn(
                      [&observed_override_name]() -> absl::Status {
                        observed_override_name =
                            thread::Fiber::Current()->Diagnostics().name;
                        return absl::OkStatus();
                      },
                      overrides)
                  .ok());

  EXPECT_TRUE(group.Join(absl::Now() + absl::Seconds(5)).ok());
  EXPECT_EQ(observed_default_name, "tg_default");
  EXPECT_EQ(observed_override_name, "tg_override");
}

TEST(TaskGroupTest, ConcurrentSpawnRacesWithCancelAllSafely) {
  for (int iter = 0; iter < 8; ++iter) {
    TaskGroup group(TaskGroupPolicy::kFailFast);
    std::atomic<int> started{0};

    // Spawn tasks that themselves try to spawn siblings while CancelAll races.
    for (int i = 0; i < 4; ++i) {
      const absl::StatusOr<Task> outer = group.Spawn([&]() -> absl::Status {
        started.fetch_add(1, std::memory_order_relaxed);
        for (int j = 0; j < 4; ++j) {
          const absl::StatusOr<Task> inner = group.Spawn([&]() -> absl::Status {
            thread::SelectUntil(absl::Now() + absl::Milliseconds(5),
                                {thread::OnCancel()});
            return absl::OkStatus();
          });
          if (!inner.ok()) {
            EXPECT_EQ(inner.status().code(), absl::StatusCode::kCancelled);
            break;
          }
        }
        return absl::OkStatus();
      });
      if (!outer.ok()) {
        EXPECT_EQ(outer.status().code(), absl::StatusCode::kCancelled);
      }
    }

    group.CancelAll();
    const absl::Status status = group.Join(absl::Now() + absl::Seconds(5));
    EXPECT_TRUE(status.ok() || status.code() == absl::StatusCode::kCancelled)
        << status;
    EXPECT_EQ(group.ActiveCount(), 0U);
  }
}

}  // namespace
}  // namespace a11
