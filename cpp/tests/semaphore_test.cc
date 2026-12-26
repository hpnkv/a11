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

#include "a11/concurrency/semaphore.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include <absl/status/status.h>
#include <absl/status/statusor.h>
#include <absl/time/clock.h>
#include <absl/time/time.h>
#include <gtest/gtest.h>

#include "a11/concurrency/cancellation.h"
#include "a11/concurrency/executor.h"
#include "a11/concurrency/future.h"
#include "thread/boost_primitives.h"
#include "thread/introspect.h"

namespace a11 {
namespace {

static_assert(!std::is_copy_constructible_v<Semaphore::Permit>);
static_assert(!std::is_copy_assignable_v<Semaphore::Permit>);
static_assert(std::is_move_constructible_v<Semaphore::Permit>);
static_assert(std::is_move_assignable_v<Semaphore::Permit>);
static_assert(std::is_copy_constructible_v<Semaphore::SharedPermit>);
static_assert(std::is_copy_assignable_v<Semaphore::SharedPermit>);

TEST(SemaphoreTest, TryAcquirePermitMoveReleaseAndEdgeCounts) {
  Semaphore sem(3);
  EXPECT_EQ(sem.Capacity(), 3U);
  EXPECT_EQ(sem.Available(), 3U);

  // Default-constructed permit is empty and Release() is a no-op.
  Semaphore::Permit empty;
  EXPECT_FALSE(empty.held());
  EXPECT_FALSE(static_cast<bool>(empty));
  EXPECT_EQ(empty.count(), 0U);
  empty.Release();
  EXPECT_EQ(sem.Available(), 3U);

  // count == 0 succeeds immediately with an empty permit.
  std::optional<Semaphore::Permit> zero = sem.TryAcquire(0);
  ASSERT_TRUE(zero.has_value());
  EXPECT_FALSE(zero->held());
  EXPECT_EQ(zero->count(), 0U);
  EXPECT_EQ(sem.Available(), 3U);

  // count > capacity fails cleanly.
  EXPECT_FALSE(sem.TryAcquire(4).has_value());
  EXPECT_EQ(sem.Acquire(absl::InfiniteFuture(), {}, 4).status().code(),
            absl::StatusCode::kInvalidArgument);
  EXPECT_EQ(sem.AcquireAsync(4).Await().status().code(),
            absl::StatusCode::kInvalidArgument);

  // TryAcquire and RAII move construction / assignment / release.
  std::optional<Semaphore::Permit> p1 = sem.TryAcquire(2);
  ASSERT_TRUE(p1.has_value());
  EXPECT_TRUE(p1->held());
  EXPECT_TRUE(static_cast<bool>(*p1));
  EXPECT_EQ(p1->count(), 2U);
  EXPECT_EQ(sem.Available(), 1U);

  // Move construct.
  Semaphore::Permit moved(std::move(*p1));
  EXPECT_FALSE(p1->held());
  EXPECT_EQ(p1->count(), 0U);
  EXPECT_TRUE(moved.held());
  EXPECT_EQ(moved.count(), 2U);
  EXPECT_EQ(sem.Available(), 1U);

  // Acquire remaining permit; semaphore is now exhausted.
  std::optional<Semaphore::Permit> p2 = sem.TryAcquire(1);
  ASSERT_TRUE(p2.has_value());
  EXPECT_EQ(sem.Available(), 0U);
  EXPECT_FALSE(sem.TryAcquire(1).has_value());

  // Move assignment releases the previously held permit before taking the new
  // one.
  moved = std::move(*p2);
  EXPECT_FALSE(p2->held());
  EXPECT_TRUE(moved.held());
  EXPECT_EQ(moved.count(), 1U);
  EXPECT_EQ(sem.Available(), 2U);

  // Explicit Release() is idempotent.
  moved.Release();
  EXPECT_FALSE(moved.held());
  EXPECT_EQ(moved.count(), 0U);
  EXPECT_EQ(sem.Available(), 3U);
  moved.Release();
  EXPECT_EQ(sem.Available(), 3U);

  // Zero-capacity semaphore accepts count == 0 and rejects count > 0.
  Semaphore zero_cap(0);
  EXPECT_EQ(zero_cap.Capacity(), 0U);
  EXPECT_EQ(zero_cap.Available(), 0U);
  EXPECT_TRUE(zero_cap.TryAcquire(0).has_value());
  EXPECT_FALSE(zero_cap.TryAcquire(1).has_value());
  EXPECT_TRUE(zero_cap.Acquire(absl::InfiniteFuture(), {}, 0).ok());
  EXPECT_EQ(zero_cap.Acquire(absl::InfiniteFuture(), {}, 1).status().code(),
            absl::StatusCode::kInvalidArgument);
  EXPECT_TRUE(zero_cap.AcquireAsync(0).Await().ok());
  EXPECT_EQ(zero_cap.AcquireAsync(1).Await().status().code(),
            absl::StatusCode::kInvalidArgument);
}

TEST(SemaphoreTest, StrictFifoOrderingUnderContentionAndNoBarging) {
  Semaphore sem(1);
  std::optional<Semaphore::Permit> initial = sem.TryAcquire(1);
  ASSERT_TRUE(initial.has_value());

  constexpr int kWaiters = 8;
  thread::Mutex order_mu;
  std::vector<int> granted_order;
  std::vector<Task> waiters;
  waiters.reserve(kWaiters);

  // Enqueue waiters sequentially so their arrival order in `waiters_` is
  // strictly 0, 1, ..., kWaiters - 1.
  for (int i = 0; i < kWaiters; ++i) {
    Promise<Unit> started;
    const Task started_future = started.future();
    waiters.push_back(SubmitTask(
        [&, i, started = std::move(started)]() mutable -> absl::Status {
          started.SetValue(Unit{}).IgnoreError();
          absl::StatusOr<Semaphore::Permit> permit =
              sem.Acquire(absl::Now() + absl::Seconds(5));
          if (!permit.ok()) {
            return permit.status();
          }
          {
            thread::MutexLock lock(&order_mu);
            granted_order.push_back(i);
          }
          return absl::OkStatus();
        }));
    ASSERT_TRUE(started_future.Await(absl::Now() + absl::Seconds(5)).ok());
    // Wait until this fiber is actually parked in the semaphore's waiter queue
    // before launching the next one, ensuring deterministic arrival order.
    const absl::Time spin_deadline = absl::Now() + absl::Seconds(2);
    while (absl::Now() < spin_deadline) {
      const std::vector<thread::FiberSnapshot> fibers =
          thread::SnapshotFibers(/*max_frames=*/0);
      int parked_count = 0;
      for (const thread::FiberSnapshot& snap : fibers) {
        if (snap.kind == thread::WaitKind::kCondVar) {
          ++parked_count;
        }
      }
      if (parked_count >= i + 1) {
        break;
      }
      thread::SleepFor(absl::Milliseconds(1));
    }
  }

  // Release the initial permit; waiters must be granted strictly in FIFO order.
  initial->Release();
  for (const Task& waiter : waiters) {
    ASSERT_TRUE(waiter.Await(absl::Now() + absl::Seconds(5)).ok());
  }

  ASSERT_EQ(granted_order.size(), static_cast<size_t>(kWaiters));
  for (int i = 0; i < kWaiters; ++i) {
    EXPECT_EQ(granted_order[static_cast<size_t>(i)], i);
  }
  EXPECT_EQ(sem.Available(), 1U);
}

TEST(SemaphoreTest, ZeroThunderingHerdWakesOnlyGrantedWaiter) {
  Semaphore sem(1);
  std::optional<Semaphore::Permit> initial = sem.TryAcquire(1);
  ASSERT_TRUE(initial.has_value());

  constexpr int kWaiters = 6;
  Promise<Unit> first_acquired;
  const Task first_acquired_future = first_acquired.future();
  Promise<Unit> release_first;
  const Task release_first_future = release_first.future();
  std::vector<uint64_t> waiter_ids(kWaiters, 0);
  std::vector<Task> waiters;
  waiters.reserve(kWaiters);

  for (int i = 0; i < kWaiters; ++i) {
    Promise<Unit> started;
    const Task started_future = started.future();
    waiters.push_back(SubmitTask(
        [&, i, started = std::move(started)]() mutable -> absl::Status {
          waiter_ids[static_cast<size_t>(i)] = thread::CurrentFiberId();
          started.SetValue(Unit{}).IgnoreError();
          absl::StatusOr<Semaphore::Permit> permit =
              sem.Acquire(absl::Now() + absl::Seconds(5));
          if (!permit.ok()) {
            return permit.status();
          }
          if (i == 0) {
            first_acquired.SetValue(Unit{}).IgnoreError();
            return release_first_future.Await(absl::Now() + absl::Seconds(5))
                .status();
          }
          return absl::OkStatus();
        }));
    ASSERT_TRUE(started_future.Await(absl::Now() + absl::Seconds(5)).ok());
    const absl::Time spin_deadline = absl::Now() + absl::Seconds(2);
    while (absl::Now() < spin_deadline) {
      bool parked = false;
      for (const thread::FiberSnapshot& snap :
           thread::SnapshotFibers(/*max_frames=*/0)) {
        if (snap.id == waiter_ids[static_cast<size_t>(i)] &&
            snap.kind == thread::WaitKind::kCondVar) {
          parked = true;
          break;
        }
      }
      if (parked) {
        break;
      }
      thread::SleepFor(absl::Milliseconds(1));
    }
  }

  // Record waits_completed for waiters 1..kWaiters-1 before releasing `initial`.
  std::vector<uint64_t> before_waits(kWaiters, 0);
  for (const thread::FiberSnapshot& snap :
       thread::SnapshotFibers(/*max_frames=*/0)) {
    for (int i = 1; i < kWaiters; ++i) {
      if (snap.id == waiter_ids[static_cast<size_t>(i)]) {
        before_waits[static_cast<size_t>(i)] = snap.waits_completed;
      }
    }
  }

  // Release 1 permit: ONLY waiter 0 wakes and acquires it. Waiters 1..kWaiters-1
  // must stay parked with zero spurious wakes (zero thundering herd).
  initial->Release();
  ASSERT_TRUE(first_acquired_future.Await(absl::Now() + absl::Seconds(5)).ok());
  thread::SleepFor(absl::Milliseconds(15));

  for (const thread::FiberSnapshot& snap :
       thread::SnapshotFibers(/*max_frames=*/0)) {
    for (int i = 1; i < kWaiters; ++i) {
      if (snap.id == waiter_ids[static_cast<size_t>(i)]) {
        EXPECT_EQ(snap.kind, thread::WaitKind::kCondVar);
        EXPECT_EQ(snap.waits_completed, before_waits[static_cast<size_t>(i)]);
      }
    }
  }

  release_first.SetValue(Unit{}).IgnoreError();
  for (const Task& waiter : waiters) {
    ASSERT_TRUE(waiter.Await(absl::Now() + absl::Seconds(5)).ok());
  }
  EXPECT_EQ(sem.Available(), 1U);
}

TEST(SemaphoreTest, MultiPermitHeadOfLineCancellationUnblocksSmallerWaiters) {
  Semaphore sem(4);
  // Hold 2 permits -> 2 remain available.
  std::optional<Semaphore::Permit> holder = sem.TryAcquire(2);
  ASSERT_TRUE(holder.has_value());
  EXPECT_EQ(sem.Available(), 2U);

  // Waiter A wants 3 permits -> blocks at head (available == 2 < 3).
  CancellationSource cancel_a;
  Promise<Unit> a_started;
  const Task a_started_future = a_started.future();
  Future<absl::StatusCode> waiter_a = Submit<absl::StatusCode>(
      [&, started = std::move(
              a_started)]() mutable -> absl::StatusOr<absl::StatusCode> {
        started.SetValue(Unit{}).IgnoreError();
        absl::StatusOr<Semaphore::Permit> res = sem.Acquire(
            absl::Now() + absl::Seconds(5), cancel_a.Token(), /*count=*/3);
        if (res.ok()) {
          return absl::StatusCode::kOk;
        }
        return res.status().code();
      });
  ASSERT_TRUE(a_started_future.Await(absl::Now() + absl::Seconds(5)).ok());

  // Wait until waiter A is parked at head (TryAcquire(1) returns nullopt once
  // waiter A is queued, proving no barging even though Available() == 2).
  const absl::Time wait_head_deadline = absl::Now() + absl::Seconds(2);
  while (absl::Now() < wait_head_deadline) {
    std::optional<Semaphore::Permit> probe = sem.TryAcquire(1);
    if (!probe.has_value()) {
      break;
    }
    probe->Release();
    thread::SleepFor(absl::Milliseconds(1));
  }
  EXPECT_FALSE(sem.TryAcquire(1).has_value());
  EXPECT_EQ(sem.Available(), 2U);

  // Enqueue two smaller waiters behind A: sync waiter B (count=1) and async
  // waiter C (count=1), plus async waiter D (count=2) that must stay parked
  // until `holder` releases.
  Promise<Unit> b_acquired;
  const Task b_acquired_future = b_acquired.future();
  Promise<Unit> release_b;
  const Task release_b_future = release_b.future();
  Task waiter_b =
      SubmitTask([&, acquired = std::move(b_acquired),
                  release_future = release_b_future]() mutable -> absl::Status {
        absl::StatusOr<Semaphore::Permit> permit =
            sem.Acquire(absl::Now() + absl::Seconds(5), {}, /*count=*/1);
        if (!permit.ok()) {
          return permit.status();
        }
        acquired.SetValue(Unit{}).IgnoreError();
        return release_future.Await(absl::Now() + absl::Seconds(5)).status();
      });

  // Ensure B is queued before C and D.
  thread::SleepFor(absl::Milliseconds(15));
  Future<Semaphore::SharedPermit> waiter_c = sem.AcquireAsync(1);
  Future<Semaphore::SharedPermit> waiter_d = sem.AcquireAsync(2);
  EXPECT_FALSE(waiter_c.IsReady());
  EXPECT_FALSE(waiter_d.IsReady());

  // Cancel head waiter A with a custom status: B (1) and C (1) must both be
  // unblocked immediately by the 2 available permits, while D (2) stays parked.
  EXPECT_TRUE(cancel_a.RequestCancel(absl::PermissionDeniedError("aborted A")));
  const absl::StatusOr<absl::StatusCode> a_code =
      waiter_a.Await(absl::Now() + absl::Seconds(5));
  ASSERT_TRUE(a_code.ok());
  EXPECT_EQ(*a_code, absl::StatusCode::kPermissionDenied);

  ASSERT_TRUE(b_acquired_future.Await(absl::Now() + absl::Seconds(5)).ok());
  const absl::StatusOr<Semaphore::SharedPermit> c_permit =
      waiter_c.Await(absl::Now() + absl::Seconds(5));
  ASSERT_TRUE(c_permit.ok()) << c_permit.status();
  EXPECT_TRUE(c_permit->held());
  EXPECT_EQ(c_permit->count(), 1U);
  EXPECT_EQ(sem.Available(), 0U);
  EXPECT_FALSE(waiter_d.IsReady());

  // Release B and C -> 2 permits freed -> D (count=2) now unblocks.
  release_b.SetValue(Unit{}).IgnoreError();
  ASSERT_TRUE(waiter_b.Await(absl::Now() + absl::Seconds(5)).ok());
  c_permit->Release();
  EXPECT_FALSE(c_permit->held());

  const absl::StatusOr<Semaphore::SharedPermit> d_permit =
      waiter_d.Await(absl::Now() + absl::Seconds(5));
  ASSERT_TRUE(d_permit.ok()) << d_permit.status();
  EXPECT_EQ(d_permit->count(), 2U);
  d_permit->Release();
  holder->Release();
  EXPECT_EQ(sem.Available(), 4U);
}

TEST(SemaphoreTest, AcquireCancellationViaFiberCancelTokenAndDeadline) {
  Semaphore sem(1);
  std::optional<Semaphore::Permit> holder = sem.TryAcquire(1);
  ASSERT_TRUE(holder.has_value());

  // 1. Pre-cancelled CancellationToken preserves custom status without parking.
  {
    CancellationSource src;
    ASSERT_TRUE(src.RequestCancel(absl::ResourceExhaustedError("quota hit")));
    const absl::StatusOr<Semaphore::Permit> res =
        sem.Acquire(absl::InfiniteFuture(), src.Token());
    EXPECT_EQ(res.status().code(), absl::StatusCode::kResourceExhausted);
    EXPECT_EQ(res.status().message(), "quota hit");
  }

  // 2. CancellationToken fired while parked on a fiber preserves status reason.
  {
    CancellationSource src;
    Promise<Unit> started;
    const Task started_future = started.future();
    Future<absl::Status> waiter = Submit<absl::Status>(
        [&, started =
                std::move(started)]() mutable -> absl::StatusOr<absl::Status> {
          started.SetValue(Unit{}).IgnoreError();
          return sem.Acquire(absl::Now() + absl::Seconds(5), src.Token())
              .status();
        });
    ASSERT_TRUE(started_future.Await(absl::Now() + absl::Seconds(5)).ok());
    thread::SleepFor(absl::Milliseconds(15));
    ASSERT_TRUE(src.RequestCancel(absl::AbortedError("token reason")));
    const absl::StatusOr<absl::Status> res =
        waiter.Await(absl::Now() + absl::Seconds(5));
    ASSERT_TRUE(res.ok());
    EXPECT_EQ(res->code(), absl::StatusCode::kAborted);
    EXPECT_EQ(res->message(), "token reason");
  }

  // 3. CancellationToken fired while parked on a plain OS thread.
  {
    CancellationSource src;
    std::atomic<bool> thread_started{false};
    absl::Status os_status;
    std::thread os_waiter([&]() {
      thread_started.store(true, std::memory_order_release);
      os_status =
          sem.Acquire(absl::Now() + absl::Seconds(5), src.Token()).status();
    });
    while (!thread_started.load(std::memory_order_acquire)) {
      std::this_thread::yield();
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(15));
    ASSERT_TRUE(src.RequestCancel(absl::UnavailableError("os cancel")));
    os_waiter.join();
    EXPECT_EQ(os_status.code(), absl::StatusCode::kUnavailable);
    EXPECT_EQ(os_status.message(), "os cancel");
  }

  // 4. Fiber cancellation via thread::OnCancel() (Future::Cancel on Submit).
  {
    Promise<Unit> started;
    const Task started_future = started.future();
    std::atomic<bool> observed_cancelled{false};
    Task waiter =
        SubmitTask([&, started = std::move(started)]() mutable -> absl::Status {
          started.SetValue(Unit{}).IgnoreError();
          const absl::StatusOr<Semaphore::Permit> res =
              sem.Acquire(absl::Now() + absl::Seconds(5));
          if (!res.ok() &&
              res.status().code() == absl::StatusCode::kCancelled) {
            observed_cancelled.store(true, std::memory_order_release);
          }
          return res.status();
        });
    ASSERT_TRUE(started_future.Await(absl::Now() + absl::Seconds(5)).ok());
    thread::SleepFor(absl::Milliseconds(15));
    ASSERT_TRUE(waiter.Cancel().ok());
    const absl::StatusOr<Unit> waiter_res =
        waiter.Await(absl::Now() + absl::Seconds(5));
    EXPECT_EQ(waiter_res.status().code(), absl::StatusCode::kCancelled);
    EXPECT_TRUE(observed_cancelled.load(std::memory_order_acquire));
  }

  // 5. Deadline expiry (past deadline and finite future deadline).
  {
    const absl::StatusOr<Semaphore::Permit> past =
        sem.Acquire(absl::InfinitePast());
    EXPECT_EQ(past.status().code(), absl::StatusCode::kDeadlineExceeded);

    const absl::Time start = absl::Now();
    const absl::StatusOr<Semaphore::Permit> timed =
        sem.Acquire(start + absl::Milliseconds(25));
    EXPECT_EQ(timed.status().code(), absl::StatusCode::kDeadlineExceeded);
    EXPECT_GE(absl::Now() - start, absl::Milliseconds(15));
  }

  holder->Release();
  EXPECT_EQ(sem.Available(), 1U);
}

TEST(SemaphoreTest, AcquireAsyncImmediateDeferredSharedPermitAndCancel) {
  Semaphore sem(2);

  // Immediate fast path returns ReadyFuture.
  Future<Semaphore::SharedPermit> f1 = sem.AcquireAsync(1);
  ASSERT_TRUE(f1.IsReady());
  EXPECT_EQ(sem.Available(), 1U);

  // SharedPermit::Take() inside OnReady works from `const StatusOr&` without
  // destroying the Future first.
  Semaphore::Permit taken_permit;
  bool on_ready_ran = false;
  f1.OnReady([&](const absl::StatusOr<Semaphore::SharedPermit>& res) {
    on_ready_ran = true;
    ASSERT_TRUE(res.ok()) << res.status();
    EXPECT_TRUE(res->held());
    EXPECT_EQ(res->count(), 1U);
    taken_permit = res->Take();
    EXPECT_FALSE(res->held());
    EXPECT_EQ(res->count(), 0U);
    // Second Take() returns an empty Permit.
    const Semaphore::Permit second = res->Take();
    EXPECT_FALSE(second.held());
    EXPECT_EQ(second.count(), 0U);
  });
  ASSERT_TRUE(on_ready_ran);
  EXPECT_TRUE(taken_permit.held());
  EXPECT_EQ(taken_permit.count(), 1U);
  // Releasing taken_permit frees the permit even though f1 is still alive!
  taken_permit.Release();
  EXPECT_EQ(sem.Available(), 2U);

  // Dropping a Future<SharedPermit> without calling Take() or Release()
  // automatically returns its permits when the last copy dies.
  {
    Future<Semaphore::SharedPermit> dropped = sem.AcquireAsync(2);
    ASSERT_TRUE(dropped.IsReady());
    EXPECT_EQ(sem.Available(), 0U);
  }
  EXPECT_EQ(sem.Available(), 2U);

  // Exhaust semaphore, then queue deferred async waiters:
  // A wants 2, B wants 1, C wants 1.
  std::optional<Semaphore::Permit> hold1 = sem.TryAcquire(1);
  std::optional<Semaphore::Permit> hold2 = sem.TryAcquire(1);
  ASSERT_TRUE(hold1.has_value());
  ASSERT_TRUE(hold2.has_value());

  Future<Semaphore::SharedPermit> async_a = sem.AcquireAsync(2);
  Future<Semaphore::SharedPermit> async_b = sem.AcquireAsync(1);
  Future<Semaphore::SharedPermit> async_c = sem.AcquireAsync(1);
  EXPECT_FALSE(async_a.IsReady());
  EXPECT_FALSE(async_b.IsReady());
  EXPECT_FALSE(async_c.IsReady());

  // Release 1 permit: available == 1 < A's count (2), so A, B, C all wait.
  hold1->Release();
  EXPECT_EQ(sem.Available(), 1U);
  EXPECT_FALSE(async_a.IsReady());
  EXPECT_FALSE(async_b.IsReady());
  EXPECT_FALSE(async_c.IsReady());

  // Cancel head async waiter A: B (count=1) must unblock immediately!
  ASSERT_TRUE(async_a.Cancel().ok());
  EXPECT_TRUE(async_a.IsReady());
  EXPECT_EQ(async_a.Await().status().code(), absl::StatusCode::kCancelled);
  // Second Cancel() is a safe no-op.
  EXPECT_TRUE(async_a.Cancel().ok());

  ASSERT_TRUE(async_b.IsReady());
  EXPECT_EQ(sem.Available(), 0U);
  EXPECT_FALSE(async_c.IsReady());

  // Release B directly via SharedPermit::Release() even while async_b is alive
  // -> C unblocks immediately.
  const absl::StatusOr<Semaphore::SharedPermit> b_res = async_b.Await();
  ASSERT_TRUE(b_res.ok());
  b_res->Release();
  ASSERT_TRUE(async_c.IsReady());
  EXPECT_EQ(sem.Available(), 0U);

  // Take C into a Permit, release it and hold2 -> full capacity restored.
  const absl::StatusOr<Semaphore::SharedPermit> c_res = async_c.Await();
  ASSERT_TRUE(c_res.ok());
  Semaphore::Permit c_owned = c_res->Take();
  EXPECT_TRUE(c_owned.held());
  c_owned.Release();
  hold2->Release();
  EXPECT_EQ(sem.Available(), 2U);
}

TEST(SemaphoreTest, AcquireAsyncSpawnsZeroFibers) {
  const size_t created_before = thread::internal::CreatedFiberCountForTesting();

  Semaphore sem(1);
  std::optional<Semaphore::Permit> holder = sem.TryAcquire(1);
  ASSERT_TRUE(holder.has_value());

  constexpr size_t kQueuedAsync = 64;
  std::vector<Future<Semaphore::SharedPermit>> futures;
  futures.reserve(kQueuedAsync);
  for (size_t i = 0; i < kQueuedAsync; ++i) {
    futures.push_back(sem.AcquireAsync(1));
    EXPECT_FALSE(futures.back().IsReady());
  }

  // None of the 64 deferred AcquireAsync operations spawned a fiber.
  EXPECT_EQ(thread::internal::CreatedFiberCountForTesting(), created_before);

  // Cancel half, then drain the remaining half via chained releases.
  for (size_t i = 0; i < kQueuedAsync; i += 2) {
    ASSERT_TRUE(futures[i].Cancel().ok());
    EXPECT_EQ(futures[i].Await().status().code(), absl::StatusCode::kCancelled);
  }
  holder->Release();
  for (size_t i = 1; i < kQueuedAsync; i += 2) {
    ASSERT_TRUE(futures[i].IsReady());
    const absl::StatusOr<Semaphore::SharedPermit> permit = futures[i].Await();
    ASSERT_TRUE(permit.ok()) << permit.status();
    permit->Release();
  }

  EXPECT_EQ(sem.Available(), 1U);
  EXPECT_EQ(thread::internal::CreatedFiberCountForTesting(), created_before);
}

TEST(SemaphoreTest, StressRacesCancelTimeoutAsyncAndReleaseZeroLeaks) {
  constexpr size_t kCapacity = 3;
  Semaphore sem(kCapacity);

  // 1. Concurrent Release vs CancellationToken vs deadline vs thread::OnCancel.
  for (int round = 0; round < 60; ++round) {
    std::optional<Semaphore::Permit> hold = sem.TryAcquire(kCapacity);
    ASSERT_TRUE(hold.has_value());

    CancellationSource cancel_src;
    std::vector<Task> tasks;
    tasks.reserve(6);

    // Token-cancelled sync waiters.
    for (int i = 0; i < 2; ++i) {
      tasks.push_back(SubmitTask([&sem, token = cancel_src.Token()]() {
        absl::StatusOr<Semaphore::Permit> p =
            sem.Acquire(absl::Now() + absl::Milliseconds(50), token, 1);
        if (p.ok()) {
          p->Release();
        }
        return absl::OkStatus();
      }));
    }

    // Fiber-cancelled sync waiter.
    Task fiber_cancel_task = SubmitTask([&sem]() {
      absl::StatusOr<Semaphore::Permit> p =
          sem.Acquire(absl::Now() + absl::Milliseconds(50), {}, 1);
      if (p.ok()) {
        p->Release();
      }
      return absl::OkStatus();
    });

    // Short-deadline sync waiter.
    tasks.push_back(SubmitTask([&sem]() {
      absl::StatusOr<Semaphore::Permit> p =
          sem.Acquire(absl::Now() + absl::Milliseconds(2), {}, 2);
      if (p.ok()) {
        p->Release();
      }
      return absl::OkStatus();
    }));

    // Async waiters racing Future::Cancel() against Release().
    Future<Semaphore::SharedPermit> async1 = sem.AcquireAsync(1);
    Future<Semaphore::SharedPermit> async2 = sem.AcquireAsync(2);

    // Race all cancellations with releasing the held permits.
    Task releaser = SubmitTask([&hold]() {
      hold->Release();
      return absl::OkStatus();
    });
    Task canceller = SubmitTask([&]() {
      cancel_src.RequestCancel(absl::CancelledError("stress cancel"));
      fiber_cancel_task.Cancel().IgnoreError();
      async1.Cancel().IgnoreError();
      async2.Cancel().IgnoreError();
      return absl::OkStatus();
    });

    ASSERT_TRUE(releaser.Await(absl::Now() + absl::Seconds(5)).ok());
    ASSERT_TRUE(canceller.Await(absl::Now() + absl::Seconds(5)).ok());
    EXPECT_TRUE(fiber_cancel_task.Join(absl::Now() + absl::Seconds(5)));
    for (const Task& task : tasks) {
      ASSERT_TRUE(task.Await(absl::Now() + absl::Seconds(5)).ok());
    }

    const absl::StatusOr<Semaphore::SharedPermit> r1 =
        async1.Await(absl::Now() + absl::Seconds(5));
    if (r1.ok()) {
      r1->Release();
    }
    const absl::StatusOr<Semaphore::SharedPermit> r2 =
        async2.Await(absl::Now() + absl::Seconds(5));
    if (r2.ok()) {
      r2->Release();
    }
    // Dropping async1/async2 also verifies zero leaks even if not released.
    ASSERT_EQ(sem.Available(), kCapacity) << "Permit leak on round " << round;
  }

  // 2. Concurrent Take() vs Release() on copies of the same SharedPermit.
  for (int round = 0; round < 100; ++round) {
    Future<Semaphore::SharedPermit> future = sem.AcquireAsync(kCapacity);
    ASSERT_TRUE(future.IsReady());
    const absl::StatusOr<Semaphore::SharedPermit> res = future.Await();
    ASSERT_TRUE(res.ok());
    const Semaphore::SharedPermit shared = *res;
    std::atomic<int> winners{0};

    Task t1 = SubmitTask([shared, &winners]() {
      Semaphore::Permit p = shared.Take();
      if (p.held()) {
        winners.fetch_add(1, std::memory_order_relaxed);
      }
      return absl::OkStatus();
    });
    Task t2 = SubmitTask([shared, &winners]() {
      Semaphore::Permit p = shared.Take();
      if (p.held()) {
        winners.fetch_add(1, std::memory_order_relaxed);
      }
      return absl::OkStatus();
    });
    Task t3 = SubmitTask([shared]() {
      shared.Release();
      return absl::OkStatus();
    });

    ASSERT_TRUE(t1.Await(absl::Now() + absl::Seconds(5)).ok());
    ASSERT_TRUE(t2.Await(absl::Now() + absl::Seconds(5)).ok());
    ASSERT_TRUE(t3.Await(absl::Now() + absl::Seconds(5)).ok());
    EXPECT_LE(winners.load(std::memory_order_relaxed), 1);
    ASSERT_EQ(sem.Available(), kCapacity);
  }
}

}  // namespace
}  // namespace a11
