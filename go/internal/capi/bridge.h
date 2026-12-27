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

#ifndef A11_GO_INTERNAL_CAPI_BRIDGE_H_
#define A11_GO_INTERNAL_CAPI_BRIDGE_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "a11/c_api/a11_c_api.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum a11_go_event_kind {
  A11_GO_EV_FUTURE_READY = 1,
  A11_GO_EV_ACTION_INVOKE = 2,
  A11_GO_EV_HANDLER_DESTROY = 3,
  A11_GO_EV_WORK_RUN = 4,
  A11_GO_EV_TASK_RUN = 5,
  A11_GO_EV_TASK_DESTROY = 6,
  A11_GO_EV_SHUTDOWN = 7,
  A11_GO_EV_SEM_PERMIT_READY = 8,
  A11_GO_EV_WIRE_MESSAGE = 9,
  A11_GO_EV_WIRE_DONE = 10,
  A11_GO_EV_STREAM_ACCEPT = 11,
  A11_GO_EV_SESSION_MESSAGE = 12,
  A11_GO_EV_SESSION_DONE = 13,
  A11_GO_EV_SERVICE_CONNECTION = 14,
  A11_GO_EV_CALLBACK_DESTROY = 15,
} a11_go_event_kind_t;

typedef struct a11_go_event {
  uint32_t kind;
  uint32_t flags;
  uint64_t token;
  a11_action_t* action;
  a11_promise_unit_t* promise;
  a11_action_t action_val;
  a11_promise_unit_t promise_val;
  a11_semaphore_permit_t* permit;
  a11_wire_message_t* message;
  a11_wire_stream_t* stream;
  a11_session_t* session;
  a11_status_t status;
} a11_go_event_t;

/* Event queue driver interface. */
void a11_go_queue_init(void);
size_t a11_go_drain_events(a11_go_event_t* out_events, size_t cap,
                           int64_t timeout_ms);
void a11_go_queue_wake(void);

/* Status helpers taking flat pointer+length arguments. */
a11_status_t a11_go_status_make(int32_t code, const char* msg, size_t msg_len);
a11_status_t a11_go_status_make_with_payload(int32_t code, const char* msg,
                                             size_t msg_len,
                                             const char* type_url,
                                             size_t type_url_len,
                                             const uint8_t* payload,
                                             size_t payload_len);
void a11_go_status_message(const a11_status_t* status, const char** out_data,
                           size_t* out_len);

/* Promise settlement helpers that destroy and free the heap promise. */
void a11_go_finish_promise_ok(a11_promise_unit_t* promise);
void a11_go_finish_promise_status(a11_promise_unit_t* promise,
                                  a11_status_t status);
void a11_go_finish_promise_ok_val(a11_promise_unit_t promise);
void a11_go_finish_promise_status_val(a11_promise_unit_t promise,
                                      a11_status_t status);

/* Future arming helpers (register C callbacks that push to the event queue). */
void a11_go_arm_future_unit(const a11_future_unit_t* future, uint64_t token);
void a11_go_arm_future_status(const a11_future_status_t* future,
                              uint64_t token);
void a11_go_arm_future_int64(const a11_future_int64_t* future, uint64_t token);
void a11_go_arm_future_opt_chunk(const a11_future_optional_chunk_t* future,
                                 uint64_t token);
void a11_go_arm_future_opt_wire_msg(
    const a11_future_optional_wire_message_t* future, uint64_t token);
void a11_go_arm_future_http2_client(const a11_future_http2_client_t* future,
                                    uint64_t token);
void a11_go_arm_future_sem_permit(const a11_future_semaphore_permit_t* future,
                                  uint64_t token);

/* TaskGroup, Semaphore, and Notification helpers. */
a11_status_t a11_go_task_group_spawn(a11_task_group_t* group, uint64_t token,
                                     a11_future_unit_t* out_future);

/* Cancellation source flat helpers. */
void a11_go_cancellation_source_cancel(a11_cancellation_source_t* source,
                                       int32_t code, const char* reason,
                                       size_t reason_len);

/* BlockingPool and Strand event-dispatched helpers. */
a11_status_t a11_go_blocking_pool_try_post(a11_blocking_pool_t* pool,
                                           uint64_t token);
a11_status_t a11_go_blocking_pool_execute(a11_blocking_pool_t* pool,
                                          uint64_t token);
a11_status_t a11_go_strand_post_task(a11_strand_t* strand, uint64_t token,
                                     a11_future_unit_t* out_future);

/* Buffer and BufferBuilder flat helpers. */
a11_status_t a11_go_buffer_init_copy(const uint8_t* data, size_t size,
                                     a11_buffer_t* out_buffer);
a11_status_t a11_go_buffer_builder_append(a11_buffer_builder_t* builder,
                                          const uint8_t* data, size_t size);
a11_status_t a11_go_buffer_builder_append_flat(a11_buffer_builder_t* builder,
                                               const uint8_t* flat_data,
                                               size_t flat_len,
                                               const int32_t* lengths,
                                               size_t count);
a11_status_t a11_go_buffer_builder_commit_slice_copy_to(
    a11_buffer_builder_t* builder, size_t offset, size_t length, uint8_t* dst,
    size_t dst_size);

/* Chunk and WireMessage flat helpers. */
a11_status_t a11_go_chunk_init(
    const uint8_t* data, size_t data_len, const char* mime, size_t mime_len,
    const char* key_buf, const uint64_t* key_offs, const uint64_t* key_lens,
    const uint8_t* val_buf, const uint64_t* val_offs, const uint64_t* val_lens,
    size_t attr_count, a11_chunk_t* out_chunk);
void a11_go_chunk_data(const a11_chunk_t* chunk, const uint8_t** out_data,
                       size_t* out_len);
void a11_go_chunk_mimetype(const a11_chunk_t* chunk, const char** out_data,
                           size_t* out_len);
a11_status_t a11_go_chunk_from_msgpack(const uint8_t* data, size_t len,
                                       a11_chunk_t* out_chunk);
a11_status_t a11_go_wire_message_from_msgpack(const uint8_t* data, size_t len,
                                              a11_wire_message_t* out_msg);
a11_status_t a11_go_wire_message_set_header(a11_wire_message_t* msg,
                                            const char* key, size_t key_len,
                                            const uint8_t* val, size_t val_len);
a11_status_t a11_go_wire_message_add_node_fragment(a11_wire_message_t* msg,
                                                   const char* node_id,
                                                   size_t node_id_len,
                                                   const a11_chunk_t* chunk,
                                                   int32_t seq,
                                                   bool continued);

/* Stores and NodeMap flat helpers. */
a11_status_t a11_go_sqlite_factory_init(
    const char* db_path, size_t db_path_len,
    a11_sqlite_chunk_store_factory_t* out_factory);
a11_status_t a11_go_redis_connect_url(const char* url, size_t url_len,
                                      a11_redis_client_t* out_client);
a11_status_t a11_go_node_map_init_redis(const a11_redis_client_t* client,
                                        const char* prefix, size_t prefix_len,
                                        a11_node_map_t* out_map);
a11_status_t a11_go_node_map_get(a11_node_map_t* map, const char* id,
                                 size_t id_len, a11_async_node_t* out_node);
a11_status_t a11_go_node_map_get_if_exists(a11_node_map_t* map, const char* id,
                                           size_t id_len, bool* out_found,
                                           a11_async_node_t* out_node);
bool a11_go_node_map_contains(const a11_node_map_t* map, const char* id,
                              size_t id_len);

/* AsyncNode flat helpers (1-call fast path with optional short wait). */
a11_status_t a11_go_node_put_chunk_try(a11_async_node_t* node,
                                       const a11_chunk_t* chunk,
                                       bool final_chunk,
                                       int64_t short_wait_nanos,
                                       a11_future_unit_t* out_future,
                                       bool* out_has_pending);
a11_status_t a11_go_node_put_chunk_move_try(a11_async_node_t* node,
                                            a11_chunk_t* chunk,
                                            bool final_chunk,
                                            int64_t short_wait_nanos,
                                            a11_future_unit_t* out_future,
                                            bool* out_has_pending);
a11_status_t a11_go_node_put_buffer_try(a11_async_node_t* node,
                                        const a11_buffer_t* buffer,
                                        const char* mime, size_t mime_len,
                                        bool final_chunk,
                                        int64_t short_wait_nanos,
                                        a11_future_unit_t* out_future,
                                        bool* out_has_pending);
a11_status_t a11_go_node_put_bytes_try(a11_async_node_t* node,
                                       const uint8_t* data, size_t data_len,
                                       const char* mime, size_t mime_len,
                                       bool final_chunk,
                                       int64_t short_wait_nanos,
                                       a11_future_unit_t* out_future,
                                       bool* out_has_pending);
a11_status_t a11_go_node_finalize_try(a11_async_node_t* node, bool wait,
                                      bool close_writer,
                                      int64_t short_wait_nanos,
                                      a11_future_unit_t* out_future,
                                      bool* out_has_pending);
a11_status_t a11_go_node_next_chunk_try(
    a11_async_node_t* node, int64_t timeout_nanos, int64_t short_wait_nanos,
    a11_future_optional_chunk_t* out_future, a11_chunk_t* out_chunk,
    bool* out_has_value, bool* out_has_pending);
bool a11_go_future_opt_chunk_take_and_destroy(
    a11_future_optional_chunk_t* future, a11_status_t* out_status,
    bool* out_has_value, a11_chunk_t* out_chunk);
a11_status_t a11_go_node_put_buffer(a11_async_node_t* node,
                                    const a11_buffer_t* buffer,
                                    const char* mime, size_t mime_len,
                                    bool final_chunk,
                                    a11_future_unit_t* out_future);
a11_status_t a11_go_node_put_bytes(a11_async_node_t* node, const uint8_t* data,
                                   size_t data_len, const char* mime,
                                   size_t mime_len, bool final_chunk,
                                   a11_future_unit_t* out_future);
a11_status_t a11_go_node_put_bytes_batch(
    a11_async_node_t* node, const uint8_t* data_buf, const uint64_t* data_offs,
    const uint64_t* data_lens, const char* mime_buf, const uint64_t* mime_offs,
    const uint64_t* mime_lens, const uint8_t* finals, size_t count,
    int64_t short_wait_nanos, size_t* out_submitted, bool* out_has_pending,
    a11_future_unit_t* out_pending_future);
a11_status_t a11_go_node_try_take_bytes(
    a11_async_node_t* node, size_t max_chunks, uint8_t** out_flat_buf,
    size_t* out_flat_len, uint64_t* out_offs, uint64_t* out_lens,
    size_t* out_count, bool* out_eof);
typedef struct a11_go_put_batch_result {
  a11_status_t status;
  size_t submitted;
  size_t bytes_submitted;
  bool has_pending;
} a11_go_put_batch_result_t;

typedef struct a11_go_take_bytes_result {
  a11_status_t status;
  size_t count;
  size_t total_bytes;
  bool eof;
} a11_go_take_bytes_result_t;

a11_go_put_batch_result_t a11_go_node_put_bytes_batch_flat(
    a11_async_node_t* node, const uint8_t* flat_data, size_t flat_len,
    const int32_t* lengths, size_t count, const char* mime, size_t mime_len,
    bool final_chunk, int64_t short_wait_nanos,
    a11_future_unit_t* out_pending_future);
a11_go_take_bytes_result_t a11_go_node_try_take_bytes_into(
    a11_async_node_t* node, size_t max_chunks, uint8_t* dst, size_t dst_cap,
    int32_t* lengths_dst, size_t lengths_cap);
a11_status_t a11_go_node_put_chunks_move_try(
    a11_async_node_t* node, a11_chunk_t* chunks, size_t count, bool final_chunk,
    int64_t short_wait_nanos, size_t* out_submitted, bool* out_has_pending,
    a11_future_unit_t* out_pending_future);
a11_status_t a11_go_node_next_chunks_try(
    a11_async_node_t* node, a11_chunk_t* out_chunks, size_t max_chunks,
    int64_t timeout_nanos, int64_t short_wait_nanos, bool has_existing_pending,
    size_t* out_count, bool* out_eof, bool* out_has_pending,
    a11_future_optional_chunk_t* in_out_pending_future);
a11_go_take_bytes_result_t a11_go_node_next_bytes_into_try(
    a11_async_node_t* node, size_t max_chunks, int64_t timeout_nanos,
    int64_t short_wait_nanos, bool has_existing_pending, uint8_t* dst,
    size_t dst_cap, int32_t* lengths_dst, size_t lengths_cap,
    bool* out_has_pending, a11_future_optional_chunk_t* in_out_pending_future);

/* Actions flat helpers. */
a11_status_t a11_go_action_schema_init(const char* name, size_t name_len,
                                       const char* desc, size_t desc_len,
                                       a11_action_schema_t* out_schema);
a11_status_t a11_go_action_schema_add_input(a11_action_schema_t* schema,
                                            const char* name, size_t name_len,
                                            const char* type, size_t type_len,
                                            bool required, bool unary);
a11_status_t a11_go_action_schema_add_output(a11_action_schema_t* schema,
                                             const char* name, size_t name_len,
                                             const char* type, size_t type_len,
                                             bool required, bool unary);
a11_status_t a11_go_register_action_handler(
    a11_action_registry_t* registry, const a11_action_schema_t* schema,
    uint64_t token);
a11_status_t a11_go_action_registry_unregister(a11_action_registry_t* registry,
                                               const char* name,
                                               size_t name_len);
bool a11_go_action_registry_is_registered(const a11_action_registry_t* registry,
                                          const char* name, size_t name_len);
a11_status_t a11_go_action_registry_make_action(
    a11_action_registry_t* registry, const char* name, size_t name_len,
    const char* action_id, size_t action_id_len,
    const a11_node_map_t* node_map, const a11_wire_stream_t* stream,
    const a11_session_t* session, a11_action_t* out_action);
a11_status_t a11_go_action_get_input(a11_action_t* action, const char* port,
                                     size_t port_len,
                                     a11_async_node_t* out_node);
a11_status_t a11_go_action_get_output(a11_action_t* action, const char* port,
                                      size_t port_len,
                                      a11_async_node_t* out_node);
a11_status_t a11_go_action_call_try(a11_action_t* action,
                                    int64_t short_wait_nanos,
                                    a11_future_unit_t* out_future,
                                    bool* out_has_pending);
a11_status_t a11_go_action_wait_for_dispatch_try(
    a11_action_t* action, int64_t short_wait_nanos,
    a11_future_status_t* out_future, a11_status_t* out_inner_status,
    bool* out_has_pending);
a11_status_t a11_go_action_wait_try(a11_action_t* action,
                                    int64_t short_wait_nanos,
                                    a11_future_unit_t* out_future,
                                    bool* out_has_pending);
a11_status_t a11_go_action_wait_for_cleanup_try(a11_action_t* action,
                                                int64_t short_wait_nanos,
                                                a11_future_unit_t* out_future,
                                                bool* out_has_pending);

/* Service and Session flat helpers. */
a11_status_t a11_go_session_init(
    const a11_node_map_t* node_map, const a11_action_registry_t* registry,
    const char* key_buf, const uint64_t* key_offs, const uint64_t* key_lens,
    const uint8_t* val_buf, const uint64_t* val_offs, const uint64_t* val_lens,
    size_t header_count, a11_session_t* out_session);
a11_status_t a11_go_session_init_with_callbacks(
    const a11_node_map_t* node_map, const a11_action_registry_t* registry,
    const char* key_buf, const uint64_t* key_offs, const uint64_t* key_lens,
    const uint8_t* val_buf, const uint64_t* val_offs, const uint64_t* val_lens,
    size_t header_count, uint64_t on_message_token, uint64_t on_done_token,
    a11_session_t* out_session);
a11_status_t a11_go_service_init_with_callbacks(
    const a11_action_registry_t* registry,
    const a11_node_map_t* shared_node_map, bool auto_half_close_on_peer_close,
    uint64_t on_connection_token, uint64_t on_message_token,
    uint64_t on_done_token, a11_service_t* out_service);
a11_status_t a11_go_service_describe_copy(const a11_service_t* service,
                                          const char* action_name,
                                          size_t action_name_len,
                                          const char* query, size_t query_len,
                                          char* dst, size_t cap,
                                          size_t* out_len);

/* Net flat helpers. */
a11_status_t a11_go_wire_stream_start(a11_wire_stream_t* stream,
                                      uint64_t on_message_token,
                                      uint64_t on_done_token,
                                      a11_future_unit_t* out_future);
a11_status_t a11_go_wire_stream_accept(a11_wire_stream_t* stream,
                                       uint64_t on_message_token,
                                       uint64_t on_done_token,
                                       a11_future_unit_t* out_future);
a11_status_t a11_go_websocket_server_create_with_handler(
    const char* bind_addr, size_t bind_addr_len, uint16_t port,
    const char* cert_pem, size_t cert_pem_len, const char* key_pem,
    size_t key_pem_len, uint64_t on_stream_token,
    a11_websocket_wire_server_t* out_server, uint16_t* out_bound_port);
a11_status_t a11_go_http_sse_server_create_with_handler(
    const char* bind_addr, size_t bind_addr_len, uint16_t port,
    const char* cert_pem, size_t cert_pem_len, const char* key_pem,
    size_t key_pem_len, uint64_t on_stream_token,
    a11_http_sse_server_t* out_server, uint16_t* out_bound_port);
a11_status_t a11_go_tcp_server_create_with_handler(
    const char* bind_addr, size_t bind_addr_len, uint16_t port,
    bool compact_envelopes, uint64_t on_stream_token,
    a11_tcp_wire_server_t* out_server, uint16_t* out_bound_port);
a11_status_t a11_go_udp_server_create_with_handler(
    const char* bind_addr, size_t bind_addr_len, uint16_t port, bool reliable,
    bool compact_envelopes, uint64_t on_stream_token,
    a11_udp_wire_server_t* out_server, uint16_t* out_bound_port);
a11_status_t a11_go_webrtc_server_create_with_handler(
    const char* identity, size_t identity_len,
    const a11_signalling_service_t* signalling, uint64_t on_stream_token,
    a11_webrtc_wire_server_t* out_server);
a11_status_t a11_go_websocket_client_create(const char* url, size_t url_len,
                                            const char* ca_pem,
                                            size_t ca_pem_len, bool verify_peer,
                                            a11_wire_stream_t* out_stream);
a11_status_t a11_go_tcp_client_create(const char* host, size_t host_len,
                                      uint16_t port, bool compact_envelopes,
                                      a11_wire_stream_t* out_stream);
a11_status_t a11_go_udp_client_create(const char* host, size_t host_len,
                                      uint16_t port, bool reliable,
                                      bool compact_envelopes,
                                      a11_wire_stream_t* out_stream);
a11_status_t a11_go_http_sse_client_create(const char* url, size_t url_len,
                                           const char* ca_pem,
                                           size_t ca_pem_len, bool verify_peer,
                                           bool streamed_outbound,
                                           a11_wire_stream_t* out_stream);
a11_status_t a11_go_websocket_server_create(
    const a11_service_t* service, const char* bind_addr, size_t bind_addr_len,
    uint16_t port, const char* cert_pem, size_t cert_pem_len,
    const char* key_pem, size_t key_pem_len,
    a11_websocket_wire_server_t* out_server, uint16_t* out_bound_port);
a11_status_t a11_go_http_sse_server_create(
    const a11_service_t* service, const char* bind_addr, size_t bind_addr_len,
    uint16_t port, const char* cert_pem, size_t cert_pem_len,
    const char* key_pem, size_t key_pem_len, a11_http_sse_server_t* out_server,
    uint16_t* out_bound_port);
a11_status_t a11_go_tcp_server_create(const a11_service_t* service,
                                      const char* bind_addr,
                                      size_t bind_addr_len, uint16_t port,
                                      bool compact_envelopes,
                                      a11_tcp_wire_server_t* out_server,
                                      uint16_t* out_bound_port);
a11_status_t a11_go_udp_server_create(const a11_service_t* service,
                                      const char* bind_addr,
                                      size_t bind_addr_len, uint16_t port,
                                      bool reliable, bool compact_envelopes,
                                      a11_udp_wire_server_t* out_server,
                                      uint16_t* out_bound_port);
a11_status_t a11_go_ws_signalling_server_create(
    const a11_signalling_service_t* service, const char* bind_addr,
    size_t bind_addr_len, uint16_t port,
    a11_websocket_signalling_server_t* out_server, uint16_t* out_bound_port);
a11_status_t a11_go_webrtc_server_create(
    const char* identity, size_t identity_len,
    const a11_signalling_service_t* signalling, const a11_service_t* service,
    a11_webrtc_wire_server_t* out_server);
a11_status_t a11_go_webrtc_client_create(
    const char* identity, size_t identity_len, const char* peer_identity,
    size_t peer_identity_len, const a11_signalling_service_t* signalling,
    a11_wire_stream_t* out_stream);
a11_status_t a11_go_http2_connect_url(const char* url, size_t url_len,
                                      int32_t pref, const char* ca_pem,
                                      size_t ca_pem_len, bool verify_peer,
                                      a11_future_http2_client_t* out_future);
a11_status_t a11_go_http2_request(
    a11_http2_client_t* client, const char* method, size_t method_len,
    const char* path, size_t path_len, const char* key_buf,
    const uint64_t* key_offs, const uint64_t* key_lens, const char* val_buf,
    const uint64_t* val_offs, const uint64_t* val_lens, size_t header_count,
    const uint8_t* body, size_t body_len, int64_t timeout_nanos,
    a11_http_response_t* out_response);
void a11_go_http_response_protocol(const a11_http_response_t* resp,
                                   const char** out_data, size_t* out_len);

/* Flow and SDK flat helpers. */
a11_status_t a11_go_register_flow_actions(a11_action_registry_t* registry,
                                          const char* root_dir,
                                          size_t root_dir_len, bool writable);
a11_status_t a11_go_flow_service_handle(const char* req, size_t req_len,
                                        a11_owned_string_t* out_resp);
a11_status_t a11_go_flow_interpreter_run(
    const char* source, size_t source_len, const char* name, size_t name_len,
    const a11_action_registry_t* registry, const char* root_dir,
    size_t root_dir_len, bool writable, const a11_wire_stream_t* dispatch_stream,
    const a11_session_t* session, int64_t timeout_nanos,
    a11_future_int64_t* out_future);
a11_status_t a11_go_obs_configure(
    const char* service_name, size_t service_name_len, int32_t exporter,
    const char* endpoint, size_t endpoint_len, const char* key_buf,
    const uint64_t* key_offs, const uint64_t* key_lens, const char* val_buf,
    const uint64_t* val_offs, const uint64_t* val_lens, size_t header_count,
    bool simple_processor);
a11_status_t a11_go_register_search_actions(a11_action_registry_t* registry,
                                            const char* root_dir,
                                            size_t root_dir_len);
a11_obs_span_t* a11_go_alloc_obs_span(void);
a11_status_t a11_go_obs_start_root_span(const char* name, size_t name_len,
                                        int32_t kind, const char* trace_id,
                                        size_t trace_id_len,
                                        a11_obs_span_t* out_span);
a11_status_t a11_go_obs_start_child_span(const char* name, size_t name_len,
                                         int32_t kind,
                                         const a11_obs_span_t* parent,
                                         a11_obs_span_t* out_span);
void a11_go_obs_span_set_string_attr(a11_obs_span_t* span, const char* key,
                                     size_t key_len, const char* val,
                                     size_t val_len);
void a11_go_obs_span_set_int_attr(a11_obs_span_t* span, const char* key,
                                  size_t key_len, int64_t val);
void a11_go_obs_span_add_event(a11_obs_span_t* span, const char* name,
                               size_t name_len);
void a11_go_owned_string_view(const a11_owned_string_t* s,
                              const char** out_data, size_t* out_len);

#ifdef __cplusplus
}  // extern "C"
#endif

#endif  // A11_GO_INTERNAL_CAPI_BRIDGE_H_
