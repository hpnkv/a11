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

#ifndef A11_C_API_CONCURRENCY_H_
#define A11_C_API_CONCURRENCY_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "a11/c_api/core.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Inline value holding a11::CancellationSource directly. */
typedef struct a11_cancellation_source {
  A11_ALIGNAS(8) uint8_t _opaque[16];
} a11_cancellation_source_t;

/* Inline value holding a11::Future<a11::Unit> directly. */
typedef struct a11_future_unit {
  A11_ALIGNAS(8) uint8_t _opaque[32];
} a11_future_unit_t;

/* Inline value holding a11::Future<absl::Status> directly. */
typedef struct a11_future_status {
  A11_ALIGNAS(8) uint8_t _opaque[32];
} a11_future_status_t;

/* Inline value holding a11::Future<int64_t> directly. */
typedef struct a11_future_int64 {
  A11_ALIGNAS(8) uint8_t _opaque[32];
} a11_future_int64_t;

/* Inline value holding a11::SharedPromise<a11::Unit> directly. */
typedef struct a11_promise_unit {
  A11_ALIGNAS(8) uint8_t _opaque[16];
} a11_promise_unit_t;

/* Inline 16-byte shared_ptr handle holding a11::BlockingPool. */
typedef struct a11_blocking_pool {
  uintptr_t _opaque[2];
} a11_blocking_pool_t;

/* Inline 16-byte shared_ptr handle holding a11::Strand. */
typedef struct a11_strand {
  uintptr_t _opaque[2];
} a11_strand_t;

/* Inline 16-byte shared_ptr handle holding a11::TaskGroup. */
typedef struct a11_task_group {
  uintptr_t _opaque[2];
} a11_task_group_t;

typedef enum a11_task_group_policy {
  A11_TASK_GROUP_RUN_TO_COMPLETION = 0,
  A11_TASK_GROUP_FAIL_FAST = 1,
} a11_task_group_policy_t;

/* Inline 16-byte shared_ptr handle holding a11::Semaphore. */
typedef struct a11_semaphore {
  uintptr_t _opaque[2];
} a11_semaphore_t;

/* Inline value holding a retained Semaphore permit (owner + SharedPermit). */
typedef struct a11_semaphore_permit {
  A11_ALIGNAS(8) uint8_t _opaque[32];
} a11_semaphore_permit_t;

/* Inline value holding an async Semaphore acquire future + owner reference. */
typedef struct a11_future_semaphore_permit {
  A11_ALIGNAS(8) uint8_t _opaque[64];
} a11_future_semaphore_permit_t;

/* Inline 16-byte shared_ptr handle holding a11::Notification. */
typedef struct a11_notification {
  uintptr_t _opaque[2];
} a11_notification_t;

/* Completion callbacks receive owned a11_status_t values (destroy if !ok). */
typedef void (*a11_future_unit_cb)(void* A11_NULLABLE user_ctx,
                                   a11_status_t status);
typedef void (*a11_future_status_cb)(void* A11_NULLABLE user_ctx,
                                     a11_status_t outer_status,
                                     a11_status_t inner_status);
typedef void (*a11_future_int64_cb)(void* A11_NULLABLE user_ctx,
                                    a11_status_t status, int64_t value);
typedef void (*a11_future_semaphore_permit_cb)(
    void* A11_NULLABLE user_ctx, a11_status_t status,
    a11_semaphore_permit_t* A11_NULLABLE permit);

/* Execution callbacks for Schedule, SubmitTask, BlockingPool, and Strand. */
typedef void (*a11_work_fn)(void* A11_NULLABLE user_ctx);
typedef a11_status_t (*a11_task_fn)(void* A11_NULLABLE user_ctx);
typedef void (*a11_destroy_ctx_fn)(void* A11_NULLABLE user_ctx);

/* --- a11::CancellationSource --------------------------------------------- */

A11_C_API a11_status_t a11_cancellation_source_init(
    a11_cancellation_source_t* A11_NONNULL out_source);
A11_C_API a11_status_t a11_cancellation_source_init_linked(
    const a11_cancellation_source_t* A11_NONNULL parent,
    a11_cancellation_source_t* A11_NONNULL out_source);
A11_C_API void a11_cancellation_source_request_cancel(
    a11_cancellation_source_t* A11_NULLABLE source, int32_t status_code,
    a11_string_view_t reason);
A11_C_API bool a11_cancellation_source_is_cancelled(
    const a11_cancellation_source_t* A11_NULLABLE source);
A11_C_API void a11_cancellation_source_destroy(
    a11_cancellation_source_t* A11_NULLABLE source);

/* --- a11::Future<a11::Unit> ---------------------------------------------- */

A11_C_API bool a11_future_unit_valid(
    const a11_future_unit_t* A11_NULLABLE future);
A11_C_API bool a11_future_unit_is_ready(
    const a11_future_unit_t* A11_NULLABLE future);
A11_C_API bool a11_future_unit_try_get(
    const a11_future_unit_t* A11_NONNULL future,
    a11_status_t* A11_NONNULL out_status);
A11_C_API a11_status_t a11_future_unit_await(
    const a11_future_unit_t* A11_NONNULL future, a11_time_t deadline);
A11_C_API void a11_future_unit_on_ready(
    const a11_future_unit_t* A11_NONNULL future,
    a11_future_unit_cb A11_NONNULL cb, void* A11_NULLABLE user_ctx);
A11_C_API a11_status_t
a11_future_unit_cancel(const a11_future_unit_t* A11_NONNULL future);
A11_C_API void a11_future_unit_destroy(a11_future_unit_t* A11_NULLABLE future);

/* --- a11::Future<absl::Status> ------------------------------------------- */

A11_C_API bool a11_future_status_valid(
    const a11_future_status_t* A11_NULLABLE future);
A11_C_API bool a11_future_status_is_ready(
    const a11_future_status_t* A11_NULLABLE future);
A11_C_API bool a11_future_status_try_get(
    const a11_future_status_t* A11_NONNULL future,
    a11_status_t* A11_NONNULL out_outer_status,
    a11_status_t* A11_NONNULL out_inner_status);
A11_C_API a11_status_t a11_future_status_await(
    const a11_future_status_t* A11_NONNULL future, a11_time_t deadline,
    a11_status_t* A11_NONNULL out_inner_status);
A11_C_API void a11_future_status_on_ready(
    const a11_future_status_t* A11_NONNULL future,
    a11_future_status_cb A11_NONNULL cb, void* A11_NULLABLE user_ctx);
A11_C_API a11_status_t
a11_future_status_cancel(const a11_future_status_t* A11_NONNULL future);
A11_C_API void a11_future_status_destroy(
    a11_future_status_t* A11_NULLABLE future);

/* --- a11::Future<int64_t> ------------------------------------------------ */

A11_C_API bool a11_future_int64_valid(
    const a11_future_int64_t* A11_NULLABLE future);
A11_C_API bool a11_future_int64_is_ready(
    const a11_future_int64_t* A11_NULLABLE future);
A11_C_API bool a11_future_int64_try_get(
    const a11_future_int64_t* A11_NONNULL future,
    a11_status_t* A11_NONNULL out_status, int64_t* A11_NONNULL out_value);
A11_C_API a11_status_t a11_future_int64_await(
    const a11_future_int64_t* A11_NONNULL future, a11_time_t deadline,
    int64_t* A11_NONNULL out_value);
A11_C_API void a11_future_int64_on_ready(
    const a11_future_int64_t* A11_NONNULL future,
    a11_future_int64_cb A11_NONNULL cb, void* A11_NULLABLE user_ctx);
A11_C_API a11_status_t
a11_future_int64_cancel(const a11_future_int64_t* A11_NONNULL future);
A11_C_API void a11_future_int64_destroy(
    a11_future_int64_t* A11_NULLABLE future);

/* --- a11::SharedPromise<a11::Unit> --------------------------------------- */

A11_C_API a11_status_t
a11_promise_unit_init(a11_promise_unit_t* A11_NONNULL out_promise);
A11_C_API a11_status_t a11_promise_unit_get_future(
    const a11_promise_unit_t* A11_NONNULL promise,
    a11_future_unit_t* A11_NONNULL out_future);
A11_C_API a11_status_t
a11_promise_unit_set_ok(a11_promise_unit_t* A11_NONNULL promise);
A11_C_API a11_status_t a11_promise_unit_set_status(
    a11_promise_unit_t* A11_NONNULL promise, a11_status_t status);
A11_C_API void a11_promise_unit_destroy(
    a11_promise_unit_t* A11_NULLABLE promise);

/* --- Fiber pool, BlockingPool, Strand, and sleep ------------------------- */

/* Returns true when the calling thread is executing inside an A11 fiber. */
A11_C_API bool a11_on_fiber(void);

/* Schedules fire-and-forget work on A11's cooperative fiber pool. */
A11_C_API a11_status_t a11_schedule(
    a11_work_fn A11_NONNULL work, void* A11_NULLABLE user_ctx,
    a11_destroy_ctx_fn A11_NULLABLE destroy_ctx);

/* Submits status-returning work to A11's cooperative fiber pool. */
A11_C_API a11_status_t a11_submit_task(
    a11_task_fn A11_NONNULL task, void* A11_NULLABLE user_ctx,
    a11_destroy_ctx_fn A11_NULLABLE destroy_ctx,
    a11_future_unit_t* A11_NONNULL out_future);

/* Fixed OS worker pool (a11::BlockingPool) separate from the fiber pool. */
A11_C_API a11_status_t a11_blocking_pool_init(
    size_t workers, size_t queue_capacity,
    a11_blocking_pool_t* A11_NONNULL out_pool);
A11_C_API a11_status_t a11_blocking_pool_try_post(
    a11_blocking_pool_t* A11_NONNULL pool, a11_work_fn A11_NONNULL work,
    void* A11_NULLABLE user_ctx, a11_destroy_ctx_fn A11_NULLABLE destroy_ctx);
A11_C_API a11_status_t a11_blocking_pool_execute(
    a11_blocking_pool_t* A11_NONNULL pool, a11_task_fn A11_NONNULL task,
    void* A11_NULLABLE user_ctx);
A11_C_API void a11_blocking_pool_wait_idle(
    a11_blocking_pool_t* A11_NULLABLE pool);
A11_C_API size_t
a11_blocking_pool_concurrency(const a11_blocking_pool_t* A11_NULLABLE pool);
A11_C_API bool
a11_blocking_pool_is_worker(const a11_blocking_pool_t* A11_NULLABLE pool);
A11_C_API void a11_blocking_pool_destroy(
    a11_blocking_pool_t* A11_NULLABLE pool);

/* Stackless FIFO serializer (a11::Strand) dispatched on A11's fiber pool. */
A11_C_API a11_status_t a11_strand_init(size_t max_batch_per_turn,
                                       a11_strand_t* A11_NONNULL out_strand);
A11_C_API a11_status_t a11_strand_post_task(
    a11_strand_t* A11_NONNULL strand, a11_task_fn A11_NONNULL task,
    void* A11_NULLABLE user_ctx, a11_destroy_ctx_fn A11_NULLABLE destroy_ctx,
    a11_future_unit_t* A11_NONNULL out_future);
A11_C_API a11_status_t a11_strand_drain_async(
    a11_strand_t* A11_NONNULL strand,
    a11_future_unit_t* A11_NONNULL out_future);
A11_C_API void a11_strand_close(a11_strand_t* A11_NULLABLE strand,
                                a11_status_t reason);
A11_C_API bool a11_strand_is_closed(const a11_strand_t* A11_NULLABLE strand);
A11_C_API void a11_strand_destroy(a11_strand_t* A11_NULLABLE strand);

/* Timer-backed cancelable sleep returning a11::Future<a11::Unit>. */
A11_C_API a11_status_t a11_sleep_for(
    int64_t delay_nanos,
    const a11_cancellation_source_t* A11_NULLABLE cancel_source,
    a11_future_unit_t* A11_NONNULL out_future);

/* --- a11::TaskGroup ------------------------------------------------------ */

A11_C_API a11_status_t a11_task_group_init(
    int32_t policy, a11_task_group_t* A11_NONNULL out_group);
A11_C_API a11_status_t a11_task_group_spawn(
    a11_task_group_t* A11_NONNULL group, a11_task_fn A11_NONNULL task,
    void* A11_NULLABLE user_ctx, a11_destroy_ctx_fn A11_NULLABLE destroy_ctx,
    a11_future_unit_t* A11_NULLABLE out_future);
A11_C_API a11_status_t a11_task_group_track(
    a11_task_group_t* A11_NONNULL group,
    const a11_future_unit_t* A11_NONNULL future);
A11_C_API void a11_task_group_seal(a11_task_group_t* A11_NULLABLE group);
A11_C_API void a11_task_group_cancel_all(a11_task_group_t* A11_NULLABLE group);
A11_C_API a11_status_t a11_task_group_drain_async(
    a11_task_group_t* A11_NONNULL group,
    a11_future_unit_t* A11_NONNULL out_future);
A11_C_API size_t
a11_task_group_active_count(const a11_task_group_t* A11_NULLABLE group);
A11_C_API void a11_task_group_destroy(a11_task_group_t* A11_NULLABLE group);

/* --- a11::Semaphore ------------------------------------------------------ */

A11_C_API a11_status_t a11_semaphore_init(
    size_t capacity, a11_semaphore_t* A11_NONNULL out_semaphore);
A11_C_API size_t
a11_semaphore_capacity(const a11_semaphore_t* A11_NULLABLE semaphore);
A11_C_API size_t
a11_semaphore_available(const a11_semaphore_t* A11_NULLABLE semaphore);
A11_C_API bool a11_semaphore_try_acquire(
    a11_semaphore_t* A11_NONNULL semaphore, size_t count,
    a11_semaphore_permit_t* A11_NONNULL out_permit);
A11_C_API a11_status_t a11_semaphore_acquire_async(
    a11_semaphore_t* A11_NONNULL semaphore, size_t count,
    a11_future_semaphore_permit_t* A11_NONNULL out_future);
A11_C_API void a11_semaphore_destroy(a11_semaphore_t* A11_NULLABLE semaphore);

A11_C_API bool a11_semaphore_permit_held(
    const a11_semaphore_permit_t* A11_NULLABLE permit);
A11_C_API size_t a11_semaphore_permit_count(
    const a11_semaphore_permit_t* A11_NULLABLE permit);
A11_C_API void a11_semaphore_permit_release(
    a11_semaphore_permit_t* A11_NULLABLE permit);
A11_C_API void a11_semaphore_permit_destroy(
    a11_semaphore_permit_t* A11_NULLABLE permit);

A11_C_API bool a11_future_semaphore_permit_valid(
    const a11_future_semaphore_permit_t* A11_NULLABLE future);
A11_C_API bool a11_future_semaphore_permit_is_ready(
    const a11_future_semaphore_permit_t* A11_NULLABLE future);
A11_C_API bool a11_future_semaphore_permit_try_take(
    a11_future_semaphore_permit_t* A11_NONNULL future,
    a11_status_t* A11_NONNULL out_status,
    a11_semaphore_permit_t* A11_NONNULL out_permit);
A11_C_API a11_status_t a11_future_semaphore_permit_await(
    a11_future_semaphore_permit_t* A11_NONNULL future, a11_time_t deadline,
    a11_semaphore_permit_t* A11_NONNULL out_permit);
A11_C_API void a11_future_semaphore_permit_on_ready(
    const a11_future_semaphore_permit_t* A11_NONNULL future,
    a11_future_semaphore_permit_cb A11_NONNULL cb, void* A11_NULLABLE user_ctx);
A11_C_API a11_status_t a11_future_semaphore_permit_cancel(
    const a11_future_semaphore_permit_t* A11_NONNULL future);
A11_C_API void a11_future_semaphore_permit_destroy(
    a11_future_semaphore_permit_t* A11_NULLABLE future);

/* --- a11::Notification --------------------------------------------------- */

A11_C_API a11_status_t a11_notification_init(
    a11_notification_t* A11_NONNULL out_notification);
A11_C_API bool a11_notification_notify(
    a11_notification_t* A11_NULLABLE notification);
A11_C_API bool a11_notification_has_been_notified(
    const a11_notification_t* A11_NULLABLE notification);
A11_C_API a11_status_t a11_notification_wait(
    a11_notification_t* A11_NONNULL notification, a11_time_t deadline,
    const a11_cancellation_source_t* A11_NULLABLE cancel_source,
    a11_future_unit_t* A11_NONNULL out_future);
A11_C_API void a11_notification_destroy(
    a11_notification_t* A11_NULLABLE notification);

#ifdef __cplusplus
}  // extern "C"
#endif

#endif  // A11_C_API_CONCURRENCY_H_
