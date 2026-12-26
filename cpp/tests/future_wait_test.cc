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
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <absl/cleanup/cleanup.h>
#include <absl/status/status.h>
#include <absl/status/statusor.h>
#include <absl/time/clock.h>
#include <absl/time/time.h>
#include <gtest/gtest.h>

#include "a11/concurrency/cancellation.h"
#include "a11/concurrency/executor.h"
#include "a11/concurrency/future.h"
#include "thread/boost_primitives.h"
#include "thread/fiber.h"
#include "thread/select.h"

namespace a11 {
namespace {

// --- WaitCancelable & WaitUntil ----------------------------------------------

TEST(FutureWaitTest, WaitCancelableWithoutTokenSignaledTimeoutAndFiberCancel) {
  // Signaled on OS thread.
  {
    thread::Mutex mu;
    thread::CondVar cv;
    bool ready = false;
    std::atomic<bool> waiter_entered{false};
    absl::Status status;

    std::thread waiter([&]() {
      thread::MutexLock lock(&mu);
      waiter_entered.store(true, std::memory_order_release);
      status = WaitUntil(
          &cv, &mu, [&ready]() { return ready; },
          absl::Now() + absl::Seconds(5));
    });

    while (!waiter_entered.load(std::memory_order_acquire)) {
      std::this_thread::yield();
    }
    {
      thread::MutexLock lock(&mu);
      ready = true;
      cv.SignalAll();
    }
    waiter.join();
    EXPECT_TRUE(status.ok()) << status;
  }

  // Deadline exceeded on OS thread.
  {
    thread::Mutex mu;
    thread::CondVar cv;
    absl::Status status;
    std::thread waiter([&]() {
      thread::MutexLock lock(&mu);
      status = WaitCancelable(&cv, &mu, absl::Now() + absl::Milliseconds(15));
    });
    waiter.join();
    EXPECT_EQ(status.code(), absl::StatusCode::kDeadlineExceeded);
  }

  // Calling fiber cancellation without a CancellationToken.
  {
    thread::Mutex mu;
    thread::CondVar cv;
    SharedPromise<Unit> entered;

    Task task = SubmitTask([&]() -> absl::Status {
      thread::MutexLock lock(&mu);
      entered.SetValue(Unit{}).IgnoreError();
      return WaitCancelable(&cv, &mu, absl::Now() + absl::Seconds(10));
    });

    ASSERT_TRUE(entered.future().Await(absl::Now() + absl::Seconds(5)).ok());
    const absl::Time cancel_at = absl::Now();
    ASSERT_TRUE(task.Cancel().ok());
    const absl::Status status =
        task.Await(absl::Now() + absl::Seconds(5)).status();
    EXPECT_EQ(status.code(), absl::StatusCode::kCancelled);
    EXPECT_LT(absl::Now() - cancel_at, absl::Seconds(2));
  }
}

TEST(FutureWaitTest, WaitCancelableAndWaitUntilAlreadyCancelled) {
  CancellationSource source;
  const absl::Status custom_error =
      absl::PermissionDeniedError("token denied before wait");
  ASSERT_TRUE(source.RequestCancel(custom_error));
  const CancellationToken token = source.Token();

  // Plain OS thread: WaitCancelable returns immediately with custom reason.
  {
    thread::Mutex mu;
    thread::CondVar cv;
    absl::Status status;
    std::thread waiter([&]() {
      thread::MutexLock lock(&mu);
      status = WaitCancelable(&cv, &mu, absl::Now() + absl::Seconds(10), token);
    });
    waiter.join();
    EXPECT_EQ(status, custom_error);
  }

  // Fiber: WaitCancelable returns immediately with custom reason.
  {
    Task task = SubmitTask([token]() -> absl::Status {
      thread::Mutex mu;
      thread::CondVar cv;
      thread::MutexLock lock(&mu);
      return WaitCancelable(&cv, &mu, absl::Now() + absl::Seconds(10), token);
    });
    const absl::Status status =
        task.Await(absl::Now() + absl::Seconds(5)).status();
    EXPECT_EQ(status, custom_error);
  }

  // WaitUntil returns OkStatus if predicate is already true even when token is
  // cancelled, and returns custom reason when predicate is false.
  {
    thread::Mutex mu;
    thread::CondVar cv;
    thread::MutexLock lock(&mu);
    const absl::Status already_true = WaitUntil(
        &cv, &mu, []() { return true; }, absl::Now() + absl::Seconds(10),
        token);
    EXPECT_TRUE(already_true.ok()) << already_true;

    const absl::Status still_false = WaitUntil(
        &cv, &mu, []() { return false; }, absl::Now() + absl::Seconds(10),
        token);
    EXPECT_EQ(still_false, custom_error);
  }
}

TEST(FutureWaitTest, WaitCancelableAndWaitUntilCancelMidWaitOnFiberAndThread) {
  // Plain std::thread woken mid-wait with custom Status reason.
  {
    CancellationSource source;
    thread::Mutex mu;
    thread::CondVar cv;
    bool ready = false;
    std::atomic<bool> entered{false};
    absl::Status status;

    std::thread waiter([&]() {
      thread::MutexLock lock(&mu);
      entered.store(true, std::memory_order_release);
      status = WaitUntil(
          &cv, &mu, [&ready]() { return ready; },
          absl::Now() + absl::Seconds(10), source.Token());
    });

    while (!entered.load(std::memory_order_acquire)) {
      std::this_thread::yield();
    }
    // Acquire and release mu to ensure waiter has entered Suspend().
    { thread::MutexLock lock(&mu); }
    const absl::Time cancel_at = absl::Now();
    const absl::Status reason =
        absl::UnavailableError("os thread wait aborted");
    ASSERT_TRUE(source.RequestCancel(reason));
    waiter.join();
    EXPECT_EQ(status, reason);
    EXPECT_LT(absl::Now() - cancel_at, absl::Seconds(2));
  }

  // Fiber woken mid-wait with custom Status reason, after a false-predicate
  // wakeup to verify ExternalCancelHook re-arms cleanly across loop iterations.
  {
    CancellationSource source;
    thread::Mutex mu;
    thread::CondVar cv;
    bool ready = false;
    int predicate_checks = 0;
    SharedPromise<Unit> entered;

    Task waiter = SubmitTask([&, token = source.Token()]() -> absl::Status {
      thread::MutexLock lock(&mu);
      entered.SetValue(Unit{}).IgnoreError();
      return WaitUntil(
          &cv, &mu,
          [&]() {
            ++predicate_checks;
            return ready;
          },
          absl::Now() + absl::Seconds(10), token);
    });

    ASSERT_TRUE(entered.future().Await(absl::Now() + absl::Seconds(5)).ok());
    {
      thread::MutexLock lock(&mu);
      cv.SignalAll();  // Spurious wake with ready == false.
    }
    thread::SleepFor(absl::Milliseconds(15));
    EXPECT_FALSE(waiter.IsReady());

    const absl::Time cancel_at = absl::Now();
    const absl::Status reason = absl::AbortedError("fiber wait aborted");
    ASSERT_TRUE(source.RequestCancel(reason));

    const absl::Status status =
        waiter.Await(absl::Now() + absl::Seconds(5)).status();
    EXPECT_EQ(status, reason);
    EXPECT_LT(absl::Now() - cancel_at, absl::Seconds(2));
    EXPECT_GE(predicate_checks, 2);
  }

  // Deadline expiry with live (uncancelled) CancellationToken on both OS thread
  // and fiber.
  {
    CancellationSource source;
    thread::Mutex mu;
    thread::CondVar cv;
    absl::Status os_status;
    std::thread os_waiter([&]() {
      thread::MutexLock lock(&mu);
      os_status = WaitCancelable(&cv, &mu, absl::Now() + absl::Milliseconds(15),
                                 source.Token());
    });
    os_waiter.join();
    EXPECT_EQ(os_status.code(), absl::StatusCode::kDeadlineExceeded);

    Task fiber_waiter = SubmitTask([token = source.Token()]() -> absl::Status {
      thread::Mutex local_mu;
      thread::CondVar local_cv;
      thread::MutexLock lock(&local_mu);
      return WaitUntil(
          &local_cv, &local_mu, []() { return false; },
          absl::Now() + absl::Milliseconds(15), token);
    });
    EXPECT_EQ(
        fiber_waiter.Await(absl::Now() + absl::Seconds(5)).status().code(),
        absl::StatusCode::kDeadlineExceeded);
  }
}

TEST(FutureWaitTest, WaitCancelableConcurrentRaceStress) {
  for (int i = 0; i < 100; ++i) {
    CancellationSource source;
    thread::Mutex mu;
    thread::CondVar cv;
    bool ready = false;
    const absl::Status custom = absl::ResourceExhaustedError("stress cancel");

    std::thread canceller([&]() { source.RequestCancel(custom); });
    absl::Status status;
    {
      thread::MutexLock lock(&mu);
      status = WaitUntil(
          &cv, &mu, [&ready]() { return ready; },
          absl::Now() + absl::Seconds(5), source.Token());
    }
    canceller.join();
    EXPECT_EQ(status, custom);
  }
}

// --- a11::Await --------------------------------------------------------------

TEST(FutureWaitTest, AwaitInvalidAndReadyFastPath) {
  // Invalid future.
  const Future<int> invalid;
  EXPECT_EQ(Await(invalid).status().code(),
            absl::StatusCode::kFailedPrecondition);

  CancellationSource cancelled_source;
  ASSERT_TRUE(cancelled_source.RequestCancel(absl::AbortedError("aborted")));
  EXPECT_EQ(Await(invalid, cancelled_source.Token()).status().code(),
            absl::StatusCode::kFailedPrecondition);

  // Already-ready future wins even with cancelled token and past deadline.
  const Future<int> ready = ReadyFuture<int>(42);
  const absl::StatusOr<int> ready_res =
      Await(ready, cancelled_source.Token(), absl::InfinitePast());
  ASSERT_TRUE(ready_res.ok()) << ready_res.status();
  EXPECT_EQ(*ready_res, 42);

  // Already-ready pending-state future.
  Promise<int> p;
  std::atomic<int> cancel_calls{0};
  ASSERT_TRUE(p.SetCancellationCallback([&]() { ++cancel_calls; }).ok());
  ASSERT_TRUE(p.SetValue(77).ok());
  const absl::StatusOr<int> settled_res =
      Await(p.future(), cancelled_source.Token(), absl::InfinitePast(),
            /*cancel_future_on_abort=*/true);
  ASSERT_TRUE(settled_res.ok()) << settled_res.status();
  EXPECT_EQ(*settled_res, 77);
  EXPECT_EQ(cancel_calls.load(), 0);
}

TEST(FutureWaitTest, AwaitWithoutTokenRespectsDeadlineAndCancelFlag) {
  // Timeout with cancel_future_on_abort = true cancels underlying future.
  {
    Promise<int> p;
    std::atomic<int> cancel_calls{0};
    ASSERT_TRUE(p.SetCancellationCallback([&]() { ++cancel_calls; }).ok());
    const absl::StatusOr<int> res = Await(p.future(), CancellationToken::None(),
                                          absl::Now() + absl::Milliseconds(15),
                                          /*cancel_future_on_abort=*/true);
    EXPECT_EQ(res.status().code(), absl::StatusCode::kDeadlineExceeded);
    EXPECT_EQ(cancel_calls.load(), 1);
  }

  // Timeout with cancel_future_on_abort = false does NOT cancel future.
  {
    Promise<int> p;
    std::atomic<int> cancel_calls{0};
    ASSERT_TRUE(p.SetCancellationCallback([&]() { ++cancel_calls; }).ok());
    const absl::StatusOr<int> res = Await(p.future(), CancellationToken::None(),
                                          absl::Now() + absl::Milliseconds(15),
                                          /*cancel_future_on_abort=*/false);
    EXPECT_EQ(res.status().code(), absl::StatusCode::kDeadlineExceeded);
    EXPECT_EQ(cancel_calls.load(), 0);
  }

  // Calling fiber cancelled without token.
  {
    Promise<int> p;
    std::atomic<int> cancel_calls{0};
    ASSERT_TRUE(p.SetCancellationCallback([&]() { ++cancel_calls; }).ok());
    SharedPromise<Unit> entered;

    Future<int> waiter = Submit<int>([&]() -> absl::StatusOr<int> {
      entered.SetValue(Unit{}).IgnoreError();
      return Await(p.future(), CancellationToken::None(),
                   absl::Now() + absl::Seconds(10),
                   /*cancel_future_on_abort=*/true);
    });

    ASSERT_TRUE(entered.future().Await(absl::Now() + absl::Seconds(5)).ok());
    ASSERT_TRUE(waiter.Cancel().ok());
    const absl::StatusOr<int> res =
        waiter.Await(absl::Now() + absl::Seconds(5));
    EXPECT_EQ(res.status().code(), absl::StatusCode::kCancelled);
    EXPECT_EQ(cancel_calls.load(), 1);
  }
}

TEST(FutureWaitTest, AwaitWithTokenOnFiberInstantCancelAndCompletion) {
  // Instant mid-wait cancel on fiber, cancel_future_on_abort = true.
  {
    Promise<int> p;
    std::atomic<int> cancel_calls{0};
    ASSERT_TRUE(p.SetCancellationCallback([&]() { ++cancel_calls; }).ok());
    CancellationSource source;
    SharedPromise<Unit> entered;

    Future<int> waiter =
        Submit<int>([&, token = source.Token()]() -> absl::StatusOr<int> {
          entered.SetValue(Unit{}).IgnoreError();
          return Await(p.future(), token, absl::Now() + absl::Seconds(10),
                       /*cancel_future_on_abort=*/true);
        });

    ASSERT_TRUE(entered.future().Await(absl::Now() + absl::Seconds(5)).ok());
    const absl::Time cancel_at = absl::Now();
    const absl::Status reason = absl::UnavailableError("fiber token cancel");
    ASSERT_TRUE(source.RequestCancel(reason));

    const absl::StatusOr<int> res =
        waiter.Await(absl::Now() + absl::Seconds(5));
    EXPECT_EQ(res.status(), reason);
    EXPECT_LT(absl::Now() - cancel_at, absl::Seconds(2));
    EXPECT_EQ(cancel_calls.load(), 1);
  }

  // Instant mid-wait cancel on fiber, cancel_future_on_abort = false.
  {
    Promise<int> p;
    std::atomic<int> cancel_calls{0};
    ASSERT_TRUE(p.SetCancellationCallback([&]() { ++cancel_calls; }).ok());
    CancellationSource source;
    SharedPromise<Unit> entered;

    Future<int> waiter =
        Submit<int>([&, token = source.Token()]() -> absl::StatusOr<int> {
          entered.SetValue(Unit{}).IgnoreError();
          return Await(p.future(), token, absl::Now() + absl::Seconds(10),
                       /*cancel_future_on_abort=*/false);
        });

    ASSERT_TRUE(entered.future().Await(absl::Now() + absl::Seconds(5)).ok());
    ASSERT_TRUE(source.RequestCancel(absl::AbortedError("no forward")));
    const absl::StatusOr<int> res =
        waiter.Await(absl::Now() + absl::Seconds(5));
    EXPECT_EQ(res.status().code(), absl::StatusCode::kAborted);
    EXPECT_EQ(cancel_calls.load(), 0);
  }

  // Normal completion on fiber with live token.
  {
    Promise<int> p;
    CancellationSource source;
    SharedPromise<Unit> entered;

    Future<int> waiter =
        Submit<int>([&, token = source.Token()]() -> absl::StatusOr<int> {
          entered.SetValue(Unit{}).IgnoreError();
          return Await(p.future(), token, absl::Now() + absl::Seconds(5));
        });

    ASSERT_TRUE(entered.future().Await(absl::Now() + absl::Seconds(5)).ok());
    ASSERT_TRUE(p.SetValue(321).ok());
    const absl::StatusOr<int> res =
        waiter.Await(absl::Now() + absl::Seconds(5));
    ASSERT_TRUE(res.ok()) << res.status();
    EXPECT_EQ(*res, 321);
  }

  // Calling fiber cancelled while token is still live.
  {
    Promise<int> p;
    std::atomic<int> cancel_calls{0};
    ASSERT_TRUE(p.SetCancellationCallback([&]() { ++cancel_calls; }).ok());
    CancellationSource source;
    SharedPromise<Unit> entered;

    Future<int> waiter =
        Submit<int>([&, token = source.Token()]() -> absl::StatusOr<int> {
          entered.SetValue(Unit{}).IgnoreError();
          return Await(p.future(), token, absl::Now() + absl::Seconds(10),
                       /*cancel_future_on_abort=*/true);
        });

    ASSERT_TRUE(entered.future().Await(absl::Now() + absl::Seconds(5)).ok());
    ASSERT_TRUE(waiter.Cancel().ok());
    const absl::StatusOr<int> res =
        waiter.Await(absl::Now() + absl::Seconds(5));
    EXPECT_EQ(res.status().code(), absl::StatusCode::kCancelled);
    EXPECT_EQ(cancel_calls.load(), 1);
  }
}

TEST(FutureWaitTest, AwaitWithTokenOnOsThreadInstantCancelAndCompletion) {
  // Instant mid-wait cancel on plain OS thread, cancel_future_on_abort = true,
  // including synchronous settlement inside future's Cancel callback (must not
  // deadlock on FutureState::mu).
  {
    SharedPromise<int> p;
    std::atomic<int> cancel_calls{0};
    ASSERT_TRUE(
        p.SetCancellationCallback([p, &cancel_calls]() {
           cancel_calls.fetch_add(1, std::memory_order_relaxed);
           p.SetStatus(absl::CancelledError("sync cancel")).IgnoreError();
         }).ok());
    CancellationSource source;
    std::atomic<bool> started{false};
    absl::StatusOr<int> res;

    std::thread waiter([&]() {
      started.store(true, std::memory_order_release);
      res = Await(p.future(), source.Token(), absl::Now() + absl::Seconds(10),
                  /*cancel_future_on_abort=*/true);
    });

    while (!started.load(std::memory_order_acquire)) {
      std::this_thread::yield();
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(15));
    const absl::Time cancel_at = absl::Now();
    const absl::Status reason =
        absl::PermissionDeniedError("os thread token cancel");
    ASSERT_TRUE(source.RequestCancel(reason));
    waiter.join();

    EXPECT_EQ(res.status(), reason);
    EXPECT_LT(absl::Now() - cancel_at, absl::Seconds(2));
    EXPECT_EQ(cancel_calls.load(), 1);
  }

  // Plain OS thread cancel_future_on_abort = false.
  {
    Promise<int> p;
    std::atomic<int> cancel_calls{0};
    ASSERT_TRUE(p.SetCancellationCallback([&]() { ++cancel_calls; }).ok());
    CancellationSource source;
    absl::StatusOr<int> res;

    std::thread waiter([&]() {
      res = Await(p.future(), source.Token(), absl::Now() + absl::Seconds(10),
                  /*cancel_future_on_abort=*/false);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(15));
    ASSERT_TRUE(source.RequestCancel(absl::AbortedError("os no cancel")));
    waiter.join();

    EXPECT_EQ(res.status().code(), absl::StatusCode::kAborted);
    EXPECT_EQ(cancel_calls.load(), 0);
  }

  // Plain OS thread normal completion before deadline/cancel.
  {
    Promise<int> p;
    CancellationSource source;
    absl::StatusOr<int> res;

    std::thread waiter([&]() {
      res = Await(p.future(), source.Token(), absl::Now() + absl::Seconds(5));
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(15));
    ASSERT_TRUE(p.SetValue(999).ok());
    waiter.join();

    ASSERT_TRUE(res.ok()) << res.status();
    EXPECT_EQ(*res, 999);
  }

  // Plain OS thread deadline expiry with live token.
  {
    Promise<int> p;
    std::atomic<int> cancel_calls{0};
    ASSERT_TRUE(p.SetCancellationCallback([&]() { ++cancel_calls; }).ok());
    CancellationSource source;
    absl::StatusOr<int> res;

    std::thread waiter([&]() {
      res = Await(p.future(), source.Token(),
                  absl::Now() + absl::Milliseconds(15),
                  /*cancel_future_on_abort=*/true);
    });
    waiter.join();
    EXPECT_EQ(res.status().code(), absl::StatusCode::kDeadlineExceeded);
    EXPECT_EQ(cancel_calls.load(), 1);
  }
}

TEST(FutureWaitTest, AwaitFutureOfStatusDistinguishesPayloadFromWaitError) {
  // 1. Producer publishes absl::Status as data payload (both fiber & thread).
  {
    Promise<absl::Status> p;
    CancellationSource source;
    absl::StatusOr<absl::Status> os_res;
    std::thread os_waiter([&]() {
      os_res =
          Await(p.future(), source.Token(), absl::Now() + absl::Seconds(5));
    });
    Future<absl::Status> fiber_waiter = Submit<absl::Status>(
        [f = p.future(),
         token = source.Token()]() -> absl::StatusOr<absl::Status> {
          return Await(f, token, absl::Now() + absl::Seconds(5));
        });
    std::this_thread::sleep_for(std::chrono::milliseconds(15));
    ASSERT_TRUE(p.SetValue(absl::NotFoundError("payload status")).ok());
    os_waiter.join();

    ASSERT_TRUE(os_res.ok()) << os_res.status();
    EXPECT_TRUE(absl::IsNotFound(*os_res));

    const absl::StatusOr<absl::Status> fiber_res =
        fiber_waiter.Await(absl::Now() + absl::Seconds(5));
    ASSERT_TRUE(fiber_res.ok()) << fiber_res.status();
    EXPECT_TRUE(absl::IsNotFound(*fiber_res));
  }

  // 2. Token cancel produces outer error (NOT wrapped as data) on both fiber
  //    and OS thread.
  {
    Promise<absl::Status> p;
    CancellationSource source;
    const absl::Status reason = absl::AbortedError("outer cancel error");

    absl::StatusOr<absl::Status> os_res;
    std::thread os_waiter([&]() {
      os_res =
          Await(p.future(), source.Token(), absl::Now() + absl::Seconds(10),
                /*cancel_future_on_abort=*/false);
    });
    Future<absl::Status> fiber_waiter = Submit<absl::Status>(
        [f = p.future(),
         token = source.Token()]() -> absl::StatusOr<absl::Status> {
          return Await(f, token, absl::Now() + absl::Seconds(10),
                       /*cancel_future_on_abort=*/false);
        });

    std::this_thread::sleep_for(std::chrono::milliseconds(15));
    ASSERT_TRUE(source.RequestCancel(reason));
    os_waiter.join();

    EXPECT_FALSE(os_res.ok());
    EXPECT_EQ(os_res.status(), reason);

    const absl::StatusOr<absl::Status> fiber_res =
        fiber_waiter.Await(absl::Now() + absl::Seconds(5));
    EXPECT_FALSE(fiber_res.ok());
    EXPECT_EQ(fiber_res.status(), reason);
  }

  // 3. Already-cancelled token and deadline exceeded produce outer errors.
  {
    Promise<absl::Status> p;
    CancellationSource source;
    ASSERT_TRUE(source.RequestCancel(absl::DataLossError("pre-cancelled")));

    const absl::StatusOr<absl::Status> pre_res =
        Await(p.future(), source.Token());
    EXPECT_FALSE(pre_res.ok());
    EXPECT_EQ(pre_res.status().code(), absl::StatusCode::kDataLoss);

    CancellationSource live;
    const absl::StatusOr<absl::Status> timeout_res =
        Await(p.future(), live.Token(), absl::Now() + absl::Milliseconds(10),
              /*cancel_future_on_abort=*/false);
    EXPECT_FALSE(timeout_res.ok());
    EXPECT_EQ(timeout_res.status().code(), absl::StatusCode::kDeadlineExceeded);
  }
}

// --- a11::Delay & a11::DelayUntil --------------------------------------------

TEST(FutureWaitTest, DelayAndDelayUntilFastPaths) {
  // Zero / negative duration and past deadline return ready immediately.
  const Task zero_delay = Delay(absl::ZeroDuration());
  EXPECT_TRUE(zero_delay.IsReady());
  EXPECT_TRUE(zero_delay.Await().ok());

  const Task neg_delay = Delay(-absl::Milliseconds(10));
  EXPECT_TRUE(neg_delay.IsReady());
  EXPECT_TRUE(neg_delay.Await().ok());

  const Task past_deadline = DelayUntil(absl::Now() - absl::Seconds(1));
  EXPECT_TRUE(past_deadline.IsReady());
  EXPECT_TRUE(past_deadline.Await().ok());

  // Already-cancelled token returns FailedTask with exact reason (even for
  // zero duration).
  CancellationSource source;
  const absl::Status reason = absl::PermissionDeniedError("delay denied");
  ASSERT_TRUE(source.RequestCancel(reason));

  const Task cancelled_zero = Delay(absl::ZeroDuration(), source.Token());
  EXPECT_TRUE(cancelled_zero.IsReady());
  EXPECT_EQ(cancelled_zero.Await().status(), reason);

  const Task cancelled_future = Delay(absl::Seconds(10), source.Token());
  EXPECT_TRUE(cancelled_future.IsReady());
  EXPECT_EQ(cancelled_future.Await().status(), reason);

  const Task cancelled_until =
      DelayUntil(absl::Now() + absl::Seconds(10), source.Token());
  EXPECT_TRUE(cancelled_until.IsReady());
  EXPECT_EQ(cancelled_until.Await().status(), reason);
}

TEST(FutureWaitTest, DelayAndDelayUntilCompleteCancelAndAllocateZeroFibers) {
  // Warm up worker pool once before measuring fiber creations.
  ASSERT_TRUE(
      Delay(absl::Milliseconds(1)).Await(absl::Now() + absl::Seconds(5)).ok());

  const size_t fibers_before = thread::internal::CreatedFiberCountForTesting();

  // 1. Normal completion of Delay and DelayUntil.
  {
    const absl::Time start = absl::Now();
    const Task t = Delay(absl::Milliseconds(25));
    EXPECT_TRUE(t.Await(absl::Now() + absl::Seconds(5)).ok());
    EXPECT_GE(absl::Now() - start, absl::Milliseconds(15));
  }
  {
    const absl::Time target = absl::Now() + absl::Milliseconds(25);
    const Task t = DelayUntil(target);
    EXPECT_TRUE(t.Await(absl::Now() + absl::Seconds(5)).ok());
    EXPECT_GE(absl::Now(), target - absl::Milliseconds(5));
  }

  // 2. Cancel via Future::Cancel().
  {
    const absl::Time start = absl::Now();
    const Task t = Delay(absl::Seconds(10));
    EXPECT_FALSE(t.IsReady());
    ASSERT_TRUE(t.Cancel().ok());
    EXPECT_TRUE(t.IsReady());
    EXPECT_EQ(t.Await().status().code(), absl::StatusCode::kCancelled);
    EXPECT_LT(absl::Now() - start, absl::Seconds(2));
  }

  // 3. Cancel via CancellationToken (preserves custom reason).
  {
    CancellationSource source;
    const absl::Time start = absl::Now();
    const Task t = Delay(absl::Seconds(10), source.Token());
    EXPECT_FALSE(t.IsReady());
    const absl::Status reason = absl::UnavailableError("shutdown");
    ASSERT_TRUE(source.RequestCancel(reason));
    EXPECT_TRUE(t.IsReady());
    EXPECT_EQ(t.Await().status(), reason);
    EXPECT_LT(absl::Now() - start, absl::Seconds(2));
  }

  // 4. Infinite delay cancelled by token and by Future::Cancel().
  {
    CancellationSource source;
    const Task t1 = Delay(absl::InfiniteDuration(), source.Token());
    EXPECT_FALSE(t1.IsReady());
    const absl::Status reason = absl::AbortedError("infinite cancelled");
    ASSERT_TRUE(source.RequestCancel(reason));
    EXPECT_EQ(t1.Await().status(), reason);

    const Task t2 = Delay(absl::InfiniteDuration());
    EXPECT_FALSE(t2.IsReady());
    ASSERT_TRUE(t2.Cancel().ok());
    EXPECT_EQ(t2.Await().status().code(), absl::StatusCode::kCancelled);
  }

  // 5. Normal completion with a live CancellationToken cleans up callback so
  //    cancelling the source afterwards is harmless.
  {
    CancellationSource source;
    const Task t = Delay(absl::Milliseconds(15), source.Token());
    EXPECT_TRUE(t.Await(absl::Now() + absl::Seconds(5)).ok());
    EXPECT_TRUE(source.RequestCancel(absl::InternalError("late")));
    EXPECT_TRUE(t.Await().ok());
  }

  const size_t fibers_after = thread::internal::CreatedFiberCountForTesting();
  EXPECT_EQ(fibers_after, fibers_before);
}

TEST(FutureWaitTest, DelayConcurrentCancelStress) {
  for (int i = 0; i < 100; ++i) {
    CancellationSource source;
    const Task t = Delay(absl::Milliseconds(2), source.Token());
    std::thread t_cancel([&source]() {
      source.RequestCancel(absl::AbortedError("race token"));
    });
    std::thread f_cancel([t]() { t.Cancel().IgnoreError(); });
    const absl::Status status =
        t.Await(absl::Now() + absl::Seconds(5)).status();
    t_cancel.join();
    f_cancel.join();
    EXPECT_TRUE(status.ok() || status.code() == absl::StatusCode::kCancelled ||
                status.code() == absl::StatusCode::kAborted)
        << status;
  }
}

// --- a11::WithTimeout --------------------------------------------------------

TEST(FutureWaitTest, WithTimeoutFastPaths) {
  // Invalid future returned as-is.
  const Future<int> invalid = WithTimeout(Future<int>{}, absl::Seconds(1));
  EXPECT_FALSE(invalid.valid());

  // Already-ready future returned immediately even for zero/negative timeout.
  const Future<int> ready =
      WithTimeout(ReadyFuture<int>(123), absl::ZeroDuration());
  EXPECT_TRUE(ready.IsReady());
  ASSERT_TRUE(ready.Await().ok());
  EXPECT_EQ(*ready.Await(), 123);

  // Infinite timeout returns original future directly.
  Promise<int> inf_p;
  std::atomic<int> inf_cancels{0};
  ASSERT_TRUE(inf_p.SetCancellationCallback([&]() { ++inf_cancels; }).ok());
  const Future<int> inf_f =
      WithTimeout(inf_p.future(), absl::InfiniteDuration());
  EXPECT_FALSE(inf_f.IsReady());
  ASSERT_TRUE(inf_f.Cancel().ok());
  EXPECT_EQ(inf_cancels.load(), 1);
  ASSERT_TRUE(inf_p.SetValue(5).ok());
  EXPECT_EQ(*inf_f.Await(), 5);

  // Zero/negative timeout on pending future fails immediately and respects
  // cancel_on_timeout.
  {
    Promise<int> p;
    std::atomic<int> cancels{0};
    ASSERT_TRUE(p.SetCancellationCallback([&]() { ++cancels; }).ok());
    const Future<int> timed = WithTimeout(p.future(), absl::ZeroDuration(),
                                          /*cancel_on_timeout=*/true);
    EXPECT_TRUE(timed.IsReady());
    EXPECT_EQ(timed.Await().status().code(),
              absl::StatusCode::kDeadlineExceeded);
    EXPECT_EQ(cancels.load(), 1);
  }
  {
    Promise<int> p;
    std::atomic<int> cancels{0};
    ASSERT_TRUE(p.SetCancellationCallback([&]() { ++cancels; }).ok());
    const Future<int> timed = WithTimeout(p.future(), -absl::Milliseconds(5),
                                          /*cancel_on_timeout=*/false);
    EXPECT_TRUE(timed.IsReady());
    EXPECT_EQ(timed.Await().status().code(),
              absl::StatusCode::kDeadlineExceeded);
    EXPECT_EQ(cancels.load(), 0);
  }
}

TEST(FutureWaitTest, WithTimeoutWinLoseCancelAndZeroFibers) {
  // Warm up worker pool once before measuring fiber creations.
  ASSERT_TRUE(
      Delay(absl::Milliseconds(1)).Await(absl::Now() + absl::Seconds(5)).ok());

  const size_t fibers_before = thread::internal::CreatedFiberCountForTesting();

  // 1. Future wins before timeout and cancels timer immediately.
  {
    Promise<int> p;
    std::atomic<int> cancels{0};
    ASSERT_TRUE(p.SetCancellationCallback([&]() { ++cancels; }).ok());

    const Future<int> raced = WithTimeout(p.future(), absl::Seconds(10),
                                          /*cancel_on_timeout=*/true);
    EXPECT_FALSE(raced.IsReady());
    ASSERT_TRUE(p.SetValue(42).ok());
    EXPECT_TRUE(raced.IsReady());
    const absl::StatusOr<int> res = raced.Await();
    ASSERT_TRUE(res.ok()) << res.status();
    EXPECT_EQ(*res, 42);
    EXPECT_EQ(cancels.load(), 0);
  }

  // 2. Timeout wins and cancels future (including synchronous re-entrant
  //    settlement inside inner Cancel callback).
  {
    SharedPromise<int> p;
    std::atomic<int> cancels{0};
    ASSERT_TRUE(
        p.SetCancellationCallback([p, &cancels]() {
           cancels.fetch_add(1, std::memory_order_relaxed);
           p.SetStatus(absl::CancelledError("sync inner cancel")).IgnoreError();
         }).ok());

    const Future<int> raced = WithTimeout(p.future(), absl::Milliseconds(20),
                                          /*cancel_on_timeout=*/true);
    const absl::StatusOr<int> res = raced.Await(absl::Now() + absl::Seconds(5));
    EXPECT_EQ(res.status().code(), absl::StatusCode::kDeadlineExceeded);
    EXPECT_EQ(cancels.load(), 1);
  }

  // 3. Timeout wins with cancel_on_timeout = false: does NOT cancel future,
  //    and late inner completion is safely ignored.
  {
    Promise<int> p;
    std::atomic<int> cancels{0};
    ASSERT_TRUE(p.SetCancellationCallback([&]() { ++cancels; }).ok());

    const Future<int> raced = WithTimeout(p.future(), absl::Milliseconds(20),
                                          /*cancel_on_timeout=*/false);
    const absl::StatusOr<int> res = raced.Await(absl::Now() + absl::Seconds(5));
    EXPECT_EQ(res.status().code(), absl::StatusCode::kDeadlineExceeded);
    EXPECT_EQ(cancels.load(), 0);

    ASSERT_TRUE(p.SetValue(88).ok());
    EXPECT_EQ(raced.Await().status().code(),
              absl::StatusCode::kDeadlineExceeded);
  }

  // 4. Outer Cancel() cancels both timer and inner future; inner settling
  //    after the original timeout duration still propagates its result rather
  //    than DeadlineExceededError.
  {
    Promise<int> p;
    std::atomic<int> cancels{0};
    ASSERT_TRUE(p.SetCancellationCallback([&]() { ++cancels; }).ok());

    const Future<int> raced = WithTimeout(p.future(), absl::Milliseconds(25),
                                          /*cancel_on_timeout=*/true);
    ASSERT_TRUE(raced.Cancel().ok());
    EXPECT_EQ(cancels.load(), 1);

    // Wait past the original 25ms timeout to verify the timer was cancelled.
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    EXPECT_FALSE(raced.IsReady());

    ASSERT_TRUE(p.SetStatus(absl::CancelledError("inner unwound")).ok());
    EXPECT_TRUE(raced.IsReady());
    EXPECT_EQ(raced.Await().status().code(), absl::StatusCode::kCancelled);
    EXPECT_EQ(raced.Await().status().message(), "inner unwound");
  }

  // 5. Future<absl::Status> timeout produces outer DeadlineExceededError, not
  //    a Status payload.
  {
    Promise<absl::Status> p;
    const Future<absl::Status> raced =
        WithTimeout(p.future(), absl::Milliseconds(15),
                    /*cancel_on_timeout=*/false);
    const absl::StatusOr<absl::Status> res =
        raced.Await(absl::Now() + absl::Seconds(5));
    EXPECT_FALSE(res.ok());
    EXPECT_EQ(res.status().code(), absl::StatusCode::kDeadlineExceeded);
  }

  const size_t fibers_after = thread::internal::CreatedFiberCountForTesting();
  EXPECT_EQ(fibers_after, fibers_before);
}

TEST(FutureWaitTest, WithTimeoutConcurrentRaceStress) {
  for (int i = 0; i < 100; ++i) {
    SharedPromise<int> p;
    std::atomic<int> cancels{0};
    ASSERT_TRUE(p.SetCancellationCallback([p, &cancels]() {
                   cancels.fetch_add(1, std::memory_order_relaxed);
                   p.SetStatus(absl::CancelledError("cancelled")).IgnoreError();
                 }).ok());
    const Future<int> raced = WithTimeout(p.future(), absl::Milliseconds(2),
                                          /*cancel_on_timeout=*/true);
    std::thread completer([p]() { p.SetValue(7).IgnoreError(); });
    std::thread canceller([raced]() { raced.Cancel().IgnoreError(); });

    const absl::StatusOr<int> res = raced.Await(absl::Now() + absl::Seconds(5));
    completer.join();
    canceller.join();
    if (res.ok()) {
      EXPECT_EQ(*res, 7);
    } else {
      EXPECT_TRUE(res.status().code() == absl::StatusCode::kDeadlineExceeded ||
                  res.status().code() == absl::StatusCode::kCancelled)
          << res.status();
    }
  }
}

}  // namespace
}  // namespace a11
