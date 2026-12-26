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
#include <thread>
#include <utility>
#include <vector>

#include <absl/base/nullability.h>
#include <absl/base/thread_annotations.h>
#include <absl/functional/any_invocable.h>
#include <absl/log/check.h>
#include <absl/status/status.h>

#include "a11/concurrency/future.h"
#include "thread/boost_primitives.h"
#include "thread/executor.h"
#include "thread/thread_pool.h"

namespace a11 {
namespace {

struct ExecutionIdentity {
  const thread::Fiber* absl_nullable fiber = nullptr;
  std::thread::id os_thread_id;

  bool operator==(const ExecutionIdentity&) const noexcept = default;
};

ExecutionIdentity CurrentExecutionIdentity() noexcept {
  if (const thread::Fiber* fiber = thread::internal::GetScheduledFiberPtr();
      fiber != nullptr) {
    return ExecutionIdentity{.fiber = fiber, .os_thread_id = {}};
  }
  return ExecutionIdentity{.fiber = nullptr,
                           .os_thread_id = std::this_thread::get_id()};
}

}  // namespace

namespace internal {

struct StrandState final {
  using DispatchFn = Strand::DispatchFn;
  using QueuedItem =
      absl::AnyInvocable<void(const absl::Status* absl_nullable) &&>;

  StrandState(DispatchFn dispatch_fn, size_t max_batch)
      : dispatch(std::move(dispatch_fn)),
        max_batch_per_turn(max_batch == 0 ? 1 : max_batch) {}

  DispatchFn dispatch;
  const size_t max_batch_per_turn;

  std::atomic<bool> accepting{true};
  std::atomic<bool> closed{false};

  mutable thread::Mutex mu;
  std::deque<QueuedItem> queue ABSL_GUARDED_BY(mu);
  std::vector<SharedPromise<Unit>> drain_waiters ABSL_GUARDED_BY(mu);
  absl::Status close_reason ABSL_GUARDED_BY(mu);
  bool running ABSL_GUARDED_BY(mu) = false;
  bool draining ABSL_GUARDED_BY(mu) = false;
  bool has_active_runner ABSL_GUARDED_BY(mu) = false;
  ExecutionIdentity active_runner ABSL_GUARDED_BY(mu);

  absl::Status RejectionStatusIfClosedOrDraining() const
      ABSL_LOCKS_EXCLUDED(mu) {
    if (accepting.load(std::memory_order_acquire)) {
      return absl::OkStatus();
    }
    thread::MutexLock lock(&mu);
    if (closed.load(std::memory_order_relaxed)) {
      return close_reason;
    }
    if (draining) {
      return absl::CancelledError("Strand is draining");
    }
    return absl::OkStatus();
  }

  bool IsCurrentRunner() const noexcept ABSL_LOCKS_EXCLUDED(mu) {
    thread::MutexLock lock(&mu);
    return has_active_runner && active_runner == CurrentExecutionIdentity();
  }

  void DispatchTurn(std::shared_ptr<StrandState> self_keep_alive) const
      ABSL_LOCKS_EXCLUDED(mu) {
    if (dispatch != nullptr) {
      // Keep `self_keep_alive` alive across `dispatch(...)` in case a custom
      // dispatcher runs the turn inline and destroys the owning Strand.
      absl::AnyInvocable<void() &&> turn = [state = self_keep_alive]() mutable {
        StrandState* raw = state.get();
        raw->RunTurn(std::move(state));
      };
      self_keep_alive->dispatch(std::move(turn));
      return;
    }
    thread::Post([state = std::move(self_keep_alive)]() mutable {
      StrandState* raw = state.get();
      raw->RunTurn(std::move(state));
    });
  }

  absl::Status Enqueue(std::shared_ptr<StrandState> self_keep_alive,
                       QueuedItem item) ABSL_LOCKS_EXCLUDED(mu) {
    absl::Status rejected;
    bool should_dispatch = false;
    {
      thread::MutexLock lock(&mu);
      if (closed.load(std::memory_order_relaxed)) {
        rejected = close_reason;
      } else if (draining) {
        rejected = absl::CancelledError("Strand is draining");
      } else {
        queue.push_back(std::move(item));
        if (!running) {
          running = true;
          should_dispatch = true;
        }
      }
    }
    if (!rejected.ok()) {
      return rejected;
    }
    if (should_dispatch) {
      DispatchTurn(std::move(self_keep_alive));
    }
    return absl::OkStatus();
  }

  void RunTurn(std::shared_ptr<StrandState> self_keep_alive)
      ABSL_LOCKS_EXCLUDED(mu) {
    const ExecutionIdentity self = CurrentExecutionIdentity();
    size_t executed = 0;

    while (executed < max_batch_per_turn) {
      QueuedItem item;
      std::vector<SharedPromise<Unit>> pending_drain_waiters;
      bool finished = false;
      {
        thread::MutexLock lock(&mu);
        has_active_runner = false;
        active_runner = {};
        if (closed.load(std::memory_order_relaxed) || queue.empty()) {
          running = false;
          pending_drain_waiters.swap(drain_waiters);
          finished = true;
        } else {
          item = std::move(queue.front());
          queue.pop_front();
          active_runner = self;
          has_active_runner = true;
        }
      }

      if (finished) {
        for (const SharedPromise<Unit>& waiter : pending_drain_waiters) {
          waiter.SetValue(Unit{}).IgnoreError();
        }
        return;
      }

      std::move(item)(nullptr);
      item = nullptr;
      ++executed;
    }

    std::vector<SharedPromise<Unit>> pending_drain_waiters;
    bool should_redispatch = false;
    {
      thread::MutexLock lock(&mu);
      has_active_runner = false;
      active_runner = {};
      if (closed.load(std::memory_order_relaxed) || queue.empty()) {
        running = false;
        pending_drain_waiters.swap(drain_waiters);
      } else {
        should_redispatch = true;
      }
    }

    if (should_redispatch) {
      DispatchTurn(std::move(self_keep_alive));
      return;
    }
    for (const SharedPromise<Unit>& waiter : pending_drain_waiters) {
      waiter.SetValue(Unit{}).IgnoreError();
    }
  }

  Task DrainAsync() ABSL_LOCKS_EXCLUDED(mu) {
    thread::MutexLock lock(&mu);
    draining = true;
    accepting.store(false, std::memory_order_release);
    if (!running && queue.empty()) {
      return ReadyTask();
    }
    SharedPromise<Unit> waiter;
    Task task = waiter.future();
    drain_waiters.push_back(std::move(waiter));
    return task;
  }

  void Close(absl::Status reason) ABSL_LOCKS_EXCLUDED(mu) {
    std::deque<QueuedItem> pending_items;
    std::vector<SharedPromise<Unit>> pending_drain_waiters;
    absl::Status stored_reason;
    {
      thread::MutexLock lock(&mu);
      if (closed.load(std::memory_order_relaxed)) {
        return;
      }
      if (reason.ok()) {
        reason = absl::CancelledError("Strand closed");
      }
      close_reason = std::move(reason);
      stored_reason = close_reason;
      draining = true;
      accepting.store(false, std::memory_order_release);
      closed.store(true, std::memory_order_release);
      pending_items.swap(queue);
      if (!running) {
        pending_drain_waiters.swap(drain_waiters);
      }
    }

    for (QueuedItem& item : pending_items) {
      std::move(item)(&stored_reason);
    }
    pending_items.clear();

    for (const SharedPromise<Unit>& waiter : pending_drain_waiters) {
      waiter.SetValue(Unit{}).IgnoreError();
    }
  }
};

}  // namespace internal

Strand::Strand(DispatchFn dispatch, size_t max_batch_per_turn)
    : state_(std::make_shared<internal::StrandState>(std::move(dispatch),
                                                     max_batch_per_turn)) {}

Strand::~Strand() {
  Close();
}

void Strand::AssertOnStrand() const noexcept {
#ifndef NDEBUG
  DCHECK(state_ != nullptr);
  DCHECK(state_->IsCurrentRunner())
      << "Strand::AssertOnStrand() failed: caller is not executing inside a "
         "turn of this Strand.";
#endif
}

Task Strand::DrainAsync() {
  return state_->DrainAsync();
}

void Strand::Close(absl::Status reason) {
  state_->Close(std::move(reason));
}

bool Strand::IsClosed() const noexcept {
  return state_->closed.load(std::memory_order_acquire);
}

absl::Status Strand::RejectionStatusIfClosedOrDraining() const {
  return state_->RejectionStatusIfClosedOrDraining();
}

absl::Status Strand::Enqueue(QueuedItem item) {
  return state_->Enqueue(state_, std::move(item));
}

}  // namespace a11
