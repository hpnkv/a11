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
#include <variant>
#include <vector>

#include <absl/cleanup/cleanup.h>
#include <absl/status/status.h>
#include <absl/status/status_macros.h>
#include <absl/status/statusor.h>
#include <absl/time/clock.h>
#include <gtest/gtest.h>

#include "a11/concurrency/executor.h"
#include "a11/concurrency/parallel.h"
#include "thread/boost_primitives.h"
#include "thread/fiber.h"

namespace a11 {
namespace {

TEST(FutureTest, CompletesAcrossFiberAndExternalThread) {
  Future<int> value = Submit<int>([]() -> absl::StatusOr<int> { return 42; });
  const absl::StatusOr<int> result =
      value.Await(absl::Now() + absl::Seconds(5));
  ASSERT_TRUE(result.ok()) << result.status();
  EXPECT_EQ(*result, 42);
}

TEST(FutureTest, ReadyCasesComposeAndSurviveCompletionRaces) {
  for (unsigned i = 0; i < 500; ++i) {
    Promise<int> producer;
    const auto future = producer.future();
    std::thread setter([producer = std::move(producer)]() mutable {
      EXPECT_TRUE(producer.SetValue(42).ok());
    });
    const auto selected = thread::SelectUntil(absl::Now() + absl::Seconds(5),
                                              {future.OnReadyCase()});
    setter.join();
    ASSERT_EQ(selected, 0);
    ASSERT_TRUE(future.Await().ok());
    EXPECT_EQ(*future.Await(), 42);
    EXPECT_EQ(thread::SelectUntil(absl::Now(), {future.OnReadyCase()}), 0);
  }
  Promise<int> pending;
  thread::PermanentEvent cancel;
  cancel.Notify();
  EXPECT_EQ(thread::Select({pending.future().OnReadyCase(), cancel.OnEvent()}),
            1);
  EXPECT_FALSE(pending.future().IsReady());
  ASSERT_TRUE(pending.SetStatus(absl::CancelledError("producer stopped")).ok());
  EXPECT_EQ(thread::Select({pending.future().OnReadyCase()}), 0);
}

TEST(FutureTest, PropagatesStatus) {
  Future<int> value = Submit<int>(
      []() -> absl::StatusOr<int> { return absl::DataLossError("bad data"); });
  EXPECT_EQ(value.Await(absl::Now() + absl::Seconds(5)).status().code(),
            absl::StatusCode::kDataLoss);
}

TEST(FutureTest, StatusValuesRemainDistinctFromProducerAndWaitFailures) {
  Promise<absl::Status> producer;
  auto pending = producer.future();
  absl::StatusCode external = absl::StatusCode::kOk;
  std::thread waiter([pending, &external] {
    external = pending.Await(absl::Now()).status().code();
  });
  waiter.join();
  EXPECT_EQ(external, absl::StatusCode::kDeadlineExceeded);
  auto cooperative =
      Submit<absl::Status>([pending] { return pending.Await(absl::Now()); });
  EXPECT_EQ(cooperative.Await(absl::Now() + absl::Seconds(5)).status().code(),
            absl::StatusCode::kDeadlineExceeded);
  EXPECT_FALSE(pending.IsReady());
  ASSERT_TRUE(producer.SetValue(absl::NotFoundError("status as data")).ok());
  auto value = pending.Await();
  ASSERT_TRUE(value.ok()) << value.status();
  EXPECT_TRUE(absl::IsNotFound(*value));
  Promise<absl::Status> failure;
  ASSERT_TRUE(failure.SetStatus(absl::DataLossError("producer failure")).ok());
  EXPECT_EQ(failure.future().Await().status().code(),
            absl::StatusCode::kDataLoss);
  Future<absl::Status> invalid;
  EXPECT_EQ(invalid.Await().status().code(),
            absl::StatusCode::kFailedPrecondition);
  bool called = false;
  invalid.OnReady([&called](const absl::StatusOr<absl::Status>& result) {
    called = true;
    EXPECT_EQ(result.status().code(), absl::StatusCode::kFailedPrecondition);
  });
  EXPECT_TRUE(called);
}

TEST(FutureTest, StatusWaitCancellationLeavesTheProducerAvailable) {
  Promise<absl::Status> producer;
  const auto pending = producer.future();
  auto entered = std::make_shared<Promise<Unit>>();
  auto observed = std::make_shared<Promise<absl::StatusCode>>();
  auto waiter =
      Submit<Unit>([pending, entered, observed]() -> absl::StatusOr<Unit> {
        ABSL_RETURN_IF_ERROR(entered->SetValue(Unit{}));
        const auto result = pending.Await();
        ABSL_RETURN_IF_ERROR(observed->SetValue(result.status().code()));
        ABSL_RETURN_IF_ERROR(result.status());
        return Unit{};
      });
  ASSERT_TRUE(entered->future().Await(absl::Now() + absl::Seconds(5)).ok());
  ASSERT_TRUE(waiter.Cancel().ok());
  const auto result = observed->future().Await(absl::Now() + absl::Seconds(5));
  ASSERT_TRUE(result.ok()) << result.status();
  EXPECT_EQ(*result, absl::StatusCode::kCancelled);
  EXPECT_FALSE(pending.IsReady());
  EXPECT_EQ(waiter.Await(absl::Now() + absl::Seconds(5)).status().code(),
            absl::StatusCode::kCancelled);
  ASSERT_TRUE(producer.SetValue(absl::OkStatus()).ok());
  const auto value = pending.Await();
  ASSERT_TRUE(value.ok()) << value.status();
  EXPECT_TRUE(value->ok());
}

TEST(FutureTest, RunAllJoinsOwnedWorkAfterTheWaitingFiberIsCancelled) {
  for (const bool cooperative : {false, true}) {
    struct Signals {
      Promise<Unit> entered;
      thread::PermanentEvent release;
      Promise<Unit> child_done;
    };

    auto signals = std::make_shared<Signals>();
    auto parent = SubmitTask([signals, cooperative] {
      std::vector<absl::AnyInvocable<absl::Status() &&>> work;
      work.emplace_back([signals, cooperative] {
        signals->entered.SetValue(Unit{}).IgnoreError();
        if (cooperative) {
          thread::Select({thread::OnCancel(), signals->release.OnEvent()});
        } else {
          thread::Select({signals->release.OnEvent()});
        }
        signals->child_done.SetValue(Unit{}).IgnoreError();
        return absl::OkStatus();
      });
      work.emplace_back([] { return absl::OkStatus(); });
      return RunAllToCompletion(std::move(work));
    });
    const absl::Cleanup release = [&] {
      if (!signals->release.HasBeenNotified()) {
        signals->release.Notify();
      }
      parent.Await(absl::Now() + absl::Seconds(2)).IgnoreError();
      signals->child_done.future()
          .Await(absl::Now() + absl::Seconds(2))
          .IgnoreError();
    };
    ASSERT_TRUE(
        signals->entered.future().Await(absl::Now() + absl::Seconds(2)).ok());
    ASSERT_TRUE(parent.Cancel().ok());
    if (!cooperative) {
      const auto pending = parent.Await(absl::Now() + absl::Milliseconds(50));
      EXPECT_TRUE(absl::IsDeadlineExceeded(pending.status()))
          << pending.status();
      signals->release.Notify();
    }
    EXPECT_TRUE(absl::IsCancelled(
        parent.Await(absl::Now() + absl::Seconds(2)).status()));
    EXPECT_TRUE(signals->child_done.future()
                    .Await(absl::Now() + absl::Seconds(2))
                    .ok());
  }
}

TEST(FutureTest, PendingWaitersWakeOnCompletionAndAbandonment) {
  for (const bool abandon : {false, true}) {
    auto producer = std::make_unique<Promise<int>>();
    Future<int> pending = producer->future();
    std::atomic<int> entered{0};
    std::optional<absl::StatusOr<int>> thread_result;
    const absl::Time deadline = absl::Now() + absl::Seconds(5);
    std::thread external([&] {
      ++entered;
      thread_result = pending.Await(deadline);
    });
    Future<int> fiber =
        Submit<int>([pending, &entered, deadline]() -> absl::StatusOr<int> {
          ++entered;
          return pending.Await(deadline);
        });

    while (entered.load() != 2 && absl::Now() < deadline) {
      thread::SleepFor(absl::Milliseconds(1));
    }
    if (abandon) {
      producer.reset();
    } else {
      EXPECT_TRUE(producer->SetValue(42).ok());
    }
    const absl::StatusOr<int> fiber_result = fiber.Await(deadline);
    external.join();
    ASSERT_TRUE(thread_result.has_value());
    if (abandon) {
      EXPECT_EQ(fiber_result.status().code(), absl::StatusCode::kCancelled);
      EXPECT_EQ(thread_result->status().code(), absl::StatusCode::kCancelled);
    } else {
      ASSERT_TRUE(fiber_result.ok()) << fiber_result.status();
      ASSERT_TRUE(thread_result->ok()) << thread_result->status();
      EXPECT_EQ(*fiber_result, 42);
      EXPECT_EQ(**thread_result, 42);
    }
  }
}

TEST(FutureTest, CancellingFiberWaitDoesNotCompleteProducer) {
  Promise<Unit> producer;
  Future<Unit> pending = producer.future();
  std::atomic<bool> entered{false};
  Task waiter = Submit<Unit>([pending, &entered]() -> absl::StatusOr<Unit> {
    entered = true;
    return pending.Await(absl::Now() + absl::Seconds(5));
  });
  const absl::Time deadline = absl::Now() + absl::Seconds(5);
  while (!entered && absl::Now() < deadline) {
    thread::SleepFor(absl::Milliseconds(1));
  }
  EXPECT_TRUE(entered);
  ASSERT_TRUE(waiter.Cancel().ok());
  EXPECT_EQ(waiter.Await(deadline).status().code(),
            absl::StatusCode::kCancelled);
  EXPECT_FALSE(pending.IsReady());
  EXPECT_TRUE(producer.SetValue(Unit{}).ok());
  EXPECT_TRUE(pending.Await(deadline).ok());
}

TEST(FutureTest, CancelSafelyOwnsRootFiberUntilCompletion) {
  std::atomic<bool> started = false;
  Future<int> value = Submit<int>([&started]() -> absl::StatusOr<int> {
    started = true;
    while (!thread::Cancelled()) {
      thread::SleepFor(absl::Milliseconds(1));
    }
    return absl::CancelledError("observed cancellation");
  });
  const absl::Time start_limit = absl::Now() + absl::Seconds(5);
  while (!started && absl::Now() < start_limit) {
    thread::SleepFor(absl::Milliseconds(1));
  }
  ASSERT_TRUE(started);
  ASSERT_TRUE(value.Cancel().ok());
  EXPECT_EQ(value.Await(absl::Now() + absl::Seconds(5)).status().code(),
            absl::StatusCode::kCancelled);
  // Cancellation after completion is idempotent.
  EXPECT_TRUE(value.Cancel().ok());
}

TEST(FutureTest, CallableCapturesAreReleasedBeforeCompletionObservation) {
  for (const bool fail : {false, true}) {
    auto payload = std::make_shared<int>(42);
    const std::weak_ptr<int> weak = payload;
    std::atomic<bool> cleaned = false;
    Promise<Unit> gate;
    auto ready = gate.future();
    auto task = Submit<int>(
        [payload = std::move(payload), fail, ready]() -> absl::StatusOr<int> {
          ABSL_RETURN_IF_ERROR(ready.Await().status());
          if (fail) {
            return absl::DataLossError("original failure");
          }
          return *payload;
        });
    task.OnReady([&](const auto&) { cleaned = weak.expired(); });
    ASSERT_TRUE(gate.SetValue(Unit{}).ok());
    const auto result = task.Await(absl::Now() + absl::Seconds(5));
    EXPECT_EQ(result.ok(), !fail);
    EXPECT_TRUE(weak.expired());
    const auto limit = absl::Now() + absl::Seconds(5);
    while (!cleaned && absl::Now() < limit) {
      thread::SleepFor(absl::Milliseconds(1));
    }
    EXPECT_TRUE(cleaned);
  }
}

TEST(FutureTest, InlineReadyFuturesWorkAcrossAllOperations) {
  Future<int> ready = ReadyFuture<int>(42);
  EXPECT_TRUE(ready.valid());
  EXPECT_TRUE(ready.IsReady());
  EXPECT_TRUE(ready.Cancel().ok());
  EXPECT_EQ(thread::SelectUntil(absl::Now(), {ready.OnReadyCase()}), 0);
  const absl::StatusOr<int> value = ready.Await(absl::InfinitePast());
  ASSERT_TRUE(value.ok()) << value.status();
  EXPECT_EQ(*value, 42);

  int observed = 0;
  ready.OnReady([&observed](const absl::StatusOr<int>& result) {
    ASSERT_TRUE(result.ok());
    observed = *result;
  });
  EXPECT_EQ(observed, 42);

  const Future<int> copied = ready;
  EXPECT_TRUE(copied.valid());
  EXPECT_EQ(*copied.Await(), 42);

  const Future<int> continued =
      Then(ready, [](const absl::StatusOr<int>& result) -> absl::StatusOr<int> {
        ABSL_RETURN_IF_ERROR(result.status());
        return *result + 1;
      });
  EXPECT_TRUE(continued.IsReady());
  EXPECT_EQ(*continued.Await(), 43);

  Future<int> moved = std::move(ready);
  EXPECT_FALSE(ready.valid());
  EXPECT_FALSE(ready.IsReady());
  EXPECT_EQ(ready.Await().status().code(),
            absl::StatusCode::kFailedPrecondition);
  EXPECT_TRUE(moved.valid());
  EXPECT_EQ(*moved.Await(), 42);

  const Future<int> completed_err =
      CompletedFuture<int>(absl::NotFoundError("missing"));
  EXPECT_TRUE(completed_err.valid());
  EXPECT_TRUE(completed_err.IsReady());
  EXPECT_EQ(completed_err.Await().status().code(), absl::StatusCode::kNotFound);

  const Future<int> failed =
      FailedFuture<int>(absl::PermissionDeniedError("denied"));
  EXPECT_TRUE(failed.valid());
  EXPECT_TRUE(failed.IsReady());
  EXPECT_TRUE(failed.Cancel().ok());
  EXPECT_EQ(thread::Select({failed.OnReadyCase()}), 0);
  EXPECT_EQ(failed.Await().status().code(),
            absl::StatusCode::kPermissionDenied);

  const Future<absl::Status> status_data =
      ReadyFuture<absl::Status>(absl::NotFoundError("payload"));
  ASSERT_TRUE(status_data.Await().ok());
  EXPECT_EQ(status_data.Await()->code(), absl::StatusCode::kNotFound);

  const Future<absl::Status> status_err =
      FailedFuture<absl::Status>(absl::DataLossError("outer"));
  EXPECT_EQ(status_err.Await().status().code(), absl::StatusCode::kDataLoss);

  const Task ready_task = ReadyTask();
  EXPECT_TRUE(ready_task.valid());
  EXPECT_TRUE(ready_task.IsReady());
  EXPECT_TRUE(ready_task.Await().ok());

  const Task failed_task = FailedTask(absl::AbortedError("stopped"));
  EXPECT_TRUE(failed_task.valid());
  EXPECT_TRUE(failed_task.IsReady());
  EXPECT_EQ(failed_task.Await().status().code(), absl::StatusCode::kAborted);

  const Future<std::monostate> mono = ReadyFuture(std::monostate{});
  EXPECT_TRUE(mono.valid());
  EXPECT_TRUE(mono.IsReady());
  EXPECT_TRUE(mono.Await().ok());
}

TEST(FutureTest, SubmitTaskAndCancellationHookBehaveAsExpected) {
  auto payload = std::make_shared<int>(99);
  const std::weak_ptr<int> weak = payload;
  std::atomic<bool> cleaned = false;
  Task ok_task = SubmitTask([payload = std::move(payload)]() -> absl::Status {
    EXPECT_EQ(*payload, 99);
    return absl::OkStatus();
  });
  ok_task.OnReady([&](const absl::StatusOr<Unit>&) {
    cleaned.store(weak.expired(), std::memory_order_release);
  });
  EXPECT_TRUE(ok_task.Await(absl::Now() + absl::Seconds(5)).ok());
  EXPECT_TRUE(weak.expired());
  const absl::Time limit = absl::Now() + absl::Seconds(5);
  while (!cleaned.load(std::memory_order_acquire) && absl::Now() < limit) {
    thread::SleepFor(absl::Milliseconds(1));
  }
  EXPECT_TRUE(cleaned.load(std::memory_order_acquire));

  Task err_task = SubmitTask(
      []() -> absl::Status { return absl::InvalidArgumentError("bad"); });
  EXPECT_EQ(err_task.Await(absl::Now() + absl::Seconds(5)).status().code(),
            absl::StatusCode::kInvalidArgument);

  std::atomic<bool> hook_called = false;
  Promise<Unit> gate;
  const Task gate_future = gate.future();
  Future<int> hooked = SubmitWithCancellationHook<int>(
      [gate_future]() -> absl::StatusOr<int> {
        ABSL_RETURN_IF_ERROR(gate_future.Await().status());
        return 1;
      },
      [&hook_called]() { hook_called.store(true, std::memory_order_release); });
  ASSERT_TRUE(hooked.Cancel().ok());
  EXPECT_TRUE(hook_called.load(std::memory_order_acquire));
  EXPECT_EQ(hooked.Await(absl::Now() + absl::Seconds(5)).status().code(),
            absl::StatusCode::kCancelled);
}

TEST(FutureTest, ConcurrentMigratingFiberStacksHaveIndependentLifetime) {
  constexpr size_t kTaskCount = 512;
  std::vector<Future<size_t>> tasks;
  tasks.reserve(kTaskCount);
  for (size_t index = 0; index < kTaskCount; ++index) {
    tasks.push_back(
        Submit<size_t>([index]() -> absl::StatusOr<size_t> { return index; }));
  }
  for (size_t index = 0; index < tasks.size(); ++index) {
    absl::StatusOr<size_t> result =
        tasks[index].Await(absl::Now() + absl::Seconds(5));
    ASSERT_TRUE(result.ok()) << result.status();
    EXPECT_EQ(*result, index);
  }
}

}  // namespace
}  // namespace a11
