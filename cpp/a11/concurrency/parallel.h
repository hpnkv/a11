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

#ifndef A11_CONCURRENCY_PARALLEL_H_
#define A11_CONCURRENCY_PARALLEL_H_

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <type_traits>
#include <utility>
#include <vector>

#include <absl/base/nullability.h>
#include <absl/base/thread_annotations.h>
#include <absl/functional/any_invocable.h>
#include <absl/status/status.h>
#include <absl/status/statusor.h>
#include <absl/time/time.h>

#include "a11/concurrency/blocking_pool.h"
#include "a11/concurrency/cancellation.h"
#include "a11/concurrency/executor.h"
#include "a11/concurrency/future.h"
#include "thread/boost_primitives.h"
#include "thread/concurrency.h"
#include "thread/fiber.h"

/// @file
/// Utilities for running independent work concurrently.

namespace a11 {

/// Awaits futures that are already running, and returns every result.
///
/// This function starts no work. It awaits every future, including those after
/// a failed result, and returns results in input order.
template <typename T>
std::vector<absl::StatusOr<T>> AwaitAll(
    const std::vector<Future<T>>& futures,
    absl::Time deadline = absl::InfiniteFuture()) {
  std::vector<absl::StatusOr<T>> results;
  results.reserve(futures.size());
  for (const Future<T>& future : futures) {
    results.push_back(future.Await(deadline));
  }
  return results;
}

// Runs each callable on its own fiber and waits for all of them. `stack_size`
// sets each fiber's stack.
/// Runs each callable on its own fiber and waits for all of them.
///
/// Each callable runs to completion even after another fails; the function
/// returns the first error. Use it for independent ordered chains such as a
/// sequence of writes followed by a close. `stack_size` sets each fiber's
/// stack.
/// Cancellation of the waiting fiber requests cancellation of pending work
/// and still joins every callable before returning.
absl::Status RunAllToCompletion(
    std::vector<absl::AnyInvocable<absl::Status() &&>> work,
    size_t stack_size = 256 * 1024);

/// Runs `fn(index)` for `index` in `[0, count)` using up to `max_workers`
/// threads from `pool`, participating as worker 0 on the calling thread/fiber.
///
/// `fn` must be invocable with `size_t` and return either `void` or a type
/// convertible to `absl::Status`. Falls back inline without posting helpers
/// when `pool == nullptr`, `max_workers <= 1`, `count == 1`,
/// `pool->concurrency() <= 1`, or `pool->IsWorker()` (preventing re-entrant
/// deadlock). Pool saturation (`TryPost` failure) degrades gracefully by
/// finishing remaining items on the caller and already-admitted helpers.
///
/// Stops claiming further indices on the first non-OK status, `cancel`, or
/// caller fiber cancellation (`thread::Cancelled()`), and always joins every
/// admitted helper uninterruptibly before returning so stack captures of `fn`
/// never outlive the call.
template <typename Fn>
absl::Status ParallelFor(BlockingPool* absl_nullable pool, size_t count,
                         size_t max_workers, CancellationToken cancel,
                         Fn&& fn) {
  static_assert(std::is_invocable_v<Fn&, size_t>,
                "ParallelFor callback must be invocable with size_t");
  using InvokeResult = std::invoke_result_t<Fn&, size_t>;
  static_assert(std::is_same_v<InvokeResult, void> ||
                    std::is_convertible_v<InvokeResult, absl::Status>,
                "ParallelFor callback must return void or absl::Status");

  if (count == 0) {
    return absl::OkStatus();
  }

  auto invoke = [&fn](size_t index) -> absl::Status {
    if constexpr (std::is_same_v<InvokeResult, void>) {
      fn(index);
      return absl::OkStatus();
    } else {
      return fn(index);
    }
  };

  if (pool == nullptr || max_workers <= 1 || count == 1 ||
      pool->concurrency() <= 1 || pool->IsWorker()) {
    for (size_t i = 0; i < count; ++i) {
      if (cancel.IsCancelled()) {
        return cancel.Status();
      }
      if (thread::Cancelled()) {
        return absl::CancelledError("Cancelled");
      }
      absl::Status status = invoke(i);
      if (!status.ok()) {
        return status;
      }
    }
    return absl::OkStatus();
  }

  if (cancel.IsCancelled()) {
    return cancel.Status();
  }
  if (thread::Cancelled()) {
    return absl::CancelledError("Cancelled");
  }

  struct SharedState final {
    std::atomic<size_t> next_index{0};
    std::atomic<bool> stop{false};
    thread::Mutex mu;
    thread::CondVar done_cv;
    size_t active_helpers ABSL_GUARDED_BY(mu) = 0;
    absl::Status first_error ABSL_GUARDED_BY(mu);
  } state;

  auto record_error = [&state](absl::Status status) {
    state.stop.store(true, std::memory_order_release);
    thread::MutexLock lock(&state.mu);
    if (state.first_error.ok()) {
      state.first_error = std::move(status);
    }
  };

  auto run_loop = [&state, &cancel, &invoke, &record_error,
                   count](bool check_fiber_cancel) {
    while (true) {
      if (state.stop.load(std::memory_order_acquire)) {
        return;
      }
      if (cancel.IsCancelled()) {
        record_error(cancel.Status());
        return;
      }
      if (check_fiber_cancel && thread::Cancelled()) {
        record_error(absl::CancelledError("Cancelled"));
        return;
      }
      const size_t index =
          state.next_index.fetch_add(1, std::memory_order_relaxed);
      if (index >= count) {
        return;
      }
      absl::Status status = invoke(index);
      if (!status.ok()) {
        record_error(std::move(status));
        return;
      }
    }
  };

  const size_t workers = std::min({count, max_workers, pool->concurrency()});
  for (size_t w = 1; w < workers; ++w) {
    if (state.stop.load(std::memory_order_acquire)) {
      break;
    }
    {
      thread::MutexLock lock(&state.mu);
      ++state.active_helpers;
    }
    const absl::Status posted = pool->TryPost([&state, &run_loop]() {
      run_loop(/*check_fiber_cancel=*/false);
      // Signal inside `state.mu` so the caller cannot observe
      // `active_helpers == 0` and destroy stack-allocated `state` before
      // `done_cv.Signal()` completes.
      thread::MutexLock lock(&state.mu);
      --state.active_helpers;
      if (state.active_helpers == 0) {
        state.done_cv.Signal();
      }
    });
    if (!posted.ok()) {
      {
        thread::MutexLock lock(&state.mu);
        --state.active_helpers;
      }
      break;
    }
  }

  run_loop(/*check_fiber_cancel=*/true);

  thread::MutexLock lock(&state.mu);
  while (state.active_helpers > 0) {
    state.done_cv.Wait(&state.mu);
  }
  return state.first_error;
}

}  // namespace a11

#endif  // A11_CONCURRENCY_PARALLEL_H_
