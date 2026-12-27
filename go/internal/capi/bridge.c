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

#include "bridge.h"

#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

typedef struct a11_go_event_queue {
  pthread_mutex_t mu;
  pthread_cond_t cv;
  a11_go_event_t* ring;
  size_t cap;
  size_t head;
  size_t count;
  bool wake_requested;
} a11_go_event_queue_t;

static pthread_once_t g_queue_once = PTHREAD_ONCE_INIT;
static a11_go_event_queue_t g_queue;

static void queue_init_once(void) {
  pthread_mutex_init(&g_queue.mu, NULL);
  pthread_cond_init(&g_queue.cv, NULL);
  g_queue.cap = 256;
  g_queue.ring = (a11_go_event_t*)calloc(g_queue.cap, sizeof(a11_go_event_t));
  g_queue.head = 0;
  g_queue.count = 0;
  g_queue.wake_requested = false;
}

void a11_go_queue_init(void) { pthread_once(&g_queue_once, queue_init_once); }

static void queue_push(const a11_go_event_t* ev) {
  a11_go_queue_init();
  pthread_mutex_lock(&g_queue.mu);
  if (g_queue.count == g_queue.cap) {
    size_t new_cap = g_queue.cap * 2;
    a11_go_event_t* next =
        (a11_go_event_t*)calloc(new_cap, sizeof(a11_go_event_t));
    if (next != NULL) {
      for (size_t i = 0; i < g_queue.count; ++i) {
        next[i] = g_queue.ring[(g_queue.head + i) % g_queue.cap];
      }
      free(g_queue.ring);
      g_queue.ring = next;
      g_queue.cap = new_cap;
      g_queue.head = 0;
    }
  }
  if (g_queue.count < g_queue.cap) {
    bool was_empty = (g_queue.count == 0);
    size_t tail = (g_queue.head + g_queue.count) % g_queue.cap;
    g_queue.ring[tail] = *ev;
    g_queue.count++;
    if (was_empty) {
      pthread_cond_signal(&g_queue.cv);
    }
  }
  pthread_mutex_unlock(&g_queue.mu);
}

void a11_go_queue_wake(void) {
  a11_go_queue_init();
  pthread_mutex_lock(&g_queue.mu);
  g_queue.wake_requested = true;
  pthread_cond_broadcast(&g_queue.cv);
  pthread_mutex_unlock(&g_queue.mu);
}

size_t a11_go_drain_events(a11_go_event_t* out_events, size_t cap,
                           int64_t timeout_ms) {
  a11_go_queue_init();
  if (out_events == NULL || cap == 0) {
    return 0;
  }
  pthread_mutex_lock(&g_queue.mu);
  if (g_queue.count == 0 && !g_queue.wake_requested && timeout_ms != 0) {
    if (timeout_ms < 0) {
      while (g_queue.count == 0 && !g_queue.wake_requested) {
        pthread_cond_wait(&g_queue.cv, &g_queue.mu);
      }
    } else {
      struct timespec ts;
      clock_gettime(CLOCK_REALTIME, &ts);
      int64_t add_ns = timeout_ms * 1000000LL;
      ts.tv_sec += add_ns / 1000000000LL;
      ts.tv_nsec += add_ns % 1000000000LL;
      if (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec += 1;
        ts.tv_nsec -= 1000000000L;
      }
      while (g_queue.count == 0 && !g_queue.wake_requested) {
        int rc = pthread_cond_timedwait(&g_queue.cv, &g_queue.mu, &ts);
        if (rc == ETIMEDOUT) {
          break;
        }
      }
    }
  }
  g_queue.wake_requested = false;
  size_t n = 0;
  while (n < cap && g_queue.count > 0) {
    out_events[n++] = g_queue.ring[g_queue.head];
    g_queue.head = (g_queue.head + 1) % g_queue.cap;
    g_queue.count--;
  }
  pthread_mutex_unlock(&g_queue.mu);
  return n;
}

/* --- Native callbacks (always execute in C, never enter Go) -------------- */

static void push_future_ready(void* user_ctx) {
  a11_go_event_t ev;
  memset(&ev, 0, sizeof(ev));
  ev.kind = A11_GO_EV_FUTURE_READY;
  ev.token = (uint64_t)(uintptr_t)user_ctx;
  queue_push(&ev);
}

static void on_future_unit_ready(void* user_ctx, a11_status_t status) {
  a11_status_destroy(&status);
  push_future_ready(user_ctx);
}

static void on_future_status_ready(void* user_ctx, a11_status_t outer_status,
                                   a11_status_t inner_status) {
  a11_status_destroy(&outer_status);
  a11_status_destroy(&inner_status);
  push_future_ready(user_ctx);
}

static void on_future_int64_ready(void* user_ctx, a11_status_t status,
                                  int64_t value) {
  (void)value;
  a11_status_destroy(&status);
  push_future_ready(user_ctx);
}

static void on_future_opt_chunk_ready(void* user_ctx, a11_status_t status,
                                      bool has_value, a11_chunk_t* value) {
  a11_status_destroy(&status);
  if (has_value && value != NULL) {
    a11_chunk_destroy(value);
  }
  push_future_ready(user_ctx);
}

static void on_future_opt_wire_msg_ready(void* user_ctx, a11_status_t status,
                                         bool has_value,
                                         a11_wire_message_t* value) {
  a11_status_destroy(&status);
  if (has_value && value != NULL) {
    a11_wire_message_destroy(value);
  }
  push_future_ready(user_ctx);
}

static void on_future_http2_client_ready(void* user_ctx, a11_status_t status,
                                         a11_http2_client_t* client) {
  a11_status_destroy(&status);
  if (client != NULL) {
    a11_http2_client_destroy(client);
  }
  push_future_ready(user_ctx);
}

static void on_future_sem_permit_ready(void* user_ctx, a11_status_t status,
                                       a11_semaphore_permit_t* permit) {
  a11_go_event_t ev;
  memset(&ev, 0, sizeof(ev));
  ev.kind = A11_GO_EV_SEM_PERMIT_READY;
  ev.token = (uint64_t)(uintptr_t)user_ctx;
  ev.status = status;
  if (a11_status_is_ok(status) && permit != NULL) {
    a11_semaphore_permit_t* heap_permit =
        (a11_semaphore_permit_t*)calloc(1, sizeof(a11_semaphore_permit_t));
    if (heap_permit != NULL) {
      memcpy(heap_permit, permit, sizeof(a11_semaphore_permit_t));
      ev.permit = heap_permit;
    } else {
      a11_semaphore_permit_destroy(permit);
      a11_string_view_t msg = {"out of memory", 13};
      ev.status = a11_status_make(A11_STATUS_RESOURCE_EXHAUSTED, msg);
    }
  } else if (permit != NULL) {
    a11_semaphore_permit_destroy(permit);
  }
  queue_push(&ev);
}

static void on_action_handler(void* user_ctx, a11_action_t* action,
                              a11_promise_unit_t* promise) {
  a11_go_event_t ev;
  memset(&ev, 0, sizeof(ev));
  ev.kind = A11_GO_EV_ACTION_INVOKE;
  ev.token = (uint64_t)(uintptr_t)user_ctx;
  memcpy(&ev.action_val, action, sizeof(a11_action_t));
  memcpy(&ev.promise_val, promise, sizeof(a11_promise_unit_t));
  queue_push(&ev);
}

static void on_handler_destroy(void* user_ctx) {
  a11_go_event_t ev;
  memset(&ev, 0, sizeof(ev));
  ev.kind = A11_GO_EV_HANDLER_DESTROY;
  ev.token = (uint64_t)(uintptr_t)user_ctx;
  queue_push(&ev);
}

static a11_status_t dispatch_go_task_sync(void* user_ctx, uint32_t kind) {
  a11_promise_unit_t* heap_prom =
      (a11_promise_unit_t*)calloc(1, sizeof(a11_promise_unit_t));
  if (heap_prom == NULL) {
    a11_string_view_t msg = {"out of memory", 13};
    return a11_status_make(A11_STATUS_RESOURCE_EXHAUSTED, msg);
  }
  a11_status_t st = a11_promise_unit_init(heap_prom);
  if (!a11_status_is_ok(st)) {
    free(heap_prom);
    return st;
  }
  a11_future_unit_t fut;
  memset(&fut, 0, sizeof(fut));
  st = a11_promise_unit_get_future(heap_prom, &fut);
  if (!a11_status_is_ok(st)) {
    a11_promise_unit_destroy(heap_prom);
    free(heap_prom);
    return st;
  }
  a11_go_event_t ev;
  memset(&ev, 0, sizeof(ev));
  ev.kind = kind;
  ev.token = (uint64_t)(uintptr_t)user_ctx;
  ev.promise = heap_prom;
  queue_push(&ev);

  /* Parks cooperatively on an A11 fiber or OS worker until Go settles. */
  a11_status_t result = a11_future_unit_await(&fut, a11_time_infinite_future());
  a11_future_unit_destroy(&fut);
  return result;
}

static void on_work_cb(void* user_ctx) {
  a11_status_t st = dispatch_go_task_sync(user_ctx, A11_GO_EV_WORK_RUN);
  a11_status_destroy(&st);
}

static a11_status_t on_task_cb(void* user_ctx) {
  return dispatch_go_task_sync(user_ctx, A11_GO_EV_TASK_RUN);
}

static void on_task_destroy_cb(void* user_ctx) {
  a11_go_event_t ev;
  memset(&ev, 0, sizeof(ev));
  ev.kind = A11_GO_EV_TASK_DESTROY;
  ev.token = (uint64_t)(uintptr_t)user_ctx;
  queue_push(&ev);
}

static void on_callback_destroy_cb(void* user_ctx) {
  a11_go_event_t ev;
  memset(&ev, 0, sizeof(ev));
  ev.kind = A11_GO_EV_CALLBACK_DESTROY;
  ev.token = (uint64_t)(uintptr_t)user_ctx;
  queue_push(&ev);
}

static void fail_promise_oom(a11_promise_unit_t* promise) {
  if (promise == NULL) {
    return;
  }
  a11_string_view_t msg = {"out of memory", 13};
  a11_status_t err = a11_status_make(A11_STATUS_RESOURCE_EXHAUSTED, msg);
  a11_status_t r = a11_promise_unit_set_status(promise, err);
  a11_status_destroy(&r);
  a11_status_destroy(&err);
  a11_promise_unit_destroy(promise);
}

static void on_wire_message_cb(void* user_ctx, bool has_message,
                               a11_wire_message_t* message,
                               a11_promise_unit_t* promise) {
  a11_promise_unit_t* heap_prom =
      (a11_promise_unit_t*)calloc(1, sizeof(a11_promise_unit_t));
  a11_wire_message_t* heap_msg = NULL;
  if (has_message && message != NULL) {
    heap_msg = (a11_wire_message_t*)calloc(1, sizeof(a11_wire_message_t));
  }
  if (heap_prom == NULL || (has_message && message != NULL && heap_msg == NULL)) {
    free(heap_prom);
    free(heap_msg);
    if (has_message && message != NULL) {
      a11_wire_message_destroy(message);
    }
    fail_promise_oom(promise);
    return;
  }
  memcpy(heap_prom, promise, sizeof(a11_promise_unit_t));
  if (heap_msg != NULL) {
    memcpy(heap_msg, message, sizeof(a11_wire_message_t));
  }
  a11_go_event_t ev;
  memset(&ev, 0, sizeof(ev));
  ev.kind = A11_GO_EV_WIRE_MESSAGE;
  ev.flags = has_message ? 1u : 0u;
  ev.token = (uint64_t)(uintptr_t)user_ctx;
  ev.message = heap_msg;
  ev.promise = heap_prom;
  queue_push(&ev);
}

static void on_wire_done_cb(void* user_ctx, a11_promise_unit_t* promise) {
  a11_promise_unit_t* heap_prom =
      (a11_promise_unit_t*)calloc(1, sizeof(a11_promise_unit_t));
  if (heap_prom == NULL) {
    fail_promise_oom(promise);
    return;
  }
  memcpy(heap_prom, promise, sizeof(a11_promise_unit_t));
  a11_go_event_t ev;
  memset(&ev, 0, sizeof(ev));
  ev.kind = A11_GO_EV_WIRE_DONE;
  ev.token = (uint64_t)(uintptr_t)user_ctx;
  ev.promise = heap_prom;
  queue_push(&ev);
}

static void on_stream_cb(void* user_ctx, a11_wire_stream_t* stream,
                         a11_promise_unit_t* promise) {
  a11_wire_stream_t* heap_stream =
      (a11_wire_stream_t*)calloc(1, sizeof(a11_wire_stream_t));
  a11_promise_unit_t* heap_prom =
      (a11_promise_unit_t*)calloc(1, sizeof(a11_promise_unit_t));
  if (heap_stream == NULL || heap_prom == NULL) {
    free(heap_stream);
    free(heap_prom);
    a11_wire_stream_destroy(stream);
    fail_promise_oom(promise);
    return;
  }
  memcpy(heap_stream, stream, sizeof(a11_wire_stream_t));
  memcpy(heap_prom, promise, sizeof(a11_promise_unit_t));
  a11_go_event_t ev;
  memset(&ev, 0, sizeof(ev));
  ev.kind = A11_GO_EV_STREAM_ACCEPT;
  ev.token = (uint64_t)(uintptr_t)user_ctx;
  ev.stream = heap_stream;
  ev.promise = heap_prom;
  queue_push(&ev);
}

static void on_session_message_cb(void* user_ctx, a11_session_t* session,
                                  a11_wire_stream_t* stream, bool has_message,
                                  a11_wire_message_t* message,
                                  a11_promise_unit_t* promise) {
  a11_session_t* heap_sess = (a11_session_t*)calloc(1, sizeof(a11_session_t));
  a11_wire_stream_t* heap_stream =
      (a11_wire_stream_t*)calloc(1, sizeof(a11_wire_stream_t));
  a11_promise_unit_t* heap_prom =
      (a11_promise_unit_t*)calloc(1, sizeof(a11_promise_unit_t));
  a11_wire_message_t* heap_msg = NULL;
  if (has_message && message != NULL) {
    heap_msg = (a11_wire_message_t*)calloc(1, sizeof(a11_wire_message_t));
  }
  if (heap_sess == NULL || heap_stream == NULL || heap_prom == NULL ||
      (has_message && message != NULL && heap_msg == NULL)) {
    free(heap_sess);
    free(heap_stream);
    free(heap_prom);
    free(heap_msg);
    a11_session_destroy(session);
    a11_wire_stream_destroy(stream);
    if (has_message && message != NULL) {
      a11_wire_message_destroy(message);
    }
    fail_promise_oom(promise);
    return;
  }
  memcpy(heap_sess, session, sizeof(a11_session_t));
  memcpy(heap_stream, stream, sizeof(a11_wire_stream_t));
  memcpy(heap_prom, promise, sizeof(a11_promise_unit_t));
  if (heap_msg != NULL) {
    memcpy(heap_msg, message, sizeof(a11_wire_message_t));
  }
  a11_go_event_t ev;
  memset(&ev, 0, sizeof(ev));
  ev.kind = A11_GO_EV_SESSION_MESSAGE;
  ev.flags = has_message ? 1u : 0u;
  ev.token = (uint64_t)(uintptr_t)user_ctx;
  ev.session = heap_sess;
  ev.stream = heap_stream;
  ev.message = heap_msg;
  ev.promise = heap_prom;
  queue_push(&ev);
}

static void push_session_stream_event(uint32_t kind, void* user_ctx,
                                      a11_session_t* session,
                                      a11_wire_stream_t* stream,
                                      a11_promise_unit_t* promise) {
  a11_session_t* heap_sess = (a11_session_t*)calloc(1, sizeof(a11_session_t));
  a11_wire_stream_t* heap_stream =
      (a11_wire_stream_t*)calloc(1, sizeof(a11_wire_stream_t));
  a11_promise_unit_t* heap_prom =
      (a11_promise_unit_t*)calloc(1, sizeof(a11_promise_unit_t));
  if (heap_sess == NULL || heap_stream == NULL || heap_prom == NULL) {
    free(heap_sess);
    free(heap_stream);
    free(heap_prom);
    a11_session_destroy(session);
    a11_wire_stream_destroy(stream);
    fail_promise_oom(promise);
    return;
  }
  memcpy(heap_sess, session, sizeof(a11_session_t));
  memcpy(heap_stream, stream, sizeof(a11_wire_stream_t));
  memcpy(heap_prom, promise, sizeof(a11_promise_unit_t));
  a11_go_event_t ev;
  memset(&ev, 0, sizeof(ev));
  ev.kind = kind;
  ev.token = (uint64_t)(uintptr_t)user_ctx;
  ev.session = heap_sess;
  ev.stream = heap_stream;
  ev.promise = heap_prom;
  queue_push(&ev);
}

static void on_session_done_cb(void* user_ctx, a11_session_t* session,
                               a11_wire_stream_t* stream,
                               a11_promise_unit_t* promise) {
  push_session_stream_event(A11_GO_EV_SESSION_DONE, user_ctx, session, stream,
                            promise);
}

static void on_service_connection_cb(void* user_ctx, a11_session_t* session,
                                     a11_wire_stream_t* stream,
                                     a11_promise_unit_t* promise) {
  push_session_stream_event(A11_GO_EV_SERVICE_CONNECTION, user_ctx, session,
                            stream, promise);
}

/* --- Public bridge wrappers ---------------------------------------------- */

static inline a11_string_view_t make_sv(const char* p, size_t n) {
  a11_string_view_t v = {n > 0 ? p : NULL, n};
  return v;
}

static inline a11_bytes_view_t make_bv(const uint8_t* p, size_t n) {
  a11_bytes_view_t v = {n > 0 ? p : NULL, n};
  return v;
}

a11_status_t a11_go_status_make(int32_t code, const char* msg, size_t msg_len) {
  return a11_status_make(code, make_sv(msg, msg_len));
}

a11_status_t a11_go_status_make_with_payload(int32_t code, const char* msg,
                                             size_t msg_len,
                                             const char* type_url,
                                             size_t type_url_len,
                                             const uint8_t* payload,
                                             size_t payload_len) {
  return a11_status_make_with_payload(code, make_sv(msg, msg_len),
                                      make_sv(type_url, type_url_len),
                                      make_bv(payload, payload_len));
}

void a11_go_status_message(const a11_status_t* status, const char** out_data,
                           size_t* out_len) {
  a11_string_view_t sv = a11_status_message(status);
  *out_data = sv.data;
  *out_len = sv.size;
}

void a11_go_finish_promise_ok(a11_promise_unit_t* promise) {
  if (promise == NULL) {
    return;
  }
  a11_status_t r = a11_promise_unit_set_ok(promise);
  a11_status_destroy(&r);
  a11_promise_unit_destroy(promise);
  free(promise);
}

void a11_go_finish_promise_status(a11_promise_unit_t* promise,
                                  a11_status_t status) {
  if (promise == NULL) {
    a11_status_destroy(&status);
    return;
  }
  a11_status_t r = a11_promise_unit_set_status(promise, status);
  a11_status_destroy(&r);
  a11_status_destroy(&status);
  a11_promise_unit_destroy(promise);
  free(promise);
}

void a11_go_finish_promise_ok_val(a11_promise_unit_t promise) {
  a11_status_t r = a11_promise_unit_set_ok(&promise);
  a11_status_destroy(&r);
  a11_promise_unit_destroy(&promise);
}

void a11_go_finish_promise_status_val(a11_promise_unit_t promise,
                                      a11_status_t status) {
  a11_status_t r = a11_promise_unit_set_status(&promise, status);
  a11_status_destroy(&r);
  a11_status_destroy(&status);
  a11_promise_unit_destroy(&promise);
}

void a11_go_arm_future_unit(const a11_future_unit_t* future, uint64_t token) {
  a11_future_unit_on_ready(future, on_future_unit_ready,
                           (void*)(uintptr_t)token);
}

void a11_go_arm_future_status(const a11_future_status_t* future,
                              uint64_t token) {
  a11_future_status_on_ready(future, on_future_status_ready,
                             (void*)(uintptr_t)token);
}

void a11_go_arm_future_int64(const a11_future_int64_t* future, uint64_t token) {
  a11_future_int64_on_ready(future, on_future_int64_ready,
                            (void*)(uintptr_t)token);
}

void a11_go_arm_future_opt_chunk(const a11_future_optional_chunk_t* future,
                                 uint64_t token) {
  a11_future_optional_chunk_on_ready(future, on_future_opt_chunk_ready,
                                     (void*)(uintptr_t)token);
}

void a11_go_arm_future_opt_wire_msg(
    const a11_future_optional_wire_message_t* future, uint64_t token) {
  a11_future_optional_wire_message_on_ready(
      future, on_future_opt_wire_msg_ready, (void*)(uintptr_t)token);
}

void a11_go_arm_future_http2_client(const a11_future_http2_client_t* future,
                                    uint64_t token) {
  a11_future_http2_client_on_ready(future, on_future_http2_client_ready,
                                   (void*)(uintptr_t)token);
}

void a11_go_arm_future_sem_permit(const a11_future_semaphore_permit_t* future,
                                  uint64_t token) {
  a11_future_semaphore_permit_on_ready(future, on_future_sem_permit_ready,
                                       (void*)(uintptr_t)token);
}

a11_status_t a11_go_task_group_spawn(a11_task_group_t* group, uint64_t token,
                                     a11_future_unit_t* out_future) {
  return a11_task_group_spawn(group, on_task_cb, (void*)(uintptr_t)token,
                              on_task_destroy_cb, out_future);
}

void a11_go_cancellation_source_cancel(a11_cancellation_source_t* source,
                                       int32_t code, const char* reason,
                                       size_t reason_len) {
  a11_cancellation_source_request_cancel(source, code,
                                         make_sv(reason, reason_len));
}

a11_status_t a11_go_blocking_pool_try_post(a11_blocking_pool_t* pool,
                                           uint64_t token) {
  return a11_blocking_pool_try_post(pool, on_work_cb, (void*)(uintptr_t)token,
                                    on_task_destroy_cb);
}

a11_status_t a11_go_blocking_pool_execute(a11_blocking_pool_t* pool,
                                          uint64_t token) {
  return a11_blocking_pool_execute(pool, on_task_cb, (void*)(uintptr_t)token);
}

a11_status_t a11_go_strand_post_task(a11_strand_t* strand, uint64_t token,
                                     a11_future_unit_t* out_future) {
  return a11_strand_post_task(strand, on_task_cb, (void*)(uintptr_t)token,
                              on_task_destroy_cb, out_future);
}

a11_status_t a11_go_buffer_init_copy(const uint8_t* data, size_t size,
                                     a11_buffer_t* out_buffer) {
  return a11_buffer_init_copy(make_bv(data, size), out_buffer);
}

a11_status_t a11_go_buffer_builder_append(a11_buffer_builder_t* builder,
                                          const uint8_t* data, size_t size) {
  return a11_buffer_builder_append(builder, make_bv(data, size));
}

a11_status_t a11_go_buffer_builder_append_flat(a11_buffer_builder_t* builder,
                                               const uint8_t* flat_data,
                                               size_t flat_len,
                                               const int32_t* lengths,
                                               size_t count) {
  size_t off = 0;
  for (size_t i = 0; i < count; ++i) {
    int32_t ln = lengths[i];
    if (ln < 0 || (size_t)ln > flat_len - off) {
      return a11_status_make(
          A11_STATUS_INVALID_ARGUMENT,
          make_sv("length out of bounds of flatData", 32));
    }
    if (ln > 0) {
      a11_status_t st = a11_buffer_builder_append(
          builder, make_bv(flat_data + off, (size_t)ln));
      if (!a11_status_is_ok(st)) {
        return st;
      }
      off += (size_t)ln;
    }
  }
  return A11_STATUS_OK_VALUE;
}

a11_status_t a11_go_buffer_builder_commit_slice_copy_to(
    a11_buffer_builder_t* builder, size_t offset, size_t length, uint8_t* dst,
    size_t dst_size) {
  if (length != dst_size) {
    return a11_status_make(A11_STATUS_INVALID_ARGUMENT,
                           make_sv("length must match dst size", 26));
  }
  a11_buffer_t tmp;
  memset(&tmp, 0, sizeof(tmp));
  a11_status_t st = a11_buffer_builder_commit(builder, &tmp);
  if (!a11_status_is_ok(st)) {
    return st;
  }
  st = a11_buffer_copy_to(&tmp, offset, dst, dst_size);
  a11_buffer_destroy(&tmp);
  return st;
}

a11_status_t a11_go_chunk_init(
    const uint8_t* data, size_t data_len, const char* mime, size_t mime_len,
    const char* key_buf, const uint64_t* key_offs, const uint64_t* key_lens,
    const uint8_t* val_buf, const uint64_t* val_offs, const uint64_t* val_lens,
    size_t attr_count, a11_chunk_t* out_chunk) {
  a11_kv_bytes_t stack_kv[32];
  a11_kv_bytes_t* kv = stack_kv;
  if (attr_count > 32) {
    kv = (a11_kv_bytes_t*)calloc(attr_count, sizeof(a11_kv_bytes_t));
    if (kv == NULL) {
      return a11_status_make(A11_STATUS_RESOURCE_EXHAUSTED,
                             make_sv("out of memory", 13));
    }
  }
  for (size_t i = 0; i < attr_count; ++i) {
    kv[i].key = make_sv(key_buf != NULL ? key_buf + key_offs[i] : NULL,
                        (size_t)key_lens[i]);
    kv[i].value = make_bv(val_buf != NULL ? val_buf + val_offs[i] : NULL,
                          (size_t)val_lens[i]);
  }
  a11_status_t st = a11_chunk_init(make_bv(data, data_len),
                                   make_sv(mime, mime_len),
                                   attr_count > 0 ? kv : NULL, attr_count,
                                   out_chunk);
  if (kv != stack_kv) {
    free(kv);
  }
  return st;
}

void a11_go_chunk_data(const a11_chunk_t* chunk, const uint8_t** out_data,
                       size_t* out_len) {
  a11_bytes_view_t bv = a11_chunk_data(chunk);
  *out_data = bv.data;
  *out_len = bv.size;
}

void a11_go_chunk_mimetype(const a11_chunk_t* chunk, const char** out_data,
                           size_t* out_len) {
  a11_string_view_t sv = a11_chunk_mimetype(chunk);
  *out_data = sv.data;
  *out_len = sv.size;
}

a11_status_t a11_go_chunk_from_msgpack(const uint8_t* data, size_t len,
                                       a11_chunk_t* out_chunk) {
  return a11_chunk_from_msgpack(make_bv(data, len), out_chunk);
}

a11_status_t a11_go_wire_message_from_msgpack(const uint8_t* data, size_t len,
                                              a11_wire_message_t* out_msg) {
  return a11_wire_message_from_msgpack(make_bv(data, len), out_msg);
}

a11_status_t a11_go_wire_message_set_header(a11_wire_message_t* msg,
                                            const char* key, size_t key_len,
                                            const uint8_t* val,
                                            size_t val_len) {
  return a11_wire_message_set_header(msg, make_sv(key, key_len),
                                     make_bv(val, val_len));
}

a11_status_t a11_go_wire_message_add_node_fragment(a11_wire_message_t* msg,
                                                   const char* node_id,
                                                   size_t node_id_len,
                                                   const a11_chunk_t* chunk,
                                                   int32_t seq,
                                                   bool continued) {
  return a11_wire_message_add_node_fragment(msg, make_sv(node_id, node_id_len),
                                            chunk, seq, continued);
}

a11_status_t a11_go_sqlite_factory_init(
    const char* db_path, size_t db_path_len,
    a11_sqlite_chunk_store_factory_t* out_factory) {
  return a11_sqlite_chunk_store_factory_init(make_sv(db_path, db_path_len),
                                             out_factory);
}

a11_status_t a11_go_redis_connect_url(const char* url, size_t url_len,
                                      a11_redis_client_t* out_client) {
  return a11_redis_client_connect_url(make_sv(url, url_len), out_client);
}

a11_status_t a11_go_node_map_init_redis(const a11_redis_client_t* client,
                                        const char* prefix, size_t prefix_len,
                                        a11_node_map_t* out_map) {
  return a11_node_map_init_with_redis_client(client, make_sv(prefix, prefix_len),
                                             out_map);
}

a11_status_t a11_go_node_map_get(a11_node_map_t* map, const char* id,
                                 size_t id_len, a11_async_node_t* out_node) {
  return a11_node_map_get(map, make_sv(id, id_len), out_node);
}

a11_status_t a11_go_node_map_get_if_exists(a11_node_map_t* map, const char* id,
                                           size_t id_len, bool* out_found,
                                           a11_async_node_t* out_node) {
  return a11_node_map_get_if_exists(map, make_sv(id, id_len), out_found,
                                    out_node);
}

bool a11_go_node_map_contains(const a11_node_map_t* map, const char* id,
                              size_t id_len) {
  return a11_node_map_contains(map, make_sv(id, id_len));
}

static inline a11_time_t make_short_deadline(int64_t wait_nanos) {
  struct timespec ts;
  clock_gettime(CLOCK_REALTIME, &ts);
  int64_t now_ns = (int64_t)ts.tv_sec * 1000000000LL + (int64_t)ts.tv_nsec;
  return a11_time_from_unix_nanos(now_ns + wait_nanos);
}

static a11_status_t finish_or_keep_unit_future(a11_status_t init_st,
                                               int64_t short_wait_nanos,
                                               a11_future_unit_t* out_future,
                                               bool* out_has_pending) {
  *out_has_pending = false;
  if (!a11_status_is_ok(init_st)) {
    return init_st;
  }
  a11_status_t done_st = A11_STATUS_OK_VALUE;
  if (a11_future_unit_try_get(out_future, &done_st)) {
    a11_future_unit_destroy(out_future);
    return done_st;
  }
  if (short_wait_nanos > 0) {
    a11_status_t wait_st = a11_future_unit_await(
        out_future, make_short_deadline(short_wait_nanos));
    if (a11_status_is_ok(wait_st)) {
      a11_future_unit_destroy(out_future);
      return A11_STATUS_OK_VALUE;
    }
    if (a11_status_code(wait_st) != A11_STATUS_DEADLINE_EXCEEDED) {
      a11_future_unit_destroy(out_future);
      return wait_st;
    }
    a11_status_destroy(&wait_st);
    if (a11_future_unit_try_get(out_future, &done_st)) {
      a11_future_unit_destroy(out_future);
      return done_st;
    }
  }
  *out_has_pending = true;
  return A11_STATUS_OK_VALUE;
}

a11_status_t a11_go_node_put_chunk_try(a11_async_node_t* node,
                                       const a11_chunk_t* chunk,
                                       bool final_chunk,
                                       int64_t short_wait_nanos,
                                       a11_future_unit_t* out_future,
                                       bool* out_has_pending) {
  a11_status_t st =
      a11_async_node_put_chunk(node, chunk, final_chunk, out_future);
  return finish_or_keep_unit_future(st, short_wait_nanos, out_future,
                                    out_has_pending);
}

a11_status_t a11_go_node_put_chunk_move_try(a11_async_node_t* node,
                                            a11_chunk_t* chunk,
                                            bool final_chunk,
                                            int64_t short_wait_nanos,
                                            a11_future_unit_t* out_future,
                                            bool* out_has_pending) {
  a11_status_t st =
      a11_async_node_put_chunk_move(node, chunk, final_chunk, out_future);
  return finish_or_keep_unit_future(st, short_wait_nanos, out_future,
                                    out_has_pending);
}

a11_status_t a11_go_node_put_buffer_try(a11_async_node_t* node,
                                        const a11_buffer_t* buffer,
                                        const char* mime, size_t mime_len,
                                        bool final_chunk,
                                        int64_t short_wait_nanos,
                                        a11_future_unit_t* out_future,
                                        bool* out_has_pending) {
  a11_status_t st = a11_async_node_put_buffer(
      node, buffer, make_sv(mime, mime_len), final_chunk, out_future);
  return finish_or_keep_unit_future(st, short_wait_nanos, out_future,
                                    out_has_pending);
}

a11_status_t a11_go_node_put_bytes_try(a11_async_node_t* node,
                                       const uint8_t* data, size_t data_len,
                                       const char* mime, size_t mime_len,
                                       bool final_chunk,
                                       int64_t short_wait_nanos,
                                       a11_future_unit_t* out_future,
                                       bool* out_has_pending) {
  a11_status_t st = a11_async_node_put_bytes(
      node, make_bv(data, data_len), make_sv(mime, mime_len), final_chunk,
      out_future);
  return finish_or_keep_unit_future(st, short_wait_nanos, out_future,
                                    out_has_pending);
}

a11_status_t a11_go_node_finalize_try(a11_async_node_t* node, bool wait,
                                      bool close_writer,
                                      int64_t short_wait_nanos,
                                      a11_future_unit_t* out_future,
                                      bool* out_has_pending) {
  a11_status_t st =
      a11_async_node_finalize(node, wait, close_writer, out_future);
  return finish_or_keep_unit_future(st, short_wait_nanos, out_future,
                                    out_has_pending);
}

a11_status_t a11_go_node_next_chunk_try(
    a11_async_node_t* node, int64_t timeout_nanos, int64_t short_wait_nanos,
    a11_future_optional_chunk_t* out_future, a11_chunk_t* out_chunk,
    bool* out_has_value, bool* out_has_pending) {
  *out_has_value = false;
  *out_has_pending = false;
  a11_status_t st = a11_async_node_next_chunk(node, timeout_nanos, out_future);
  if (!a11_status_is_ok(st)) {
    return st;
  }
  a11_status_t done_st = A11_STATUS_OK_VALUE;
  if (a11_future_optional_chunk_try_take(out_future, &done_st, out_has_value,
                                         out_chunk)) {
    a11_future_optional_chunk_destroy(out_future);
    return done_st;
  }
  if (short_wait_nanos > 0) {
    a11_status_t wait_st = a11_future_optional_chunk_await(
        out_future, make_short_deadline(short_wait_nanos), out_has_value,
        out_chunk);
    if (a11_status_is_ok(wait_st)) {
      a11_future_optional_chunk_destroy(out_future);
      return A11_STATUS_OK_VALUE;
    }
    if (a11_status_code(wait_st) != A11_STATUS_DEADLINE_EXCEEDED ||
        !a11_future_optional_chunk_valid(out_future)) {
      a11_future_optional_chunk_destroy(out_future);
      return wait_st;
    }
    a11_status_destroy(&wait_st);
    if (a11_future_optional_chunk_try_take(out_future, &done_st, out_has_value,
                                           out_chunk)) {
      a11_future_optional_chunk_destroy(out_future);
      return done_st;
    }
  }
  *out_has_pending = true;
  return A11_STATUS_OK_VALUE;
}

bool a11_go_future_opt_chunk_take_and_destroy(
    a11_future_optional_chunk_t* future, a11_status_t* out_status,
    bool* out_has_value, a11_chunk_t* out_chunk) {
  if (!a11_future_optional_chunk_try_take(future, out_status, out_has_value,
                                          out_chunk)) {
    return false;
  }
  a11_future_optional_chunk_destroy(future);
  return true;
}

a11_status_t a11_go_node_put_buffer(a11_async_node_t* node,
                                    const a11_buffer_t* buffer,
                                    const char* mime, size_t mime_len,
                                    bool final_chunk,
                                    a11_future_unit_t* out_future) {
  return a11_async_node_put_buffer(node, buffer, make_sv(mime, mime_len),
                                   final_chunk, out_future);
}

a11_status_t a11_go_node_put_bytes(a11_async_node_t* node, const uint8_t* data,
                                   size_t data_len, const char* mime,
                                   size_t mime_len, bool final_chunk,
                                   a11_future_unit_t* out_future) {
  return a11_async_node_put_bytes(node, make_bv(data, data_len),
                                  make_sv(mime, mime_len), final_chunk,
                                  out_future);
}

a11_status_t a11_go_node_put_bytes_batch(
    a11_async_node_t* node, const uint8_t* data_buf, const uint64_t* data_offs,
    const uint64_t* data_lens, const char* mime_buf, const uint64_t* mime_offs,
    const uint64_t* mime_lens, const uint8_t* finals, size_t count,
    int64_t short_wait_nanos, size_t* out_submitted, bool* out_has_pending,
    a11_future_unit_t* out_pending_future) {
  *out_submitted = 0;
  *out_has_pending = false;
  if (count == 0) {
    return A11_STATUS_OK_VALUE;
  }
  a11_put_bytes_item_t stack_items[64];
  a11_put_bytes_item_t* items = stack_items;
  if (count > 64) {
    items = (a11_put_bytes_item_t*)calloc(count, sizeof(a11_put_bytes_item_t));
    if (items == NULL) {
      return a11_status_make(A11_STATUS_RESOURCE_EXHAUSTED,
                             make_sv("out of memory", 13));
    }
  }
  for (size_t i = 0; i < count; ++i) {
    items[i].data = make_bv(data_buf != NULL ? data_buf + data_offs[i] : NULL,
                            (size_t)data_lens[i]);
    items[i].mimetype =
        make_sv(mime_buf != NULL ? mime_buf + mime_offs[i] : NULL,
                (size_t)mime_lens[i]);
    items[i].final_chunk = finals[i] != 0;
    memset(items[i].reserved, 0, sizeof(items[i].reserved));
  }
  a11_time_t budget_dl = a11_time_infinite_future();
  bool have_budget_dl = false;
  size_t total_sub = 0;
  a11_status_t out_st = A11_STATUS_OK_VALUE;
  while (total_sub < count) {
    size_t submitted = 0;
    bool has_pending = false;
    a11_status_t st = a11_async_node_put_bytes_batch(
        node, items + total_sub, count - total_sub, &submitted, &has_pending,
        out_pending_future);
    total_sub += submitted;
    if (!a11_status_is_ok(st)) {
      out_st = st;
      break;
    }
    if (!has_pending) {
      if (submitted == 0) {
        break;
      }
      continue;
    }
    if (short_wait_nanos > 0) {
      if (!have_budget_dl) {
        budget_dl = make_short_deadline(short_wait_nanos);
        have_budget_dl = true;
      }
      a11_status_t wait_st =
          a11_future_unit_await(out_pending_future, budget_dl);
      if (a11_status_is_ok(wait_st)) {
        a11_future_unit_destroy(out_pending_future);
        continue;
      }
      if (a11_status_code(wait_st) != A11_STATUS_DEADLINE_EXCEEDED) {
        a11_future_unit_destroy(out_pending_future);
        out_st = wait_st;
        break;
      }
      a11_status_destroy(&wait_st);
      a11_status_t done_st = A11_STATUS_OK_VALUE;
      if (a11_future_unit_try_get(out_pending_future, &done_st)) {
        a11_future_unit_destroy(out_pending_future);
        if (!a11_status_is_ok(done_st)) {
          out_st = done_st;
          break;
        }
        continue;
      }
    }
    *out_has_pending = true;
    break;
  }
  *out_submitted = total_sub;
  if (items != stack_items) {
    free(items);
  }
  return out_st;
}

a11_status_t a11_go_node_try_take_bytes(
    a11_async_node_t* node, size_t max_chunks, uint8_t** out_flat_buf,
    size_t* out_flat_len, uint64_t* out_offs, uint64_t* out_lens,
    size_t* out_count, bool* out_eof) {
  *out_flat_buf = NULL;
  *out_flat_len = 0;
  *out_count = 0;
  *out_eof = false;
  if (max_chunks == 0) {
    return A11_STATUS_OK_VALUE;
  }
  a11_chunk_t stack_chunks[64];
  a11_chunk_t* chunks = stack_chunks;
  if (max_chunks > 64) {
    chunks = (a11_chunk_t*)calloc(max_chunks, sizeof(a11_chunk_t));
    if (chunks == NULL) {
      return a11_status_make(A11_STATUS_RESOURCE_EXHAUSTED,
                             make_sv("out of memory", 13));
    }
  }
  size_t taken = 0;
  bool eof = false;
  a11_status_t st = a11_async_node_try_take_chunks(
      node, chunks, max_chunks, 0, &taken, &eof, NULL, NULL);
  *out_eof = eof;
  if (!a11_status_is_ok(st) || taken == 0) {
    if (taken > 0) {
      a11_chunk_destroy_batch(chunks, taken);
    }
    if (chunks != stack_chunks) {
      free(chunks);
    }
    return st;
  }
  size_t total = 0;
  for (size_t i = 0; i < taken; ++i) {
    a11_bytes_view_t bv = a11_chunk_data(&chunks[i]);
    out_offs[i] = (uint64_t)total;
    out_lens[i] = (uint64_t)bv.size;
    total += bv.size;
  }
  if (total > 0) {
    uint8_t* flat = (uint8_t*)malloc(total);
    if (flat == NULL) {
      a11_chunk_destroy_batch(chunks, taken);
      if (chunks != stack_chunks) {
        free(chunks);
      }
      return a11_status_make(A11_STATUS_RESOURCE_EXHAUSTED,
                             make_sv("out of memory", 13));
    }
    for (size_t i = 0; i < taken; ++i) {
      a11_bytes_view_t bv = a11_chunk_data(&chunks[i]);
      if (bv.size > 0 && bv.data != NULL) {
        memcpy(flat + out_offs[i], bv.data, bv.size);
      }
    }
    *out_flat_buf = flat;
    *out_flat_len = total;
  }
  *out_count = taken;
  a11_chunk_destroy_batch(chunks, taken);
  if (chunks != stack_chunks) {
    free(chunks);
  }
  return A11_STATUS_OK_VALUE;
}

a11_go_put_batch_result_t a11_go_node_put_bytes_batch_flat(
    a11_async_node_t* node, const uint8_t* flat_data, size_t flat_len,
    const int32_t* lengths, size_t count, const char* mime, size_t mime_len,
    bool final_chunk, int64_t short_wait_nanos,
    a11_future_unit_t* out_pending_future) {
  a11_go_put_batch_result_t out;
  memset(&out, 0, sizeof(out));
  if (count == 0) {
    return out;
  }
  a11_put_bytes_item_t stack_items[64];
  a11_put_bytes_item_t* items = stack_items;
  if (count > 64) {
    items = (a11_put_bytes_item_t*)calloc(count, sizeof(a11_put_bytes_item_t));
    if (items == NULL) {
      out.status = a11_status_make(A11_STATUS_RESOURCE_EXHAUSTED,
                                   make_sv("out of memory", 13));
      return out;
    }
  }
  a11_string_view_t mime_sv = make_sv(mime, mime_len);
  size_t off = 0;
  for (size_t i = 0; i < count; ++i) {
    int32_t ln = lengths[i];
    if (ln < 0 || (size_t)ln > flat_len - off) {
      if (items != stack_items) {
        free(items);
      }
      out.status = a11_status_make(
          A11_STATUS_INVALID_ARGUMENT,
          make_sv("length out of bounds of flatData", 32));
      return out;
    }
    items[i].data =
        make_bv(flat_data != NULL ? flat_data + off : NULL, (size_t)ln);
    items[i].mimetype = mime_sv;
    items[i].final_chunk = (final_chunk && i == count - 1);
    memset(items[i].reserved, 0, sizeof(items[i].reserved));
    off += (size_t)ln;
  }
  a11_time_t budget_dl = a11_time_infinite_future();
  bool have_budget_dl = false;
  size_t total_sub = 0;
  size_t bytes_sub = 0;
  while (total_sub < count) {
    size_t submitted = 0;
    bool has_pending = false;
    a11_status_t st = a11_async_node_put_bytes_batch(
        node, items + total_sub, count - total_sub, &submitted, &has_pending,
        out_pending_future);
    if (total_sub == 0 && submitted == count) {
      bytes_sub = off;
    } else {
      for (size_t i = 0; i < submitted; ++i) {
        bytes_sub += (size_t)lengths[total_sub + i];
      }
    }
    total_sub += submitted;
    if (!a11_status_is_ok(st)) {
      out.status = st;
      break;
    }
    if (!has_pending) {
      if (submitted == 0) {
        break;
      }
      continue;
    }
    if (short_wait_nanos > 0) {
      if (!have_budget_dl) {
        budget_dl = make_short_deadline(short_wait_nanos);
        have_budget_dl = true;
      }
      a11_status_t wait_st =
          a11_future_unit_await(out_pending_future, budget_dl);
      if (a11_status_is_ok(wait_st)) {
        a11_future_unit_destroy(out_pending_future);
        continue;
      }
      if (a11_status_code(wait_st) != A11_STATUS_DEADLINE_EXCEEDED) {
        a11_future_unit_destroy(out_pending_future);
        out.status = wait_st;
        break;
      }
      a11_status_destroy(&wait_st);
      a11_status_t done_st = A11_STATUS_OK_VALUE;
      if (a11_future_unit_try_get(out_pending_future, &done_st)) {
        a11_future_unit_destroy(out_pending_future);
        if (!a11_status_is_ok(done_st)) {
          out.status = done_st;
          break;
        }
        continue;
      }
    }
    out.has_pending = true;
    break;
  }
  out.submitted = total_sub;
  out.bytes_submitted = bytes_sub;
  if (items != stack_items) {
    free(items);
  }
  return out;
}

a11_go_take_bytes_result_t a11_go_node_try_take_bytes_into(
    a11_async_node_t* node, size_t max_chunks, uint8_t* dst, size_t dst_cap,
    int32_t* lengths_dst, size_t lengths_cap) {
  a11_go_take_bytes_result_t out;
  memset(&out, 0, sizeof(out));
  size_t limit = max_chunks < lengths_cap ? max_chunks : lengths_cap;
  if (limit == 0) {
    return out;
  }
  a11_chunk_t stack_chunks[64];
  a11_chunk_t* chunks = stack_chunks;
  if (limit > 64) {
    chunks = (a11_chunk_t*)calloc(limit, sizeof(a11_chunk_t));
    if (chunks == NULL) {
      out.status = a11_status_make(A11_STATUS_RESOURCE_EXHAUSTED,
                                   make_sv("out of memory", 13));
      return out;
    }
  }
  size_t taken = 0;
  bool eof = false;
  out.status = a11_async_node_try_take_chunks(
      node, chunks, limit, 0, &taken, &eof, NULL, NULL);
  out.eof = eof;
  if (!a11_status_is_ok(out.status) || taken == 0) {
    if (taken > 0) {
      a11_chunk_destroy_batch(chunks, taken);
    }
    if (chunks != stack_chunks) {
      free(chunks);
    }
    return out;
  }
  size_t pos = 0;
  for (size_t i = 0; i < taken; ++i) {
    a11_bytes_view_t bv = a11_chunk_data(&chunks[i]);
    if (bv.size > dst_cap - pos) {
      a11_chunk_destroy_batch(chunks, taken);
      if (chunks != stack_chunks) {
        free(chunks);
      }
      out.status = a11_status_make(A11_STATUS_OUT_OF_RANGE,
                                   make_sv("destination buffer too small", 28));
      return out;
    }
    if (bv.size > 0 && bv.data != NULL) {
      memcpy(dst + pos, bv.data, bv.size);
    }
    lengths_dst[i] = (int32_t)bv.size;
    pos += bv.size;
  }
  a11_chunk_destroy_batch(chunks, taken);
  if (chunks != stack_chunks) {
    free(chunks);
  }
  out.count = taken;
  out.total_bytes = pos;
  return out;
}

a11_status_t a11_go_node_put_chunks_move_try(
    a11_async_node_t* node, a11_chunk_t* chunks, size_t count, bool final_chunk,
    int64_t short_wait_nanos, size_t* out_submitted, bool* out_has_pending,
    a11_future_unit_t* out_pending_future) {
  *out_submitted = 0;
  *out_has_pending = false;
  if (count == 0) {
    return A11_STATUS_OK_VALUE;
  }
  a11_time_t budget_dl = a11_time_infinite_future();
  bool have_budget_dl = false;
  for (size_t i = 0; i < count; ++i) {
    bool is_final = final_chunk && (i == count - 1);
    a11_status_t st = a11_async_node_put_chunk_move(node, &chunks[i], is_final,
                                                    out_pending_future);
    if (!a11_status_is_ok(st)) {
      *out_submitted = i;
      return st;
    }
    *out_submitted = i + 1;
    a11_status_t done_st = A11_STATUS_OK_VALUE;
    if (a11_future_unit_try_get(out_pending_future, &done_st)) {
      a11_future_unit_destroy(out_pending_future);
      if (!a11_status_is_ok(done_st)) {
        return done_st;
      }
      continue;
    }
    if (short_wait_nanos > 0) {
      if (!have_budget_dl) {
        budget_dl = make_short_deadline(short_wait_nanos);
        have_budget_dl = true;
      }
      a11_status_t wait_st =
          a11_future_unit_await(out_pending_future, budget_dl);
      if (a11_status_is_ok(wait_st)) {
        a11_future_unit_destroy(out_pending_future);
        continue;
      }
      if (a11_status_code(wait_st) != A11_STATUS_DEADLINE_EXCEEDED) {
        a11_future_unit_destroy(out_pending_future);
        return wait_st;
      }
      a11_status_destroy(&wait_st);
      if (a11_future_unit_try_get(out_pending_future, &done_st)) {
        a11_future_unit_destroy(out_pending_future);
        if (!a11_status_is_ok(done_st)) {
          return done_st;
        }
        continue;
      }
    }
    *out_has_pending = true;
    return A11_STATUS_OK_VALUE;
  }
  return A11_STATUS_OK_VALUE;
}

a11_status_t a11_go_node_next_chunks_try(
    a11_async_node_t* node, a11_chunk_t* out_chunks, size_t max_chunks,
    int64_t timeout_nanos, int64_t short_wait_nanos, bool has_existing_pending,
    size_t* out_count, bool* out_eof, bool* out_has_pending,
    a11_future_optional_chunk_t* in_out_pending_future) {
  *out_count = 0;
  *out_eof = false;
  *out_has_pending = has_existing_pending;
  if (max_chunks == 0) {
    return A11_STATUS_OK_VALUE;
  }
  bool have_fut = has_existing_pending;
  size_t taken = 0;
  while (taken < max_chunks) {
    if (!have_fut) {
      a11_status_t st = a11_async_node_next_chunk(node, timeout_nanos,
                                                  in_out_pending_future);
      if (!a11_status_is_ok(st)) {
        *out_count = taken;
        *out_has_pending = false;
        return st;
      }
      have_fut = true;
    }
    a11_status_t done_st = A11_STATUS_OK_VALUE;
    bool has_val = false;
    if (a11_future_optional_chunk_try_take(in_out_pending_future, &done_st,
                                           &has_val, &out_chunks[taken])) {
      a11_future_optional_chunk_destroy(in_out_pending_future);
      have_fut = false;
      if (!a11_status_is_ok(done_st)) {
        *out_count = taken;
        *out_has_pending = false;
        return done_st;
      }
      if (!has_val) {
        *out_count = taken;
        *out_eof = true;
        *out_has_pending = false;
        return A11_STATUS_OK_VALUE;
      }
      taken++;
      continue;
    }
    if (taken > 0) {
      *out_count = taken;
      *out_has_pending = true;
      return A11_STATUS_OK_VALUE;
    }
    if (short_wait_nanos > 0) {
      a11_status_t wait_st = a11_future_optional_chunk_await(
          in_out_pending_future, make_short_deadline(short_wait_nanos),
          &has_val, &out_chunks[0]);
      if (a11_status_is_ok(wait_st)) {
        a11_future_optional_chunk_destroy(in_out_pending_future);
        have_fut = false;
        if (!has_val) {
          *out_count = 0;
          *out_eof = true;
          *out_has_pending = false;
          return A11_STATUS_OK_VALUE;
        }
        taken = 1;
        short_wait_nanos = 0;
        continue;
      }
      if (a11_status_code(wait_st) != A11_STATUS_DEADLINE_EXCEEDED ||
          !a11_future_optional_chunk_valid(in_out_pending_future)) {
        a11_future_optional_chunk_destroy(in_out_pending_future);
        *out_count = 0;
        *out_has_pending = false;
        return wait_st;
      }
      a11_status_destroy(&wait_st);
      if (a11_future_optional_chunk_try_take(in_out_pending_future, &done_st,
                                             &has_val, &out_chunks[0])) {
        a11_future_optional_chunk_destroy(in_out_pending_future);
        have_fut = false;
        if (!a11_status_is_ok(done_st)) {
          *out_count = 0;
          *out_has_pending = false;
          return done_st;
        }
        if (!has_val) {
          *out_count = 0;
          *out_eof = true;
          *out_has_pending = false;
          return A11_STATUS_OK_VALUE;
        }
        taken = 1;
        short_wait_nanos = 0;
        continue;
      }
    }
    *out_count = 0;
    *out_has_pending = true;
    return A11_STATUS_OK_VALUE;
  }
  *out_count = taken;
  *out_has_pending = have_fut;
  return A11_STATUS_OK_VALUE;
}

a11_go_take_bytes_result_t a11_go_node_next_bytes_into_try(
    a11_async_node_t* node, size_t max_chunks, int64_t timeout_nanos,
    int64_t short_wait_nanos, bool has_existing_pending, uint8_t* dst,
    size_t dst_cap, int32_t* lengths_dst, size_t lengths_cap,
    bool* out_has_pending, a11_future_optional_chunk_t* in_out_pending_future) {
  a11_go_take_bytes_result_t out;
  memset(&out, 0, sizeof(out));
  *out_has_pending = has_existing_pending;
  size_t limit = max_chunks < lengths_cap ? max_chunks : lengths_cap;
  if (limit == 0) {
    return out;
  }
  a11_chunk_t stack_chunks[64];
  a11_chunk_t* chunks = stack_chunks;
  if (limit > 64) {
    chunks = (a11_chunk_t*)calloc(limit, sizeof(a11_chunk_t));
    if (chunks == NULL) {
      out.status = a11_status_make(A11_STATUS_RESOURCE_EXHAUSTED,
                                   make_sv("out of memory", 13));
      return out;
    }
  }
  size_t taken = 0;
  bool eof = false;
  out.status = a11_go_node_next_chunks_try(
      node, chunks, limit, timeout_nanos, short_wait_nanos,
      has_existing_pending, &taken, &eof, out_has_pending,
      in_out_pending_future);
  out.eof = eof;
  if (!a11_status_is_ok(out.status) || taken == 0) {
    if (taken > 0) {
      a11_chunk_destroy_batch(chunks, taken);
    }
    if (chunks != stack_chunks) {
      free(chunks);
    }
    return out;
  }
  size_t pos = 0;
  for (size_t i = 0; i < taken; ++i) {
    a11_bytes_view_t bv = a11_chunk_data(&chunks[i]);
    if (bv.size > dst_cap - pos) {
      a11_chunk_destroy_batch(chunks, taken);
      if (chunks != stack_chunks) {
        free(chunks);
      }
      out.status = a11_status_make(A11_STATUS_OUT_OF_RANGE,
                                   make_sv("destination buffer too small", 28));
      return out;
    }
    if (bv.size > 0 && bv.data != NULL) {
      memcpy(dst + pos, bv.data, bv.size);
    }
    lengths_dst[i] = (int32_t)bv.size;
    pos += bv.size;
  }
  a11_chunk_destroy_batch(chunks, taken);
  if (chunks != stack_chunks) {
    free(chunks);
  }
  out.count = taken;
  out.total_bytes = pos;
  return out;
}

a11_status_t a11_go_action_schema_init(const char* name, size_t name_len,
                                       const char* desc, size_t desc_len,
                                       a11_action_schema_t* out_schema) {
  return a11_action_schema_init(make_sv(name, name_len),
                                make_sv(desc, desc_len), out_schema);
}

a11_status_t a11_go_action_schema_add_input(a11_action_schema_t* schema,
                                            const char* name, size_t name_len,
                                            const char* type, size_t type_len,
                                            bool required, bool unary) {
  return a11_action_schema_add_input(schema, make_sv(name, name_len),
                                     make_sv(type, type_len), required, unary);
}

a11_status_t a11_go_action_schema_add_output(a11_action_schema_t* schema,
                                             const char* name, size_t name_len,
                                             const char* type, size_t type_len,
                                             bool required, bool unary) {
  return a11_action_schema_add_output(schema, make_sv(name, name_len),
                                      make_sv(type, type_len), required, unary);
}

a11_status_t a11_go_register_action_handler(
    a11_action_registry_t* registry, const a11_action_schema_t* schema,
    uint64_t token) {
  return a11_action_registry_register_handler(
      registry, schema, on_action_handler, (void*)(uintptr_t)token,
      on_handler_destroy);
}

a11_status_t a11_go_action_registry_unregister(a11_action_registry_t* registry,
                                               const char* name,
                                               size_t name_len) {
  return a11_action_registry_unregister(registry, make_sv(name, name_len));
}

bool a11_go_action_registry_is_registered(const a11_action_registry_t* registry,
                                          const char* name, size_t name_len) {
  return a11_action_registry_is_registered(registry, make_sv(name, name_len));
}

a11_status_t a11_go_action_registry_make_action(
    a11_action_registry_t* registry, const char* name, size_t name_len,
    const char* action_id, size_t action_id_len,
    const a11_node_map_t* node_map, const a11_wire_stream_t* stream,
    const a11_session_t* session, a11_action_t* out_action) {
  return a11_action_registry_make_action(
      registry, make_sv(name, name_len), make_sv(action_id, action_id_len),
      node_map, stream, session, out_action);
}

a11_status_t a11_go_action_get_input(a11_action_t* action, const char* port,
                                     size_t port_len,
                                     a11_async_node_t* out_node) {
  return a11_action_get_input(action, make_sv(port, port_len), out_node);
}

a11_status_t a11_go_action_get_output(a11_action_t* action, const char* port,
                                      size_t port_len,
                                      a11_async_node_t* out_node) {
  return a11_action_get_output(action, make_sv(port, port_len), out_node);
}

a11_status_t a11_go_action_call_try(a11_action_t* action,
                                    int64_t short_wait_nanos,
                                    a11_future_unit_t* out_future,
                                    bool* out_has_pending) {
  a11_status_t st = a11_action_call(action, out_future);
  return finish_or_keep_unit_future(st, short_wait_nanos, out_future,
                                    out_has_pending);
}

a11_status_t a11_go_action_wait_for_dispatch_try(
    a11_action_t* action, int64_t short_wait_nanos,
    a11_future_status_t* out_future, a11_status_t* out_inner_status,
    bool* out_has_pending) {
  *out_inner_status = A11_STATUS_OK_VALUE;
  *out_has_pending = false;
  a11_status_t st = a11_action_wait_for_dispatch(action, out_future);
  if (!a11_status_is_ok(st)) {
    return st;
  }
  a11_status_t outer_st = A11_STATUS_OK_VALUE;
  if (a11_future_status_try_get(out_future, &outer_st, out_inner_status)) {
    a11_future_status_destroy(out_future);
    return outer_st;
  }
  if (short_wait_nanos > 0) {
    a11_status_t wait_st = a11_future_status_await(
        out_future, make_short_deadline(short_wait_nanos), out_inner_status);
    if (a11_status_is_ok(wait_st)) {
      a11_future_status_destroy(out_future);
      return A11_STATUS_OK_VALUE;
    }
    if (a11_status_code(wait_st) != A11_STATUS_DEADLINE_EXCEEDED) {
      a11_status_destroy(out_inner_status);
      *out_inner_status = A11_STATUS_OK_VALUE;
      a11_future_status_destroy(out_future);
      return wait_st;
    }
    a11_status_destroy(&wait_st);
    a11_status_destroy(out_inner_status);
    *out_inner_status = A11_STATUS_OK_VALUE;
    if (a11_future_status_try_get(out_future, &outer_st, out_inner_status)) {
      a11_future_status_destroy(out_future);
      return outer_st;
    }
  }
  *out_has_pending = true;
  return A11_STATUS_OK_VALUE;
}

a11_status_t a11_go_action_wait_try(a11_action_t* action,
                                    int64_t short_wait_nanos,
                                    a11_future_unit_t* out_future,
                                    bool* out_has_pending) {
  a11_status_t st = a11_action_wait(action, out_future);
  return finish_or_keep_unit_future(st, short_wait_nanos, out_future,
                                    out_has_pending);
}

a11_status_t a11_go_action_wait_for_cleanup_try(a11_action_t* action,
                                                int64_t short_wait_nanos,
                                                a11_future_unit_t* out_future,
                                                bool* out_has_pending) {
  a11_status_t st = a11_action_wait_for_cleanup(action, out_future);
  return finish_or_keep_unit_future(st, short_wait_nanos, out_future,
                                    out_has_pending);
}

a11_status_t a11_go_session_init(
    const a11_node_map_t* node_map, const a11_action_registry_t* registry,
    const char* key_buf, const uint64_t* key_offs, const uint64_t* key_lens,
    const uint8_t* val_buf, const uint64_t* val_offs, const uint64_t* val_lens,
    size_t header_count, a11_session_t* out_session) {
  a11_kv_bytes_t stack_kv[32];
  a11_kv_bytes_t* kv = stack_kv;
  if (header_count > 32) {
    kv = (a11_kv_bytes_t*)calloc(header_count, sizeof(a11_kv_bytes_t));
    if (kv == NULL) {
      return a11_status_make(A11_STATUS_RESOURCE_EXHAUSTED,
                             make_sv("out of memory", 13));
    }
  }
  for (size_t i = 0; i < header_count; ++i) {
    kv[i].key = make_sv(key_buf != NULL ? key_buf + key_offs[i] : NULL,
                        (size_t)key_lens[i]);
    kv[i].value = make_bv(val_buf != NULL ? val_buf + val_offs[i] : NULL,
                          (size_t)val_lens[i]);
  }
  a11_status_t st = a11_session_init(
      node_map, registry, header_count > 0 ? kv : NULL, header_count,
      out_session);
  if (kv != stack_kv) {
    free(kv);
  }
  return st;
}

a11_status_t a11_go_session_init_with_callbacks(
    const a11_node_map_t* node_map, const a11_action_registry_t* registry,
    const char* key_buf, const uint64_t* key_offs, const uint64_t* key_lens,
    const uint8_t* val_buf, const uint64_t* val_offs, const uint64_t* val_lens,
    size_t header_count, uint64_t on_message_token, uint64_t on_done_token,
    a11_session_t* out_session) {
  a11_kv_bytes_t stack_kv[32];
  a11_kv_bytes_t* kv = stack_kv;
  if (header_count > 32) {
    kv = (a11_kv_bytes_t*)calloc(header_count, sizeof(a11_kv_bytes_t));
    if (kv == NULL) {
      if (on_message_token != 0) {
        on_callback_destroy_cb((void*)(uintptr_t)on_message_token);
      }
      if (on_done_token != 0) {
        on_callback_destroy_cb((void*)(uintptr_t)on_done_token);
      }
      return a11_status_make(A11_STATUS_RESOURCE_EXHAUSTED,
                             make_sv("out of memory", 13));
    }
  }
  for (size_t i = 0; i < header_count; ++i) {
    kv[i].key = make_sv(key_buf != NULL ? key_buf + key_offs[i] : NULL,
                        (size_t)key_lens[i]);
    kv[i].value = make_bv(val_buf != NULL ? val_buf + val_offs[i] : NULL,
                          (size_t)val_lens[i]);
  }
  a11_status_t st = a11_session_init_with_callbacks(
      node_map, registry, header_count > 0 ? kv : NULL, header_count,
      on_message_token != 0 ? on_session_message_cb : NULL,
      (void*)(uintptr_t)on_message_token,
      on_message_token != 0 ? on_callback_destroy_cb : NULL,
      on_done_token != 0 ? on_session_done_cb : NULL,
      (void*)(uintptr_t)on_done_token,
      on_done_token != 0 ? on_callback_destroy_cb : NULL, out_session);
  if (kv != stack_kv) {
    free(kv);
  }
  return st;
}

a11_status_t a11_go_service_init_with_callbacks(
    const a11_action_registry_t* registry,
    const a11_node_map_t* shared_node_map, bool auto_half_close_on_peer_close,
    uint64_t on_connection_token, uint64_t on_message_token,
    uint64_t on_done_token, a11_service_t* out_service) {
  return a11_service_init_with_callbacks(
      registry, shared_node_map, auto_half_close_on_peer_close,
      on_connection_token != 0 ? on_service_connection_cb : NULL,
      (void*)(uintptr_t)on_connection_token,
      on_connection_token != 0 ? on_callback_destroy_cb : NULL,
      on_message_token != 0 ? on_session_message_cb : NULL,
      (void*)(uintptr_t)on_message_token,
      on_message_token != 0 ? on_callback_destroy_cb : NULL,
      on_done_token != 0 ? on_session_done_cb : NULL,
      (void*)(uintptr_t)on_done_token,
      on_done_token != 0 ? on_callback_destroy_cb : NULL, out_service);
}

a11_status_t a11_go_service_describe_copy(const a11_service_t* service,
                                          const char* action_name,
                                          size_t action_name_len,
                                          const char* query, size_t query_len,
                                          char* dst, size_t cap,
                                          size_t* out_len) {
  return a11_service_describe_copy(service, make_sv(action_name, action_name_len),
                                   make_sv(query, query_len), dst, cap, out_len);
}

a11_status_t a11_go_wire_stream_start(a11_wire_stream_t* stream,
                                      uint64_t on_message_token,
                                      uint64_t on_done_token,
                                      a11_future_unit_t* out_future) {
  return a11_wire_stream_start(
      stream, on_message_token != 0 ? on_wire_message_cb : NULL,
      (void*)(uintptr_t)on_message_token,
      on_message_token != 0 ? on_callback_destroy_cb : NULL,
      on_done_token != 0 ? on_wire_done_cb : NULL,
      (void*)(uintptr_t)on_done_token,
      on_done_token != 0 ? on_callback_destroy_cb : NULL, out_future);
}

a11_status_t a11_go_wire_stream_accept(a11_wire_stream_t* stream,
                                       uint64_t on_message_token,
                                       uint64_t on_done_token,
                                       a11_future_unit_t* out_future) {
  return a11_wire_stream_accept(
      stream, on_message_token != 0 ? on_wire_message_cb : NULL,
      (void*)(uintptr_t)on_message_token,
      on_message_token != 0 ? on_callback_destroy_cb : NULL,
      on_done_token != 0 ? on_wire_done_cb : NULL,
      (void*)(uintptr_t)on_done_token,
      on_done_token != 0 ? on_callback_destroy_cb : NULL, out_future);
}

a11_status_t a11_go_websocket_server_create_with_handler(
    const char* bind_addr, size_t bind_addr_len, uint16_t port,
    const char* cert_pem, size_t cert_pem_len, const char* key_pem,
    size_t key_pem_len, uint64_t on_stream_token,
    a11_websocket_wire_server_t* out_server, uint16_t* out_bound_port) {
  return a11_websocket_wire_server_create_with_handler(
      make_sv(bind_addr, bind_addr_len), port, make_sv(cert_pem, cert_pem_len),
      make_sv(key_pem, key_pem_len), on_stream_cb,
      (void*)(uintptr_t)on_stream_token, on_callback_destroy_cb, out_server,
      out_bound_port);
}

a11_status_t a11_go_http_sse_server_create_with_handler(
    const char* bind_addr, size_t bind_addr_len, uint16_t port,
    const char* cert_pem, size_t cert_pem_len, const char* key_pem,
    size_t key_pem_len, uint64_t on_stream_token,
    a11_http_sse_server_t* out_server, uint16_t* out_bound_port) {
  return a11_http_sse_server_create_with_handler(
      make_sv(bind_addr, bind_addr_len), port, make_sv(cert_pem, cert_pem_len),
      make_sv(key_pem, key_pem_len), on_stream_cb,
      (void*)(uintptr_t)on_stream_token, on_callback_destroy_cb, out_server,
      out_bound_port);
}

a11_status_t a11_go_tcp_server_create_with_handler(
    const char* bind_addr, size_t bind_addr_len, uint16_t port,
    bool compact_envelopes, uint64_t on_stream_token,
    a11_tcp_wire_server_t* out_server, uint16_t* out_bound_port) {
  return a11_tcp_wire_server_create_with_handler(
      make_sv(bind_addr, bind_addr_len), port, compact_envelopes, on_stream_cb,
      (void*)(uintptr_t)on_stream_token, on_callback_destroy_cb, out_server,
      out_bound_port);
}

a11_status_t a11_go_udp_server_create_with_handler(
    const char* bind_addr, size_t bind_addr_len, uint16_t port, bool reliable,
    bool compact_envelopes, uint64_t on_stream_token,
    a11_udp_wire_server_t* out_server, uint16_t* out_bound_port) {
  return a11_udp_wire_server_create_with_handler(
      make_sv(bind_addr, bind_addr_len), port, reliable, compact_envelopes,
      on_stream_cb, (void*)(uintptr_t)on_stream_token, on_callback_destroy_cb,
      out_server, out_bound_port);
}

a11_status_t a11_go_webrtc_server_create_with_handler(
    const char* identity, size_t identity_len,
    const a11_signalling_service_t* signalling, uint64_t on_stream_token,
    a11_webrtc_wire_server_t* out_server) {
  return a11_webrtc_wire_server_create_with_handler(
      make_sv(identity, identity_len), signalling, on_stream_cb,
      (void*)(uintptr_t)on_stream_token, on_callback_destroy_cb, out_server);
}

a11_status_t a11_go_websocket_client_create(const char* url, size_t url_len,
                                            const char* ca_pem,
                                            size_t ca_pem_len, bool verify_peer,
                                            a11_wire_stream_t* out_stream) {
  return a11_websocket_wire_stream_create_client(
      make_sv(url, url_len), make_sv(ca_pem, ca_pem_len), verify_peer,
      out_stream);
}

a11_status_t a11_go_tcp_client_create(const char* host, size_t host_len,
                                      uint16_t port, bool compact_envelopes,
                                      a11_wire_stream_t* out_stream) {
  return a11_tcp_wire_stream_create_client(make_sv(host, host_len), port,
                                           compact_envelopes, out_stream);
}

a11_status_t a11_go_udp_client_create(const char* host, size_t host_len,
                                      uint16_t port, bool reliable,
                                      bool compact_envelopes,
                                      a11_wire_stream_t* out_stream) {
  return a11_udp_wire_stream_create_client(make_sv(host, host_len), port,
                                           reliable, compact_envelopes,
                                           out_stream);
}

a11_status_t a11_go_http_sse_client_create(const char* url, size_t url_len,
                                           const char* ca_pem,
                                           size_t ca_pem_len, bool verify_peer,
                                           bool streamed_outbound,
                                           a11_wire_stream_t* out_stream) {
  return a11_http_sse_client_wire_stream_create(
      make_sv(url, url_len), make_sv(ca_pem, ca_pem_len), verify_peer,
      streamed_outbound, out_stream);
}

a11_status_t a11_go_websocket_server_create(
    const a11_service_t* service, const char* bind_addr, size_t bind_addr_len,
    uint16_t port, const char* cert_pem, size_t cert_pem_len,
    const char* key_pem, size_t key_pem_len,
    a11_websocket_wire_server_t* out_server, uint16_t* out_bound_port) {
  return a11_websocket_wire_server_create(
      service, make_sv(bind_addr, bind_addr_len), port,
      make_sv(cert_pem, cert_pem_len), make_sv(key_pem, key_pem_len),
      out_server, out_bound_port);
}

a11_status_t a11_go_http_sse_server_create(
    const a11_service_t* service, const char* bind_addr, size_t bind_addr_len,
    uint16_t port, const char* cert_pem, size_t cert_pem_len,
    const char* key_pem, size_t key_pem_len, a11_http_sse_server_t* out_server,
    uint16_t* out_bound_port) {
  return a11_http_sse_server_create(
      service, make_sv(bind_addr, bind_addr_len), port,
      make_sv(cert_pem, cert_pem_len), make_sv(key_pem, key_pem_len),
      out_server, out_bound_port);
}

a11_status_t a11_go_tcp_server_create(const a11_service_t* service,
                                      const char* bind_addr,
                                      size_t bind_addr_len, uint16_t port,
                                      bool compact_envelopes,
                                      a11_tcp_wire_server_t* out_server,
                                      uint16_t* out_bound_port) {
  return a11_tcp_wire_server_create(service, make_sv(bind_addr, bind_addr_len),
                                    port, compact_envelopes, out_server,
                                    out_bound_port);
}

a11_status_t a11_go_udp_server_create(const a11_service_t* service,
                                      const char* bind_addr,
                                      size_t bind_addr_len, uint16_t port,
                                      bool reliable, bool compact_envelopes,
                                      a11_udp_wire_server_t* out_server,
                                      uint16_t* out_bound_port) {
  return a11_udp_wire_server_create(service, make_sv(bind_addr, bind_addr_len),
                                    port, reliable, compact_envelopes,
                                    out_server, out_bound_port);
}

a11_status_t a11_go_ws_signalling_server_create(
    const a11_signalling_service_t* service, const char* bind_addr,
    size_t bind_addr_len, uint16_t port,
    a11_websocket_signalling_server_t* out_server, uint16_t* out_bound_port) {
  return a11_websocket_signalling_server_create(
      service, make_sv(bind_addr, bind_addr_len), port, out_server,
      out_bound_port);
}

a11_status_t a11_go_webrtc_server_create(
    const char* identity, size_t identity_len,
    const a11_signalling_service_t* signalling, const a11_service_t* service,
    a11_webrtc_wire_server_t* out_server) {
  return a11_webrtc_wire_server_create(make_sv(identity, identity_len),
                                       signalling, service, out_server);
}

a11_status_t a11_go_webrtc_client_create(
    const char* identity, size_t identity_len, const char* peer_identity,
    size_t peer_identity_len, const a11_signalling_service_t* signalling,
    a11_wire_stream_t* out_stream) {
  return a11_webrtc_wire_stream_create_client(
      make_sv(identity, identity_len), make_sv(peer_identity, peer_identity_len),
      signalling, out_stream);
}

a11_status_t a11_go_http2_connect_url(const char* url, size_t url_len,
                                      int32_t pref, const char* ca_pem,
                                      size_t ca_pem_len, bool verify_peer,
                                      a11_future_http2_client_t* out_future) {
  return a11_http2_client_connect_url(make_sv(url, url_len), pref,
                                      make_sv(ca_pem, ca_pem_len), verify_peer,
                                      out_future);
}

a11_status_t a11_go_http2_request(
    a11_http2_client_t* client, const char* method, size_t method_len,
    const char* path, size_t path_len, const char* key_buf,
    const uint64_t* key_offs, const uint64_t* key_lens, const char* val_buf,
    const uint64_t* val_offs, const uint64_t* val_lens, size_t header_count,
    const uint8_t* body, size_t body_len, int64_t timeout_nanos,
    a11_http_response_t* out_response) {
  a11_kv_string_t stack_kv[32];
  a11_kv_string_t* kv = stack_kv;
  if (header_count > 32) {
    kv = (a11_kv_string_t*)calloc(header_count, sizeof(a11_kv_string_t));
    if (kv == NULL) {
      return a11_status_make(A11_STATUS_RESOURCE_EXHAUSTED,
                             make_sv("out of memory", 13));
    }
  }
  for (size_t i = 0; i < header_count; ++i) {
    kv[i].key = make_sv(key_buf != NULL ? key_buf + key_offs[i] : NULL,
                        (size_t)key_lens[i]);
    kv[i].value = make_sv(val_buf != NULL ? val_buf + val_offs[i] : NULL,
                          (size_t)val_lens[i]);
  }
  a11_status_t st = a11_http2_client_request(
      client, make_sv(method, method_len), make_sv(path, path_len),
      header_count > 0 ? kv : NULL, header_count, make_bv(body, body_len),
      timeout_nanos, out_response);
  if (kv != stack_kv) {
    free(kv);
  }
  return st;
}

void a11_go_http_response_protocol(const a11_http_response_t* resp,
                                   const char** out_data, size_t* out_len) {
  a11_string_view_t sv = a11_owned_string_view(&resp->protocol);
  *out_data = sv.data;
  *out_len = sv.size;
}

a11_status_t a11_go_register_flow_actions(a11_action_registry_t* registry,
                                          const char* root_dir,
                                          size_t root_dir_len, bool writable) {
  return a11_register_flow_actions(registry, make_sv(root_dir, root_dir_len),
                                   writable);
}

a11_status_t a11_go_flow_service_handle(const char* req, size_t req_len,
                                        a11_owned_string_t* out_resp) {
  return a11_flow_service_handle(make_sv(req, req_len), out_resp);
}

a11_status_t a11_go_flow_interpreter_run(
    const char* source, size_t source_len, const char* name, size_t name_len,
    const a11_action_registry_t* registry, const char* root_dir,
    size_t root_dir_len, bool writable, const a11_wire_stream_t* dispatch_stream,
    const a11_session_t* session, int64_t timeout_nanos,
    a11_future_int64_t* out_future) {
  return a11_flow_interpreter_run(
      make_sv(source, source_len), make_sv(name, name_len), registry,
      make_sv(root_dir, root_dir_len), writable, dispatch_stream, session,
      timeout_nanos, out_future);
}

a11_status_t a11_go_obs_configure(
    const char* service_name, size_t service_name_len, int32_t exporter,
    const char* endpoint, size_t endpoint_len, const char* key_buf,
    const uint64_t* key_offs, const uint64_t* key_lens, const char* val_buf,
    const uint64_t* val_offs, const uint64_t* val_lens, size_t header_count,
    bool simple_processor) {
  a11_kv_string_t stack_kv[32];
  a11_kv_string_t* kv = stack_kv;
  if (header_count > 32) {
    kv = (a11_kv_string_t*)calloc(header_count, sizeof(a11_kv_string_t));
    if (kv == NULL) {
      return a11_status_make(A11_STATUS_RESOURCE_EXHAUSTED,
                             make_sv("out of memory", 13));
    }
  }
  for (size_t i = 0; i < header_count; ++i) {
    kv[i].key = make_sv(key_buf != NULL ? key_buf + key_offs[i] : NULL,
                        (size_t)key_lens[i]);
    kv[i].value = make_sv(val_buf != NULL ? val_buf + val_offs[i] : NULL,
                          (size_t)val_lens[i]);
  }
  a11_status_t st = a11_obs_configure(
      make_sv(service_name, service_name_len), exporter,
      make_sv(endpoint, endpoint_len), header_count > 0 ? kv : NULL,
      header_count, simple_processor);
  if (kv != stack_kv) {
    free(kv);
  }
  return st;
}

a11_status_t a11_go_register_search_actions(a11_action_registry_t* registry,
                                            const char* root_dir,
                                            size_t root_dir_len) {
  return a11_register_search_actions(registry, make_sv(root_dir, root_dir_len));
}

a11_obs_span_t* a11_go_alloc_obs_span(void) {
  void* ptr = NULL;
  if (posix_memalign(&ptr, 16, sizeof(a11_obs_span_t)) != 0 || ptr == NULL) {
    return NULL;
  }
  memset(ptr, 0, sizeof(a11_obs_span_t));
  return (a11_obs_span_t*)ptr;
}

a11_status_t a11_go_obs_start_root_span(const char* name, size_t name_len,
                                        int32_t kind, const char* trace_id,
                                        size_t trace_id_len,
                                        a11_obs_span_t* out_span) {
  return a11_obs_start_root_span(make_sv(name, name_len), kind,
                                 make_sv(trace_id, trace_id_len), out_span);
}

a11_status_t a11_go_obs_start_child_span(const char* name, size_t name_len,
                                         int32_t kind,
                                         const a11_obs_span_t* parent,
                                         a11_obs_span_t* out_span) {
  return a11_obs_start_child_span(make_sv(name, name_len), kind, parent,
                                  out_span);
}

void a11_go_obs_span_set_string_attr(a11_obs_span_t* span, const char* key,
                                     size_t key_len, const char* val,
                                     size_t val_len) {
  a11_obs_span_set_string_attribute(span, make_sv(key, key_len),
                                    make_sv(val, val_len));
}

void a11_go_obs_span_set_int_attr(a11_obs_span_t* span, const char* key,
                                  size_t key_len, int64_t val) {
  a11_obs_span_set_int_attribute(span, make_sv(key, key_len), val);
}

void a11_go_obs_span_add_event(a11_obs_span_t* span, const char* name,
                               size_t name_len) {
  a11_obs_span_add_event(span, make_sv(name, name_len));
}

void a11_go_owned_string_view(const a11_owned_string_t* s,
                              const char** out_data, size_t* out_len) {
  a11_string_view_t sv = a11_owned_string_view(s);
  *out_data = sv.data;
  *out_len = sv.size;
}
