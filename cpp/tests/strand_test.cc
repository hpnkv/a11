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

#include "a11/concurrency/strand.h"

#include <atomic>
#include <cstddef>
#include <deque>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <absl/base/thread_annotations.h>
#include <absl/functional/any_invocable.h>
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

// Exercises Clang -Wthread-safety annotations with `ABSL_GUARDED_BY(strand_)`
// and `ABSL_EXCLUSIVE_LOCKS_REQUIRED(strand_)` plus runtime `AssertOnStrand()`.
class SerializedState final {
 public:
  explicit SerializedState(Strand::DispatchFn dispatch = nullptr,
                           size_t max_batch_per_turn = 64)
      : strand_(std::move(dispatch), max_batch_per_turn) {}

  Future<int> Record(size_t producer_id, size_t sequence) {
    return strand_.Post<int>(
        [this, producer_id, sequence]() -> absl::StatusOr<int> {
          strand_.AssertOnStrand();
          return RecordOnStrand(producer_id, sequence);
        });
  }

  Future<int> GetTotal() {
    return strand_.Post<int>([this]() -> absl::StatusOr<int> {
      strand_.AssertOnStrand();
      return total_;
    });
  }

  Future<std::vector<std::pair<size_t, size_t>>> SnapshotLog() {
    return strand_.Post<std::vector<std::pair<size_t, size_t>>>(
        [this]() -> absl::StatusOr<std::vector<std::pair<size_t, size_t>>> {
          strand_.AssertOnStrand();
          return log_;
        });
  }

  [[nodiscard]] int MaxObservedOverlap() const noexcept {
    return max_overlap_.load(std::memory_order_acquire);
  }

 private:
  int RecordOnStrand(size_t producer_id, size_t sequence)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(strand_) {
    const int active =
        atomic_in_flight_.fetch_add(1, std::memory_order_acq_rel) + 1;
    int prev_max = max_overlap_.load(std::memory_order_relaxed);
    while (active > prev_max &&
           !max_overlap_.compare_exchange_weak(prev_max, active,
                                               std::memory_order_acq_rel)) {}

    ++in_flight_;
    EXPECT_EQ(in_flight_, 1);

    // Non-atomic mutations guarded strictly by `strand_`.
    ++total_;
    log_.emplace_back(producer_id, sequence);
    const int snapshot = total_;

    --in_flight_;
    atomic_in_flight_.fetch_sub(1, std::memory_order_acq_rel);
    return snapshot;
  }

  Strand strand_;
  int total_ ABSL_GUARDED_BY(strand_) = 0;
  int in_flight_ ABSL_GUARDED_BY(strand_) = 0;
  std::vector<std::pair<size_t, size_t>> log_ ABSL_GUARDED_BY(strand_);
  std::atomic<int> atomic_in_flight_{0};
  std::atomic<int> max_overlap_{0};
};

TEST(StrandTest, StrictFifoAndZeroOverlapUnderConcurrentProducers) {
  // 1. Single-producer strict FIFO ordering.
  {
    SerializedState state;
    constexpr size_t kCount = 100;
    std::vector<Future<int>> futures;
    futures.reserve(kCount);
    for (size_t i = 0; i < kCount; ++i) {
      futures.push_back(state.Record(/*producer_id=*/0, i));
    }
    for (size_t i = 0; i < kCount; ++i) {
      const absl::StatusOr<int> value =
          futures[i].Await(absl::Now() + absl::Seconds(5));
      ASSERT_TRUE(value.ok());
      EXPECT_EQ(*value, static_cast<int>(i + 1));
    }
    const absl::StatusOr<std::vector<std::pair<size_t, size_t>>> log =
        state.SnapshotLog().Await(absl::Now() + absl::Seconds(5));
    ASSERT_TRUE(log.ok());
    ASSERT_EQ(log->size(), kCount);
    for (size_t i = 0; i < kCount; ++i) {
      EXPECT_EQ((*log)[i].second, i);
    }
    EXPECT_EQ(state.MaxObservedOverlap(), 1);
  }

  // 2. Concurrent serialization under 4 OS threads + 4 fibers (8 producers).
  {
    SerializedState state(/*dispatch=*/nullptr, /*max_batch_per_turn=*/16);
    constexpr size_t kThreadProducers = 4;
    constexpr size_t kFiberProducers = 4;
    constexpr size_t kTotalProducers = kThreadProducers + kFiberProducers;
    constexpr size_t kItemsPerProducer = 100;

    std::vector<std::thread> threads;
    threads.reserve(kThreadProducers);
    for (size_t p = 0; p < kThreadProducers; ++p) {
      threads.emplace_back([&state, p]() {
        std::vector<Future<int>> local;
        local.reserve(kItemsPerProducer);
        for (size_t i = 0; i < kItemsPerProducer; ++i) {
          local.push_back(state.Record(p, i));
        }
        for (const Future<int>& f : local) {
          EXPECT_TRUE(f.Await(absl::Now() + absl::Seconds(10)).ok());
        }
      });
    }

    std::vector<Task> fiber_tasks;
    fiber_tasks.reserve(kFiberProducers);
    for (size_t p = kThreadProducers; p < kTotalProducers; ++p) {
      fiber_tasks.push_back(SubmitTask([&state, p]() -> absl::Status {
        std::vector<Future<int>> local;
        local.reserve(kItemsPerProducer);
        for (size_t i = 0; i < kItemsPerProducer; ++i) {
          local.push_back(state.Record(p, i));
        }
        for (const Future<int>& f : local) {
          if (const absl::StatusOr<int> r =
                  f.Await(absl::Now() + absl::Seconds(10));
              !r.ok()) {
            return r.status();
          }
        }
        return absl::OkStatus();
      }));
    }

    for (std::thread& t : threads) {
      t.join();
    }
    for (const Task& task : fiber_tasks) {
      EXPECT_TRUE(task.Await(absl::Now() + absl::Seconds(10)).ok());
    }

    const absl::StatusOr<int> total =
        state.GetTotal().Await(absl::Now() + absl::Seconds(5));
    ASSERT_TRUE(total.ok());
    EXPECT_EQ(*total, static_cast<int>(kTotalProducers * kItemsPerProducer));
    EXPECT_EQ(state.MaxObservedOverlap(), 1);

    // Every individual producer's items must appear strictly in FIFO order.
    const absl::StatusOr<std::vector<std::pair<size_t, size_t>>> log =
        state.SnapshotLog().Await(absl::Now() + absl::Seconds(5));
    ASSERT_TRUE(log.ok());
    ASSERT_EQ(log->size(), kTotalProducers * kItemsPerProducer);
    std::vector<size_t> expected_seq(kTotalProducers, 0);
    for (const auto& [producer_id, seq] : *log) {
      ASSERT_LT(producer_id, kTotalProducers);
      EXPECT_EQ(seq, expected_seq[producer_id]);
      ++expected_seq[producer_id];
    }
    for (size_t p = 0; p < kTotalProducers; ++p) {
      EXPECT_EQ(expected_seq[p], kItemsPerProducer);
    }
  }
}

TEST(StrandTest, BatchYieldingRespectsMaxBatchPerTurn) {
  std::deque<absl::AnyInvocable<void() &&>> pending_turns;
  size_t dispatch_count = 0;
  Strand strand(
      [&pending_turns, &dispatch_count](absl::AnyInvocable<void() &&> turn) {
        ++dispatch_count;
        pending_turns.push_back(std::move(turn));
      },
      /*max_batch_per_turn=*/2);

  constexpr size_t kTotalItems = 20;
  std::vector<size_t> executed;
  std::vector<Future<size_t>> futures;
  futures.reserve(kTotalItems);
  for (size_t i = 0; i < kTotalItems; ++i) {
    futures.push_back(strand.Post<size_t>(
        [&strand, &executed, i]() -> absl::StatusOr<size_t> {
          strand.AssertOnStrand();
          executed.push_back(i);
          return i * 10;
        }));
  }

  // Only a single initial turn should be scheduled while queue fills.
  EXPECT_EQ(dispatch_count, 1U);
  EXPECT_EQ(pending_turns.size(), 1U);
  EXPECT_TRUE(executed.empty());

  size_t turns_run = 0;
  while (!pending_turns.empty()) {
    absl::AnyInvocable<void() &&> turn = std::move(pending_turns.front());
    pending_turns.pop_front();
    std::move(turn)();
    ++turns_run;
    EXPECT_EQ(executed.size(), turns_run * 2U);
    if (turns_run < 10U) {
      EXPECT_EQ(pending_turns.size(), 1U);
    } else {
      // Exact multiple of batch size must not schedule an extra empty turn.
      EXPECT_TRUE(pending_turns.empty());
    }
  }

  EXPECT_EQ(turns_run, 10U);
  EXPECT_EQ(dispatch_count, 10U);
  ASSERT_EQ(executed.size(), kTotalItems);
  for (size_t i = 0; i < kTotalItems; ++i) {
    EXPECT_EQ(executed[i], i);
    const absl::StatusOr<size_t> value = futures[i].Await();
    ASSERT_TRUE(value.ok());
    EXPECT_EQ(*value, i * 10);
  }
}

TEST(StrandTest, CustomDispatchFnManualHostLoopAndEdgeCases) {
  std::deque<absl::AnyInvocable<void() &&>> host_queue;
  // max_batch_per_turn == 0 must clamp to 1 to guarantee forward progress.
  Strand strand(
      [&host_queue](absl::AnyInvocable<void() &&> turn) {
        host_queue.push_back(std::move(turn));
      },
      /*max_batch_per_turn=*/0);

  // Null work returns InvalidArgumentError immediately without dispatching.
  const Future<int> null_value =
      strand.Post<int>(absl::AnyInvocable<absl::StatusOr<int>() &&>{});
  EXPECT_TRUE(null_value.IsReady());
  EXPECT_EQ(null_value.Await().status().code(),
            absl::StatusCode::kInvalidArgument);
  const Task null_task =
      strand.PostTask(absl::AnyInvocable<absl::Status() &&>{});
  EXPECT_TRUE(null_task.IsReady());
  EXPECT_EQ(null_task.Await().status().code(),
            absl::StatusCode::kInvalidArgument);
  EXPECT_TRUE(host_queue.empty());

  std::vector<std::string> trace;
  Future<std::string> nested_future;
  const Task first = strand.PostTask([&]() -> absl::Status {
    strand.AssertOnStrand();
    trace.emplace_back("first");
    nested_future =
        strand.Post<std::string>([&]() -> absl::StatusOr<std::string> {
          strand.AssertOnStrand();
          trace.emplace_back("nested");
          return std::string("ok");
        });
    return absl::OkStatus();
  });
  const Task failing = strand.PostTask([&]() -> absl::Status {
    strand.AssertOnStrand();
    trace.emplace_back("failing");
    return absl::PermissionDeniedError("denied");
  });
  const Future<absl::Status> status_as_value =
      strand.Post<absl::Status>([&]() -> absl::StatusOr<absl::Status> {
        strand.AssertOnStrand();
        trace.emplace_back("status_value");
        return absl::InvalidArgumentError("payload status");
      });

  size_t turns = 0;
  while (!host_queue.empty()) {
    absl::AnyInvocable<void() &&> turn = std::move(host_queue.front());
    host_queue.pop_front();
    std::move(turn)();
    ++turns;
  }

  // Clamped batch size of 1 runs 4 items across 4 turns in FIFO order.
  EXPECT_EQ(turns, 4U);
  ASSERT_EQ(trace.size(), 4U);
  EXPECT_EQ(trace[0], "first");
  EXPECT_EQ(trace[1], "failing");
  EXPECT_EQ(trace[2], "status_value");
  EXPECT_EQ(trace[3], "nested");

  EXPECT_TRUE(first.Await().ok());
  EXPECT_EQ(failing.Await().status().code(),
            absl::StatusCode::kPermissionDenied);
  ASSERT_TRUE(status_as_value.Await().ok());
  EXPECT_EQ(status_as_value.Await()->code(),
            absl::StatusCode::kInvalidArgument);
  ASSERT_TRUE(nested_future.valid());
  ASSERT_TRUE(nested_future.Await().ok());
  EXPECT_EQ(*nested_future.Await(), "ok");
}

TEST(StrandTest, DrainAsyncWhenIdleAndBusySpawnsZeroFibers) {
  // 1. DrainAsync() when idle returns ReadyTask immediately and rejects new
  //    posts without spawning any fiber.
  {
    Strand strand;
    const size_t fibers_before =
        thread::internal::CreatedFiberCountForTesting();
    const Task drain = strand.DrainAsync();
    const size_t fibers_after = thread::internal::CreatedFiberCountForTesting();

    EXPECT_EQ(fibers_after, fibers_before);
    EXPECT_TRUE(drain.IsReady());
    EXPECT_TRUE(drain.Await().ok());
    EXPECT_FALSE(strand.IsClosed());

    const Future<int> rejected =
        strand.Post<int>([]() -> absl::StatusOr<int> { return 1; });
    EXPECT_TRUE(rejected.IsReady());
    EXPECT_EQ(rejected.Await().status().code(), absl::StatusCode::kCancelled);
  }

  // 2. DrainAsync() when busy (manual dispatcher) settles only after all
  //    already-queued items finish across batches, and spawns zero fibers.
  {
    std::deque<absl::AnyInvocable<void() &&>> pending_turns;
    Strand strand(
        [&pending_turns](absl::AnyInvocable<void() &&> turn) {
          pending_turns.push_back(std::move(turn));
        },
        /*max_batch_per_turn=*/2);

    int completed = 0;
    std::vector<Task> tasks;
    tasks.reserve(5);
    for (int i = 0; i < 5; ++i) {
      tasks.push_back(strand.PostTask([&strand, &completed]() -> absl::Status {
        strand.AssertOnStrand();
        ++completed;
        return absl::OkStatus();
      }));
    }

    const size_t fibers_before =
        thread::internal::CreatedFiberCountForTesting();
    const Task drain1 = strand.DrainAsync();
    const Task drain2 = strand.DrainAsync();
    const size_t fibers_after = thread::internal::CreatedFiberCountForTesting();

    EXPECT_EQ(fibers_after, fibers_before);
    EXPECT_FALSE(drain1.IsReady());
    EXPECT_FALSE(drain2.IsReady());

    // New posts are rejected immediately once draining starts.
    const Task rejected =
        strand.PostTask([]() -> absl::Status { return absl::OkStatus(); });
    EXPECT_TRUE(rejected.IsReady());
    EXPECT_EQ(rejected.Await().status().code(), absl::StatusCode::kCancelled);

    // Run first two batches (4 of 5 items): drain must still be pending.
    for (int batch = 0; batch < 2; ++batch) {
      ASSERT_FALSE(pending_turns.empty());
      absl::AnyInvocable<void() &&> turn = std::move(pending_turns.front());
      pending_turns.pop_front();
      std::move(turn)();
      EXPECT_FALSE(drain1.IsReady());
      EXPECT_FALSE(drain2.IsReady());
    }
    EXPECT_EQ(completed, 4);

    // Final batch finishes the 5th item and settles both drain waiters.
    ASSERT_EQ(pending_turns.size(), 1U);
    absl::AnyInvocable<void() &&> final_turn = std::move(pending_turns.front());
    pending_turns.pop_front();
    std::move(final_turn)();

    EXPECT_EQ(completed, 5);
    EXPECT_TRUE(drain1.IsReady());
    EXPECT_TRUE(drain2.IsReady());
    EXPECT_TRUE(drain1.Await().ok());
    EXPECT_TRUE(drain2.Await().ok());
    for (const Task& task : tasks) {
      EXPECT_TRUE(task.Await().ok());
    }

    // Calling DrainAsync() again after drain completed is immediately ready.
    const Task drain3 = strand.DrainAsync();
    EXPECT_TRUE(drain3.IsReady());
    EXPECT_TRUE(drain3.Await().ok());
  }

  // 3. DrainAsync() while a worker turn is actively running on default pool.
  {
    Strand strand;
    thread::PermanentEvent entered;
    thread::PermanentEvent release;

    const Task running = strand.PostTask([&]() -> absl::Status {
      strand.AssertOnStrand();
      entered.Notify();
      thread::Select({release.OnEvent()});
      return absl::OkStatus();
    });
    const Future<int> queued =
        strand.Post<int>([&strand]() -> absl::StatusOr<int> {
          strand.AssertOnStrand();
          return 42;
        });

    thread::Select({entered.OnEvent()});
    const size_t fibers_before =
        thread::internal::CreatedFiberCountForTesting();
    const Task drain = strand.DrainAsync();
    EXPECT_EQ(thread::internal::CreatedFiberCountForTesting(), fibers_before);
    EXPECT_FALSE(drain.IsReady());

    release.Notify();
    EXPECT_TRUE(drain.Await(absl::Now() + absl::Seconds(5)).ok());
    EXPECT_TRUE(running.Await(absl::Now() + absl::Seconds(5)).ok());
    const absl::StatusOr<int> queued_value =
        queued.Await(absl::Now() + absl::Seconds(5));
    ASSERT_TRUE(queued_value.ok());
    EXPECT_EQ(*queued_value, 42);
  }
}

TEST(StrandTest, CloseFailsUnstartedItemsOutsideLockAndSupportsReentrancy) {
  std::deque<absl::AnyInvocable<void() &&>> pending_turns;
  Strand strand([&pending_turns](absl::AnyInvocable<void() &&> turn) {
    pending_turns.push_back(std::move(turn));
  });

  int executed_count = 0;
  const Future<int> f1 = strand.Post<int>([&]() -> absl::StatusOr<int> {
    ++executed_count;
    return 1;
  });
  const Future<int> f2 = strand.Post<int>([&]() -> absl::StatusOr<int> {
    ++executed_count;
    return 2;
  });
  const Task f3 = strand.PostTask([&]() -> absl::Status {
    ++executed_count;
    return absl::OkStatus();
  });

  // Attach OnReady callbacks that re-enter Strand methods (Post, IsClosed,
  // Close, DrainAsync). If Close() held `mu`, these would deadlock immediately.
  bool f1_callback_ran = false;
  bool f2_callback_ran = false;
  bool f3_callback_ran = false;
  f1.OnReady([&](const absl::StatusOr<int>& result) {
    f1_callback_ran = true;
    EXPECT_EQ(result.status().code(), absl::StatusCode::kUnavailable);
    EXPECT_EQ(result.status().message(), "shutting down");
    EXPECT_TRUE(strand.IsClosed());
    const Future<int> nested =
        strand.Post<int>([]() -> absl::StatusOr<int> { return 99; });
    EXPECT_TRUE(nested.IsReady());
    EXPECT_EQ(nested.Await().status().code(), absl::StatusCode::kUnavailable);
  });
  f2.OnReady([&](const absl::StatusOr<int>& result) {
    f2_callback_ran = true;
    EXPECT_EQ(result.status().code(), absl::StatusCode::kUnavailable);
    // Idempotent re-entrant Close() with a different status must not deadlock
    // or overwrite the original close reason.
    strand.Close(absl::InternalError("ignored"));
  });
  f3.OnReady([&](const absl::StatusOr<Unit>& result) {
    f3_callback_ran = true;
    EXPECT_EQ(result.status().code(), absl::StatusCode::kUnavailable);
    // Pending turn is still queued in `pending_turns`, so DrainAsync() must
    // not deadlock.
    const Task drain = strand.DrainAsync();
    EXPECT_TRUE(drain.valid());
  });

  EXPECT_FALSE(strand.IsClosed());
  strand.Close(absl::UnavailableError("shutting down"));
  EXPECT_TRUE(strand.IsClosed());

  EXPECT_TRUE(f1_callback_ran);
  EXPECT_TRUE(f2_callback_ran);
  EXPECT_TRUE(f3_callback_ran);
  EXPECT_EQ(executed_count, 0);

  // Subsequent Post preserves the first Close() reason.
  const Future<int> after_close =
      strand.Post<int>([]() -> absl::StatusOr<int> { return 7; });
  EXPECT_TRUE(after_close.IsReady());
  EXPECT_EQ(after_close.Await().status().code(),
            absl::StatusCode::kUnavailable);
  EXPECT_EQ(after_close.Await().status().message(), "shutting down");

  // Draining the already-dispatched turn sees an empty closed queue and exits.
  while (!pending_turns.empty()) {
    absl::AnyInvocable<void() &&> turn = std::move(pending_turns.front());
    pending_turns.pop_front();
    std::move(turn)();
  }
  EXPECT_EQ(executed_count, 0);
  EXPECT_TRUE(strand.DrainAsync().IsReady());

  // Close(OkStatus()) normalizes to CancelledError.
  Strand ok_close_strand;
  ok_close_strand.Close(absl::OkStatus());
  EXPECT_TRUE(ok_close_strand.IsClosed());
  const Task after_ok_close = ok_close_strand.PostTask(
      []() -> absl::Status { return absl::OkStatus(); });
  EXPECT_EQ(after_ok_close.Await().status().code(),
            absl::StatusCode::kCancelled);
}

TEST(StrandTest, DestructorWhileTurnIsRunningAndSelfDestructionAreSafe) {
  // 1. ~Strand() runs on another thread while an item is mid-execution.
  {
    auto strand = std::make_unique<Strand>();
    thread::PermanentEvent entered;
    thread::PermanentEvent release;
    std::atomic<int> queued_runs{0};

    const Future<int> in_flight =
        strand->Post<int>([&]() -> absl::StatusOr<int> {
          entered.Notify();
          thread::Select({release.OnEvent()});
          return 77;
        });
    const Future<int> queued1 =
        strand->Post<int>([&queued_runs]() -> absl::StatusOr<int> {
          queued_runs.fetch_add(1, std::memory_order_relaxed);
          return 1;
        });
    const Task queued2 = strand->PostTask([&queued_runs]() -> absl::Status {
      queued_runs.fetch_add(1, std::memory_order_relaxed);
      return absl::OkStatus();
    });
    const Task drain = strand->DrainAsync();

    thread::Select({entered.OnEvent()});

    // Destroy Strand while `in_flight` is still running on a worker thread.
    strand.reset();

    // Unstarted items fail immediately; drain waits for `in_flight` to finish.
    EXPECT_EQ(queued1.Await(absl::Now() + absl::Seconds(5)).status().code(),
              absl::StatusCode::kCancelled);
    EXPECT_EQ(queued2.Await(absl::Now() + absl::Seconds(5)).status().code(),
              absl::StatusCode::kCancelled);
    EXPECT_FALSE(drain.IsReady());

    release.Notify();

    const absl::StatusOr<int> result =
        in_flight.Await(absl::Now() + absl::Seconds(5));
    ASSERT_TRUE(result.ok());
    EXPECT_EQ(*result, 77);
    EXPECT_TRUE(drain.Await(absl::Now() + absl::Seconds(5)).ok());
    EXPECT_EQ(queued_runs.load(std::memory_order_acquire), 0);
  }

  // 2. A posted callback destroys the owning Strand from inside its own turn.
  {
    auto strand = std::make_unique<Strand>();
    std::atomic<int> second_runs{0};
    const Future<int> first =
        strand->Post<int>([&strand]() -> absl::StatusOr<int> {
          strand->AssertOnStrand();
          strand.reset();
          return 123;
        });
    const Future<int> second =
        strand->Post<int>([&second_runs]() -> absl::StatusOr<int> {
          second_runs.fetch_add(1, std::memory_order_relaxed);
          return 456;
        });

    const absl::StatusOr<int> first_result =
        first.Await(absl::Now() + absl::Seconds(5));
    ASSERT_TRUE(first_result.ok());
    EXPECT_EQ(*first_result, 123);
    EXPECT_EQ(strand, nullptr);

    const absl::StatusOr<int> second_result =
        second.Await(absl::Now() + absl::Seconds(5));
    EXPECT_EQ(second_result.status().code(), absl::StatusCode::kCancelled);
    EXPECT_EQ(second_runs.load(std::memory_order_acquire), 0);
  }
}

TEST(StrandTest, CancelQueuedFutureBeforeTurnRuns) {
  // 1. Manual dispatcher: cancel item 2 before pumping; verify immediate
  //    cancellation and that work2 never runs.
  {
    std::deque<absl::AnyInvocable<void() &&>> pending_turns;
    Strand strand([&pending_turns](absl::AnyInvocable<void() &&> turn) {
      pending_turns.push_back(std::move(turn));
    });

    int ran1 = 0;
    int ran2 = 0;
    int ran3 = 0;
    int ran4 = 0;
    const Future<int> f1 = strand.Post<int>([&]() -> absl::StatusOr<int> {
      ++ran1;
      return 10;
    });
    const Future<int> f2 = strand.Post<int>([&]() -> absl::StatusOr<int> {
      ++ran2;
      return 20;
    });
    const Task f3 = strand.PostTask([&]() -> absl::Status {
      ++ran3;
      return absl::OkStatus();
    });
    const Future<int> f4 = strand.Post<int>([&]() -> absl::StatusOr<int> {
      ++ran4;
      return 40;
    });

    EXPECT_TRUE(f2.Cancel().ok());
    EXPECT_TRUE(f3.Cancel().ok());
    EXPECT_TRUE(f2.IsReady());
    EXPECT_TRUE(f3.IsReady());
    EXPECT_EQ(f2.Await().status().code(), absl::StatusCode::kCancelled);
    EXPECT_EQ(f3.Await().status().code(), absl::StatusCode::kCancelled);

    while (!pending_turns.empty()) {
      absl::AnyInvocable<void() &&> turn = std::move(pending_turns.front());
      pending_turns.pop_front();
      std::move(turn)();
    }

    EXPECT_EQ(ran1, 1);
    EXPECT_EQ(ran2, 0);
    EXPECT_EQ(ran3, 0);
    EXPECT_EQ(ran4, 1);
    ASSERT_TRUE(f1.Await().ok());
    EXPECT_EQ(*f1.Await(), 10);
    ASSERT_TRUE(f4.Await().ok());
    EXPECT_EQ(*f4.Await(), 40);
  }

  // 2. Worker pool: cancel a queued item behind a blocked running item, and
  //    verify cancelling an already-started item lets it finish normally.
  {
    Strand strand;
    thread::PermanentEvent entered;
    thread::PermanentEvent release;
    std::atomic<int> cancelled_item_runs{0};

    const Future<int> running = strand.Post<int>([&]() -> absl::StatusOr<int> {
      strand.AssertOnStrand();
      entered.Notify();
      thread::Select({release.OnEvent()});
      return 55;
    });
    const Future<int> queued_cancelled =
        strand.Post<int>([&cancelled_item_runs]() -> absl::StatusOr<int> {
          cancelled_item_runs.fetch_add(1, std::memory_order_relaxed);
          return 66;
        });
    const Future<int> trailing =
        strand.Post<int>([&strand]() -> absl::StatusOr<int> {
          strand.AssertOnStrand();
          return 77;
        });

    thread::Select({entered.OnEvent()});

    // Cancelling the queued item settles it immediately without waiting for
    // `running` to release.
    EXPECT_TRUE(queued_cancelled.Cancel().ok());
    EXPECT_EQ(
        queued_cancelled.Await(absl::Now() + absl::Seconds(5)).status().code(),
        absl::StatusCode::kCancelled);

    // Cancelling the already-started item is a safe request; it still settles
    // with its own result once released.
    EXPECT_TRUE(running.Cancel().ok());
    release.Notify();

    const absl::StatusOr<int> running_result =
        running.Await(absl::Now() + absl::Seconds(5));
    ASSERT_TRUE(running_result.ok());
    EXPECT_EQ(*running_result, 55);

    const absl::StatusOr<int> trailing_result =
        trailing.Await(absl::Now() + absl::Seconds(5));
    ASSERT_TRUE(trailing_result.ok());
    EXPECT_EQ(*trailing_result, 77);
    EXPECT_EQ(cancelled_item_runs.load(std::memory_order_acquire), 0);
  }
}

}  // namespace
}  // namespace a11
