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

#include "a11/concurrency/executor.h"
#include "a11/concurrency/future.h"
#include "thread/boost_primitives.h"
#include "thread/fiber.h"
#include "thread/select.h"

namespace a11 {
namespace {

// --- Future::Join ------------------------------------------------------------

TEST(FutureCombinatorsTest, JoinHandlesInvalidAndAlreadyReadyFutures) {
  Future<int> invalid;
  EXPECT_FALSE(invalid.Join());
  EXPECT_FALSE(invalid.Join(absl::InfinitePast()));

  Future<int> ready = ReadyFuture<int>(7);
  EXPECT_TRUE(ready.Join(absl::InfinitePast()));
  Future<int> moved = std::move(ready);
  EXPECT_FALSE(ready.Join());
  EXPECT_TRUE(moved.Join(absl::InfinitePast()));

  const Future<int> failed = FailedFuture<int>(absl::NotFoundError("missing"));
  EXPECT_TRUE(failed.Join(absl::InfinitePast()));

  Promise<int> settled;
  ASSERT_TRUE(settled.SetValue(12).ok());
  EXPECT_TRUE(settled.future().Join(absl::InfinitePast()));
}

TEST(FutureCombinatorsTest, JoinIgnoresCallingFiberCancellation) {
  for (const bool fail_child : {false, true}) {
    SharedPromise<Unit> child_started;
    SharedPromise<Unit> waiter_entered_join;
    thread::PermanentEvent release_child;
    std::atomic<bool> child_finished{false};
    std::atomic<bool> join_returned{false};
    std::atomic<bool> child_finished_before_join_returned{false};

    Task parent = SubmitTask([&, fail_child]() -> absl::Status {
      int stack_capture = 123;
      Task child = SubmitTask([&, fail_child]() -> absl::Status {
        child_started.SetValue(Unit{}).IgnoreError();
        thread::Select({release_child.OnEvent()});
        stack_capture += 1;
        child_finished.store(true, std::memory_order_release);
        if (fail_child) {
          return absl::DataLossError("child failed");
        }
        return absl::OkStatus();
      });

      const absl::Status wait_start = child_started.future().Await().status();
      if (!wait_start.ok()) {
        child.Join();
        return wait_start;
      }

      waiter_entered_join.SetValue(Unit{}).IgnoreError();
      const bool joined = child.Join();
      child_finished_before_join_returned.store(
          child_finished.load(std::memory_order_acquire) &&
              stack_capture == 124,
          std::memory_order_release);
      join_returned.store(joined, std::memory_order_release);
      return joined ? absl::OkStatus()
                    : absl::InternalError("Join returned false");
    });

    const absl::Cleanup cleanup = [&] {
      if (!release_child.HasBeenNotified()) {
        release_child.Notify();
      }
      parent.Join(absl::Now() + absl::Seconds(5));
    };

    ASSERT_TRUE(waiter_entered_join.future()
                    .Await(absl::Now() + absl::Seconds(5))
                    .ok());
    // Cancel the parent fiber while it is blocked inside child.Join().
    ASSERT_TRUE(parent.Cancel().ok());

    // Give the scheduler time to deliver cancellation to parent; Join() must
    // NOT return early before child actually finishes.
    thread::SleepFor(absl::Milliseconds(40));
    EXPECT_FALSE(join_returned.load(std::memory_order_acquire));
    EXPECT_FALSE(parent.IsReady());

    release_child.Notify();
    ASSERT_TRUE(parent.Join(absl::Now() + absl::Seconds(5)));
    EXPECT_TRUE(parent.Await().ok());
    EXPECT_TRUE(join_returned.load(std::memory_order_acquire));
    EXPECT_TRUE(
        child_finished_before_join_returned.load(std::memory_order_acquire));
  }
}

TEST(FutureCombinatorsTest, JoinRespectsDeadlineOnFiberAndOsThread) {
  Promise<int> producer;
  const Future<int> pending = producer.future();

  // Plain OS thread timeout.
  std::atomic<bool> thread_timed_out_join{true};
  std::thread timeout_thread([pending, &thread_timed_out_join]() {
    thread_timed_out_join.store(
        pending.Join(absl::Now() + absl::Milliseconds(10)),
        std::memory_order_release);
  });
  timeout_thread.join();
  EXPECT_FALSE(thread_timed_out_join.load(std::memory_order_acquire));

  // Fiber timeout (even when the calling fiber is cancelled while waiting).
  SharedPromise<Unit> fiber_entered;
  Future<bool> fiber_timeout =
      Submit<bool>([pending, fiber_entered]() -> absl::StatusOr<bool> {
        fiber_entered.SetValue(Unit{}).IgnoreError();
        return pending.Join(absl::Now() + absl::Milliseconds(25));
      });
  ASSERT_TRUE(
      fiber_entered.future().Await(absl::Now() + absl::Seconds(5)).ok());
  const absl::Time cancel_at = absl::Now();
  ASSERT_TRUE(fiber_timeout.Cancel().ok());
  const absl::StatusOr<bool> fiber_res =
      fiber_timeout.Await(absl::Now() + absl::Seconds(5));
  ASSERT_TRUE(fiber_res.ok()) << fiber_res.status();
  EXPECT_FALSE(*fiber_res);
  EXPECT_GE(absl::Now() - cancel_at, absl::Milliseconds(10));

  // Plain OS thread wakes on completion.
  std::atomic<bool> os_joined{false};
  std::thread waiter([pending, &os_joined]() {
    os_joined.store(pending.Join(absl::Now() + absl::Seconds(5)),
                    std::memory_order_release);
  });
  ASSERT_TRUE(producer.SetStatus(absl::AbortedError("done")).ok());
  waiter.join();
  EXPECT_TRUE(os_joined.load(std::memory_order_acquire));
  EXPECT_TRUE(pending.Join(absl::InfinitePast()));
}

// --- SharedPromise & ResolveTask ---------------------------------------------

TEST(FutureCombinatorsTest, SharedPromiseDoesNotAutoAbandonAndSupportsShare) {
  // Default-constructed SharedPromise does not abandon when all copies drop.
  Future<int> orphaned;
  {
    SharedPromise<int> first;
    const SharedPromise<int> second = first;
    EXPECT_TRUE(first.valid());
    EXPECT_TRUE(second.valid());
    orphaned = first.future();
  }
  EXPECT_FALSE(orphaned.IsReady());

  // Promise::Share moves state without abandoning on original destruction.
  Future<int> shared_future;
  SharedPromise<int> shared_handle;
  {
    Promise<int> original;
    shared_future = original.future();
    shared_handle = original.Share();
    EXPECT_EQ(original.SetValue(1).code(),
              absl::StatusCode::kFailedPrecondition);
  }
  EXPECT_FALSE(shared_future.IsReady());
  ASSERT_TRUE(shared_handle.SetValue(99).ok());
  EXPECT_EQ(shared_handle.SetValue(100).code(),
            absl::StatusCode::kAlreadyExists);
  const absl::StatusOr<int> value = shared_future.Await();
  ASSERT_TRUE(value.ok()) << value.status();
  EXPECT_EQ(*value, 99);

  // Explicit Abandon() publishes Cancelled or custom status, and is idempotent.
  SharedPromise<int> to_abandon;
  const Future<int> abandoned_default = to_abandon.future();
  to_abandon.Abandon();
  EXPECT_EQ(abandoned_default.Await().status().code(),
            absl::StatusCode::kCancelled);
  // Second Abandon() is a no-op.
  to_abandon.Abandon(absl::DataLossError("late"));
  EXPECT_EQ(abandoned_default.Await().status().code(),
            absl::StatusCode::kCancelled);

  SharedPromise<int> custom_abandon;
  const Future<int> abandoned_custom = custom_abandon.future();
  custom_abandon.Abandon(absl::UnavailableError("shutting down"));
  EXPECT_EQ(abandoned_custom.Await().status().code(),
            absl::StatusCode::kUnavailable);

  SharedPromise<int> ok_abandon;
  const Future<int> abandoned_ok = ok_abandon.future();
  ok_abandon.Abandon(absl::OkStatus());
  EXPECT_EQ(abandoned_ok.Await().status().code(), absl::StatusCode::kCancelled);
}

TEST(FutureCombinatorsTest, SharedPromiseCancelCallbackAndSelfDestructInReady) {
  std::atomic<int> cancel_count{0};
  SharedPromise<int> producer;
  ASSERT_TRUE(producer
                  .SetCancellationCallback(
                      [&cancel_count]() { cancel_count.fetch_add(1); })
                  .ok());
  const Future<int> future = producer.future();
  ASSERT_TRUE(future.Cancel().ok());
  EXPECT_EQ(cancel_count.load(), 1);

  // Callback destroys the last SharedPromise owner during SetValue().
  auto holder = std::make_unique<SharedPromise<int>>(producer);
  producer = SharedPromise<int>{};
  int observed = 0;
  future.OnReady([&holder, &observed](const absl::StatusOr<int>& result) {
    ASSERT_TRUE(result.ok());
    observed = *result;
    holder.reset();
  });
  ASSERT_TRUE(holder->SetValue(55).ok());
  EXPECT_EQ(observed, 55);
  EXPECT_EQ(holder, nullptr);
}

TEST(FutureCombinatorsTest, SharedPromiseStatusPayloadAndResolveTask) {
  SharedPromise<absl::Status> status_promise;
  ASSERT_TRUE(status_promise.SetValue(absl::NotFoundError("as data")).ok());
  const absl::StatusOr<absl::Status> payload = status_promise.future().Await();
  ASSERT_TRUE(payload.ok()) << payload.status();
  EXPECT_TRUE(absl::IsNotFound(*payload));

  SharedPromise<absl::Status> status_error;
  ASSERT_TRUE(status_error.SetStatus(absl::DataLossError("outer")).ok());
  EXPECT_EQ(status_error.future().Await().status().code(),
            absl::StatusCode::kDataLoss);

  Promise<Unit> ok_promise;
  ASSERT_TRUE(ResolveTask(&ok_promise, absl::OkStatus()).ok());
  EXPECT_TRUE(ok_promise.future().Await().ok());

  Promise<Unit> err_promise;
  ASSERT_TRUE(
      ResolveTask(&err_promise, absl::PermissionDeniedError("denied")).ok());
  EXPECT_EQ(err_promise.future().Await().status().code(),
            absl::StatusCode::kPermissionDenied);

  const SharedPromise<Unit> shared_ok;
  ASSERT_TRUE(ResolveTask(&shared_ok, absl::OkStatus()).ok());
  EXPECT_TRUE(shared_ok.future().Await().ok());

  const SharedPromise<Unit> shared_err;
  ASSERT_TRUE(
      ResolveTask(&shared_err, absl::ResourceExhaustedError("full")).ok());
  EXPECT_EQ(shared_err.future().Await().status().code(),
            absl::StatusCode::kResourceExhausted);

  const SharedPromise<Unit> unit_method;
  ASSERT_TRUE(unit_method.SetUnitStatus(absl::OkStatus()).ok());
  EXPECT_TRUE(unit_method.future().Await().ok());
}

TEST(FutureCombinatorsTest, SharedPromiseConcurrentSettlementRace) {
  constexpr int kThreads = 8;
  SharedPromise<int> producer;
  const Future<int> future = producer.future();
  std::atomic<int> winners{0};
  std::atomic<int> already_exists{0};

  std::vector<std::thread> threads;
  threads.reserve(kThreads);
  for (int i = 0; i < kThreads; ++i) {
    threads.emplace_back([producer, i, &winners, &already_exists]() {
      const absl::Status status = producer.SetValue(i);
      if (status.ok()) {
        winners.fetch_add(1);
      } else if (absl::IsAlreadyExists(status)) {
        already_exists.fetch_add(1);
      }
    });
  }
  for (std::thread& t : threads) {
    t.join();
  }
  EXPECT_EQ(winners.load(), 1);
  EXPECT_EQ(already_exists.load(), kThreads - 1);
  EXPECT_TRUE(future.Await().ok());
}

// --- ThenAsync ---------------------------------------------------------------

TEST(FutureCombinatorsTest, ThenAsyncReadyFastPathAndAsyncChaining) {
  // Ready fast path returning ready inner future.
  const Future<std::string> fast = ThenAsync(
      ReadyFuture<int>(21),
      [](const absl::StatusOr<int>& result) -> Future<std::string> {
        if (!result.ok()) {
          return FailedFuture<std::string>(result.status());
        }
        return ReadyFuture<std::string>("v=" + std::to_string(*result * 2));
      });
  EXPECT_TRUE(fast.IsReady());
  ASSERT_TRUE(fast.Await().ok());
  EXPECT_EQ(*fast.Await(), "v=42");

  // Ready fast path returning pending inner future (preserves inner Cancel).
  std::atomic<bool> inner_cancelled{false};
  Promise<int> fast_inner;
  ASSERT_TRUE(
      fast_inner.SetCancellationCallback([&]() { inner_cancelled = true; })
          .ok());
  const Future<int> fast_pending = ThenAsync(
      ReadyFuture<int>(1),
      [inner_future = fast_inner.future()](
          const absl::StatusOr<int>&) -> Future<int> { return inner_future; });
  EXPECT_FALSE(fast_pending.IsReady());
  ASSERT_TRUE(fast_pending.Cancel().ok());
  EXPECT_TRUE(inner_cancelled.load());
  ASSERT_TRUE(fast_inner.SetValue(77).ok());
  EXPECT_EQ(*fast_pending.Await(), 77);

  // Two pending stages, move-only lambda capture, release capture before stage2
  // completes.
  auto capture_guard = std::make_shared<int>(10);
  const std::weak_ptr<int> weak_capture = capture_guard;
  Promise<int> stage1;
  Promise<std::string> stage2;
  const Future<std::string> chained = ThenAsync(
      stage1.future(),
      [stage2_future = stage2.future(), owned = std::make_unique<int>(5),
       capture_guard = std::move(capture_guard)](
          const absl::StatusOr<int>& first) mutable -> Future<std::string> {
        if (!first.ok()) {
          return FailedFuture<std::string>(first.status());
        }
        EXPECT_EQ(*first + *owned + *capture_guard, 25);
        return stage2_future;
      });
  EXPECT_FALSE(chained.IsReady());
  ASSERT_TRUE(stage1.SetValue(10).ok());
  EXPECT_FALSE(chained.IsReady());
  EXPECT_TRUE(weak_capture.expired());
  ASSERT_TRUE(stage2.SetValue("done").ok());
  EXPECT_TRUE(chained.IsReady());
  ASSERT_TRUE(chained.Await().ok());
  EXPECT_EQ(*chained.Await(), "done");
}

TEST(FutureCombinatorsTest, ThenAsyncPropagatesFailuresAndInvalidInnerFuture) {
  // Stage 1 failure propagated.
  Promise<int> stage1_err;
  const Future<int> propagated =
      ThenAsync(stage1_err.future(), [](const absl::StatusOr<int>& result) {
        if (!result.ok()) {
          return FailedFuture<int>(result.status());
        }
        return ReadyFuture<int>(*result + 1);
      });
  ASSERT_TRUE(stage1_err.SetStatus(absl::NotFoundError("gone")).ok());
  EXPECT_EQ(propagated.Await().status().code(), absl::StatusCode::kNotFound);

  // Stage 1 failure recovered by stage 2.
  Promise<int> stage1_recover;
  Promise<int> fallback;
  const Future<int> recovered =
      ThenAsync(stage1_recover.future(),
                [fb = fallback.future()](const absl::StatusOr<int>& result) {
                  if (!result.ok()) {
                    return fb;
                  }
                  return ReadyFuture<int>(*result);
                });
  ASSERT_TRUE(stage1_recover.SetStatus(absl::UnavailableError("retry")).ok());
  EXPECT_FALSE(recovered.IsReady());
  ASSERT_TRUE(fallback.SetValue(101).ok());
  ASSERT_TRUE(recovered.Await().ok());
  EXPECT_EQ(*recovered.Await(), 101);

  // Stage 2 failure propagated.
  Promise<int> stage1_ok;
  Promise<int> stage2_err;
  const Future<int> failed_inner = ThenAsync(
      stage1_ok.future(),
      [f = stage2_err.future()](const absl::StatusOr<int>&) { return f; });
  ASSERT_TRUE(stage1_ok.SetValue(1).ok());
  ASSERT_TRUE(stage2_err.SetStatus(absl::DataLossError("corrupt")).ok());
  EXPECT_EQ(failed_inner.Await().status().code(), absl::StatusCode::kDataLoss);

  // Invalid inner future returned from continuation.
  Promise<int> stage1_invalid;
  const Future<int> invalid_inner =
      ThenAsync(stage1_invalid.future(),
                [](const absl::StatusOr<int>&) { return Future<int>{}; });
  ASSERT_TRUE(stage1_invalid.SetValue(1).ok());
  EXPECT_EQ(invalid_inner.Await().status().code(),
            absl::StatusCode::kFailedPrecondition);
}

TEST(FutureCombinatorsTest, ThenAsyncForwardsCancelInStage1Stage2AndRace) {
  // Stage 1 cancellation.
  std::atomic<int> stage1_cancels{0};
  std::atomic<int> stage2_cancels{0};
  Promise<int> stage1;
  Promise<int> stage2;
  ASSERT_TRUE(stage1.SetCancellationCallback([&]() { ++stage1_cancels; }).ok());
  ASSERT_TRUE(stage2.SetCancellationCallback([&]() { ++stage2_cancels; }).ok());
  const Future<int> chain1 =
      ThenAsync(stage1.future(),
                [f = stage2.future()](const absl::StatusOr<int>& result) {
                  if (!result.ok()) {
                    return FailedFuture<int>(result.status());
                  }
                  return f;
                });
  ASSERT_TRUE(chain1.Cancel().ok());
  EXPECT_EQ(stage1_cancels.load(), 1);
  EXPECT_EQ(stage2_cancels.load(), 0);
  ASSERT_TRUE(stage1.SetStatus(absl::CancelledError("s1")).ok());
  EXPECT_EQ(chain1.Await().status().code(), absl::StatusCode::kCancelled);

  // Stage 2 cancellation (stage 1 already complete; must not re-cancel s1).
  std::atomic<int> s1_cancels{0};
  std::atomic<int> s2_cancels{0};
  Promise<int> p1;
  Promise<int> p2;
  ASSERT_TRUE(p1.SetCancellationCallback([&]() { ++s1_cancels; }).ok());
  ASSERT_TRUE(p2.SetCancellationCallback([&]() { ++s2_cancels; }).ok());
  const Future<int> chain2 = ThenAsync(
      p1.future(), [f = p2.future()](const absl::StatusOr<int>&) { return f; });
  ASSERT_TRUE(p1.SetValue(5).ok());
  ASSERT_TRUE(chain2.Cancel().ok());
  EXPECT_EQ(s1_cancels.load(), 0);
  EXPECT_EQ(s2_cancels.load(), 1);
  ASSERT_TRUE(p2.SetStatus(absl::CancelledError("s2")).ok());
  EXPECT_EQ(chain2.Await().status().code(), absl::StatusCode::kCancelled);

  // Cancel-before-inner-stage race: cancelling stage 1 synchronously completes
  // stage 1 on the same thread, and continuation still spawns a pending stage 2
  // which must immediately receive Cancel() without deadlocking.
  SharedPromise<int> race_p1;
  SharedPromise<int> race_p2;
  std::atomic<int> race_p2_cancels{0};
  ASSERT_TRUE(race_p1
                  .SetCancellationCallback(
                      [race_p1]() { race_p1.SetValue(1).IgnoreError(); })
                  .ok());
  ASSERT_TRUE(race_p2
                  .SetCancellationCallback([race_p2, &race_p2_cancels]() {
                    ++race_p2_cancels;
                    race_p2.SetStatus(absl::CancelledError("inner cancelled"))
                        .IgnoreError();
                  })
                  .ok());
  const Future<int> race_chain = ThenAsync(
      race_p1.future(),
      [f = race_p2.future()](const absl::StatusOr<int>&) { return f; });
  ASSERT_TRUE(race_chain.Cancel().ok());
  EXPECT_EQ(race_p2_cancels.load(), 1);
  EXPECT_EQ(race_chain.Await().status().code(), absl::StatusCode::kCancelled);
}

// --- WhenAll -----------------------------------------------------------------

TEST(FutureCombinatorsTest, WhenAllEmptySingleAndMultiSuccess) {
  const Task empty = WhenAll({});
  EXPECT_TRUE(empty.IsReady());
  EXPECT_TRUE(empty.Await().ok());

  Promise<Unit> single_p;
  std::atomic<bool> single_cancelled{false};
  ASSERT_TRUE(
      single_p.SetCancellationCallback([&]() { single_cancelled = true; })
          .ok());
  const Task single = WhenAll({single_p.future()});
  EXPECT_FALSE(single.IsReady());
  ASSERT_TRUE(single.Cancel().ok());
  EXPECT_TRUE(single_cancelled.load());
  ASSERT_TRUE(single_p.SetValue(Unit{}).ok());
  EXPECT_TRUE(single.Await().ok());

  // Multi: mix of ready and pending, completing out of order.
  Promise<Unit> p0;
  Promise<Unit> p1;
  const Task all = WhenAll({ReadyTask(), p0.future(), p1.future()});
  EXPECT_FALSE(all.IsReady());
  ASSERT_TRUE(p1.SetValue(Unit{}).ok());
  EXPECT_FALSE(all.IsReady());
  ASSERT_TRUE(p0.SetValue(Unit{}).ok());
  EXPECT_TRUE(all.IsReady());
  EXPECT_TRUE(all.Await().ok());
}

TEST(FutureCombinatorsTest, WhenAllWaitsForAllBeforePublishingFirstError) {
  Promise<Unit> p0;
  Promise<Unit> p1;
  Promise<Unit> p2;
  const Task all = WhenAll({p0.future(), p1.future(), p2.future()});

  ASSERT_TRUE(p1.SetStatus(absl::NotFoundError("first failure")).ok());
  EXPECT_FALSE(all.IsReady());
  ASSERT_TRUE(p0.SetStatus(absl::DataLossError("second failure")).ok());
  EXPECT_FALSE(all.IsReady());
  ASSERT_TRUE(p2.SetValue(Unit{}).ok());
  EXPECT_TRUE(all.IsReady());
  EXPECT_EQ(all.Await().status().code(), absl::StatusCode::kNotFound);
}

TEST(FutureCombinatorsTest, WhenAllForwardsCancelAndHandlesConcurrentSettle) {
  Promise<Unit> p0;
  Promise<Unit> p1;
  std::atomic<int> cancelled{0};
  ASSERT_TRUE(p0.SetCancellationCallback([&]() { ++cancelled; }).ok());
  ASSERT_TRUE(p1.SetCancellationCallback([&]() { ++cancelled; }).ok());
  const Task all = WhenAll({p0.future(), p1.future()});
  ASSERT_TRUE(all.Cancel().ok());
  EXPECT_EQ(cancelled.load(), 2);
  ASSERT_TRUE(p0.SetStatus(absl::CancelledError("c0")).ok());
  ASSERT_TRUE(p1.SetStatus(absl::CancelledError("c1")).ok());
  EXPECT_EQ(all.Await().status().code(), absl::StatusCode::kCancelled);

  // Concurrent multi-thread settlement.
  constexpr size_t kTasks = 32;
  std::vector<SharedPromise<Unit>> promises(kTasks);
  std::vector<Task> tasks;
  tasks.reserve(kTasks);
  for (const SharedPromise<Unit>& p : promises) {
    tasks.push_back(p.future());
  }
  const Task joined = WhenAll(std::move(tasks));
  std::vector<std::thread> workers;
  workers.reserve(kTasks);
  for (size_t i = 0; i < kTasks; ++i) {
    workers.emplace_back(
        [p = promises[i]]() { p.SetValue(Unit{}).IgnoreError(); });
  }
  for (std::thread& t : workers) {
    t.join();
  }
  EXPECT_TRUE(joined.Await(absl::Now() + absl::Seconds(5)).ok());
}

// --- WhenAllSettled ----------------------------------------------------------

TEST(FutureCombinatorsTest, WhenAllSettledPreservesOrderAndForwardsCancel) {
  const Future<std::vector<absl::StatusOr<int>>> empty =
      WhenAllSettled<int>({});
  EXPECT_TRUE(empty.IsReady());
  ASSERT_TRUE(empty.Await().ok());
  EXPECT_TRUE(empty.Await()->empty());

  Promise<int> p0;
  Promise<int> p1;
  Promise<int> p2;
  std::atomic<int> cancelled{0};
  ASSERT_TRUE(p0.SetCancellationCallback([&]() { ++cancelled; }).ok());
  ASSERT_TRUE(p1.SetCancellationCallback([&]() { ++cancelled; }).ok());
  ASSERT_TRUE(p2.SetCancellationCallback([&]() { ++cancelled; }).ok());

  const Future<std::vector<absl::StatusOr<int>>> settled =
      WhenAllSettled<int>({p0.future(), p1.future(), p2.future(),
                           ReadyFuture<int>(30), Future<int>{}});
  EXPECT_FALSE(settled.IsReady());
  ASSERT_TRUE(settled.Cancel().ok());
  EXPECT_EQ(cancelled.load(), 3);

  // Complete out of order with mix of values and errors.
  ASSERT_TRUE(p2.SetValue(20).ok());
  EXPECT_FALSE(settled.IsReady());
  ASSERT_TRUE(p0.SetStatus(absl::InvalidArgumentError("bad0")).ok());
  EXPECT_FALSE(settled.IsReady());
  ASSERT_TRUE(p1.SetValue(10).ok());

  EXPECT_TRUE(settled.IsReady());
  const absl::StatusOr<std::vector<absl::StatusOr<int>>> results =
      settled.Await();
  ASSERT_TRUE(results.ok()) << results.status();
  ASSERT_EQ(results->size(), 5U);
  EXPECT_EQ((*results)[0].status().code(), absl::StatusCode::kInvalidArgument);
  ASSERT_TRUE((*results)[1].ok());
  EXPECT_EQ(*(*results)[1], 10);
  ASSERT_TRUE((*results)[2].ok());
  EXPECT_EQ(*(*results)[2], 20);
  ASSERT_TRUE((*results)[3].ok());
  EXPECT_EQ(*(*results)[3], 30);
  EXPECT_EQ((*results)[4].status().code(),
            absl::StatusCode::kFailedPrecondition);
}

// --- WhenAny -----------------------------------------------------------------

TEST(FutureCombinatorsTest, WhenAnyEmptyAndReadyFastPath) {
  const auto empty = WhenAny<int>({});
  EXPECT_TRUE(empty.IsReady());
  EXPECT_EQ(empty.Await().status().code(), absl::StatusCode::kInvalidArgument);

  // Ready fast path with cancel_others = false.
  Promise<int> pending0;
  Promise<int> pending2;
  std::atomic<int> cancelled{0};
  ASSERT_TRUE(pending0.SetCancellationCallback([&]() { ++cancelled; }).ok());
  ASSERT_TRUE(pending2.SetCancellationCallback([&]() { ++cancelled; }).ok());
  const auto fast_no_cancel =
      WhenAny<int>({pending0.future(), ReadyFuture<int>(88), pending2.future()},
                   /*cancel_others=*/false);
  EXPECT_TRUE(fast_no_cancel.IsReady());
  EXPECT_EQ(cancelled.load(), 0);
  ASSERT_TRUE(fast_no_cancel.Await().ok());
  EXPECT_EQ(fast_no_cancel.Await()->first, 1U);
  ASSERT_TRUE(fast_no_cancel.Await()->second.ok());
  EXPECT_EQ(*fast_no_cancel.Await()->second, 88);

  // Ready fast path with cancel_others = true.
  const auto fast_cancel =
      WhenAny<int>({pending0.future(), ReadyFuture<int>(99), pending2.future()},
                   /*cancel_others=*/true);
  EXPECT_TRUE(fast_cancel.IsReady());
  EXPECT_EQ(cancelled.load(), 2);
  ASSERT_TRUE(fast_cancel.Await().ok());
  EXPECT_EQ(fast_cancel.Await()->first, 1U);
  EXPECT_EQ(*fast_cancel.Await()->second, 99);
}

TEST(FutureCombinatorsTest, WhenAnyWithoutAndWithCancelOthers) {
  // cancel_others = false: losers are not cancelled and late completions are
  // ignored.
  {
    Promise<int> p0;
    Promise<int> p1;
    Promise<int> p2;
    std::atomic<int> cancelled{0};
    ASSERT_TRUE(p0.SetCancellationCallback([&]() { ++cancelled; }).ok());
    ASSERT_TRUE(p1.SetCancellationCallback([&]() { ++cancelled; }).ok());
    ASSERT_TRUE(p2.SetCancellationCallback([&]() { ++cancelled; }).ok());

    const auto any = WhenAny<int>({p0.future(), p1.future(), p2.future()},
                                  /*cancel_others=*/false);
    EXPECT_FALSE(any.IsReady());
    ASSERT_TRUE(p2.SetValue(200).ok());
    EXPECT_TRUE(any.IsReady());
    EXPECT_EQ(cancelled.load(), 0);

    // Late losers settle cleanly without changing winner.
    ASSERT_TRUE(p0.SetValue(100).ok());
    ASSERT_TRUE(p1.SetStatus(absl::DataLossError("late")).ok());
    ASSERT_TRUE(any.Await().ok());
    EXPECT_EQ(any.Await()->first, 2U);
    ASSERT_TRUE(any.Await()->second.ok());
    EXPECT_EQ(*any.Await()->second, 200);
  }

  // cancel_others = true: cancels all losers BEFORE settling outer future,
  // even when loser cancellation synchronously completes the loser on the same
  // thread.
  {
    SharedPromise<int> p0;
    SharedPromise<int> p1;
    SharedPromise<int> p2;
    std::atomic<int> p0_cancelled{0};
    std::atomic<int> p1_cancelled{0};
    std::atomic<int> p2_cancelled{0};
    ASSERT_TRUE(p0.SetCancellationCallback([p0, &p0_cancelled]() {
                    ++p0_cancelled;
                    p0.SetStatus(absl::CancelledError("sync c0")).IgnoreError();
                  }).ok());
    ASSERT_TRUE(p1.SetCancellationCallback([&]() { ++p1_cancelled; }).ok());
    ASSERT_TRUE(p2.SetCancellationCallback([p2, &p2_cancelled]() {
                    ++p2_cancelled;
                    p2.SetStatus(absl::CancelledError("sync c2")).IgnoreError();
                  }).ok());

    const auto any = WhenAny<int>({p0.future(), p1.future(), p2.future()},
                                  /*cancel_others=*/true);
    bool losers_cancelled_before_ready = false;
    any.OnReady([&](const auto&) {
      losers_cancelled_before_ready =
          (p0_cancelled.load() == 1 && p1_cancelled.load() == 0 &&
           p2_cancelled.load() == 1);
    });

    ASSERT_TRUE(p1.SetStatus(absl::NotFoundError("winner error")).ok());
    EXPECT_TRUE(any.IsReady());
    EXPECT_TRUE(losers_cancelled_before_ready);
    EXPECT_EQ(p0_cancelled.load(), 1);
    EXPECT_EQ(p1_cancelled.load(), 0);
    EXPECT_EQ(p2_cancelled.load(), 1);
    ASSERT_TRUE(any.Await().ok());
    EXPECT_EQ(any.Await()->first, 1U);
    EXPECT_EQ(any.Await()->second.status().code(), absl::StatusCode::kNotFound);
  }
}

TEST(FutureCombinatorsTest, WhenAnyOuterCancelAndConcurrentRace) {
  // Outer Cancel() forwards to every constituent future.
  {
    Promise<int> p0;
    Promise<int> p1;
    std::atomic<int> cancelled{0};
    ASSERT_TRUE(p0.SetCancellationCallback([&]() { ++cancelled; }).ok());
    ASSERT_TRUE(p1.SetCancellationCallback([&]() { ++cancelled; }).ok());

    const auto any = WhenAny<int>({p0.future(), p1.future()},
                                  /*cancel_others=*/false);
    ASSERT_TRUE(any.Cancel().ok());
    EXPECT_EQ(cancelled.load(), 2);
    ASSERT_TRUE(p0.SetStatus(absl::CancelledError("c0")).ok());
    ASSERT_TRUE(any.Await().ok());
    EXPECT_EQ(any.Await()->first, 0U);
    EXPECT_EQ(any.Await()->second.status().code(),
              absl::StatusCode::kCancelled);
  }

  // Concurrent multi-thread race with cancel_others = true.
  constexpr size_t kRacers = 16;
  std::vector<SharedPromise<size_t>> promises(kRacers);
  std::vector<Future<size_t>> futures;
  futures.reserve(kRacers);
  std::atomic<int> cancel_calls{0};
  for (size_t i = 0; i < kRacers; ++i) {
    ASSERT_TRUE(promises[i]
                    .SetCancellationCallback([&cancel_calls]() {
                      cancel_calls.fetch_add(1, std::memory_order_relaxed);
                    })
                    .ok());
    futures.push_back(promises[i].future());
  }
  const auto raced = WhenAny<size_t>(std::move(futures),
                                     /*cancel_others=*/true);
  std::vector<std::thread> threads;
  threads.reserve(kRacers);
  for (size_t i = 0; i < kRacers; ++i) {
    threads.emplace_back(
        [p = promises[i], i]() { p.SetValue(i * 10).IgnoreError(); });
  }
  for (std::thread& t : threads) {
    t.join();
  }
  const auto result = raced.Await(absl::Now() + absl::Seconds(5));
  ASSERT_TRUE(result.ok()) << result.status();
  ASSERT_LT(result->first, kRacers);
  ASSERT_TRUE(result->second.ok());
  EXPECT_EQ(*result->second, result->first * 10);
}

}  // namespace
}  // namespace a11
