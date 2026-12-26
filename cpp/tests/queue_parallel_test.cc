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

#include <atomic>
#include <cstddef>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <absl/status/status.h>
#include <absl/status/statusor.h>
#include <absl/time/clock.h>
#include <absl/time/time.h>
#include <gtest/gtest.h>

#include "a11/concurrency/blocking_pool.h"
#include "a11/concurrency/cancellation.h"
#include "a11/concurrency/executor.h"
#include "a11/concurrency/future.h"
#include "a11/concurrency/parallel.h"
#include "a11/concurrency/queue.h"
#include "thread/boost_primitives.h"
#include "thread/channel.h"
#include "thread/fiber.h"
#include "thread/select.h"
#include "thread/selectables.h"

namespace a11 {
namespace {

// ---------------------------------------------------------------------------
// thread::Channel helper tests
// ---------------------------------------------------------------------------

TEST(ChannelHelpersTest, TryReadEmptyBufferedAndClosed) {
  thread::Channel<int> ch(2);
  int value = -1;
  bool closed = true;

  // Empty open channel.
  EXPECT_FALSE(TryRead(ch.reader(), &value, &closed));
  EXPECT_FALSE(closed);
  EXPECT_EQ(value, -1);

  // Buffered items read in FIFO order.
  ch.writer()->Write(10);
  ch.writer()->Write(20);

  closed = true;
  EXPECT_TRUE(TryRead(ch.reader(), &value, &closed));
  EXPECT_FALSE(closed);
  EXPECT_EQ(value, 10);

  // Null `closed` output pointer is supported.
  EXPECT_TRUE(TryRead(ch.reader(), &value));
  EXPECT_EQ(value, 20);

  // Empty open again.
  closed = true;
  EXPECT_FALSE(TryRead(ch.reader(), &value, &closed));
  EXPECT_FALSE(closed);

  // Closed and drained.
  ch.writer()->Close();
  EXPECT_FALSE(TryRead(ch.reader(), &value, &closed));
  EXPECT_TRUE(closed);
  EXPECT_FALSE(TryRead(ch.reader(), &value));
}

TEST(ChannelHelpersTest, TryWriteSpaceFullAndMoveOnly) {
  {
    thread::Channel<std::string> ch(2);
    const std::string lvalue = "first";
    EXPECT_TRUE(TryWrite(ch.writer(), lvalue));
    EXPECT_EQ(lvalue, "first");
    EXPECT_TRUE(TryWrite(ch.writer(), std::string("second")));
    EXPECT_FALSE(TryWrite(ch.writer(), std::string("overflow")));
    EXPECT_FALSE(TryWrite(ch.writer(), lvalue));

    std::string out;
    EXPECT_TRUE(TryRead(ch.reader(), &out));
    EXPECT_EQ(out, "first");
    EXPECT_TRUE(TryRead(ch.reader(), &out));
    EXPECT_EQ(out, "second");
    ch.writer()->Close();
  }

  // Move-only values: failing TryWrite leaves the caller's value untouched.
  {
    thread::Channel<std::unique_ptr<int>> ch(1);
    auto first = std::make_unique<int>(7);
    auto second = std::make_unique<int>(9);
    EXPECT_TRUE(TryWrite(ch.writer(), std::move(first)));
    EXPECT_EQ(first, nullptr);

    EXPECT_FALSE(TryWrite(ch.writer(), std::move(second)));
    ASSERT_NE(second, nullptr);
    EXPECT_EQ(*second, 9);

    std::unique_ptr<int> read_out;
    EXPECT_TRUE(TryRead(ch.reader(), &read_out));
    ASSERT_NE(read_out, nullptr);
    EXPECT_EQ(*read_out, 7);
    ch.writer()->Close();
  }
}

TEST(ChannelHelpersTest, ReadUntilSuccessClosedTimeoutAndCancel) {
  // Buffered read + blocking read + clean close.
  {
    thread::Channel<int> ch(1);
    ch.writer()->Write(101);

    absl::StatusOr<std::optional<int>> immediate =
        ReadUntil(ch.reader(), absl::Now() + absl::Seconds(5));
    ASSERT_TRUE(immediate.ok());
    ASSERT_TRUE(immediate->has_value());
    EXPECT_EQ(**immediate, 101);

    Task producer = SubmitTask([&ch]() -> absl::Status {
      thread::SleepFor(absl::Milliseconds(10));
      ch.writer()->Write(202);
      ch.writer()->Close();
      return absl::OkStatus();
    });

    absl::StatusOr<std::optional<int>> delayed =
        ReadUntil(ch.reader(), absl::Now() + absl::Seconds(5));
    ASSERT_TRUE(delayed.ok());
    ASSERT_TRUE(delayed->has_value());
    EXPECT_EQ(**delayed, 202);

    absl::StatusOr<std::optional<int>> eof =
        ReadUntil(ch.reader(), absl::Now() + absl::Seconds(5));
    ASSERT_TRUE(eof.ok());
    EXPECT_FALSE(eof->has_value());

    EXPECT_TRUE(producer.Await(absl::Now() + absl::Seconds(5)).ok());
  }

  // Timeout on empty channel.
  {
    thread::Channel<int> ch(1);
    absl::StatusOr<std::optional<int>> timed_out =
        ReadUntil(ch.reader(), absl::Now() + absl::Milliseconds(15));
    EXPECT_EQ(timed_out.status().code(), absl::StatusCode::kDeadlineExceeded);
    ch.writer()->Close();
  }

  // CancellationToken: already cancelled and cancelled while blocked.
  {
    thread::Channel<int> ch(1);
    ch.writer()->Write(1);
    CancellationSource pre_cancel;
    pre_cancel.RequestCancel(absl::AbortedError("pre-cancelled read"));
    absl::StatusOr<std::optional<int>> pre_res =
        ReadUntil(ch.reader(), absl::InfiniteFuture(), pre_cancel.Token());
    EXPECT_EQ(pre_res.status().code(), absl::StatusCode::kAborted);
    EXPECT_EQ(pre_res.status().message(), "pre-cancelled read");

    // Item must remain buffered since read was cancelled up front.
    int remaining = 0;
    EXPECT_TRUE(TryRead(ch.reader(), &remaining));
    EXPECT_EQ(remaining, 1);

    CancellationSource mid_cancel;
    Task canceller = SubmitTask([&mid_cancel]() -> absl::Status {
      thread::SleepFor(absl::Milliseconds(15));
      mid_cancel.RequestCancel(absl::AbortedError("mid-wait read cancel"));
      return absl::OkStatus();
    });
    absl::StatusOr<std::optional<int>> mid_res = ReadUntil(
        ch.reader(), absl::Now() + absl::Seconds(5), mid_cancel.Token());
    EXPECT_EQ(mid_res.status().code(), absl::StatusCode::kAborted);
    EXPECT_EQ(mid_res.status().message(), "mid-wait read cancel");
    EXPECT_TRUE(canceller.Await(absl::Now() + absl::Seconds(5)).ok());
    ch.writer()->Close();
  }

  // Fiber cancellation via thread::OnCancel().
  {
    thread::Channel<int> ch(1);
    thread::PermanentEvent entered;
    absl::Status observed_status;
    Task reader_task = SubmitTask([&ch, &entered, &observed_status]() {
      entered.Notify();
      absl::StatusOr<std::optional<int>> res =
          ReadUntil(ch.reader(), absl::Now() + absl::Seconds(5));
      observed_status = res.status();
      return absl::OkStatus();
    });
    thread::Select({entered.OnEvent()});
    thread::SleepFor(absl::Milliseconds(10));
    EXPECT_TRUE(reader_task.Cancel().ok());
    EXPECT_TRUE(reader_task.Join(absl::Now() + absl::Seconds(5)));
    EXPECT_EQ(observed_status.code(), absl::StatusCode::kCancelled);
    ch.writer()->Close();
  }
}

TEST(ChannelHelpersTest, WriteUntilSuccessTimeoutAndCancel) {
  // Immediate write + blocking write unblocked by reader.
  {
    thread::Channel<int> ch(1);
    EXPECT_TRUE(
        WriteUntil(ch.writer(), 1, absl::Now() + absl::Seconds(5)).ok());

    Task consumer = SubmitTask([&ch]() -> absl::Status {
      thread::SleepFor(absl::Milliseconds(10));
      int first = 0;
      EXPECT_TRUE(ch.reader()->Read(&first));
      EXPECT_EQ(first, 1);
      int second = 0;
      EXPECT_TRUE(ch.reader()->Read(&second));
      EXPECT_EQ(second, 2);
      return absl::OkStatus();
    });

    EXPECT_TRUE(
        WriteUntil(ch.writer(), 2, absl::Now() + absl::Seconds(5)).ok());
    EXPECT_TRUE(consumer.Await(absl::Now() + absl::Seconds(5)).ok());
    ch.writer()->Close();
  }

  // Timeout on full channel.
  {
    thread::Channel<int> ch(1);
    ch.writer()->Write(1);
    const absl::Status status =
        WriteUntil(ch.writer(), 2, absl::Now() + absl::Milliseconds(15));
    EXPECT_EQ(status.code(), absl::StatusCode::kDeadlineExceeded);
    ch.writer()->Close();
  }

  // CancellationToken: pre-cancelled and cancelled while blocked.
  {
    thread::Channel<int> ch(1);
    CancellationSource pre_cancel;
    pre_cancel.RequestCancel(absl::AbortedError("pre-cancelled write"));
    const absl::Status pre_status =
        WriteUntil(ch.writer(), 1, absl::InfiniteFuture(), pre_cancel.Token());
    EXPECT_EQ(pre_status.code(), absl::StatusCode::kAborted);
    EXPECT_EQ(pre_status.message(), "pre-cancelled write");
    EXPECT_EQ(ch.length(), 0U);

    ch.writer()->Write(10);
    CancellationSource mid_cancel;
    Task canceller = SubmitTask([&mid_cancel]() -> absl::Status {
      thread::SleepFor(absl::Milliseconds(15));
      mid_cancel.RequestCancel(absl::AbortedError("mid-wait write cancel"));
      return absl::OkStatus();
    });
    const absl::Status mid_status = WriteUntil(
        ch.writer(), 20, absl::Now() + absl::Seconds(5), mid_cancel.Token());
    EXPECT_EQ(mid_status.code(), absl::StatusCode::kAborted);
    EXPECT_EQ(mid_status.message(), "mid-wait write cancel");
    EXPECT_TRUE(canceller.Await(absl::Now() + absl::Seconds(5)).ok());
    ch.writer()->Close();
  }

  // Fiber cancellation via thread::OnCancel().
  {
    thread::Channel<int> ch(1);
    ch.writer()->Write(1);
    thread::PermanentEvent entered;
    absl::Status observed_status;
    Task writer_task = SubmitTask([&ch, &entered, &observed_status]() {
      entered.Notify();
      observed_status =
          WriteUntil(ch.writer(), 2, absl::Now() + absl::Seconds(5));
      return absl::OkStatus();
    });
    thread::Select({entered.OnEvent()});
    thread::SleepFor(absl::Milliseconds(10));
    EXPECT_TRUE(writer_task.Cancel().ok());
    EXPECT_TRUE(writer_task.Join(absl::Now() + absl::Seconds(5)));
    EXPECT_EQ(observed_status.code(), absl::StatusCode::kCancelled);
    ch.writer()->Close();
  }
}

// ---------------------------------------------------------------------------
// BoundedQueue<T> tests
// ---------------------------------------------------------------------------

TEST(BoundedQueueTest, FifoCapacityTryPushAndTryPop) {
  BoundedQueue<std::unique_ptr<int>> queue(2);
  EXPECT_EQ(queue.Capacity(), 2U);
  EXPECT_EQ(queue.Size(), 0U);
  EXPECT_FALSE(queue.Closed());
  EXPECT_FALSE(queue.TryPop().has_value());

  EXPECT_TRUE(queue.TryPush(std::make_unique<int>(1)).ok());
  EXPECT_TRUE(queue.TryPush(std::make_unique<int>(2)).ok());
  EXPECT_EQ(queue.Size(), 2U);

  const absl::Status full_status = queue.TryPush(std::make_unique<int>(3));
  EXPECT_EQ(full_status.code(), absl::StatusCode::kUnavailable);

  std::optional<std::unique_ptr<int>> first = queue.TryPop();
  ASSERT_TRUE(first.has_value());
  ASSERT_NE(*first, nullptr);
  EXPECT_EQ(**first, 1);

  EXPECT_TRUE(queue.TryPush(std::make_unique<int>(3)).ok());

  std::optional<std::unique_ptr<int>> second = queue.TryPop();
  ASSERT_TRUE(second.has_value());
  EXPECT_EQ(**second, 2);

  std::optional<std::unique_ptr<int>> third = queue.TryPop();
  ASSERT_TRUE(third.has_value());
  EXPECT_EQ(**third, 3);

  EXPECT_FALSE(queue.TryPop().has_value());
  EXPECT_EQ(queue.Size(), 0U);
}

TEST(BoundedQueueTest, BlockingPushPopAndTimeouts) {
  BoundedQueue<int> queue(1);

  // Empty pop times out cleanly.
  absl::StatusOr<std::optional<int>> empty_timeout =
      queue.Pop(absl::Now() + absl::Milliseconds(15));
  EXPECT_EQ(empty_timeout.status().code(), absl::StatusCode::kDeadlineExceeded);

  EXPECT_TRUE(queue.Push(11).ok());

  // Full push times out cleanly.
  const absl::Status full_timeout =
      queue.Push(22, absl::Now() + absl::Milliseconds(15));
  EXPECT_EQ(full_timeout.code(), absl::StatusCode::kDeadlineExceeded);

  // Blocked producer wakes when consumer pops.
  Task producer = SubmitTask([&queue]() -> absl::Status {
    return queue.Push(22, absl::Now() + absl::Seconds(5));
  });
  thread::SleepFor(absl::Milliseconds(15));

  absl::StatusOr<std::optional<int>> first =
      queue.Pop(absl::Now() + absl::Seconds(5));
  ASSERT_TRUE(first.ok());
  ASSERT_TRUE(first->has_value());
  EXPECT_EQ(**first, 11);

  EXPECT_TRUE(producer.Await(absl::Now() + absl::Seconds(5)).ok());

  absl::StatusOr<std::optional<int>> second =
      queue.Pop(absl::Now() + absl::Seconds(5));
  ASSERT_TRUE(second.ok());
  ASSERT_TRUE(second->has_value());
  EXPECT_EQ(**second, 22);
}

TEST(BoundedQueueTest, ReceiverInitiatedCloseDrainsAndWakesBlockedProducers) {
  BoundedQueue<int> queue(2);
  EXPECT_TRUE(queue.TryPush(10).ok());
  EXPECT_TRUE(queue.TryPush(20).ok());

  absl::Status producer1_status;
  absl::Status producer2_status;
  thread::PermanentEvent p1_started;
  thread::PermanentEvent p2_started;

  Task producer1 = SubmitTask([&]() -> absl::Status {
    p1_started.Notify();
    producer1_status = queue.Push(30, absl::Now() + absl::Seconds(5));
    return absl::OkStatus();
  });
  Task producer2 = SubmitTask([&]() -> absl::Status {
    p2_started.Notify();
    producer2_status = queue.Push(40, absl::Now() + absl::Seconds(5));
    return absl::OkStatus();
  });

  thread::Select({p1_started.OnEvent()});
  thread::Select({p2_started.OnEvent()});
  thread::SleepFor(absl::Milliseconds(15));

  // Receiver closes while producers are blocked and items remain buffered.
  queue.Close();
  EXPECT_TRUE(queue.Closed());

  EXPECT_TRUE(producer1.Await(absl::Now() + absl::Seconds(5)).ok());
  EXPECT_TRUE(producer2.Await(absl::Now() + absl::Seconds(5)).ok());
  EXPECT_EQ(producer1_status.code(), absl::StatusCode::kCancelled);
  EXPECT_EQ(producer2_status.code(), absl::StatusCode::kCancelled);
  EXPECT_EQ(queue.TryPush(50).code(), absl::StatusCode::kCancelled);

  // Buffered items drain in FIFO order before Pop reports clean EOF.
  absl::StatusOr<std::optional<int>> item1 = queue.Pop();
  ASSERT_TRUE(item1.ok());
  ASSERT_TRUE(item1->has_value());
  EXPECT_EQ(**item1, 10);

  absl::StatusOr<std::optional<int>> item2 = queue.Pop();
  ASSERT_TRUE(item2.ok());
  ASSERT_TRUE(item2->has_value());
  EXPECT_EQ(**item2, 20);

  absl::StatusOr<std::optional<int>> eof1 = queue.Pop();
  ASSERT_TRUE(eof1.ok());
  EXPECT_FALSE(eof1->has_value());

  absl::StatusOr<std::optional<int>> eof2 = queue.Pop();
  ASSERT_TRUE(eof2.ok());
  EXPECT_FALSE(eof2->has_value());
}

TEST(BoundedQueueTest, CloseWithErrorPropagatesAndIsIdempotent) {
  BoundedQueue<int> queue(1);
  EXPECT_TRUE(queue.TryPush(42).ok());

  absl::Status blocked_push_status;
  thread::PermanentEvent started;
  Task blocked_producer = SubmitTask([&]() -> absl::Status {
    started.Notify();
    blocked_push_status = queue.Push(99, absl::Now() + absl::Seconds(5));
    return absl::OkStatus();
  });
  thread::Select({started.OnEvent()});
  thread::SleepFor(absl::Milliseconds(15));

  queue.Close(absl::InternalError("stream broken"));
  // Second close is a no-op and preserves the first close status.
  queue.Close(absl::PermissionDeniedError("ignored second status"));
  queue.Close(absl::OkStatus());

  EXPECT_TRUE(blocked_producer.Await(absl::Now() + absl::Seconds(5)).ok());
  EXPECT_EQ(blocked_push_status.code(), absl::StatusCode::kInternal);
  EXPECT_EQ(blocked_push_status.message(), "stream broken");

  const absl::Status try_push_status = queue.TryPush(100);
  EXPECT_EQ(try_push_status.code(), absl::StatusCode::kInternal);
  EXPECT_EQ(try_push_status.message(), "stream broken");

  // Buffered item still drains first, then the close error surfaces.
  absl::StatusOr<std::optional<int>> drained = queue.Pop();
  ASSERT_TRUE(drained.ok());
  ASSERT_TRUE(drained->has_value());
  EXPECT_EQ(**drained, 42);

  absl::StatusOr<std::optional<int>> err = queue.Pop();
  EXPECT_EQ(err.status().code(), absl::StatusCode::kInternal);
  EXPECT_EQ(err.status().message(), "stream broken");
}

TEST(BoundedQueueTest, CancellationViaTokenAndFiberCancel) {
  // Pop woken by CancellationToken.
  {
    BoundedQueue<int> queue(2);
    CancellationSource source;
    Task canceller = SubmitTask([&source]() -> absl::Status {
      thread::SleepFor(absl::Milliseconds(15));
      source.RequestCancel(absl::AbortedError("pop token cancel"));
      return absl::OkStatus();
    });
    absl::StatusOr<std::optional<int>> res =
        queue.Pop(absl::Now() + absl::Seconds(5), source.Token());
    EXPECT_EQ(res.status().code(), absl::StatusCode::kAborted);
    EXPECT_EQ(res.status().message(), "pop token cancel");
    EXPECT_TRUE(canceller.Await(absl::Now() + absl::Seconds(5)).ok());
  }

  // Push woken by CancellationToken.
  {
    BoundedQueue<int> queue(1);
    EXPECT_TRUE(queue.TryPush(1).ok());
    CancellationSource source;
    Task canceller = SubmitTask([&source]() -> absl::Status {
      thread::SleepFor(absl::Milliseconds(15));
      source.RequestCancel(absl::AbortedError("push token cancel"));
      return absl::OkStatus();
    });
    const absl::Status status =
        queue.Push(2, absl::Now() + absl::Seconds(5), source.Token());
    EXPECT_EQ(status.code(), absl::StatusCode::kAborted);
    EXPECT_EQ(status.message(), "push token cancel");
    EXPECT_TRUE(canceller.Await(absl::Now() + absl::Seconds(5)).ok());
  }

  // Pop woken by fiber Cancel().
  {
    BoundedQueue<int> queue(2);
    thread::PermanentEvent started;
    absl::Status observed;
    Task waiter = SubmitTask([&]() -> absl::Status {
      started.Notify();
      observed = queue.Pop(absl::Now() + absl::Seconds(5)).status();
      return absl::OkStatus();
    });
    thread::Select({started.OnEvent()});
    thread::SleepFor(absl::Milliseconds(10));
    EXPECT_TRUE(waiter.Cancel().ok());
    EXPECT_TRUE(waiter.Join(absl::Now() + absl::Seconds(5)));
    EXPECT_EQ(observed.code(), absl::StatusCode::kCancelled);
  }

  // Push woken by fiber Cancel().
  {
    BoundedQueue<int> queue(1);
    EXPECT_TRUE(queue.TryPush(1).ok());
    thread::PermanentEvent started;
    absl::Status observed;
    Task waiter = SubmitTask([&]() -> absl::Status {
      started.Notify();
      observed = queue.Push(2, absl::Now() + absl::Seconds(5));
      return absl::OkStatus();
    });
    thread::Select({started.OnEvent()});
    thread::SleepFor(absl::Milliseconds(10));
    EXPECT_TRUE(waiter.Cancel().ok());
    EXPECT_TRUE(waiter.Join(absl::Now() + absl::Seconds(5)));
    EXPECT_EQ(observed.code(), absl::StatusCode::kCancelled);
  }
}

TEST(BoundedQueueTest, MultiProducerMultiConsumerStress) {
  constexpr int kProducers = 4;
  constexpr int kConsumers = 4;
  constexpr int kItemsPerProducer = 200;
  constexpr int kTotalItems = kProducers * kItemsPerProducer;

  BoundedQueue<int> queue(8);
  std::vector<std::atomic<int>> seen(kTotalItems);
  for (std::atomic<int>& count : seen) {
    count.store(0, std::memory_order_relaxed);
  }
  std::atomic<int> consumed_total{0};

  std::vector<Task> consumers;
  consumers.reserve(kConsumers);
  for (int c = 0; c < kConsumers; ++c) {
    consumers.push_back(SubmitTask([&]() -> absl::Status {
      while (true) {
        absl::StatusOr<std::optional<int>> item =
            queue.Pop(absl::Now() + absl::Seconds(10));
        if (!item.ok()) {
          return item.status();
        }
        if (!item->has_value()) {
          return absl::OkStatus();
        }
        const int idx = **item;
        EXPECT_GE(idx, 0);
        EXPECT_LT(idx, kTotalItems);
        seen[static_cast<size_t>(idx)].fetch_add(1, std::memory_order_relaxed);
        consumed_total.fetch_add(1, std::memory_order_relaxed);
      }
    }));
  }

  std::vector<Task> producers;
  producers.reserve(kProducers);
  for (int p = 0; p < kProducers; ++p) {
    producers.push_back(SubmitTask([&queue, p]() -> absl::Status {
      const int base = p * kItemsPerProducer;
      for (int i = 0; i < kItemsPerProducer; ++i) {
        absl::Status status =
            queue.Push(base + i, absl::Now() + absl::Seconds(10));
        if (!status.ok()) {
          return status;
        }
      }
      return absl::OkStatus();
    }));
  }

  for (const Task& producer : producers) {
    EXPECT_TRUE(producer.Await(absl::Now() + absl::Seconds(10)).ok());
  }
  queue.Close();
  for (const Task& consumer : consumers) {
    EXPECT_TRUE(consumer.Await(absl::Now() + absl::Seconds(10)).ok());
  }

  EXPECT_EQ(consumed_total.load(std::memory_order_relaxed), kTotalItems);
  for (int i = 0; i < kTotalItems; ++i) {
    EXPECT_EQ(seen[static_cast<size_t>(i)].load(std::memory_order_relaxed), 1);
  }
}

// ---------------------------------------------------------------------------
// ParallelFor tests
// ---------------------------------------------------------------------------

TEST(ParallelForTest, ZeroSingleAndNullPoolPaths) {
  absl::StatusOr<std::unique_ptr<BlockingPool>> pool =
      BlockingPool::CreateUnique(size_t{2}, size_t{16});
  ASSERT_TRUE(pool.ok());

  // count == 0 does not invoke callback.
  int calls = 0;
  EXPECT_TRUE(ParallelFor(pool->get(), 0, 4, CancellationToken::None(),
                          [&calls](size_t) -> absl::Status {
                            ++calls;
                            return absl::OkStatus();
                          })
                  .ok());
  EXPECT_EQ(calls, 0);

  // count == 1 runs inline on the calling thread.
  const std::thread::id caller_tid = std::this_thread::get_id();
  std::thread::id ran_tid{};
  EXPECT_TRUE(ParallelFor(pool->get(), 1, 4, CancellationToken::None(),
                          [&ran_tid, &calls](size_t idx) {
                            EXPECT_EQ(idx, 0U);
                            ran_tid = std::this_thread::get_id();
                            ++calls;
                          })
                  .ok());
  EXPECT_EQ(calls, 1);
  EXPECT_EQ(ran_tid, caller_tid);

  // pool == nullptr runs all items inline in order (void callback).
  std::vector<size_t> order;
  EXPECT_TRUE(ParallelFor(nullptr, 5, 4, CancellationToken::None(),
                          [&order](size_t idx) { order.push_back(idx); })
                  .ok());
  EXPECT_EQ(order, (std::vector<size_t>{0, 1, 2, 3, 4}));

  // max_workers <= 1 runs inline.
  order.clear();
  EXPECT_TRUE(ParallelFor(pool->get(), 4, 1, CancellationToken::None(),
                          [&order](size_t idx) -> absl::Status {
                            order.push_back(idx);
                            return absl::OkStatus();
                          })
                  .ok());
  EXPECT_EQ(order, (std::vector<size_t>{0, 1, 2, 3}));
}

TEST(ParallelForTest, MultiWorkerCoversAllIndicesExactlyOnce) {
  absl::StatusOr<std::unique_ptr<BlockingPool>> pool =
      BlockingPool::CreateUnique(size_t{4}, size_t{32});
  ASSERT_TRUE(pool.ok());

  constexpr size_t kCount = 200;
  std::vector<std::atomic<int>> visits(kCount);
  for (std::atomic<int>& count : visits) {
    count.store(0, std::memory_order_relaxed);
  }

  thread::Mutex tids_mu;
  std::set<std::thread::id> tids;

  const absl::Status status =
      ParallelFor(pool->get(), kCount, 4, CancellationToken::None(),
                  [&visits, &tids_mu, &tids](size_t index) -> absl::Status {
                    visits[index].fetch_add(1, std::memory_order_relaxed);
                    if (index < 16) {
                      std::this_thread::sleep_for(std::chrono::milliseconds(1));
                    }
                    {
                      thread::MutexLock lock(&tids_mu);
                      tids.insert(std::this_thread::get_id());
                    }
                    return absl::OkStatus();
                  });

  EXPECT_TRUE(status.ok());
  for (size_t i = 0; i < kCount; ++i) {
    EXPECT_EQ(visits[i].load(std::memory_order_relaxed), 1);
  }
  EXPECT_GT(tids.size(), 1U);
}

TEST(ParallelForTest, ErrorShortCircuitsAndJoinsHelpersBeforeReturning) {
  absl::StatusOr<std::unique_ptr<BlockingPool>> pool =
      BlockingPool::CreateUnique(size_t{4}, size_t{32});
  ASSERT_TRUE(pool.ok());

  constexpr size_t kCount = 1000;
  std::atomic<int> in_flight{0};
  std::atomic<size_t> started{0};

  const absl::Status status =
      ParallelFor(pool->get(), kCount, 4, CancellationToken::None(),
                  [&in_flight, &started](size_t index) -> absl::Status {
                    in_flight.fetch_add(1, std::memory_order_acq_rel);
                    started.fetch_add(1, std::memory_order_relaxed);
                    if (index == 2) {
                      in_flight.fetch_sub(1, std::memory_order_acq_rel);
                      return absl::InternalError("index 2 failed");
                    }
                    std::this_thread::sleep_for(std::chrono::milliseconds(5));
                    in_flight.fetch_sub(1, std::memory_order_acq_rel);
                    return absl::OkStatus();
                  });

  // All helpers must be joined before ParallelFor returns.
  EXPECT_EQ(in_flight.load(std::memory_order_acquire), 0);
  EXPECT_EQ(status.code(), absl::StatusCode::kInternal);
  EXPECT_EQ(status.message(), "index 2 failed");
  EXPECT_LT(started.load(std::memory_order_relaxed), kCount);
}

TEST(ParallelForTest, CancellationTokenMidRunStopsAndJoinsHelpers) {
  absl::StatusOr<std::unique_ptr<BlockingPool>> pool =
      BlockingPool::CreateUnique(size_t{4}, size_t{32});
  ASSERT_TRUE(pool.ok());

  // Pre-cancelled token executes zero items.
  {
    CancellationSource pre;
    pre.RequestCancel(absl::AbortedError("pre-cancel parallel"));
    std::atomic<int> ran{0};
    const absl::Status status = ParallelFor(
        pool->get(), 64, 4, pre.Token(), [&ran](size_t) { ran.fetch_add(1); });
    EXPECT_EQ(status.code(), absl::StatusCode::kAborted);
    EXPECT_EQ(status.message(), "pre-cancel parallel");
    EXPECT_EQ(ran.load(), 0);
  }

  // Mid-run cancellation stops claiming new indices and joins helpers.
  {
    CancellationSource source;
    constexpr size_t kCount = 1000;
    std::atomic<int> in_flight{0};
    std::atomic<size_t> executed{0};

    const absl::Status status = ParallelFor(
        pool->get(), kCount, 4, source.Token(),
        [&source, &in_flight, &executed](size_t) -> absl::Status {
          in_flight.fetch_add(1, std::memory_order_acq_rel);
          const size_t n = executed.fetch_add(1, std::memory_order_relaxed) + 1;
          if (n >= 6) {
            source.RequestCancel(absl::AbortedError("mid-run cancel"));
          }
          std::this_thread::sleep_for(std::chrono::milliseconds(3));
          in_flight.fetch_sub(1, std::memory_order_acq_rel);
          return absl::OkStatus();
        });

    EXPECT_EQ(in_flight.load(std::memory_order_acquire), 0);
    EXPECT_EQ(status.code(), absl::StatusCode::kAborted);
    EXPECT_EQ(status.message(), "mid-run cancel");
    EXPECT_LT(executed.load(std::memory_order_relaxed), kCount);
  }
}

TEST(ParallelForTest,
     FiberCancellationStopsWorkAndJoinsHelpersUninterruptibly) {
  absl::StatusOr<std::unique_ptr<BlockingPool>> pool =
      BlockingPool::CreateUnique(size_t{3}, size_t{16});
  ASSERT_TRUE(pool.ok());

  std::atomic<int> in_flight{0};
  std::atomic<size_t> executed{0};
  thread::PermanentEvent started;
  absl::Status observed_status;

  Task task = SubmitTask([&]() -> absl::Status {
    observed_status =
        ParallelFor(pool->get(), 500, 3, CancellationToken::None(),
                    [&](size_t index) -> absl::Status {
                      in_flight.fetch_add(1, std::memory_order_acq_rel);
                      executed.fetch_add(1, std::memory_order_relaxed);
                      if (index == 0) {
                        started.Notify();
                      }
                      std::this_thread::sleep_for(std::chrono::milliseconds(5));
                      in_flight.fetch_sub(1, std::memory_order_acq_rel);
                      return absl::OkStatus();
                    });
    // Must not return from ParallelFor while any helper is still running.
    EXPECT_EQ(in_flight.load(std::memory_order_acquire), 0);
    return absl::OkStatus();
  });

  thread::Select({started.OnEvent()});
  EXPECT_TRUE(task.Cancel().ok());
  EXPECT_TRUE(task.Join(absl::Now() + absl::Seconds(10)));
  EXPECT_EQ(in_flight.load(std::memory_order_acquire), 0);
  EXPECT_EQ(observed_status.code(), absl::StatusCode::kCancelled);
  EXPECT_LT(executed.load(std::memory_order_relaxed), 500U);
}

TEST(ParallelForTest, ReentrantCallFromBlockingPoolWorkerRunsInline) {
  absl::StatusOr<std::unique_ptr<BlockingPool>> pool =
      BlockingPool::CreateUnique(size_t{2}, size_t{8});
  ASSERT_TRUE(pool.ok());

  constexpr size_t kOuter = 8;
  constexpr size_t kInner = 16;
  std::vector<std::atomic<int>> matrix(kOuter * kInner);
  for (std::atomic<int>& cell : matrix) {
    cell.store(0, std::memory_order_relaxed);
  }

  // Nested ParallelFor inside a BlockingPool worker must fall back inline
  // (via pool->IsWorker()) and never deadlock even when all pool workers are
  // occupied by outer work.
  const absl::Status status = ParallelFor(
      pool->get(), kOuter, 2, CancellationToken::None(),
      [&pool, &matrix](size_t outer) -> absl::Status {
        const bool outer_is_worker = (*pool)->IsWorker();
        const std::thread::id worker_tid = std::this_thread::get_id();
        return ParallelFor(
            pool->get(), kInner, 4, CancellationToken::None(),
            [outer, outer_is_worker, worker_tid, &matrix](size_t inner) {
              if (outer_is_worker) {
                EXPECT_EQ(std::this_thread::get_id(), worker_tid);
              }
              matrix[outer * kInner + inner].fetch_add(
                  1, std::memory_order_relaxed);
            });
      });

  EXPECT_TRUE(status.ok());
  for (size_t i = 0; i < kOuter * kInner; ++i) {
    EXPECT_EQ(matrix[i].load(std::memory_order_relaxed), 1);
  }
}

TEST(ParallelForTest, TryPostSaturationFallsBackGracefully) {
  // Small pool with queue capacity 1 so saturation is deterministic.
  absl::StatusOr<std::unique_ptr<BlockingPool>> pool =
      BlockingPool::CreateUnique(size_t{2}, size_t{1});
  ASSERT_TRUE(pool.ok());

  thread::PermanentEvent release;
  thread::PermanentEvent worker1_busy;
  thread::PermanentEvent worker2_busy;

  // Occupy worker 1 and wait until it has dequeued its task before posting the
  // second task (queue capacity is 1).
  ASSERT_TRUE((*pool)
                  ->TryPost([&]() {
                    worker1_busy.Notify();
                    thread::Select({release.OnEvent()});
                  })
                  .ok());
  thread::Select({worker1_busy.OnEvent()});

  ASSERT_TRUE((*pool)
                  ->TryPost([&]() {
                    worker2_busy.Notify();
                    thread::Select({release.OnEvent()});
                  })
                  .ok());
  thread::Select({worker2_busy.OnEvent()});

  // Fill the single remaining queue slot so subsequent TryPost fails with
  // ResourceExhausted.
  ASSERT_TRUE((*pool)->TryPost([]() {}).ok());

  constexpr size_t kCount = 32;
  std::vector<std::atomic<int>> visits(kCount);
  for (std::atomic<int>& count : visits) {
    count.store(0, std::memory_order_relaxed);
  }

  const absl::Status status =
      ParallelFor(pool->get(), kCount, 4, CancellationToken::None(),
                  [&visits](size_t index) {
                    visits[index].fetch_add(1, std::memory_order_relaxed);
                  });

  EXPECT_TRUE(status.ok());
  for (size_t i = 0; i < kCount; ++i) {
    EXPECT_EQ(visits[i].load(std::memory_order_relaxed), 1);
  }

  release.Notify();
  (*pool)->WaitIdle();
}

}  // namespace
}  // namespace a11
