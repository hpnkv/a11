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

/* Pure C11 conformance, leak, and micro-benchmark test for a11::c_api v2. */
#include <assert.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "a11/c_api/a11_c_api.h"

#define CHECK_TRUE(expr)                                                  \
  do {                                                                    \
    if (!(expr)) {                                                        \
      fprintf(stderr, "CHECK_TRUE FAILED %s:%d: %s\n", __FILE__, __LINE__, \
              #expr);                                                     \
      abort();                                                            \
    }                                                                     \
  } while (0)

#define CHECK_OK(expr)                                                   \
  do {                                                                   \
    a11_status_t st_ = (expr);                                           \
    if (!a11_status_is_ok(st_)) {                                        \
      a11_string_view_t m_ = a11_status_message(&st_);                   \
      fprintf(stderr, "FAIL %s:%d: code=%d msg=%.*s\n", __FILE__,        \
              __LINE__, a11_status_code(st_), (int)m_.size,              \
              m_.data ? m_.data : "");                                   \
      a11_status_destroy(&st_);                                          \
      abort();                                                           \
    }                                                                    \
  } while (0)

static a11_string_view_t sv(const char* s) {
  a11_string_view_t v = {s, s ? strlen(s) : 0};
  return v;
}

static a11_bytes_view_t bv(const char* s) {
  a11_bytes_view_t v = {(const uint8_t*)s, s ? strlen(s) : 0};
  return v;
}

static a11_time_t soon_deadline(void) {
  struct timespec ts;
  clock_gettime(CLOCK_REALTIME, &ts);
  int64_t ns = (int64_t)ts.tv_sec * 1000000000LL + (int64_t)ts.tv_nsec +
               3000000000LL;
  return a11_time_from_unix_nanos(ns);
}

static uint64_t live_total(void) {
  a11_handle_counters_t c;
  memset(&c, 0, sizeof(c));
  c.struct_size = (uint32_t)sizeof(c);
  CHECK_OK(a11_get_handle_counters(&c));
  return c.live_statuses + c.live_buffers + c.live_futures + c.live_promises +
         c.live_runtime_handles;
}

static a11_status_t worker_task(void* ctx) {
  atomic_int* counter = (atomic_int*)ctx;
  atomic_fetch_add(counter, 1);
  return A11_STATUS_OK_VALUE;
}

static a11_status_t fiber_task(void* ctx) {
  atomic_int* saw_fiber = (atomic_int*)ctx;
  atomic_store(saw_fiber, a11_on_fiber() ? 1 : 0);
  return A11_STATUS_OK_VALUE;
}

static void on_ready_counter(void* ctx, a11_status_t status) {
  atomic_int* hit = (atomic_int*)ctx;
  assert(a11_status_is_ok(status));
  atomic_store(hit, 1);
}

#if defined(A11_C_API_WITH_RUNTIME)
typedef struct echo_job {
  a11_action_t action;
  a11_promise_unit_t promise;
} echo_job_t;

static a11_status_t run_echo_on_fiber(void* raw) {
  echo_job_t* job = (echo_job_t*)raw;
  a11_async_node_t in_node;
  a11_async_node_t out_node;
  CHECK_OK(a11_action_get_input(&job->action, sv("in"), &in_node));
  CHECK_OK(a11_action_get_output(&job->action, sv("out"), &out_node));

  for (;;) {
    a11_future_optional_chunk_t next_fut;
    CHECK_OK(a11_async_node_next_chunk(&in_node, -1, &next_fut));
    bool has_chunk = false;
    a11_chunk_t chunk;
    a11_status_t st = a11_future_optional_chunk_await(
        &next_fut, a11_time_infinite_future(), &has_chunk, &chunk);
    a11_future_optional_chunk_destroy(&next_fut);
    if (!a11_status_is_ok(st)) {
      a11_promise_unit_set_status(&job->promise, st);
      a11_status_destroy(&st);
      break;
    }
    if (!has_chunk) {
      a11_future_unit_t fin_fut;
      CHECK_OK(a11_async_node_finalize(&out_node, true, true, &fin_fut));
      CHECK_OK(a11_future_unit_await(&fin_fut, a11_time_infinite_future()));
      a11_future_unit_destroy(&fin_fut);
      break;
    }
    a11_future_unit_t put_fut;
    CHECK_OK(a11_async_node_put_chunk_move(&out_node, &chunk, false, &put_fut));
    a11_chunk_destroy(&chunk);
    CHECK_OK(a11_future_unit_await(&put_fut, a11_time_infinite_future()));
    a11_future_unit_destroy(&put_fut);
  }

  a11_async_node_destroy(&in_node);
  a11_async_node_destroy(&out_node);
  a11_action_destroy(&job->action);
  (void)a11_promise_unit_set_ok(&job->promise);
  a11_promise_unit_destroy(&job->promise);
  free(job);
  return A11_STATUS_OK_VALUE;
}

static void echo_handler(void* user_ctx, a11_action_t* action,
                         a11_promise_unit_t* promise) {
  (void)user_ctx;
  echo_job_t* job = (echo_job_t*)malloc(sizeof(echo_job_t));
  assert(job != NULL);
  memcpy(&job->action, action, sizeof(*action));
  memcpy(&job->promise, promise, sizeof(*promise));
  a11_future_unit_t task_fut;
  CHECK_OK(a11_submit_task(run_echo_on_fiber, job, NULL, &task_fut));
  a11_future_unit_destroy(&task_fut);
}

typedef struct cb_counts {
  atomic_int msgs;
  atomic_int eofs;
  atomic_int dones;
  atomic_int streams;
  atomic_int conns;
  a11_notification_t both_done;
  a11_notification_t got_stream;
} cb_counts_t;

static void test_on_wire_msg(void* user_ctx, bool has_msg,
                             a11_wire_message_t* msg,
                             a11_promise_unit_t* promise) {
  cb_counts_t* c = (cb_counts_t*)user_ctx;
  if (has_msg && msg != NULL) {
    atomic_fetch_add(&c->msgs, 1);
    a11_wire_message_destroy(msg);
  } else {
    atomic_fetch_add(&c->eofs, 1);
  }
  (void)a11_promise_unit_set_ok(promise);
  a11_promise_unit_destroy(promise);
}

static void test_on_done(void* user_ctx, a11_promise_unit_t* promise) {
  cb_counts_t* c = (cb_counts_t*)user_ctx;
  if (atomic_fetch_add(&c->dones, 1) + 1 >= 2) {
    (void)a11_notification_notify(&c->both_done);
  }
  (void)a11_promise_unit_set_ok(promise);
  a11_promise_unit_destroy(promise);
}

static void test_on_stream(void* user_ctx, a11_wire_stream_t* stream,
                           a11_promise_unit_t* promise) {
  cb_counts_t* c = (cb_counts_t*)user_ctx;
  atomic_fetch_add(&c->streams, 1);
  (void)a11_notification_notify(&c->got_stream);
  (void)a11_wire_stream_half_close(stream);
  a11_wire_stream_destroy(stream);
  (void)a11_promise_unit_set_ok(promise);
  a11_promise_unit_destroy(promise);
}

static void test_on_service_conn(void* user_ctx, a11_session_t* session,
                                 a11_wire_stream_t* stream,
                                 a11_promise_unit_t* promise) {
  cb_counts_t* c = (cb_counts_t*)user_ctx;
  atomic_fetch_add(&c->conns, 1);
  a11_session_destroy(session);
  a11_wire_stream_destroy(stream);
  (void)a11_promise_unit_set_ok(promise);
  a11_promise_unit_destroy(promise);
}
#endif

int main(void) {
  a11_abi_info_t info;
  memset(&info, 0, sizeof(info));
  info.struct_size = (uint32_t)sizeof(info);
  CHECK_OK(a11_query_abi_info(&info));
  assert(info.abi_major == A11_C_ABI_MAJOR);
  assert(info.pointer_size == (uint32_t)sizeof(void*));
  assert(info.page_size >= 4096u);
  assert((info.features & A11_FEATURE_FOUNDATIONS) != 0);
  printf("ABI %u.%u os=%s arch=%s page=%llu features=0x%llx\n", info.abi_major,
         info.abi_minor, info.target_os, info.target_arch,
         (unsigned long long)info.page_size, (unsigned long long)info.features);

  const uint64_t start_handles = live_total();

  /* 1) By-value status + structured payload round-trip. */
  a11_status_t ok_st = a11_status_make(A11_STATUS_OK, sv("ignored"));
  assert(a11_status_is_ok(ok_st));
  assert(a11_status_code(ok_st) == A11_STATUS_OK);

  a11_status_t err_st = a11_status_make_with_payload(
      A11_STATUS_PERMISSION_DENIED, sv("denied"), sv("type.a11.test/detail"),
      bv("payload-bytes"));
  assert(!a11_status_is_ok(err_st));
  assert(a11_status_code(err_st) == A11_STATUS_PERMISSION_DENIED);
  assert(a11_status_payload_count(&err_st) == 1);
  char url_buf[64];
  uint8_t data_buf[64];
  size_t url_len = 0;
  size_t data_len = 0;
  CHECK_OK(a11_status_copy_payload_at(&err_st, 0, url_buf, sizeof(url_buf),
                                      &url_len, data_buf, sizeof(data_buf),
                                      &data_len));
  assert(url_len == strlen("type.a11.test/detail"));
  assert(memcmp(url_buf, "type.a11.test/detail", url_len) == 0);
  assert(data_len == strlen("payload-bytes"));
  assert(memcmp(data_buf, "payload-bytes", data_len) == 0);
  a11_status_destroy(&err_st);

  /* 2) Inline BufferBuilder reserve/advance (regression check). */
  a11_buffer_builder_t builder;
  CHECK_OK(a11_buffer_builder_init(64, &builder));
  CHECK_OK(a11_buffer_builder_append(&builder, bv("hello ")));
  uint8_t* writable = NULL;
  size_t cap = 0;
  CHECK_OK(a11_buffer_builder_reserve(&builder, 5, 16, &writable, &cap));
  assert(writable != NULL && cap >= 5);
  memcpy(writable, "world", 5);
  CHECK_OK(a11_buffer_builder_advance(&builder, 5));
  a11_buffer_t buf;
  CHECK_OK(a11_buffer_builder_commit(&builder, &buf));
  assert(a11_buffer_size(&buf) == 11);
  uint8_t out_bytes[16];
  CHECK_OK(a11_buffer_copy_to(&buf, 0, out_bytes, 11));
  assert(memcmp(out_bytes, "hello world", 11) == 0);
  a11_buffer_destroy(&buf);

  /* 3) Direct Promise/Future, sleep cancel, BlockingPool, fiber SubmitTask, Strand. */
  a11_promise_unit_t prom;
  a11_future_unit_t pf;
  CHECK_OK(a11_promise_unit_init(&prom));
  CHECK_OK(a11_promise_unit_get_future(&prom, &pf));
  assert(a11_future_unit_valid(&pf));
  assert(!a11_future_unit_is_ready(&pf));
  atomic_int cb_hit = 0;
  a11_future_unit_on_ready(&pf, on_ready_counter, &cb_hit);
  CHECK_OK(a11_promise_unit_set_ok(&prom));
  assert(atomic_load(&cb_hit) == 1);
  a11_status_t got_st = A11_STATUS_OK_VALUE;
  const bool got_ready = a11_future_unit_try_get(&pf, &got_st);
  CHECK_TRUE(got_ready);
  CHECK_TRUE(a11_status_is_ok(got_st));
  a11_future_unit_destroy(&pf);
  a11_promise_unit_destroy(&prom);

  a11_cancellation_source_t cs;
  CHECK_OK(a11_cancellation_source_init(&cs));
  a11_future_unit_t sleep_fut;
  CHECK_OK(a11_sleep_for(5000000000LL, &cs, &sleep_fut));
  a11_cancellation_source_request_cancel(&cs, A11_STATUS_CANCELLED, sv("stop"));
  a11_status_t sleep_st =
      a11_future_unit_await(&sleep_fut, a11_time_infinite_future());
  assert(a11_status_code(sleep_st) == A11_STATUS_CANCELLED);
  a11_status_destroy(&sleep_st);
  a11_future_unit_destroy(&sleep_fut);
  a11_cancellation_source_destroy(&cs);

  a11_blocking_pool_t pool;
  CHECK_OK(a11_blocking_pool_init(2, 16, &pool));
  assert(a11_blocking_pool_concurrency(&pool) == 2);
  atomic_int pool_hits = 0;
  CHECK_OK(a11_blocking_pool_execute(&pool, worker_task, &pool_hits));
  assert(atomic_load(&pool_hits) == 1);
  a11_blocking_pool_destroy(&pool);

#if defined(A11_C_API_WITH_RUNTIME)
  atomic_int saw_fiber = 0;
  a11_future_unit_t fib_fut;
  CHECK_OK(a11_submit_task(fiber_task, &saw_fiber, NULL, &fib_fut));
  CHECK_OK(a11_future_unit_await(&fib_fut, a11_time_infinite_future()));
  assert(atomic_load(&saw_fiber) == 1);
  a11_future_unit_destroy(&fib_fut);

  a11_strand_t strand;
  CHECK_OK(a11_strand_init(16, &strand));
  atomic_int strand_hits = 0;
  a11_future_unit_t sf1;
  a11_future_unit_t sf2;
  CHECK_OK(a11_strand_post_task(&strand, worker_task, &strand_hits, NULL, &sf1));
  CHECK_OK(a11_strand_post_task(&strand, worker_task, &strand_hits, NULL, &sf2));
  CHECK_OK(a11_future_unit_await(&sf2, a11_time_infinite_future()));
  assert(atomic_load(&strand_hits) == 2);
  a11_future_unit_destroy(&sf1);
  a11_future_unit_destroy(&sf2);
  a11_strand_destroy(&strand);

  /* 4) Batched put_bytes_batch + try_take_chunks micro-benchmark. */
  a11_node_map_t nm;
  CHECK_OK(a11_node_map_init(&nm));
  a11_async_node_t node;
  CHECK_OK(a11_node_map_get(&nm, sv("bench"), &node));

  a11_put_bytes_item_t batch[64];
  for (size_t i = 0; i < 64; ++i) {
    batch[i].data = bv("0123456789abcdef");
    batch[i].mimetype = sv("application/octet-stream");
    batch[i].final_chunk = (i == 63);
    memset(batch[i].reserved, 0, sizeof(batch[i].reserved));
  }
  struct timespec t0, t1;
  clock_gettime(CLOCK_MONOTONIC, &t0);
  size_t submitted = 0;
  bool has_pending = false;
  a11_future_unit_t pending_put;
  CHECK_OK(a11_async_node_put_bytes_batch(&node, batch, 64, &submitted,
                                          &has_pending, &pending_put));
  assert(submitted == 64);
  if (has_pending) {
    CHECK_OK(a11_future_unit_await(&pending_put, a11_time_infinite_future()));
    a11_future_unit_destroy(&pending_put);
  }
  a11_chunk_t taken[64];
  size_t taken_count = 0;
  bool eof = false;
  CHECK_OK(a11_async_node_try_take_chunks(&node, taken, 64, 0, &taken_count,
                                          &eof, NULL, NULL));
  clock_gettime(CLOCK_MONOTONIC, &t1);
  assert(taken_count == 64);
  double us = (double)(t1.tv_sec - t0.tv_sec) * 1e6 +
              (double)(t1.tv_nsec - t0.tv_nsec) / 1e3;
  printf("Batch 64 put+take: %.2f us (%.1f ns/chunk)\n", us,
         (us * 1000.0) / 64.0);
  a11_chunk_destroy_batch(taken, taken_count);
  a11_async_node_destroy(&node);
  a11_node_map_destroy(&nm);

  /* 5) Direct Action handler + Service + WebSocket round-trip via Future::Await. */
  a11_action_registry_t reg;
  CHECK_OK(a11_action_registry_init(&reg));
  a11_action_schema_t schema;
  CHECK_OK(a11_action_schema_init(sv("echo"), sv("C echo"), &schema));
  CHECK_OK(a11_action_schema_add_input(&schema, sv("in"), sv("text"), true,
                                       false));
  CHECK_OK(a11_action_schema_add_output(&schema, sv("out"), sv("text"), true,
                                        false));
  CHECK_OK(a11_action_registry_register_handler(&reg, &schema, echo_handler,
                                                NULL, NULL));
  a11_action_schema_destroy(&schema);

  a11_service_t svc;
  CHECK_OK(a11_service_init(&reg, NULL, true, &svc));
  a11_websocket_wire_server_t ws_srv;
  uint16_t port = 0;
  CHECK_OK(a11_websocket_wire_server_create(&svc, sv("127.0.0.1"), 0, sv(""),
                                            sv(""), &ws_srv, &port));
  assert(port > 0);

  char ws_url[64];
  snprintf(ws_url, sizeof(ws_url), "ws://127.0.0.1:%u/a11", port);
  a11_wire_stream_t ws_cli;
  CHECK_OK(a11_websocket_wire_stream_create_client(sv(ws_url), sv(""), false,
                                                   &ws_cli));
  a11_node_map_t cli_map;
  CHECK_OK(a11_node_map_init(&cli_map));
  a11_session_t sess;
  CHECK_OK(a11_session_init(&cli_map, NULL, NULL, 0, &sess));
  a11_future_unit_t add_fut;
  CHECK_OK(a11_session_add_stream(&sess, &ws_cli, false, &add_fut));
  CHECK_OK(a11_future_unit_await(&add_fut, a11_time_infinite_future()));
  a11_future_unit_destroy(&add_fut);

  a11_action_t call;
  CHECK_OK(a11_action_registry_make_action(&reg, sv("echo"), sv(""), &cli_map,
                                           &ws_cli, &sess, &call));
  a11_async_node_t in_n;
  a11_async_node_t out_n;
  CHECK_OK(a11_action_get_input(&call, sv("in"), &in_n));
  CHECK_OK(a11_action_get_output(&call, sv("out"), &out_n));
  a11_future_unit_t put_f;
  CHECK_OK(a11_async_node_put_bytes(&in_n, bv("direct-future"),
                                    sv("text/plain"), false, &put_f));
  CHECK_OK(a11_future_unit_await(&put_f, a11_time_infinite_future()));
  a11_future_unit_destroy(&put_f);
  a11_future_unit_t fin_in;
  CHECK_OK(a11_async_node_finalize(&in_n, false, true, &fin_in));
  CHECK_OK(a11_future_unit_await(&fin_in, a11_time_infinite_future()));
  a11_future_unit_destroy(&fin_in);

  a11_future_unit_t call_f;
  CHECK_OK(a11_action_call(&call, &call_f));
  CHECK_OK(a11_future_unit_await(&call_f, soon_deadline()));
  a11_future_unit_destroy(&call_f);

  a11_future_status_t disp_f;
  CHECK_OK(a11_action_wait_for_dispatch(&call, &disp_f));
  a11_status_t disp_inner = A11_STATUS_OK_VALUE;
  CHECK_OK(a11_future_status_await(&disp_f, soon_deadline(), &disp_inner));
  assert(a11_status_is_ok(disp_inner));
  a11_future_status_destroy(&disp_f);

  a11_future_optional_chunk_t out_f;
  CHECK_OK(a11_async_node_next_chunk(&out_n, -1, &out_f));
  bool got_chunk = false;
  a11_chunk_t out_c;
  CHECK_OK(a11_future_optional_chunk_await(&out_f, soon_deadline(), &got_chunk,
                                           &out_c));
  a11_future_optional_chunk_destroy(&out_f);
  assert(got_chunk);
  a11_bytes_view_t out_v = a11_chunk_data(&out_c);
  assert(out_v.size == strlen("direct-future"));
  assert(memcmp(out_v.data, "direct-future", out_v.size) == 0);
  a11_chunk_destroy(&out_c);

  a11_future_optional_chunk_t eof_f;
  CHECK_OK(a11_async_node_next_chunk(&out_n, -1, &eof_f));
  bool got_eof = true;
  a11_chunk_t eof_c;
  CHECK_OK(a11_future_optional_chunk_await(&eof_f, soon_deadline(), &got_eof,
                                           &eof_c));
  a11_future_optional_chunk_destroy(&eof_f);
  assert(!got_eof);

  a11_future_unit_t wait_f;
  CHECK_OK(a11_action_wait(&call, &wait_f));
  CHECK_OK(a11_future_unit_await(&wait_f, soon_deadline()));
  a11_future_unit_destroy(&wait_f);

  a11_future_unit_t clean_f;
  CHECK_OK(a11_action_wait_for_cleanup(&call, &clean_f));
  CHECK_OK(a11_future_unit_await(&clean_f, soon_deadline()));
  a11_future_unit_destroy(&clean_f);

  a11_async_node_destroy(&in_n);
  a11_async_node_destroy(&out_n);
  a11_action_destroy(&call);
  CHECK_OK(a11_session_half_close(&sess));
  a11_future_unit_t done_f;
  CHECK_OK(a11_session_done(&sess, &done_f));
  CHECK_OK(a11_future_unit_await(&done_f, soon_deadline()));
  a11_future_unit_destroy(&done_f);
  a11_session_destroy(&sess);
  a11_node_map_destroy(&cli_map);
  a11_wire_stream_destroy(&ws_cli);
  CHECK_OK(a11_websocket_wire_server_stop(&ws_srv));
  a11_websocket_wire_server_destroy(&ws_srv);
  a11_service_destroy(&svc);
  a11_action_registry_destroy(&reg);

  /* 6) Flow language service + direct Future<int64_t> run. */
  a11_owned_string_t flow_resp;
  CHECK_OK(a11_flow_service_handle(
      sv("{\"method\":\"check\",\"source\":\"flow {}\\n\"}"), &flow_resp));
  assert(a11_owned_string_view(&flow_resp).size > 0);
  a11_owned_string_destroy(&flow_resp);

  a11_future_int64_t flow_fut;
  CHECK_OK(a11_flow_interpreter_run(sv("flow {}\n"), sv("test.flow"), NULL,
                                    sv(""), false, NULL, NULL, 0, &flow_fut));
  int64_t exit_code = -1;
  CHECK_OK(a11_future_int64_await(&flow_fut, a11_time_infinite_future(),
                                  &exit_code));
  assert(exit_code == 0);
  a11_future_int64_destroy(&flow_fut);

  /* 7) ABI 2.1: TaskGroup, Semaphore, Notification, TCP/UDP servers, Span,
   *    and RegisterHttpActions. */
  a11_task_group_t tg;
  CHECK_OK(a11_task_group_init(A11_TASK_GROUP_RUN_TO_COMPLETION, &tg));
  a11_notification_t notif;
  CHECK_OK(a11_notification_init(&notif));
  assert(!a11_notification_has_been_notified(&notif));
  a11_future_unit_t wait_notif;
  CHECK_OK(a11_notification_wait(&notif, soon_deadline(), NULL, &wait_notif));
  CHECK_OK(a11_task_group_track(&tg, &wait_notif));
  const bool first_notify = a11_notification_notify(&notif);
  CHECK_TRUE(first_notify);
  CHECK_TRUE(a11_notification_has_been_notified(&notif));
  CHECK_OK(a11_future_unit_await(&wait_notif, soon_deadline()));
  a11_future_unit_destroy(&wait_notif);
  a11_task_group_seal(&tg);
  a11_future_unit_t tg_drain;
  CHECK_OK(a11_task_group_drain_async(&tg, &tg_drain));
  CHECK_OK(a11_future_unit_await(&tg_drain, soon_deadline()));
  a11_future_unit_destroy(&tg_drain);
  CHECK_TRUE(a11_task_group_active_count(&tg) == 0);
  a11_notification_destroy(&notif);
  a11_task_group_destroy(&tg);

  a11_semaphore_t sem;
  CHECK_OK(a11_semaphore_init(2, &sem));
  CHECK_TRUE(a11_semaphore_capacity(&sem) == 2);
  a11_semaphore_permit_t p1;
  const bool acquired_p1 = a11_semaphore_try_acquire(&sem, 2, &p1);
  CHECK_TRUE(acquired_p1);
  CHECK_TRUE(a11_semaphore_permit_held(&p1));
  CHECK_TRUE(a11_semaphore_permit_count(&p1) == 2);
  CHECK_TRUE(a11_semaphore_available(&sem) == 0);
  a11_future_semaphore_permit_t p2_fut;
  CHECK_OK(a11_semaphore_acquire_async(&sem, 1, &p2_fut));
  CHECK_TRUE(!a11_future_semaphore_permit_is_ready(&p2_fut));
  a11_semaphore_permit_release(&p1);
  a11_semaphore_permit_destroy(&p1);
  a11_semaphore_permit_t p2;
  CHECK_OK(a11_future_semaphore_permit_await(&p2_fut, soon_deadline(), &p2));
  a11_future_semaphore_permit_destroy(&p2_fut);
  CHECK_TRUE(a11_semaphore_permit_held(&p2));
  a11_semaphore_permit_destroy(&p2);
  CHECK_TRUE(a11_semaphore_available(&sem) == 2);
  a11_semaphore_destroy(&sem);

  a11_action_registry_t net_reg;
  CHECK_OK(a11_action_registry_init(&net_reg));
  CHECK_OK(a11_register_http_actions(&net_reg));
  CHECK_TRUE(
      a11_action_registry_is_registered(&net_reg, sv("make_http_request")));
  CHECK_TRUE(a11_action_registry_is_registered(&net_reg, sv("web-fetch")));
  CHECK_TRUE(a11_action_registry_is_registered(&net_reg, sv("web-render")));
  a11_service_t net_svc;
  CHECK_OK(a11_service_init(&net_reg, NULL, true, &net_svc));
  a11_tcp_wire_server_t tcp_srv;
  uint16_t tcp_port = 0;
  CHECK_OK(a11_tcp_wire_server_create(&net_svc, sv("127.0.0.1"), 0, true,
                                      &tcp_srv, &tcp_port));
  CHECK_TRUE(tcp_port > 0);
  CHECK_OK(a11_tcp_wire_server_stop(&tcp_srv));
  a11_tcp_wire_server_destroy(&tcp_srv);
  a11_udp_wire_server_t udp_srv;
  uint16_t udp_port = 0;
  CHECK_OK(a11_udp_wire_server_create(&net_svc, sv("127.0.0.1"), 0, true, true,
                                      &udp_srv, &udp_port));
  CHECK_TRUE(udp_port > 0);
  CHECK_OK(a11_udp_wire_server_stop(&udp_srv));
  a11_udp_wire_server_destroy(&udp_srv);
  a11_service_destroy(&net_svc);
  a11_action_registry_destroy(&net_reg);

  CHECK_OK(a11_obs_configure(sv("c-api-test"), A11_OBS_EXPORTER_IN_MEMORY,
                             sv(""), NULL, 0, true));
  a11_obs_clear_recorded_spans();
  a11_obs_span_t root_span;
  CHECK_OK(a11_obs_start_root_span(sv("root"), A11_OBS_SPAN_SERVER, sv(""),
                                   &root_span));
  CHECK_TRUE(a11_obs_span_is_recording(&root_span));
  a11_obs_span_set_string_attribute(&root_span, sv("k"), sv("v"));
  a11_obs_span_set_int_attribute(&root_span, sv("n"), 42);
  a11_obs_span_add_event(&root_span, sv("tick"));
  a11_obs_span_t child_span;
  CHECK_OK(a11_obs_start_child_span(sv("child"), A11_OBS_SPAN_INTERNAL,
                                    &root_span, &child_span));
  char tid[64] = {0};
  size_t tid_len = 0;
  CHECK_OK(a11_obs_span_trace_id_copy(&child_span, tid, sizeof(tid), &tid_len));
  CHECK_TRUE(tid_len == 32);
  a11_obs_span_set_status(&child_span, A11_STATUS_OK_VALUE);
  a11_obs_span_end(&child_span);
  a11_obs_span_destroy(&child_span);
  a11_obs_span_end(&root_span);
  a11_obs_span_destroy(&root_span);
  CHECK_TRUE(a11_obs_recorded_span_count() >= 2);
  a11_obs_shutdown();

  /* 8) ABI 2.2: Programmable OnMessage / OnDone / OnStream / OnConnection. */
  cb_counts_t counts = {0};
  CHECK_OK(a11_notification_init(&counts.both_done));
  a11_wire_stream_t s1, s2;
  CHECK_OK(a11_in_process_wire_stream_create_pair(&s1, &s2));
  a11_future_unit_t s1_f, s2_f;
  CHECK_OK(a11_wire_stream_start(&s1, test_on_wire_msg, &counts, NULL,
                                 test_on_done, &counts, NULL, &s1_f));
  CHECK_OK(a11_wire_stream_accept(&s2, test_on_wire_msg, &counts, NULL,
                                  test_on_done, &counts, NULL, &s2_f));
  CHECK_OK(a11_future_unit_await(&s1_f, soon_deadline()));
  CHECK_OK(a11_future_unit_await(&s2_f, soon_deadline()));
  a11_future_unit_destroy(&s1_f);
  a11_future_unit_destroy(&s2_f);
  a11_wire_message_t ping;
  CHECK_OK(a11_wire_message_init_empty(&ping));
  CHECK_OK(a11_wire_message_set_header(&ping, sv("x-cb"), bv("ok")));
  a11_chunk_t ping_chunk;
  CHECK_OK(a11_chunk_init(bv("ping"), sv("text/plain"), NULL, 0, &ping_chunk));
  CHECK_OK(a11_wire_message_add_node_fragment(&ping, sv("n1"), &ping_chunk, 0,
                                              false));
  a11_chunk_destroy(&ping_chunk);
  CHECK_OK(a11_wire_stream_send(&s1, &ping));
  a11_wire_message_destroy(&ping);
  CHECK_OK(a11_wire_stream_half_close(&s1));
  CHECK_OK(a11_wire_stream_half_close(&s2));
  a11_future_unit_t d1_f, d2_f;
  CHECK_OK(a11_wire_stream_drain_outgoing(&s1, &d1_f));
  CHECK_OK(a11_wire_stream_drain_outgoing(&s2, &d2_f));
  CHECK_OK(a11_future_unit_await(&d1_f, soon_deadline()));
  CHECK_OK(a11_future_unit_await(&d2_f, soon_deadline()));
  a11_future_unit_destroy(&d1_f);
  a11_future_unit_destroy(&d2_f);
  a11_future_unit_t both_done_f;
  CHECK_OK(a11_notification_wait(&counts.both_done, soon_deadline(), NULL,
                                 &both_done_f));
  CHECK_OK(a11_future_unit_await(&both_done_f, soon_deadline()));
  a11_future_unit_destroy(&both_done_f);
  a11_notification_destroy(&counts.both_done);
  a11_wire_stream_destroy(&s1);
  a11_wire_stream_destroy(&s2);
  CHECK_TRUE(atomic_load(&counts.msgs) == 1);
  CHECK_TRUE(atomic_load(&counts.eofs) == 2);
  CHECK_TRUE(atomic_load(&counts.dones) == 2);

  CHECK_OK(a11_notification_init(&counts.got_stream));
  a11_tcp_wire_server_t custom_tcp;
  uint16_t custom_port = 0;
  CHECK_OK(a11_tcp_wire_server_create_with_handler(
      sv("127.0.0.1"), 0, true, test_on_stream, &counts, NULL, &custom_tcp,
      &custom_port));
  CHECK_TRUE(custom_port > 0);
  a11_wire_stream_t tcp_cli;
  CHECK_OK(a11_tcp_wire_stream_create_client(sv("127.0.0.1"), custom_port, true,
                                             &tcp_cli));
  a11_future_unit_t cli_f;
  CHECK_OK(a11_wire_stream_start(&tcp_cli, NULL, NULL, NULL, NULL, NULL, NULL,
                                 &cli_f));
  CHECK_OK(a11_future_unit_await(&cli_f, soon_deadline()));
  a11_future_unit_t got_stream_f;
  CHECK_OK(a11_notification_wait(&counts.got_stream, soon_deadline(), NULL,
                                 &got_stream_f));
  CHECK_OK(a11_future_unit_await(&got_stream_f, soon_deadline()));
  a11_future_unit_destroy(&got_stream_f);
  a11_notification_destroy(&counts.got_stream);
  CHECK_OK(a11_wire_stream_half_close(&tcp_cli));
  a11_future_unit_destroy(&cli_f);
  a11_wire_stream_destroy(&tcp_cli);
  CHECK_OK(a11_tcp_wire_server_stop(&custom_tcp));
  a11_tcp_wire_server_destroy(&custom_tcp);
  CHECK_TRUE(atomic_load(&counts.streams) >= 1);

  a11_action_registry_t cb_reg;
  CHECK_OK(a11_action_registry_init(&cb_reg));
  a11_service_t cb_svc;
  CHECK_OK(a11_service_init_with_callbacks(
      &cb_reg, NULL, true, test_on_service_conn, &counts, NULL, NULL, NULL,
      NULL, NULL, NULL, NULL, &cb_svc));
  a11_wire_stream_t ip1, ip2;
  CHECK_OK(a11_in_process_wire_stream_create_pair(&ip1, &ip2));
  a11_future_unit_t srv_f, cli2_f;
  CHECK_OK(a11_service_serve(&cb_svc, &ip1, true, &srv_f));
  CHECK_OK(a11_wire_stream_start(&ip2, NULL, NULL, NULL, NULL, NULL, NULL,
                                 &cli2_f));
  CHECK_OK(a11_wire_stream_half_close(&ip2));
  CHECK_OK(a11_future_unit_await(&srv_f, soon_deadline()));
  CHECK_OK(a11_future_unit_await(&cli2_f, soon_deadline()));
  a11_future_unit_destroy(&srv_f);
  a11_future_unit_destroy(&cli2_f);
  a11_wire_stream_destroy(&ip1);
  a11_wire_stream_destroy(&ip2);
  a11_service_destroy(&cb_svc);
  a11_action_registry_destroy(&cb_reg);
  CHECK_TRUE(atomic_load(&counts.conns) == 1);
#endif

  CHECK_TRUE(live_total() == start_handles);
  printf("C11 CONFORMANCE v2 PASSED (0 leaked handles)\n");
  return 0;
}
