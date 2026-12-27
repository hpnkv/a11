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

#include "a11/c_api/concurrency.h"

#include <atomic>
#include <cstdint>
#include <memory>
#include <optional>
#include <queue>
#include <string>
#include <utility>
#include <vector>

#include <absl/base/thread_annotations.h>
#include <absl/status/status.h>
#include <absl/time/clock.h>
#include <absl/time/time.h>

#include "a11/c_api/internal.h"
#include "a11/concurrency/blocking_pool.h"
#include "a11/concurrency/cancellation.h"
#include "a11/concurrency/future.h"
#include "thread/boost_primitives.h"
#include "thread/fiber.h"
#if defined(A11_C_API_WITH_RUNTIME)
#include "a11/concurrency/executor.h"
#include "a11/concurrency/notification.h"
#include "a11/concurrency/semaphore.h"
#include "a11/concurrency/strand.h"
#include "a11/concurrency/task_group.h"
#endif

namespace {

using a11::c_api::internal::ConstructIn;
using a11::c_api::internal::Counters;
using a11::c_api::internal::DestroyFuture;
using a11::c_api::internal::DestroyIn;
using a11::c_api::internal::DestroySharedHandle;
using a11::c_api::internal::InitFuture;
using a11::c_api::internal::InitSharedHandle;
using a11::c_api::internal::IsZeroed;
using a11::c_api::internal::Place;
using a11::c_api::internal::RefSharedHandle;
using a11::c_api::internal::ToAbslTime;
using a11::c_api::internal::ToStringView;
using a11::c_api::internal::UnwrapStatus;
using a11::c_api::internal::WrapStatus;

struct OwnedContext {
  void* ctx = nullptr;
  a11_destroy_ctx_fn destroy = nullptr;
  OwnedContext(void* c, a11_destroy_ctx_fn d) : ctx(c), destroy(d) {}
  ~OwnedContext() {
    if (destroy != nullptr) {
      destroy(ctx);
    }
  }
  OwnedContext(const OwnedContext&) = delete;
  OwnedContext& operator=(const OwnedContext&) = delete;
};

// Single shared timer fiber multiplexed across all active a11_sleep_for calls.
class SharedTimer {
 public:
  static SharedTimer& Instance() {
    static SharedTimer* timer = new SharedTimer();
    return *timer;
  }

  a11::Future<a11::Unit> Sleep(absl::Duration delay,
                               const a11::CancellationSource* cancel_source) {
    if (delay <= absl::ZeroDuration()) {
      return a11::CompletedFuture<a11::Unit>(a11::Unit{});
    }
    if (cancel_source != nullptr && cancel_source->IsCancelled()) {
      return a11::CompletedFuture<a11::Unit>(
          absl::CancelledError("sleep cancelled"));
    }

    auto entry = std::make_shared<Entry>();
    entry->deadline = absl::Now() + delay;
    entry->promise.emplace();
    auto future = entry->promise->future();

    auto cancel_fn = [this, entry]() {
      if (entry->settled.exchange(true, std::memory_order_acq_rel)) {
        return;
      }
      if (entry->promise.has_value()) {
        (void)entry->promise->SetStatus(
            absl::CancelledError("sleep cancelled"));
      }
      thread::MutexLock lock(&mu_);
      cv_.Signal();
    };
    (void)entry->promise->SetCancellationCallback(cancel_fn);
    if (cancel_source != nullptr) {
      entry->cancel_cb.emplace(cancel_source->Token(), cancel_fn);
    }

    {
      thread::MutexLock lock(&mu_);
      if (!started_) {
        started_ = true;
        thread::Detach(thread::TreeOptions{}, [this]() { RunLoop(); });
      }
      heap_.push(entry);
      cv_.Signal();
    }
    return future;
  }

 private:
  struct Entry {
    absl::Time deadline;
    std::optional<a11::SharedPromise<a11::Unit>> promise;
    std::optional<a11::CancellationCallback> cancel_cb;
    std::atomic<bool> settled{false};
  };

  struct LaterDeadline {
    bool operator()(const std::shared_ptr<Entry>& a,
                    const std::shared_ptr<Entry>& b) const {
      return a->deadline > b->deadline;
    }
  };

  void RunLoop() {
    thread::MutexLock lock(&mu_);
    for (;;) {
      while (!heap_.empty() &&
             heap_.top()->settled.load(std::memory_order_acquire)) {
        heap_.pop();
      }
      if (heap_.empty()) {
        cv_.Wait(&mu_);
        continue;
      }
      absl::Time now = absl::Now();
      if (heap_.top()->deadline > now) {
        cv_.WaitWithDeadline(&mu_, heap_.top()->deadline);
        continue;
      }
      auto ready = heap_.top();
      heap_.pop();
      if (!ready->settled.exchange(true, std::memory_order_acq_rel)) {
        mu_.unlock();
        if (ready->promise.has_value()) {
          (void)ready->promise->SetValue(a11::Unit{});
        }
        ready->cancel_cb.reset();
        mu_.lock();
      }
    }
  }

  thread::Mutex mu_;
  thread::CondVar cv_ ABSL_GUARDED_BY(mu_);
  bool started_ ABSL_GUARDED_BY(mu_) = false;
  std::priority_queue<std::shared_ptr<Entry>,
                      std::vector<std::shared_ptr<Entry>>, LaterDeadline>
      heap_ ABSL_GUARDED_BY(mu_);
};

}  // namespace

extern "C" {

/* --- a11::CancellationSource --------------------------------------------- */

A11_C_API a11_status_t
a11_cancellation_source_init(a11_cancellation_source_t* out_source) {
  if (out_source == nullptr) {
    return WrapStatus(absl::InvalidArgumentError("out_source is null"));
  }
  ConstructIn<a11::CancellationSource>(out_source);
  Counters().runtime_handles.fetch_add(1, std::memory_order_relaxed);
  return A11_STATUS_OK_VALUE;
}

A11_C_API a11_status_t a11_cancellation_source_init_linked(
    const a11_cancellation_source_t* parent,
    a11_cancellation_source_t* out_source) {
  if (out_source == nullptr) {
    return WrapStatus(absl::InvalidArgumentError("out_source is null"));
  }
  if (parent == nullptr || IsZeroed(parent)) {
    return a11_cancellation_source_init(out_source);
  }
  ConstructIn<a11::CancellationSource>(
      out_source, a11::CancellationSource::CreateLinked(
                      Place<a11::CancellationSource>(parent)->Token()));
  Counters().runtime_handles.fetch_add(1, std::memory_order_relaxed);
  return A11_STATUS_OK_VALUE;
}

A11_C_API void a11_cancellation_source_request_cancel(
    a11_cancellation_source_t* source, int32_t status_code,
    a11_string_view_t reason) {
  if (source == nullptr || IsZeroed(source)) {
    return;
  }
  const absl::StatusCode code =
      status_code == 0 ? absl::StatusCode::kCancelled
                       : static_cast<absl::StatusCode>(status_code);
  Place<a11::CancellationSource>(source)->RequestCancel(
      absl::Status(code, ToStringView(reason)));
}

A11_C_API bool a11_cancellation_source_is_cancelled(
    const a11_cancellation_source_t* source) {
  if (source == nullptr || IsZeroed(source)) {
    return false;
  }
  return Place<a11::CancellationSource>(source)->IsCancelled();
}

A11_C_API void a11_cancellation_source_destroy(
    a11_cancellation_source_t* source) {
  if (source == nullptr || IsZeroed(source)) {
    return;
  }
  DestroyIn<a11::CancellationSource>(source);
  Counters().runtime_handles.fetch_sub(1, std::memory_order_relaxed);
}

/* --- a11::Future<a11::Unit> ---------------------------------------------- */

A11_C_API bool a11_future_unit_valid(const a11_future_unit_t* future) {
  if (future == nullptr || IsZeroed(future)) {
    return false;
  }
  return Place<a11::Future<a11::Unit>>(future)->valid();
}

A11_C_API bool a11_future_unit_is_ready(const a11_future_unit_t* future) {
  if (future == nullptr || IsZeroed(future)) {
    return false;
  }
  return Place<a11::Future<a11::Unit>>(future)->IsReady();
}

A11_C_API bool a11_future_unit_try_get(const a11_future_unit_t* future,
                                       a11_status_t* out_status) {
  if (future == nullptr || out_status == nullptr || IsZeroed(future)) {
    return false;
  }
  const auto* ready = Place<a11::Future<a11::Unit>>(future)->TryGetReady();
  if (ready == nullptr) {
    return false;
  }
  *out_status = WrapStatus(ready->status());
  return true;
}

A11_C_API a11_status_t a11_future_unit_await(const a11_future_unit_t* future,
                                             a11_time_t deadline) {
  if (ABSL_PREDICT_FALSE(future == nullptr || IsZeroed(future))) {
    return WrapStatus(absl::InvalidArgumentError("future is empty"));
  }
  const auto* fut = Place<a11::Future<a11::Unit>>(future);
  if (const auto* ready = fut->TryGetReady(); ABSL_PREDICT_TRUE(ready != nullptr)) {
    return WrapStatus(ready->status());
  }
  auto res = fut->Await(ToAbslTime(deadline));
  return WrapStatus(res.status());
}

A11_C_API void a11_future_unit_on_ready(const a11_future_unit_t* future,
                                        a11_future_unit_cb cb, void* user_ctx) {
  if (cb == nullptr) {
    return;
  }
  if (future == nullptr || IsZeroed(future)) {
    cb(user_ctx, WrapStatus(absl::InvalidArgumentError("future is empty")));
    return;
  }
  Place<a11::Future<a11::Unit>>(future)->OnReady(
      [cb, user_ctx](const absl::StatusOr<a11::Unit>& res) {
        cb(user_ctx, WrapStatus(res.status()));
      });
}

A11_C_API a11_status_t a11_future_unit_cancel(const a11_future_unit_t* future) {
  if (future == nullptr || IsZeroed(future)) {
    return WrapStatus(absl::InvalidArgumentError("future is empty"));
  }
  return WrapStatus(Place<a11::Future<a11::Unit>>(future)->Cancel());
}

A11_C_API void a11_future_unit_destroy(a11_future_unit_t* future) {
  DestroyFuture<a11::Unit>(future);
}

/* --- a11::Future<absl::Status> ------------------------------------------- */

A11_C_API bool a11_future_status_valid(const a11_future_status_t* future) {
  if (future == nullptr || IsZeroed(future)) {
    return false;
  }
  return Place<a11::Future<absl::Status>>(future)->valid();
}

A11_C_API bool a11_future_status_is_ready(const a11_future_status_t* future) {
  if (future == nullptr || IsZeroed(future)) {
    return false;
  }
  return Place<a11::Future<absl::Status>>(future)->IsReady();
}

A11_C_API bool a11_future_status_try_get(const a11_future_status_t* future,
                                         a11_status_t* out_outer_status,
                                         a11_status_t* out_inner_status) {
  if (future == nullptr || out_outer_status == nullptr ||
      out_inner_status == nullptr || IsZeroed(future)) {
    return false;
  }
  const auto* ready = Place<a11::Future<absl::Status>>(future)->TryGetReady();
  if (ready == nullptr) {
    return false;
  }
  if (!ready->ok()) {
    *out_outer_status = WrapStatus(ready->status());
    *out_inner_status = A11_STATUS_OK_VALUE;
  } else {
    *out_outer_status = A11_STATUS_OK_VALUE;
    *out_inner_status = WrapStatus(**ready);
  }
  return true;
}

A11_C_API a11_status_t a11_future_status_await(
    const a11_future_status_t* future, a11_time_t deadline,
    a11_status_t* out_inner_status) {
  if (ABSL_PREDICT_FALSE(future == nullptr || out_inner_status == nullptr ||
                         IsZeroed(future))) {
    return WrapStatus(absl::InvalidArgumentError("invalid arguments"));
  }
  *out_inner_status = A11_STATUS_OK_VALUE;
  const auto* fut = Place<a11::Future<absl::Status>>(future);
  if (const auto* ready = fut->TryGetReady(); ready != nullptr) {
    if (!ready->ok()) {
      return WrapStatus(ready->status());
    }
    *out_inner_status = WrapStatus(**ready);
    return A11_STATUS_OK_VALUE;
  }
  auto res = fut->Await(ToAbslTime(deadline));
  if (!res.ok()) {
    return WrapStatus(res.status());
  }
  *out_inner_status = WrapStatus(std::move(*res));
  return A11_STATUS_OK_VALUE;
}

A11_C_API void a11_future_status_on_ready(const a11_future_status_t* future,
                                          a11_future_status_cb cb,
                                          void* user_ctx) {
  if (cb == nullptr) {
    return;
  }
  if (future == nullptr || IsZeroed(future)) {
    cb(user_ctx, WrapStatus(absl::InvalidArgumentError("future is empty")),
       A11_STATUS_OK_VALUE);
    return;
  }
  Place<a11::Future<absl::Status>>(future)->OnReady(
      [cb, user_ctx](const absl::StatusOr<absl::Status>& res) {
        if (!res.ok()) {
          cb(user_ctx, WrapStatus(res.status()), A11_STATUS_OK_VALUE);
        } else {
          cb(user_ctx, A11_STATUS_OK_VALUE, WrapStatus(*res));
        }
      });
}

A11_C_API a11_status_t
a11_future_status_cancel(const a11_future_status_t* future) {
  if (future == nullptr || IsZeroed(future)) {
    return WrapStatus(absl::InvalidArgumentError("future is empty"));
  }
  return WrapStatus(Place<a11::Future<absl::Status>>(future)->Cancel());
}

A11_C_API void a11_future_status_destroy(a11_future_status_t* future) {
  DestroyFuture<absl::Status>(future);
}

/* --- a11::Future<int64_t> ------------------------------------------------ */

A11_C_API bool a11_future_int64_valid(const a11_future_int64_t* future) {
  if (future == nullptr || IsZeroed(future)) {
    return false;
  }
  return Place<a11::Future<int64_t>>(future)->valid();
}

A11_C_API bool a11_future_int64_is_ready(const a11_future_int64_t* future) {
  if (future == nullptr || IsZeroed(future)) {
    return false;
  }
  return Place<a11::Future<int64_t>>(future)->IsReady();
}

A11_C_API bool a11_future_int64_try_get(const a11_future_int64_t* future,
                                        a11_status_t* out_status,
                                        int64_t* out_value) {
  if (future == nullptr || out_status == nullptr || out_value == nullptr ||
      IsZeroed(future)) {
    return false;
  }
  const auto* ready = Place<a11::Future<int64_t>>(future)->TryGetReady();
  if (ready == nullptr) {
    return false;
  }
  if (!ready->ok()) {
    *out_status = WrapStatus(ready->status());
    *out_value = 0;
  } else {
    *out_status = A11_STATUS_OK_VALUE;
    *out_value = **ready;
  }
  return true;
}

A11_C_API a11_status_t a11_future_int64_await(const a11_future_int64_t* future,
                                              a11_time_t deadline,
                                              int64_t* out_value) {
  if (ABSL_PREDICT_FALSE(future == nullptr || out_value == nullptr ||
                         IsZeroed(future))) {
    return WrapStatus(absl::InvalidArgumentError("invalid arguments"));
  }
  *out_value = 0;
  const auto* fut = Place<a11::Future<int64_t>>(future);
  if (const auto* ready = fut->TryGetReady(); ready != nullptr) {
    if (!ready->ok()) {
      return WrapStatus(ready->status());
    }
    *out_value = **ready;
    return A11_STATUS_OK_VALUE;
  }
  auto res = fut->Await(ToAbslTime(deadline));
  if (!res.ok()) {
    return WrapStatus(res.status());
  }
  *out_value = *res;
  return A11_STATUS_OK_VALUE;
}

A11_C_API void a11_future_int64_on_ready(const a11_future_int64_t* future,
                                         a11_future_int64_cb cb,
                                         void* user_ctx) {
  if (cb == nullptr) {
    return;
  }
  if (future == nullptr || IsZeroed(future)) {
    cb(user_ctx, WrapStatus(absl::InvalidArgumentError("future is empty")), 0);
    return;
  }
  Place<a11::Future<int64_t>>(future)->OnReady(
      [cb, user_ctx](const absl::StatusOr<int64_t>& res) {
        if (!res.ok()) {
          cb(user_ctx, WrapStatus(res.status()), 0);
        } else {
          cb(user_ctx, A11_STATUS_OK_VALUE, *res);
        }
      });
}

A11_C_API a11_status_t
a11_future_int64_cancel(const a11_future_int64_t* future) {
  if (future == nullptr || IsZeroed(future)) {
    return WrapStatus(absl::InvalidArgumentError("future is empty"));
  }
  return WrapStatus(Place<a11::Future<int64_t>>(future)->Cancel());
}

A11_C_API void a11_future_int64_destroy(a11_future_int64_t* future) {
  DestroyFuture<int64_t>(future);
}

/* --- a11::SharedPromise<a11::Unit> --------------------------------------- */

A11_C_API a11_status_t
a11_promise_unit_init(a11_promise_unit_t* out_promise) {
  if (out_promise == nullptr) {
    return WrapStatus(absl::InvalidArgumentError("out_promise is null"));
  }
  ConstructIn<a11::SharedPromise<a11::Unit>>(out_promise);
  Counters().promises.fetch_add(1, std::memory_order_relaxed);
  return A11_STATUS_OK_VALUE;
}

A11_C_API a11_status_t a11_promise_unit_get_future(
    const a11_promise_unit_t* promise, a11_future_unit_t* out_future) {
  if (promise == nullptr || out_future == nullptr || IsZeroed(promise)) {
    return WrapStatus(absl::InvalidArgumentError("invalid arguments"));
  }
  InitFuture(out_future,
             Place<a11::SharedPromise<a11::Unit>>(promise)->future());
  return A11_STATUS_OK_VALUE;
}

A11_C_API a11_status_t a11_promise_unit_set_ok(a11_promise_unit_t* promise) {
  if (promise == nullptr || IsZeroed(promise)) {
    return WrapStatus(absl::InvalidArgumentError("promise is empty"));
  }
  return WrapStatus(
      Place<a11::SharedPromise<a11::Unit>>(promise)->SetValue(a11::Unit{}));
}

A11_C_API a11_status_t a11_promise_unit_set_status(a11_promise_unit_t* promise,
                                                   a11_status_t status) {
  if (promise == nullptr || IsZeroed(promise)) {
    return WrapStatus(absl::InvalidArgumentError("promise is empty"));
  }
  if (a11_status_is_ok(status)) {
    return WrapStatus(
        Place<a11::SharedPromise<a11::Unit>>(promise)->SetValue(a11::Unit{}));
  }
  return WrapStatus(Place<a11::SharedPromise<a11::Unit>>(promise)->SetStatus(
      UnwrapStatus(status)));
}

A11_C_API void a11_promise_unit_destroy(a11_promise_unit_t* promise) {
  if (promise == nullptr || IsZeroed(promise)) {
    return;
  }
  DestroyIn<a11::SharedPromise<a11::Unit>>(promise);
  Counters().promises.fetch_sub(1, std::memory_order_relaxed);
}

/* --- Fiber pool, BlockingPool, Strand, and sleep ------------------------- */

A11_C_API bool a11_on_fiber(void) {
  return thread::GetPerThreadFiberPtr() != nullptr;
}

A11_C_API a11_status_t a11_schedule(a11_work_fn work, void* user_ctx,
                                    a11_destroy_ctx_fn destroy_ctx) {
  if (ABSL_PREDICT_FALSE(work == nullptr)) {
    return WrapStatus(absl::InvalidArgumentError("work is null"));
  }
#if defined(A11_C_API_WITH_RUNTIME)
  if (destroy_ctx == nullptr) {
    a11::Schedule([work, user_ctx]() { work(user_ctx); });
    return A11_STATUS_OK_VALUE;
  }
  auto holder = std::make_shared<OwnedContext>(user_ctx, destroy_ctx);
  a11::Schedule([work, holder = std::move(holder)]() mutable {
    work(holder->ctx);
  });
  return A11_STATUS_OK_VALUE;
#else
  if (destroy_ctx != nullptr) {
    destroy_ctx(user_ctx);
  }
  return WrapStatus(
      absl::UnimplementedError("a11::Schedule requires runtime build"));
#endif
}

A11_C_API a11_status_t a11_submit_task(a11_task_fn task, void* user_ctx,
                                       a11_destroy_ctx_fn destroy_ctx,
                                       a11_future_unit_t* out_future) {
  if (ABSL_PREDICT_FALSE(task == nullptr || out_future == nullptr)) {
    return WrapStatus(absl::InvalidArgumentError("invalid arguments"));
  }
#if defined(A11_C_API_WITH_RUNTIME)
  if (destroy_ctx == nullptr) {
    auto fut = a11::SubmitTask([task, user_ctx]() -> absl::Status {
      a11_status_t st = task(user_ctx);
      absl::Status out = UnwrapStatus(st);
      a11_status_destroy(&st);
      return out;
    });
    InitFuture(out_future, std::move(fut));
    return A11_STATUS_OK_VALUE;
  }
  auto holder = std::make_shared<OwnedContext>(user_ctx, destroy_ctx);
  auto fut = a11::SubmitTask(
      [task, holder = std::move(holder)]() mutable -> absl::Status {
        a11_status_t st = task(holder->ctx);
        absl::Status out = UnwrapStatus(st);
        a11_status_destroy(&st);
        return out;
      });
  InitFuture(out_future, std::move(fut));
  return A11_STATUS_OK_VALUE;
#else
  if (destroy_ctx != nullptr) {
    destroy_ctx(user_ctx);
  }
  return WrapStatus(
      absl::UnimplementedError("a11::SubmitTask requires runtime build"));
#endif
}

A11_C_API a11_status_t a11_blocking_pool_init(size_t workers,
                                              size_t queue_capacity,
                                              a11_blocking_pool_t* out_pool) {
  if (out_pool == nullptr) {
    return WrapStatus(absl::InvalidArgumentError("out_pool is null"));
  }
  const size_t cap = queue_capacity == 0 ? size_t{64} : queue_capacity;
  auto pool = a11::BlockingPool::CreateShared(workers, cap);
  if (!pool.ok()) {
    return WrapStatus(pool.status());
  }
  InitSharedHandle<a11::BlockingPool>(out_pool, std::move(*pool),
                                      &Counters().runtime_handles);
  return A11_STATUS_OK_VALUE;
}

A11_C_API a11_status_t a11_blocking_pool_try_post(
    a11_blocking_pool_t* pool, a11_work_fn work, void* user_ctx,
    a11_destroy_ctx_fn destroy_ctx) {
  if (pool == nullptr || work == nullptr || IsZeroed(pool)) {
    return WrapStatus(absl::InvalidArgumentError("invalid arguments"));
  }
  auto& sp = RefSharedHandle<a11::BlockingPool>(pool);
  if (destroy_ctx == nullptr) {
    return WrapStatus(sp->TryPost([work, user_ctx]() { work(user_ctx); }));
  }
  auto holder = std::make_shared<OwnedContext>(user_ctx, destroy_ctx);
  return WrapStatus(sp->TryPost([work, holder = std::move(holder)]() {
    work(holder->ctx);
  }));
}

A11_C_API a11_status_t a11_blocking_pool_execute(a11_blocking_pool_t* pool,
                                                 a11_task_fn task,
                                                 void* user_ctx) {
  if (pool == nullptr || task == nullptr || IsZeroed(pool)) {
    return WrapStatus(absl::InvalidArgumentError("invalid arguments"));
  }
  auto& sp = RefSharedHandle<a11::BlockingPool>(pool);
  return WrapStatus(sp->Execute([task, user_ctx]() -> absl::Status {
    a11_status_t st = task(user_ctx);
    absl::Status out = UnwrapStatus(st);
    a11_status_destroy(&st);
    return out;
  }));
}

A11_C_API void a11_blocking_pool_wait_idle(a11_blocking_pool_t* pool) {
  if (pool == nullptr || IsZeroed(pool)) {
    return;
  }
  RefSharedHandle<a11::BlockingPool>(pool)->WaitIdle();
}

A11_C_API size_t
a11_blocking_pool_concurrency(const a11_blocking_pool_t* pool) {
  if (pool == nullptr || IsZeroed(pool)) {
    return 0;
  }
  return RefSharedHandle<a11::BlockingPool>(pool)->concurrency();
}

A11_C_API bool a11_blocking_pool_is_worker(const a11_blocking_pool_t* pool) {
  if (pool == nullptr || IsZeroed(pool)) {
    return false;
  }
  return RefSharedHandle<a11::BlockingPool>(pool)->IsWorker();
}

A11_C_API void a11_blocking_pool_destroy(a11_blocking_pool_t* pool) {
  DestroySharedHandle<a11::BlockingPool>(pool, &Counters().runtime_handles);
}

A11_C_API a11_status_t a11_strand_init(size_t max_batch_per_turn,
                                       a11_strand_t* out_strand) {
  if (out_strand == nullptr) {
    return WrapStatus(absl::InvalidArgumentError("out_strand is null"));
  }
#if defined(A11_C_API_WITH_RUNTIME)
  const size_t batch = max_batch_per_turn == 0 ? size_t{64} : max_batch_per_turn;
  auto strand = std::make_shared<a11::Strand>(nullptr, batch);
  InitSharedHandle<a11::Strand>(out_strand, std::move(strand),
                                &Counters().runtime_handles);
  return A11_STATUS_OK_VALUE;
#else
  (void)max_batch_per_turn;
  return WrapStatus(
      absl::UnimplementedError("a11::Strand requires runtime build"));
#endif
}

A11_C_API a11_status_t a11_strand_post_task(a11_strand_t* strand,
                                            a11_task_fn task, void* user_ctx,
                                            a11_destroy_ctx_fn destroy_ctx,
                                            a11_future_unit_t* out_future) {
  if (strand == nullptr || task == nullptr || out_future == nullptr ||
      IsZeroed(strand)) {
    return WrapStatus(absl::InvalidArgumentError("invalid arguments"));
  }
#if defined(A11_C_API_WITH_RUNTIME)
  auto holder = std::make_shared<OwnedContext>(user_ctx, destroy_ctx);
  auto& sp = RefSharedHandle<a11::Strand>(strand);
  auto fut = sp->PostTask(
      [task, holder = std::move(holder)]() mutable -> absl::Status {
        a11_status_t st = task(holder->ctx);
        absl::Status out = UnwrapStatus(st);
        a11_status_destroy(&st);
        return out;
      });
  InitFuture(out_future, std::move(fut));
  return A11_STATUS_OK_VALUE;
#else
  if (destroy_ctx != nullptr) {
    destroy_ctx(user_ctx);
  }
  return WrapStatus(
      absl::UnimplementedError("a11::Strand requires runtime build"));
#endif
}

A11_C_API a11_status_t a11_strand_drain_async(a11_strand_t* strand,
                                              a11_future_unit_t* out_future) {
  if (strand == nullptr || out_future == nullptr || IsZeroed(strand)) {
    return WrapStatus(absl::InvalidArgumentError("invalid arguments"));
  }
#if defined(A11_C_API_WITH_RUNTIME)
  InitFuture(out_future, RefSharedHandle<a11::Strand>(strand)->DrainAsync());
  return A11_STATUS_OK_VALUE;
#else
  return WrapStatus(
      absl::UnimplementedError("a11::Strand requires runtime build"));
#endif
}

A11_C_API void a11_strand_close(a11_strand_t* strand, a11_status_t reason) {
  if (strand == nullptr || IsZeroed(strand)) {
    return;
  }
#if defined(A11_C_API_WITH_RUNTIME)
  RefSharedHandle<a11::Strand>(strand)->Close(UnwrapStatus(reason));
#else
  (void)reason;
#endif
}

A11_C_API bool a11_strand_is_closed(const a11_strand_t* strand) {
  if (strand == nullptr || IsZeroed(strand)) {
    return true;
  }
#if defined(A11_C_API_WITH_RUNTIME)
  return RefSharedHandle<a11::Strand>(strand)->IsClosed();
#else
  return true;
#endif
}

A11_C_API void a11_strand_destroy(a11_strand_t* strand) {
#if defined(A11_C_API_WITH_RUNTIME)
  DestroySharedHandle<a11::Strand>(strand, &Counters().runtime_handles);
#else
  (void)strand;
#endif
}

A11_C_API a11_status_t a11_sleep_for(
    int64_t delay_nanos, const a11_cancellation_source_t* cancel_source,
    a11_future_unit_t* out_future) {
  if (out_future == nullptr) {
    return WrapStatus(absl::InvalidArgumentError("out_future is null"));
  }
  const a11::CancellationSource* src =
      (cancel_source != nullptr && !IsZeroed(cancel_source))
          ? Place<a11::CancellationSource>(cancel_source)
          : nullptr;
  InitFuture(out_future,
             SharedTimer::Instance().Sleep(absl::Nanoseconds(delay_nanos), src));
  return A11_STATUS_OK_VALUE;
}

/* --- a11::TaskGroup ------------------------------------------------------ */

A11_C_API a11_status_t a11_task_group_init(int32_t policy,
                                           a11_task_group_t* out_group) {
  if (out_group == nullptr) {
    return WrapStatus(absl::InvalidArgumentError("out_group is null"));
  }
#if defined(A11_C_API_WITH_RUNTIME)
  const a11::TaskGroupPolicy pol =
      policy == A11_TASK_GROUP_FAIL_FAST
          ? a11::TaskGroupPolicy::kFailFast
          : a11::TaskGroupPolicy::kRunToCompletion;
  InitSharedHandle<a11::TaskGroup>(
      out_group, std::make_shared<a11::TaskGroup>(pol),
      &Counters().runtime_handles);
  return A11_STATUS_OK_VALUE;
#else
  (void)policy;
  return WrapStatus(
      absl::UnimplementedError("a11::TaskGroup requires runtime build"));
#endif
}

A11_C_API a11_status_t a11_task_group_spawn(a11_task_group_t* group,
                                            a11_task_fn task, void* user_ctx,
                                            a11_destroy_ctx_fn destroy_ctx,
                                            a11_future_unit_t* out_future) {
  if (group == nullptr || task == nullptr || IsZeroed(group)) {
    if (destroy_ctx != nullptr) {
      destroy_ctx(user_ctx);
    }
    return WrapStatus(absl::InvalidArgumentError("invalid arguments"));
  }
#if defined(A11_C_API_WITH_RUNTIME)
  auto holder = std::make_shared<OwnedContext>(user_ctx, destroy_ctx);
  auto res = RefSharedHandle<a11::TaskGroup>(group)->Spawn(
      [task, holder = std::move(holder)]() mutable -> absl::Status {
        a11_status_t st = task(holder->ctx);
        absl::Status out = UnwrapStatus(st);
        a11_status_destroy(&st);
        return out;
      });
  if (!res.ok()) {
    return WrapStatus(res.status());
  }
  if (out_future != nullptr) {
    InitFuture(out_future, std::move(*res));
  }
  return A11_STATUS_OK_VALUE;
#else
  if (destroy_ctx != nullptr) {
    destroy_ctx(user_ctx);
  }
  (void)out_future;
  return WrapStatus(
      absl::UnimplementedError("a11::TaskGroup requires runtime build"));
#endif
}

A11_C_API a11_status_t a11_task_group_track(a11_task_group_t* group,
                                            const a11_future_unit_t* future) {
  if (group == nullptr || future == nullptr || IsZeroed(group) ||
      IsZeroed(future)) {
    return WrapStatus(absl::InvalidArgumentError("invalid arguments"));
  }
#if defined(A11_C_API_WITH_RUNTIME)
  a11::Task copy = *Place<a11::Future<a11::Unit>>(future);
  return WrapStatus(
      RefSharedHandle<a11::TaskGroup>(group)->Track(std::move(copy)));
#else
  return WrapStatus(
      absl::UnimplementedError("a11::TaskGroup requires runtime build"));
#endif
}

A11_C_API void a11_task_group_seal(a11_task_group_t* group) {
  if (group == nullptr || IsZeroed(group)) {
    return;
  }
#if defined(A11_C_API_WITH_RUNTIME)
  RefSharedHandle<a11::TaskGroup>(group)->Seal();
#endif
}

A11_C_API void a11_task_group_cancel_all(a11_task_group_t* group) {
  if (group == nullptr || IsZeroed(group)) {
    return;
  }
#if defined(A11_C_API_WITH_RUNTIME)
  RefSharedHandle<a11::TaskGroup>(group)->CancelAll();
#endif
}

A11_C_API a11_status_t a11_task_group_drain_async(
    a11_task_group_t* group, a11_future_unit_t* out_future) {
  if (group == nullptr || out_future == nullptr || IsZeroed(group)) {
    return WrapStatus(absl::InvalidArgumentError("invalid arguments"));
  }
#if defined(A11_C_API_WITH_RUNTIME)
  InitFuture(out_future,
             RefSharedHandle<a11::TaskGroup>(group)->DrainAsync());
  return A11_STATUS_OK_VALUE;
#else
  return WrapStatus(
      absl::UnimplementedError("a11::TaskGroup requires runtime build"));
#endif
}

A11_C_API size_t a11_task_group_active_count(const a11_task_group_t* group) {
  if (group == nullptr || IsZeroed(group)) {
    return 0;
  }
#if defined(A11_C_API_WITH_RUNTIME)
  return RefSharedHandle<a11::TaskGroup>(group)->ActiveCount();
#else
  return 0;
#endif
}

A11_C_API void a11_task_group_destroy(a11_task_group_t* group) {
#if defined(A11_C_API_WITH_RUNTIME)
  DestroySharedHandle<a11::TaskGroup>(group, &Counters().runtime_handles);
#else
  (void)group;
#endif
}

/* --- a11::Semaphore ------------------------------------------------------ */

#if defined(A11_C_API_WITH_RUNTIME)
namespace {

struct OwnedSemaphorePermit {
  std::shared_ptr<a11::Semaphore> owner;
  a11::Semaphore::Permit permit;
};

struct SemaphoreAcquireFuture {
  std::shared_ptr<a11::Semaphore> owner;
  a11::Future<a11::Semaphore::SharedPermit> fut;
};

void InitOwnedPermit(a11_semaphore_permit_t* out_permit,
                     std::shared_ptr<a11::Semaphore> owner,
                     a11::Semaphore::Permit permit) {
  ConstructIn<OwnedSemaphorePermit>(
      out_permit, OwnedSemaphorePermit{std::move(owner), std::move(permit)});
  Counters().runtime_handles.fetch_add(1, std::memory_order_relaxed);
}

}  // namespace
#endif

A11_C_API a11_status_t a11_semaphore_init(size_t capacity,
                                          a11_semaphore_t* out_semaphore) {
  if (out_semaphore == nullptr) {
    return WrapStatus(absl::InvalidArgumentError("out_semaphore is null"));
  }
#if defined(A11_C_API_WITH_RUNTIME)
  InitSharedHandle<a11::Semaphore>(
      out_semaphore, std::make_shared<a11::Semaphore>(capacity),
      &Counters().runtime_handles);
  return A11_STATUS_OK_VALUE;
#else
  (void)capacity;
  return WrapStatus(
      absl::UnimplementedError("a11::Semaphore requires runtime build"));
#endif
}

A11_C_API size_t a11_semaphore_capacity(const a11_semaphore_t* semaphore) {
  if (semaphore == nullptr || IsZeroed(semaphore)) {
    return 0;
  }
#if defined(A11_C_API_WITH_RUNTIME)
  return RefSharedHandle<a11::Semaphore>(semaphore)->Capacity();
#else
  return 0;
#endif
}

A11_C_API size_t a11_semaphore_available(const a11_semaphore_t* semaphore) {
  if (semaphore == nullptr || IsZeroed(semaphore)) {
    return 0;
  }
#if defined(A11_C_API_WITH_RUNTIME)
  return RefSharedHandle<a11::Semaphore>(semaphore)->Available();
#else
  return 0;
#endif
}

A11_C_API bool a11_semaphore_try_acquire(a11_semaphore_t* semaphore,
                                         size_t count,
                                         a11_semaphore_permit_t* out_permit) {
  if (semaphore == nullptr || out_permit == nullptr || IsZeroed(semaphore)) {
    return false;
  }
#if defined(A11_C_API_WITH_RUNTIME)
  auto& owner = RefSharedHandle<a11::Semaphore>(semaphore);
  auto permit = owner->TryAcquire(count);
  if (!permit.has_value()) {
    return false;
  }
  InitOwnedPermit(out_permit, owner, std::move(*permit));
  return true;
#else
  (void)count;
  return false;
#endif
}

A11_C_API a11_status_t a11_semaphore_acquire_async(
    a11_semaphore_t* semaphore, size_t count,
    a11_future_semaphore_permit_t* out_future) {
  if (semaphore == nullptr || out_future == nullptr || IsZeroed(semaphore)) {
    return WrapStatus(absl::InvalidArgumentError("invalid arguments"));
  }
#if defined(A11_C_API_WITH_RUNTIME)
  auto owner = RefSharedHandle<a11::Semaphore>(semaphore);
  auto fut = owner->AcquireAsync(count);
  ConstructIn<SemaphoreAcquireFuture>(
      out_future, SemaphoreAcquireFuture{std::move(owner), std::move(fut)});
  Counters().futures.fetch_add(1, std::memory_order_relaxed);
  return A11_STATUS_OK_VALUE;
#else
  (void)count;
  return WrapStatus(
      absl::UnimplementedError("a11::Semaphore requires runtime build"));
#endif
}

A11_C_API void a11_semaphore_destroy(a11_semaphore_t* semaphore) {
#if defined(A11_C_API_WITH_RUNTIME)
  DestroySharedHandle<a11::Semaphore>(semaphore, &Counters().runtime_handles);
#else
  (void)semaphore;
#endif
}

A11_C_API bool a11_semaphore_permit_held(const a11_semaphore_permit_t* permit) {
  if (permit == nullptr || IsZeroed(permit)) {
    return false;
  }
#if defined(A11_C_API_WITH_RUNTIME)
  return Place<OwnedSemaphorePermit>(permit)->permit.held();
#else
  return false;
#endif
}

A11_C_API size_t
a11_semaphore_permit_count(const a11_semaphore_permit_t* permit) {
  if (permit == nullptr || IsZeroed(permit)) {
    return 0;
  }
#if defined(A11_C_API_WITH_RUNTIME)
  return Place<OwnedSemaphorePermit>(permit)->permit.count();
#else
  return 0;
#endif
}

A11_C_API void a11_semaphore_permit_release(a11_semaphore_permit_t* permit) {
  if (permit == nullptr || IsZeroed(permit)) {
    return;
  }
#if defined(A11_C_API_WITH_RUNTIME)
  Place<OwnedSemaphorePermit>(permit)->permit.Release();
#endif
}

A11_C_API void a11_semaphore_permit_destroy(a11_semaphore_permit_t* permit) {
  if (permit == nullptr || IsZeroed(permit)) {
    return;
  }
#if defined(A11_C_API_WITH_RUNTIME)
  DestroyIn<OwnedSemaphorePermit>(permit);
  Counters().runtime_handles.fetch_sub(1, std::memory_order_relaxed);
#endif
}

A11_C_API bool a11_future_semaphore_permit_valid(
    const a11_future_semaphore_permit_t* future) {
  if (future == nullptr || IsZeroed(future)) {
    return false;
  }
#if defined(A11_C_API_WITH_RUNTIME)
  return Place<SemaphoreAcquireFuture>(future)->fut.valid();
#else
  return false;
#endif
}

A11_C_API bool a11_future_semaphore_permit_is_ready(
    const a11_future_semaphore_permit_t* future) {
  if (future == nullptr || IsZeroed(future)) {
    return false;
  }
#if defined(A11_C_API_WITH_RUNTIME)
  return Place<SemaphoreAcquireFuture>(future)->fut.IsReady();
#else
  return false;
#endif
}

A11_C_API bool a11_future_semaphore_permit_try_take(
    a11_future_semaphore_permit_t* future, a11_status_t* out_status,
    a11_semaphore_permit_t* out_permit) {
  if (future == nullptr || out_status == nullptr || out_permit == nullptr ||
      IsZeroed(future)) {
    return false;
  }
#if defined(A11_C_API_WITH_RUNTIME)
  auto* box = Place<SemaphoreAcquireFuture>(future);
  const auto* ready = box->fut.TryGetReady();
  if (ready == nullptr) {
    return false;
  }
  if (!ready->ok()) {
    *out_status = WrapStatus(ready->status());
    return true;
  }
  InitOwnedPermit(out_permit, box->owner, ready->value().Take());
  *out_status = A11_STATUS_OK_VALUE;
  return true;
#else
  return false;
#endif
}

A11_C_API a11_status_t a11_future_semaphore_permit_await(
    a11_future_semaphore_permit_t* future, a11_time_t deadline,
    a11_semaphore_permit_t* out_permit) {
  if (future == nullptr || out_permit == nullptr || IsZeroed(future)) {
    return WrapStatus(absl::InvalidArgumentError("invalid arguments"));
  }
#if defined(A11_C_API_WITH_RUNTIME)
  auto* box = Place<SemaphoreAcquireFuture>(future);
  auto res = box->fut.Await(ToAbslTime(deadline));
  if (!res.ok()) {
    return WrapStatus(res.status());
  }
  InitOwnedPermit(out_permit, box->owner, res->Take());
  return A11_STATUS_OK_VALUE;
#else
  (void)deadline;
  return WrapStatus(
      absl::UnimplementedError("a11::Semaphore requires runtime build"));
#endif
}

A11_C_API void a11_future_semaphore_permit_on_ready(
    const a11_future_semaphore_permit_t* future,
    a11_future_semaphore_permit_cb cb, void* user_ctx) {
  if (cb == nullptr) {
    return;
  }
  if (future == nullptr || IsZeroed(future)) {
    cb(user_ctx, WrapStatus(absl::InvalidArgumentError("future is empty")),
       nullptr);
    return;
  }
#if defined(A11_C_API_WITH_RUNTIME)
  const auto* box = Place<SemaphoreAcquireFuture>(future);
  auto owner = box->owner;
  box->fut.OnReady([cb, user_ctx, owner = std::move(owner)](
                       const absl::StatusOr<a11::Semaphore::SharedPermit>&
                           res) mutable {
    if (!res.ok()) {
      cb(user_ctx, WrapStatus(res.status()), nullptr);
      return;
    }
    a11_semaphore_permit_t raw{};
    InitOwnedPermit(&raw, owner, res.value().Take());
    cb(user_ctx, A11_STATUS_OK_VALUE, &raw);
  });
#else
  cb(user_ctx,
     WrapStatus(
         absl::UnimplementedError("a11::Semaphore requires runtime build")),
     nullptr);
#endif
}

A11_C_API a11_status_t a11_future_semaphore_permit_cancel(
    const a11_future_semaphore_permit_t* future) {
  if (future == nullptr || IsZeroed(future)) {
    return WrapStatus(absl::InvalidArgumentError("future is empty"));
  }
#if defined(A11_C_API_WITH_RUNTIME)
  return WrapStatus(Place<SemaphoreAcquireFuture>(future)->fut.Cancel());
#else
  return WrapStatus(
      absl::UnimplementedError("a11::Semaphore requires runtime build"));
#endif
}

A11_C_API void a11_future_semaphore_permit_destroy(
    a11_future_semaphore_permit_t* future) {
  if (future == nullptr || IsZeroed(future)) {
    return;
  }
#if defined(A11_C_API_WITH_RUNTIME)
  DestroyIn<SemaphoreAcquireFuture>(future);
  Counters().futures.fetch_sub(1, std::memory_order_relaxed);
#endif
}

/* --- a11::Notification --------------------------------------------------- */

A11_C_API a11_status_t a11_notification_init(
    a11_notification_t* out_notification) {
  if (out_notification == nullptr) {
    return WrapStatus(absl::InvalidArgumentError("out_notification is null"));
  }
#if defined(A11_C_API_WITH_RUNTIME)
  InitSharedHandle<a11::Notification>(
      out_notification, std::make_shared<a11::Notification>(),
      &Counters().runtime_handles);
  return A11_STATUS_OK_VALUE;
#else
  return WrapStatus(
      absl::UnimplementedError("a11::Notification requires runtime build"));
#endif
}

A11_C_API bool a11_notification_notify(a11_notification_t* notification) {
  if (notification == nullptr || IsZeroed(notification)) {
    return false;
  }
#if defined(A11_C_API_WITH_RUNTIME)
  return RefSharedHandle<a11::Notification>(notification)->Notify();
#else
  return false;
#endif
}

A11_C_API bool a11_notification_has_been_notified(
    const a11_notification_t* notification) {
  if (notification == nullptr || IsZeroed(notification)) {
    return false;
  }
#if defined(A11_C_API_WITH_RUNTIME)
  return RefSharedHandle<a11::Notification>(notification)->HasBeenNotified();
#else
  return false;
#endif
}

A11_C_API a11_status_t a11_notification_wait(
    a11_notification_t* notification, a11_time_t deadline,
    const a11_cancellation_source_t* cancel_source,
    a11_future_unit_t* out_future) {
  if (notification == nullptr || out_future == nullptr ||
      IsZeroed(notification)) {
    return WrapStatus(absl::InvalidArgumentError("invalid arguments"));
  }
#if defined(A11_C_API_WITH_RUNTIME)
  auto notif = RefSharedHandle<a11::Notification>(notification);
  if (notif->HasBeenNotified()) {
    InitFuture(out_future, a11::CompletedFuture<a11::Unit>(a11::Unit{}));
    return A11_STATUS_OK_VALUE;
  }
  a11::CancellationToken token;
  if (cancel_source != nullptr && !IsZeroed(cancel_source)) {
    token = Place<a11::CancellationSource>(cancel_source)->Token();
  }
  const absl::Time abs_deadline = ToAbslTime(deadline);
  auto fut = a11::SubmitTask(
      [notif = std::move(notif), abs_deadline,
       token = std::move(token)]() -> absl::Status {
        return notif->Wait(abs_deadline, token);
      });
  InitFuture(out_future, std::move(fut));
  return A11_STATUS_OK_VALUE;
#else
  (void)deadline;
  (void)cancel_source;
  return WrapStatus(
      absl::UnimplementedError("a11::Notification requires runtime build"));
#endif
}

A11_C_API void a11_notification_destroy(a11_notification_t* notification) {
#if defined(A11_C_API_WITH_RUNTIME)
  DestroySharedHandle<a11::Notification>(notification,
                                         &Counters().runtime_handles);
#else
  (void)notification;
#endif
}

}  // extern "C"
