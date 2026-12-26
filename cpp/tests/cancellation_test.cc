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

#include "a11/concurrency/cancellation.h"

#include <atomic>
#include <cstddef>
#include <memory>
#include <optional>
#include <thread>
#include <utility>
#include <vector>

#include <absl/status/status.h>
#include <absl/time/clock.h>
#include <absl/time/time.h>
#include <gtest/gtest.h>

#include "a11/concurrency/executor.h"
#include "a11/concurrency/future.h"
#include "thread/boost_primitives.h"
#include "thread/select.h"
#include "thread/selectables.h"

namespace a11 {
namespace {

TEST(CancellationTest, DefaultAndNoneTokenAreNeverCancelledSentinel) {
  const CancellationToken default_token;
  const CancellationToken none_token = CancellationToken::None();

  EXPECT_EQ(default_token, none_token);
  EXPECT_FALSE(default_token.CanBeCancelled());
  EXPECT_FALSE(default_token.IsCancelled());
  EXPECT_TRUE(default_token.Status().ok());
  EXPECT_FALSE(none_token.CanBeCancelled());
  EXPECT_FALSE(none_token.IsCancelled());
  EXPECT_TRUE(none_token.Status().ok());

  // OnCancel() on a None token is non-selectable.
  EXPECT_EQ(thread::SelectUntil(absl::Now(), {default_token.OnCancel()}), -1);
  thread::PermanentEvent ready;
  ready.Notify();
  EXPECT_EQ(thread::Select({none_token.OnCancel(), ready.OnEvent()}), 1);

  // Registering a callback on a None token is a safe no-op.
  bool invoked = false;
  {
    const CancellationCallback cb(none_token, [&invoked]() { invoked = true; });
  }
  EXPECT_FALSE(invoked);
}

TEST(CancellationTest, RequestCancelIsIdempotentAndPreservesFirstReason) {
  CancellationSource source;
  const CancellationToken token = source.Token();

  EXPECT_TRUE(token.CanBeCancelled());
  EXPECT_FALSE(source.IsCancelled());
  EXPECT_FALSE(token.IsCancelled());
  EXPECT_TRUE(token.Status().ok());

  EXPECT_TRUE(source.RequestCancel(absl::DeadlineExceededError("timed out")));
  EXPECT_TRUE(source.IsCancelled());
  EXPECT_TRUE(token.IsCancelled());
  EXPECT_EQ(token.Status().code(), absl::StatusCode::kDeadlineExceeded);
  EXPECT_EQ(token.Status().message(), "timed out");

  // Subsequent RequestCancel calls are no-ops and preserve the original reason.
  EXPECT_FALSE(source.RequestCancel(absl::InternalError("later error")));
  EXPECT_EQ(token.Status().code(), absl::StatusCode::kDeadlineExceeded);
  EXPECT_EQ(token.Status().message(), "timed out");
}

TEST(CancellationTest, RequestCancelNormalizesOkStatus) {
  CancellationSource source;
  const CancellationToken token = source.Token();

  EXPECT_TRUE(source.RequestCancel(absl::OkStatus()));
  EXPECT_TRUE(token.IsCancelled());
  EXPECT_EQ(token.Status().code(), absl::StatusCode::kCancelled);
}

TEST(CancellationTest, SourceMoveSemanticsAndDestructionDoNotAutoCancel) {
  CancellationToken token;
  {
    CancellationSource source1;
    token = source1.Token();
    CancellationSource source2 = std::move(source1);

    EXPECT_FALSE(source1.IsCancelled());  // NOLINT(bugprone-use-after-move)
    EXPECT_FALSE(source1.Token().CanBeCancelled());
    EXPECT_FALSE(source1.RequestCancel());

    EXPECT_TRUE(token.CanBeCancelled());
    EXPECT_FALSE(source2.IsCancelled());
    EXPECT_EQ(source2.Token(), token);
  }
  // Destroying CancellationSource does not auto-cancel its token.
  EXPECT_TRUE(token.CanBeCancelled());
  EXPECT_FALSE(token.IsCancelled());
  EXPECT_TRUE(token.Status().ok());
}

TEST(CancellationTest, CallbackRunsOnCancelAndInlineIfAlreadyCancelled) {
  CancellationSource source;
  const CancellationToken token = source.Token();

  int normal_calls = 0;
  const CancellationCallback cb1(token, [&normal_calls]() { ++normal_calls; });
  EXPECT_TRUE(cb1.IsArmed());
  EXPECT_EQ(normal_calls, 0);

  EXPECT_TRUE(source.RequestCancel());
  EXPECT_EQ(normal_calls, 1);

  // Registering after cancel invokes inline before constructor returns.
  int inline_calls = 0;
  const CancellationCallback cb2(token, [&inline_calls]() { ++inline_calls; });
  EXPECT_FALSE(cb2.IsArmed());
  EXPECT_EQ(inline_calls, 1);
}

TEST(CancellationTest, CallbackUnregistersBeforeCancelAndHandlesMultiple) {
  CancellationSource source;
  const CancellationToken token = source.Token();

  std::vector<int> order;
  const CancellationCallback cb1(token, [&order]() { order.push_back(1); });
  {
    const CancellationCallback cb2(token, [&order]() { order.push_back(2); });
    const CancellationCallback cb3(token, [&order]() { order.push_back(3); });
  }
  const CancellationCallback cb4(token, [&order]() { order.push_back(4); });

  // Empty callback is a safe no-op.
  const CancellationCallback empty_cb(token, nullptr);

  EXPECT_TRUE(source.RequestCancel());
  ASSERT_EQ(order.size(), 2U);
  EXPECT_EQ(order[0], 1);
  EXPECT_EQ(order[1], 4);
}

TEST(CancellationTest, CallbackDestroyingSelfAndSiblingDoesNotDeadlock) {
  // 1. Callback destroying itself on an OS thread.
  {
    CancellationSource source;
    std::optional<CancellationCallback> self_cb;
    bool invoked = false;
    self_cb.emplace(source.Token(), [&self_cb, &invoked]() {
      invoked = true;
      self_cb.reset();
    });
    EXPECT_TRUE(source.RequestCancel());
    EXPECT_TRUE(invoked);
    EXPECT_FALSE(self_cb.has_value());
  }

  // 2. Callback destroying itself on a scheduled fiber (including after a
  //    cooperative yield that may migrate the fiber across worker threads).
  {
    Task task = SubmitTask([]() -> absl::Status {
      CancellationSource source;
      std::optional<CancellationCallback> self_cb;
      bool invoked = false;
      self_cb.emplace(source.Token(), [&self_cb, &invoked]() {
        thread::SleepFor(absl::ZeroDuration());
        invoked = true;
        self_cb.reset();
      });
      EXPECT_TRUE(source.RequestCancel());
      EXPECT_TRUE(invoked);
      EXPECT_FALSE(self_cb.has_value());
      return absl::OkStatus();
    });
    EXPECT_TRUE(task.Await(absl::Now() + absl::Seconds(5)).ok());
  }

  // 3. Callback destroying a sibling callback still queued on the same token.
  {
    CancellationSource source;
    std::optional<CancellationCallback> sibling_cb;
    bool first_invoked = false;
    bool sibling_invoked = false;
    const CancellationCallback first_cb(source.Token(),
                                        [&sibling_cb, &first_invoked]() {
                                          first_invoked = true;
                                          sibling_cb.reset();
                                        });
    sibling_cb.emplace(source.Token(),
                       [&sibling_invoked]() { sibling_invoked = true; });
    EXPECT_TRUE(source.RequestCancel());
    EXPECT_TRUE(first_invoked);
    EXPECT_FALSE(sibling_invoked);
  }

  // 4. Callback destroying the CancellationSource itself.
  {
    std::optional<CancellationSource> source;
    source.emplace();
    bool invoked = false;
    const CancellationCallback cb(source->Token(), [&source, &invoked]() {
      invoked = true;
      source.reset();
    });
    EXPECT_TRUE(source->RequestCancel());
    EXPECT_TRUE(invoked);
    EXPECT_FALSE(source.has_value());
  }
}

TEST(CancellationTest,
     ConcurrentDestructorWaitsForRunningCallbackOnOtherThread) {
  // Deterministic handshake: verify ~CancellationCallback() blocks until an
  // in-flight callback on another thread finishes accessing stack state.
  {
    CancellationSource source;
    thread::PermanentEvent entered;
    thread::PermanentEvent release;
    std::atomic<bool> callback_finished{false};
    std::atomic<bool> destructor_finished{false};

    auto guard_storage =
        std::make_unique<std::optional<CancellationCallback>>();
    int stack_value = 123;
    guard_storage->emplace(source.Token(), [&]() {
      entered.Notify();
      thread::Select({release.OnEvent()});
      EXPECT_EQ(stack_value, 123);
      callback_finished.store(true, std::memory_order_release);
    });

    std::thread canceller([&source]() { EXPECT_TRUE(source.RequestCancel()); });
    thread::Select({entered.OnEvent()});

    std::thread destroyer([&]() {
      guard_storage->reset();
      EXPECT_TRUE(callback_finished.load(std::memory_order_acquire));
      destructor_finished.store(true, std::memory_order_release);
    });

    thread::SleepFor(absl::Milliseconds(20));
    EXPECT_FALSE(destructor_finished.load(std::memory_order_acquire));
    release.Notify();

    canceller.join();
    destroyer.join();
    EXPECT_TRUE(destructor_finished.load(std::memory_order_acquire));
  }

  // Stress test across fibers: concurrent RequestCancel vs stack-allocated
  // CancellationCallback destruction (must never UAF or deadlock).
  for (int i = 0; i < 200; ++i) {
    CancellationSource source;
    const CancellationToken token = source.Token();
    std::atomic<int> counter{0};
    Promise<Unit> started;
    Task canceller = SubmitTask([&source, started_future = started.future()]() {
      started_future.Await().IgnoreError();
      source.RequestCancel();
      return absl::OkStatus();
    });
    {
      int local_state = 42;
      const CancellationCallback cb(token, [&local_state, &counter]() {
        counter.fetch_add(local_state, std::memory_order_relaxed);
      });
      started.SetValue(Unit{}).IgnoreError();
    }
    EXPECT_TRUE(canceller.Await(absl::Now() + absl::Seconds(5)).ok());
    const int total = counter.load(std::memory_order_relaxed);
    EXPECT_TRUE(total == 0 || total == 42);
  }
}

TEST(CancellationTest, ConcurrentDestructorWaitsAcrossFibers) {
  CancellationSource source;
  thread::PermanentEvent entered;
  thread::PermanentEvent release;
  std::atomic<bool> callback_finished{false};
  std::atomic<bool> destructor_finished{false};

  auto guard_storage = std::make_unique<std::optional<CancellationCallback>>();
  guard_storage->emplace(source.Token(), [&]() {
    entered.Notify();
    thread::Select({release.OnEvent()});
    callback_finished.store(true, std::memory_order_release);
  });

  Task canceller = SubmitTask([&source]() -> absl::Status {
    EXPECT_TRUE(source.RequestCancel());
    return absl::OkStatus();
  });
  thread::Select({entered.OnEvent()});

  Task destroyer = SubmitTask([&]() -> absl::Status {
    guard_storage->reset();
    EXPECT_TRUE(callback_finished.load(std::memory_order_acquire));
    destructor_finished.store(true, std::memory_order_release);
    return absl::OkStatus();
  });

  thread::SleepFor(absl::Milliseconds(20));
  EXPECT_FALSE(destructor_finished.load(std::memory_order_acquire));
  release.Notify();

  EXPECT_TRUE(canceller.Await(absl::Now() + absl::Seconds(5)).ok());
  EXPECT_TRUE(destroyer.Await(absl::Now() + absl::Seconds(5)).ok());
  EXPECT_TRUE(destructor_finished.load(std::memory_order_acquire));
}

TEST(CancellationTest, CreateLinkedPropagatesParentCancellationAndStatus) {
  CancellationSource parent;
  CancellationSource child = CancellationSource::CreateLinked(parent.Token());
  CancellationSource grandchild =
      CancellationSource::CreateLinked(child.Token());

  EXPECT_FALSE(child.IsCancelled());
  EXPECT_FALSE(grandchild.IsCancelled());

  bool child_callback_ran = false;
  const CancellationCallback child_cb(
      child.Token(), [&child_callback_ran]() { child_callback_ran = true; });

  EXPECT_TRUE(parent.RequestCancel(absl::AbortedError("parent aborted")));
  EXPECT_TRUE(child.IsCancelled());
  EXPECT_TRUE(grandchild.IsCancelled());
  EXPECT_TRUE(child_callback_ran);
  EXPECT_EQ(child.Token().Status().code(), absl::StatusCode::kAborted);
  EXPECT_EQ(child.Token().Status().message(), "parent aborted");
  EXPECT_EQ(grandchild.Token().Status().code(), absl::StatusCode::kAborted);
  EXPECT_EQ(grandchild.Token().Status().message(), "parent aborted");
}

TEST(CancellationTest, CreateLinkedChildCancelsIndependentlyOfParent) {
  CancellationSource parent;
  CancellationSource child = CancellationSource::CreateLinked(parent.Token());

  EXPECT_TRUE(child.RequestCancel(absl::PermissionDeniedError("child only")));
  EXPECT_TRUE(child.IsCancelled());
  EXPECT_FALSE(parent.IsCancelled());
  EXPECT_EQ(child.Token().Status().code(), absl::StatusCode::kPermissionDenied);

  // Subsequent parent cancellation does not overwrite the child's reason.
  EXPECT_TRUE(parent.RequestCancel(absl::InternalError("parent later")));
  EXPECT_EQ(child.Token().Status().code(), absl::StatusCode::kPermissionDenied);
  EXPECT_EQ(parent.Token().Status().code(), absl::StatusCode::kInternal);
}

TEST(CancellationTest, CreateLinkedWithAlreadyCancelledOrNoneParent) {
  // Already cancelled parent immediately cancels child with parent's status.
  CancellationSource parent;
  EXPECT_TRUE(parent.RequestCancel(absl::UnavailableError("already down")));
  CancellationSource child = CancellationSource::CreateLinked(parent.Token());
  EXPECT_TRUE(child.IsCancelled());
  EXPECT_EQ(child.Token().Status().code(), absl::StatusCode::kUnavailable);
  EXPECT_EQ(child.Token().Status().message(), "already down");

  // Linking to None creates an independent cancellable source.
  CancellationSource unlinked =
      CancellationSource::CreateLinked(CancellationToken::None());
  EXPECT_FALSE(unlinked.IsCancelled());
  EXPECT_TRUE(unlinked.Token().CanBeCancelled());
  EXPECT_TRUE(unlinked.RequestCancel());
  EXPECT_TRUE(unlinked.IsCancelled());
}

TEST(CancellationTest, CreateLinkedChildDestroyedBeforeParentDoesNotLeakOrUaf) {
  CancellationSource parent;

  // Create and destroy many linked children while parent remains live.
  for (int i = 0; i < 2000; ++i) {
    CancellationSource child = CancellationSource::CreateLinked(parent.Token());
    EXPECT_FALSE(child.IsCancelled());
  }

  // Concurrent destruction of linked children racing with parent cancellation.
  for (int round = 0; round < 100; ++round) {
    CancellationSource round_parent;
    auto child = std::make_unique<CancellationSource>(
        CancellationSource::CreateLinked(round_parent.Token()));
    Promise<Unit> go;
    Task canceller = SubmitTask([&round_parent, go_future = go.future()]() {
      go_future.Await().IgnoreError();
      round_parent.RequestCancel(absl::CancelledError("race"));
      return absl::OkStatus();
    });
    go.SetValue(Unit{}).IgnoreError();
    child.reset();
    EXPECT_TRUE(canceller.Await(absl::Now() + absl::Seconds(5)).ok());
  }

  // Cancelling long-lived parent after all children were destroyed succeeds.
  EXPECT_TRUE(parent.RequestCancel());
}

TEST(CancellationTest, OnCancelIntegratesWithSelect) {
  CancellationSource source;
  const CancellationToken token = source.Token();

  // Not yet cancelled: immediate SelectUntil times out.
  EXPECT_EQ(thread::SelectUntil(absl::Now(), {token.OnCancel()}), -1);

  // Waiting fiber wakes promptly when RequestCancel() is called.
  Promise<Unit> entered;
  const Task entered_future = entered.future();
  Task waiter = SubmitTask([token, entered = std::move(entered)]() mutable {
    entered.SetValue(Unit{}).IgnoreError();
    const int picked =
        thread::SelectUntil(absl::Now() + absl::Seconds(5), {token.OnCancel()});
    EXPECT_EQ(picked, 0);
    return picked == 0 ? absl::OkStatus()
                       : absl::DeadlineExceededError("Select did not wake");
  });

  EXPECT_TRUE(entered_future.Await(absl::Now() + absl::Seconds(5)).ok());
  EXPECT_TRUE(source.RequestCancel());
  EXPECT_TRUE(waiter.Await(absl::Now() + absl::Seconds(5)).ok());

  // Already cancelled: OnCancel() is immediately ready.
  EXPECT_EQ(thread::SelectUntil(absl::Now(), {token.OnCancel()}), 0);

  // Token that never called OnCancel() before RequestCancel() still works.
  CancellationSource fresh_source;
  EXPECT_TRUE(fresh_source.RequestCancel());
  EXPECT_EQ(thread::SelectUntil(absl::Now(), {fresh_source.Token().OnCancel()}),
            0);

  // Concurrent Select on OnCancel() racing with RequestCancel().
  for (int i = 0; i < 200; ++i) {
    CancellationSource race_source;
    const CancellationToken race_token = race_source.Token();
    std::thread canceller(
        [&race_source]() { EXPECT_TRUE(race_source.RequestCancel()); });
    const int picked = thread::SelectUntil(absl::Now() + absl::Seconds(5),
                                           {race_token.OnCancel()});
    canceller.join();
    EXPECT_EQ(picked, 0);
  }
}

}  // namespace
}  // namespace a11
