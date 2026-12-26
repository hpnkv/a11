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

#include <atomic>
#include <cstddef>
#include <memory>
#include <optional>
#include <thread>
#include <utility>
#include <vector>

#include <absl/cleanup/cleanup.h>
#include <absl/status/status.h>
#include <absl/time/clock.h>
#include <absl/time/time.h>
#include <gtest/gtest.h>

#include "a11/concurrency/cancellation.h"
#include "a11/concurrency/executor.h"
#include "a11/concurrency/future.h"
#include "a11/concurrency/notification.h"
#include "a11/concurrency/wait_group.h"
#include "thread/boost_primitives.h"
#include "thread/fiber.h"

namespace a11 {
namespace {

// --- Notification ------------------------------------------------------------

TEST(NotificationTest, NotifyIsIdempotentAndFastPathsSucceed) {
  Notification notification;
  EXPECT_FALSE(notification.HasBeenNotified());
  EXPECT_TRUE(notification.Notify());
  EXPECT_TRUE(notification.HasBeenNotified());
  EXPECT_FALSE(notification.Notify());
  EXPECT_FALSE(notification.Notify());

  // Already notified: Wait() and Join() succeed even with past deadlines or a
  // cancelled token.
  CancellationSource cancelled_source;
  ASSERT_TRUE(cancelled_source.RequestCancel(absl::AbortedError("aborted")));
  EXPECT_TRUE(
      notification.Wait(absl::InfinitePast(), cancelled_source.Token()).ok());
  EXPECT_TRUE(notification.Join(absl::InfinitePast()));

  // Concurrent Notify() race: exactly one caller observes true.
  Notification raced;
  constexpr size_t kCallers = 12;
  std::atomic<size_t> true_count{0};
  std::vector<std::thread> threads;
  threads.reserve(kCallers);
  for (size_t i = 0; i < kCallers; ++i) {
    threads.emplace_back([&raced, &true_count]() {
      if (raced.Notify()) {
        true_count.fetch_add(1, std::memory_order_relaxed);
      }
    });
  }
  for (std::thread& t : threads) {
    t.join();
  }
  EXPECT_EQ(true_count.load(std::memory_order_relaxed), 1U);
  EXPECT_TRUE(raced.HasBeenNotified());
}

TEST(NotificationTest, WakesMultipleConcurrentFiberAndOsThreadWaiters) {
  Notification notification;
  int published_payload = 0;
  constexpr size_t kFiberWaiters = 8;
  constexpr size_t kThreadWaiters = 4;

  std::atomic<size_t> woken{0};
  std::vector<Task> fiber_waiters;
  fiber_waiters.reserve(kFiberWaiters);
  for (size_t i = 0; i < kFiberWaiters; ++i) {
    fiber_waiters.push_back(SubmitTask([&notification, &published_payload,
                                        &woken]() -> absl::Status {
      absl::Status status = notification.Wait(absl::Now() + absl::Seconds(5));
      if (!status.ok()) {
        return status;
      }
      EXPECT_EQ(published_payload, 42);
      woken.fetch_add(1, std::memory_order_relaxed);
      return absl::OkStatus();
    }));
  }

  std::vector<std::thread> thread_waiters;
  thread_waiters.reserve(kThreadWaiters);
  for (size_t i = 0; i < kThreadWaiters; ++i) {
    thread_waiters.emplace_back(
        [&notification, &published_payload, &woken, i]() {
          if (i % 2 == 0) {
            EXPECT_TRUE(notification.Wait(absl::Now() + absl::Seconds(5)).ok());
          } else {
            EXPECT_TRUE(notification.Join(absl::Now() + absl::Seconds(5)));
          }
          EXPECT_EQ(published_payload, 42);
          woken.fetch_add(1, std::memory_order_relaxed);
        });
  }

  thread::SleepFor(absl::Milliseconds(15));
  EXPECT_EQ(woken.load(std::memory_order_relaxed), 0U);

  published_payload = 42;
  EXPECT_TRUE(notification.Notify());

  for (const Task& waiter : fiber_waiters) {
    EXPECT_TRUE(waiter.Await(absl::Now() + absl::Seconds(5)).ok());
  }
  for (std::thread& t : thread_waiters) {
    t.join();
  }
  EXPECT_EQ(woken.load(std::memory_order_relaxed),
            kFiberWaiters + kThreadWaiters);
}

TEST(NotificationTest, WaitHonorsFiberCancellation) {
  Notification notification;
  SharedPromise<Unit> entered;

  Future<absl::Status> waiter = Submit<absl::Status>(
      [&notification, entered]() -> absl::StatusOr<absl::Status> {
        entered.SetValue(Unit{}).IgnoreError();
        return notification.Wait(absl::Now() + absl::Seconds(5));
      });

  ASSERT_TRUE(entered.future().Await(absl::Now() + absl::Seconds(5)).ok());
  thread::SleepFor(absl::Milliseconds(10));
  ASSERT_TRUE(waiter.Cancel().ok());

  const absl::StatusOr<absl::Status> result =
      waiter.Await(absl::Now() + absl::Seconds(5));
  ASSERT_TRUE(result.ok()) << result.status();
  EXPECT_EQ(result->code(), absl::StatusCode::kCancelled);
  EXPECT_FALSE(notification.HasBeenNotified());
}

TEST(NotificationTest, WaitHonorsCancellationTokenPreCancelledAndMidWait) {
  // 1. Pre-cancelled token returns its exact status without waiting.
  {
    Notification notification;
    CancellationSource source;
    ASSERT_TRUE(source.RequestCancel(absl::PermissionDeniedError("forbidden")));
    const absl::Status status =
        notification.Wait(absl::Now() + absl::Seconds(5), source.Token());
    EXPECT_EQ(status.code(), absl::StatusCode::kPermissionDenied);
    EXPECT_EQ(status.message(), "forbidden");
  }

  // 2. Mid-wait cancellation on a scheduled fiber.
  {
    Notification notification;
    CancellationSource source;
    SharedPromise<Unit> entered;

    Future<absl::Status> waiter =
        Submit<absl::Status>([&notification, token = source.Token(),
                              entered]() -> absl::StatusOr<absl::Status> {
          entered.SetValue(Unit{}).IgnoreError();
          return notification.Wait(absl::Now() + absl::Seconds(5), token);
        });

    ASSERT_TRUE(entered.future().Await(absl::Now() + absl::Seconds(5)).ok());
    thread::SleepFor(absl::Milliseconds(10));
    ASSERT_TRUE(source.RequestCancel(absl::AbortedError("token aborted")));

    const absl::StatusOr<absl::Status> result =
        waiter.Await(absl::Now() + absl::Seconds(5));
    ASSERT_TRUE(result.ok()) << result.status();
    EXPECT_EQ(result->code(), absl::StatusCode::kAborted);
    EXPECT_EQ(result->message(), "token aborted");
  }

  // 3. Mid-wait cancellation on a plain OS thread.
  {
    Notification notification;
    CancellationSource source;
    std::atomic<bool> entered{false};
    absl::Status observed;

    std::thread os_waiter(
        [&notification, token = source.Token(), &entered, &observed]() {
          entered.store(true, std::memory_order_release);
          observed = notification.Wait(absl::Now() + absl::Seconds(5), token);
        });

    while (!entered.load(std::memory_order_acquire)) {
      thread::SleepFor(absl::Milliseconds(1));
    }
    thread::SleepFor(absl::Milliseconds(10));
    ASSERT_TRUE(
        source.RequestCancel(absl::UnavailableError("transport closed")));
    os_waiter.join();

    EXPECT_EQ(observed.code(), absl::StatusCode::kUnavailable);
    EXPECT_EQ(observed.message(), "transport closed");
  }

  // 4. Race between Notify() and RequestCancel(): never hangs or crashes.
  for (int i = 0; i < 200; ++i) {
    Notification notification;
    CancellationSource source;
    SharedPromise<Unit> go;

    Task notifier = SubmitTask([&notification, go_future = go.future()]() {
      go_future.Await().IgnoreError();
      notification.Notify();
      return absl::OkStatus();
    });
    Task canceller = SubmitTask([&source, go_future = go.future()]() {
      go_future.Await().IgnoreError();
      source.RequestCancel(absl::AbortedError("race cancel"));
      return absl::OkStatus();
    });

    go.SetValue(Unit{}).IgnoreError();
    const absl::Status status =
        notification.Wait(absl::Now() + absl::Seconds(5), source.Token());
    EXPECT_TRUE(status.ok() || status.code() == absl::StatusCode::kAborted)
        << status;
    EXPECT_TRUE(notifier.Join(absl::Now() + absl::Seconds(5)));
    EXPECT_TRUE(canceller.Join(absl::Now() + absl::Seconds(5)));
  }
}

TEST(NotificationTest, WaitRespectsDeadlineOnFiberAndOsThread) {
  Notification notification;

  // Past deadline fails immediately.
  EXPECT_EQ(notification.Wait(absl::InfinitePast()).code(),
            absl::StatusCode::kDeadlineExceeded);

  // Finite deadline on fiber.
  Future<absl::Status> fiber_wait =
      Submit<absl::Status>([&notification]() -> absl::StatusOr<absl::Status> {
        return notification.Wait(absl::Now() + absl::Milliseconds(15));
      });
  const absl::StatusOr<absl::Status> fiber_res =
      fiber_wait.Await(absl::Now() + absl::Seconds(5));
  ASSERT_TRUE(fiber_res.ok()) << fiber_res.status();
  EXPECT_EQ(fiber_res->code(), absl::StatusCode::kDeadlineExceeded);

  // Finite deadline on OS thread (with an armed non-cancelled token).
  CancellationSource source;
  absl::Status thread_status;
  std::thread os_waiter(
      [&notification, token = source.Token(), &thread_status]() {
        thread_status =
            notification.Wait(absl::Now() + absl::Milliseconds(15), token);
      });
  os_waiter.join();
  EXPECT_EQ(thread_status.code(), absl::StatusCode::kDeadlineExceeded);
}

TEST(NotificationTest, JoinIgnoresFiberCancellationAndRespectsDeadline) {
  // 1. Join ignores calling fiber cancellation and waits for Notify().
  {
    Notification notification;
    SharedPromise<Unit> entered;
    std::atomic<bool> join_returned{false};

    Future<bool> waiter = Submit<bool>(
        [&notification, entered, &join_returned]() -> absl::StatusOr<bool> {
          entered.SetValue(Unit{}).IgnoreError();
          const bool joined = notification.Join();
          join_returned.store(true, std::memory_order_release);
          return joined;
        });

    const absl::Cleanup cleanup = [&] {
      notification.Notify();
      waiter.Join(absl::Now() + absl::Seconds(5));
    };

    ASSERT_TRUE(entered.future().Await(absl::Now() + absl::Seconds(5)).ok());
    ASSERT_TRUE(waiter.Cancel().ok());

    thread::SleepFor(absl::Milliseconds(30));
    EXPECT_FALSE(join_returned.load(std::memory_order_acquire));
    EXPECT_FALSE(waiter.IsReady());

    EXPECT_TRUE(notification.Notify());
    const absl::StatusOr<bool> res =
        waiter.Await(absl::Now() + absl::Seconds(5));
    ASSERT_TRUE(res.ok()) << res.status();
    EXPECT_TRUE(*res);
    EXPECT_TRUE(join_returned.load(std::memory_order_acquire));
  }

  // 2. Join with finite deadline expires properly even while fiber is
  // cancelled.
  {
    Notification notification;
    SharedPromise<Unit> entered;
    Future<bool> waiter =
        Submit<bool>([&notification, entered]() -> absl::StatusOr<bool> {
          entered.SetValue(Unit{}).IgnoreError();
          return notification.Join(absl::Now() + absl::Milliseconds(25));
        });

    ASSERT_TRUE(entered.future().Await(absl::Now() + absl::Seconds(5)).ok());
    const absl::Time cancel_at = absl::Now();
    ASSERT_TRUE(waiter.Cancel().ok());

    const absl::StatusOr<bool> res =
        waiter.Await(absl::Now() + absl::Seconds(5));
    ASSERT_TRUE(res.ok()) << res.status();
    EXPECT_FALSE(*res);
    EXPECT_GE(absl::Now() - cancel_at, absl::Milliseconds(10));
  }

  // 3. Stack-allocated Notification destroyed right after Join() returns.
  for (int i = 0; i < 100; ++i) {
    Notification stack_notification;
    Schedule([&stack_notification]() { stack_notification.Notify(); });
    EXPECT_TRUE(stack_notification.Join(absl::Now() + absl::Seconds(5)));
  }
}

// --- WaitGroup ---------------------------------------------------------------

TEST(WaitGroupTest, FixedInitialCountLatchSemantics) {
  constexpr size_t kWorkers = 6;
  WaitGroup wg(kWorkers);
  EXPECT_EQ(wg.Count(), kWorkers);

  std::atomic<size_t> completed{0};
  const Task async_done = wg.WaitAsync();
  EXPECT_FALSE(async_done.IsReady());

  std::vector<Task> workers;
  workers.reserve(kWorkers);
  for (size_t i = 0; i < kWorkers; ++i) {
    workers.push_back(SubmitTask([&wg, &completed]() -> absl::Status {
      completed.fetch_add(1, std::memory_order_relaxed);
      wg.Done();
      return absl::OkStatus();
    }));
  }

  EXPECT_TRUE(wg.Wait(absl::Now() + absl::Seconds(5)));
  EXPECT_EQ(wg.Count(), 0U);
  EXPECT_EQ(completed.load(std::memory_order_relaxed), kWorkers);
  EXPECT_TRUE(async_done.Await(absl::Now() + absl::Seconds(5)).ok());

  for (const Task& worker : workers) {
    EXPECT_TRUE(worker.Join(absl::Now() + absl::Seconds(5)));
  }
}

TEST(WaitGroupTest, DynamicAddDoneAndGuardMoveAndRelease) {
  WaitGroup wg;
  EXPECT_EQ(wg.Count(), 0U);
  EXPECT_TRUE(wg.Wait(absl::InfinitePast()));

  // Zero delta is a safe no-op.
  wg.Add(0);
  wg.Done(0);
  EXPECT_EQ(wg.Count(), 0U);

  // Batch Add/Done.
  wg.Add(3);
  EXPECT_EQ(wg.Count(), 3U);
  wg.Done(2);
  EXPECT_EQ(wg.Count(), 1U);
  wg.Done(1);
  EXPECT_EQ(wg.Count(), 0U);

  // Default-constructed guard is empty.
  {
    WaitGroup::Guard empty_guard;
    EXPECT_FALSE(empty_guard.held());
    EXPECT_FALSE(static_cast<bool>(empty_guard));
    empty_guard.Release();  // Idempotent no-op.
  }
  EXPECT_EQ(wg.Count(), 0U);

  // Enter() + move constructor + explicit idempotent Release().
  {
    WaitGroup::Guard guard1 = wg.Enter();
    EXPECT_TRUE(guard1.held());
    EXPECT_TRUE(static_cast<bool>(guard1));
    EXPECT_EQ(wg.Count(), 1U);

    WaitGroup::Guard guard2 = std::move(guard1);
    EXPECT_FALSE(guard1.held());  // NOLINT(bugprone-use-after-move)
    EXPECT_TRUE(guard2.held());
    EXPECT_EQ(wg.Count(), 1U);

    // Move assignment over an already-held guard releases the previous guard.
    WaitGroup::Guard guard3 = wg.Enter();
    EXPECT_EQ(wg.Count(), 2U);
    guard3 = std::move(guard2);
    EXPECT_FALSE(guard2.held());  // NOLINT(bugprone-use-after-move)
    EXPECT_TRUE(guard3.held());
    EXPECT_EQ(wg.Count(), 1U);

    // Self-move assignment leaves guard intact.
    WaitGroup::Guard* const self_ptr = &guard3;
    guard3 = std::move(*self_ptr);
    EXPECT_TRUE(guard3.held());
    EXPECT_EQ(wg.Count(), 1U);

    guard3.Release();
    EXPECT_FALSE(guard3.held());
    EXPECT_EQ(wg.Count(), 0U);
    guard3.Release();  // Second Release() must not underflow.
    EXPECT_EQ(wg.Count(), 0U);
  }

  // Scope-exit release.
  {
    const WaitGroup::Guard scoped = wg.Enter();
    EXPECT_EQ(wg.Count(), 1U);
  }
  EXPECT_EQ(wg.Count(), 0U);
}

TEST(WaitGroupTest, WaitIgnoresFiberCancellationAndRespectsDeadline) {
  // 1. Wait ignores calling fiber cancellation.
  {
    WaitGroup wg(1);
    SharedPromise<Unit> entered;
    std::atomic<bool> wait_returned{false};

    Future<bool> waiter =
        Submit<bool>([&wg, entered, &wait_returned]() -> absl::StatusOr<bool> {
          entered.SetValue(Unit{}).IgnoreError();
          const bool ok = wg.Wait();
          wait_returned.store(true, std::memory_order_release);
          return ok;
        });

    const absl::Cleanup cleanup = [&] {
      if (wg.Count() > 0) {
        wg.Done(wg.Count());
      }
      waiter.Join(absl::Now() + absl::Seconds(5));
    };

    ASSERT_TRUE(entered.future().Await(absl::Now() + absl::Seconds(5)).ok());
    ASSERT_TRUE(waiter.Cancel().ok());

    thread::SleepFor(absl::Milliseconds(30));
    EXPECT_FALSE(wait_returned.load(std::memory_order_acquire));
    EXPECT_FALSE(waiter.IsReady());

    wg.Done();
    const absl::StatusOr<bool> res =
        waiter.Await(absl::Now() + absl::Seconds(5));
    ASSERT_TRUE(res.ok()) << res.status();
    EXPECT_TRUE(*res);
    EXPECT_TRUE(wait_returned.load(std::memory_order_acquire));
  }

  // 2. Wait respects finite deadline on fiber (even while cancelled) and OS
  // thread.
  {
    WaitGroup wg(1);
    EXPECT_FALSE(wg.Wait(absl::InfinitePast()));

    std::atomic<bool> thread_waited{true};
    std::thread os_waiter([&wg, &thread_waited]() {
      thread_waited.store(wg.Wait(absl::Now() + absl::Milliseconds(15)),
                          std::memory_order_release);
    });
    os_waiter.join();
    EXPECT_FALSE(thread_waited.load(std::memory_order_acquire));

    SharedPromise<Unit> entered;
    Future<bool> fiber_waiter =
        Submit<bool>([&wg, entered]() -> absl::StatusOr<bool> {
          entered.SetValue(Unit{}).IgnoreError();
          return wg.Wait(absl::Now() + absl::Milliseconds(25));
        });
    ASSERT_TRUE(entered.future().Await(absl::Now() + absl::Seconds(5)).ok());
    const absl::Time cancel_at = absl::Now();
    ASSERT_TRUE(fiber_waiter.Cancel().ok());

    const absl::StatusOr<bool> fiber_res =
        fiber_waiter.Await(absl::Now() + absl::Seconds(5));
    ASSERT_TRUE(fiber_res.ok()) << fiber_res.status();
    EXPECT_FALSE(*fiber_res);
    EXPECT_GE(absl::Now() - cancel_at, absl::Milliseconds(10));

    wg.Done();
  }
}

TEST(WaitGroupTest, WaitAsyncIsStacklessAndSpawnsZeroFibers) {
  WaitGroup wg;

  // 1. When count is already 0, WaitAsync() returns a ready Task with 0 fibers.
  const size_t created_before_zero =
      thread::internal::CreatedFiberCountForTesting();
  const Task already_zero = wg.WaitAsync();
  EXPECT_TRUE(already_zero.IsReady());
  EXPECT_TRUE(already_zero.Await().ok());
  EXPECT_EQ(thread::internal::CreatedFiberCountForTesting(),
            created_before_zero);

  // 2. When count > 0, multiple WaitAsync() calls and Done() spawn 0 fibers.
  const size_t created_before_pending =
      thread::internal::CreatedFiberCountForTesting();
  wg.Add(2);
  const Task waiter1 = wg.WaitAsync();
  const Task waiter2 = wg.WaitAsync();
  EXPECT_FALSE(waiter1.IsReady());
  EXPECT_FALSE(waiter2.IsReady());

  std::atomic<int> callbacks_ran{0};
  waiter1.OnReady([&callbacks_ran, &wg](const absl::StatusOr<Unit>& result) {
    EXPECT_TRUE(result.ok());
    // Promises settle outside mu_, so re-entering WaitGroup inside OnReady
    // must not deadlock.
    EXPECT_EQ(wg.Count(), 0U);
    callbacks_ran.fetch_add(1, std::memory_order_relaxed);
  });
  waiter2.OnReady([&callbacks_ran](const absl::StatusOr<Unit>& result) {
    EXPECT_TRUE(result.ok());
    callbacks_ran.fetch_add(1, std::memory_order_relaxed);
  });

  wg.Done();
  EXPECT_FALSE(waiter1.IsReady());
  EXPECT_FALSE(waiter2.IsReady());
  EXPECT_EQ(callbacks_ran.load(std::memory_order_relaxed), 0);

  wg.Done();
  EXPECT_TRUE(waiter1.IsReady());
  EXPECT_TRUE(waiter2.IsReady());
  EXPECT_EQ(callbacks_ran.load(std::memory_order_relaxed), 2);
  EXPECT_TRUE(waiter1.Await().ok());
  EXPECT_TRUE(waiter2.Await().ok());
  EXPECT_EQ(thread::internal::CreatedFiberCountForTesting(),
            created_before_pending);

  // 3. Destroying WaitGroup from inside a WaitAsync() OnReady callback does
  // not deadlock or UAF (because Done() settles promises outside mu_).
  auto heap_wg = std::make_unique<WaitGroup>(1);
  const Task destroy_trigger = heap_wg->WaitAsync();
  bool destroyed_in_callback = false;
  destroy_trigger.OnReady(
      [&heap_wg, &destroyed_in_callback](const absl::StatusOr<Unit>& result) {
        EXPECT_TRUE(result.ok());
        heap_wg.reset();
        destroyed_in_callback = true;
      });
  heap_wg->Done();
  EXPECT_TRUE(destroyed_in_callback);
  EXPECT_EQ(heap_wg, nullptr);
}

TEST(WaitGroupTest, ReusableAcrossZeroNonZeroZeroCycles) {
  WaitGroup wg;

  for (int cycle = 0; cycle < 5; ++cycle) {
    EXPECT_EQ(wg.Count(), 0U);
    EXPECT_TRUE(wg.WaitAsync().IsReady());

    WaitGroup::Guard g1 = wg.Enter();
    WaitGroup::Guard g2 = wg.Enter();
    EXPECT_EQ(wg.Count(), 2U);

    const Task cycle_async = wg.WaitAsync();
    EXPECT_FALSE(cycle_async.IsReady());

    Task cycle_waiter = SubmitTask([&wg]() -> absl::Status {
      return wg.Wait(absl::Now() + absl::Seconds(5))
                 ? absl::OkStatus()
                 : absl::DeadlineExceededError("WaitGroup cycle timeout");
    });

    g1.Release();
    EXPECT_FALSE(cycle_async.IsReady());
    g2.Release();

    EXPECT_TRUE(cycle_async.Await(absl::Now() + absl::Seconds(5)).ok());
    EXPECT_TRUE(cycle_waiter.Await(absl::Now() + absl::Seconds(5)).ok());
    EXPECT_EQ(wg.Count(), 0U);
  }
}

TEST(WaitGroupTest, MultiFiberAndOsThreadStressTest) {
  constexpr size_t kRounds = 12;
  constexpr size_t kFibersPerRound = 16;
  constexpr size_t kThreadsPerRound = 4;

  WaitGroup wg;
  for (size_t round = 0; round < kRounds; ++round) {
    std::atomic<size_t> finished_units{0};
    std::vector<Task> async_waiters;
    std::vector<std::thread> os_workers;
    os_workers.reserve(kThreadsPerRound);

    // Hold a barrier guard so count stays > 0 while launching all workers and
    // attaching WaitAsync observers.
    WaitGroup::Guard launch_guard = wg.Enter();

    for (size_t i = 0; i < kFibersPerRound; ++i) {
      WaitGroup::Guard guard = wg.Enter();
      Schedule([guard = std::move(guard), &finished_units, i]() mutable {
        if (i % 3 == 0) {
          thread::SleepFor(absl::ZeroDuration());
        }
        finished_units.fetch_add(1, std::memory_order_relaxed);
        guard.Release();
      });
    }

    for (size_t i = 0; i < kThreadsPerRound; ++i) {
      wg.Add(1);
      os_workers.emplace_back([&wg, &finished_units]() {
        finished_units.fetch_add(1, std::memory_order_relaxed);
        wg.Done();
      });
    }

    async_waiters.push_back(wg.WaitAsync());
    async_waiters.push_back(wg.WaitAsync());

    Task blocking_waiter = SubmitTask([&wg]() -> absl::Status {
      return wg.Wait(absl::Now() + absl::Seconds(5))
                 ? absl::OkStatus()
                 : absl::DeadlineExceededError("WaitGroup stress timeout");
    });

    launch_guard.Release();

    EXPECT_TRUE(wg.Wait(absl::Now() + absl::Seconds(5)));
    EXPECT_TRUE(blocking_waiter.Await(absl::Now() + absl::Seconds(5)).ok());
    for (const Task& async_waiter : async_waiters) {
      EXPECT_TRUE(async_waiter.Await(absl::Now() + absl::Seconds(5)).ok());
    }
    for (std::thread& t : os_workers) {
      t.join();
    }
    EXPECT_EQ(wg.Count(), 0U);
    EXPECT_EQ(finished_units.load(std::memory_order_relaxed),
              kFibersPerRound + kThreadsPerRound);
  }

  // Stack-allocated WaitGroup destroyed immediately after Wait() returns.
  for (int i = 0; i < 100; ++i) {
    WaitGroup stack_wg(1);
    Schedule([&stack_wg]() { stack_wg.Done(); });
    EXPECT_TRUE(stack_wg.Wait(absl::Now() + absl::Seconds(5)));
  }
}

}  // namespace
}  // namespace a11
