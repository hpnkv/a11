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

#ifndef A11_C_API_SERVICE_H_
#define A11_C_API_SERVICE_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "a11/c_api/actions.h"
#include "a11/c_api/concurrency.h"
#include "a11/c_api/core.h"
#include "a11/c_api/data.h"
#include "a11/c_api/nodes.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct a11_wire_stream a11_wire_stream_t;

/* Inline 16-byte std::shared_ptr handles mirroring a11::service. */
typedef struct a11_session {
  uintptr_t _opaque[2];
} a11_session_t;

typedef struct a11_session_with_recv {
  uintptr_t _opaque[2];
} a11_session_with_recv_t;

typedef struct a11_service {
  uintptr_t _opaque[2];
} a11_service_t;

/* Promise-settled callbacks mirroring Session and Service hooks. */
typedef void (*a11_on_session_stream_message_fn)(
    void* A11_NULLABLE user_ctx, a11_session_t* A11_NONNULL session,
    a11_wire_stream_t* A11_NONNULL stream, bool has_message,
    a11_wire_message_t* A11_NULLABLE message,
    a11_promise_unit_t* A11_NONNULL promise);
typedef void (*a11_on_session_stream_done_fn)(
    void* A11_NULLABLE user_ctx, a11_session_t* A11_NONNULL session,
    a11_wire_stream_t* A11_NONNULL stream,
    a11_promise_unit_t* A11_NONNULL promise);
typedef void (*a11_on_service_connection_fn)(
    void* A11_NULLABLE user_ctx, a11_session_t* A11_NONNULL session,
    a11_wire_stream_t* A11_NONNULL stream,
    a11_promise_unit_t* A11_NONNULL promise);

/* --- a11::service::Session ----------------------------------------------- */

A11_C_API a11_status_t a11_session_init(
    const a11_node_map_t* A11_NULLABLE node_map,
    const a11_action_registry_t* A11_NULLABLE registry,
    const a11_kv_bytes_t* A11_NULLABLE headers, size_t header_count,
    a11_session_t* A11_NONNULL out_session);
A11_C_API a11_status_t a11_session_init_with_callbacks(
    const a11_node_map_t* A11_NULLABLE node_map,
    const a11_action_registry_t* A11_NULLABLE registry,
    const a11_kv_bytes_t* A11_NULLABLE headers, size_t header_count,
    a11_on_session_stream_message_fn A11_NULLABLE on_message,
    void* A11_NULLABLE on_message_ctx,
    a11_destroy_ctx_fn A11_NULLABLE on_message_destroy,
    a11_on_session_stream_done_fn A11_NULLABLE on_done,
    void* A11_NULLABLE on_done_ctx,
    a11_destroy_ctx_fn A11_NULLABLE on_done_destroy,
    a11_session_t* A11_NONNULL out_session);
A11_C_API a11_status_t a11_session_dispatch_wire_message(
    a11_session_t* A11_NONNULL session,
    const a11_wire_message_t* A11_NONNULL message,
    const a11_wire_stream_t* A11_NULLABLE stream,
    a11_future_unit_t* A11_NONNULL out_future);
A11_C_API a11_status_t a11_session_get_id_copy(
    const a11_session_t* A11_NONNULL session, char* A11_NULLABLE dst,
    size_t cap, size_t* A11_NULLABLE out_len);
A11_C_API a11_status_t a11_session_set_deadline(
    a11_session_t* A11_NONNULL session, a11_time_t deadline);
A11_C_API a11_status_t a11_session_add_stream(
    a11_session_t* A11_NONNULL session,
    const a11_wire_stream_t* A11_NONNULL stream, bool accept_mode,
    a11_future_unit_t* A11_NONNULL out_future);
A11_C_API a11_status_t
a11_session_half_close(a11_session_t* A11_NONNULL session);
A11_C_API a11_status_t a11_session_done(
    a11_session_t* A11_NONNULL session,
    a11_future_unit_t* A11_NONNULL out_future);
A11_C_API a11_status_t a11_session_abort(a11_session_t* A11_NONNULL session,
                                         a11_status_t status);
A11_C_API void a11_session_destroy(a11_session_t* A11_NULLABLE session);

/* --- a11::service::SessionWithRecv --------------------------------------- */

A11_C_API a11_status_t a11_session_with_recv_init(
    const a11_node_map_t* A11_NULLABLE node_map,
    const a11_action_registry_t* A11_NULLABLE registry,
    a11_session_with_recv_t* A11_NONNULL out_session);
A11_C_API a11_status_t a11_session_with_recv_add_stream(
    a11_session_with_recv_t* A11_NONNULL session,
    const a11_wire_stream_t* A11_NONNULL stream, bool accept_mode,
    a11_future_unit_t* A11_NONNULL out_future);
A11_C_API a11_status_t a11_session_with_recv_send(
    a11_session_with_recv_t* A11_NONNULL session,
    const a11_wire_message_t* A11_NONNULL message);
A11_C_API a11_status_t a11_session_with_recv_recv(
    a11_session_with_recv_t* A11_NONNULL session,
    a11_future_optional_wire_message_t* A11_NONNULL out_future);
A11_C_API a11_status_t a11_session_with_recv_half_close(
    a11_session_with_recv_t* A11_NONNULL session);
A11_C_API a11_status_t a11_session_with_recv_done(
    a11_session_with_recv_t* A11_NONNULL session,
    a11_future_unit_t* A11_NONNULL out_future);
A11_C_API void a11_session_with_recv_destroy(
    a11_session_with_recv_t* A11_NULLABLE session);

/* --- a11::service::Service ----------------------------------------------- */

A11_C_API a11_status_t a11_service_init(
    const a11_action_registry_t* A11_NONNULL registry,
    const a11_node_map_t* A11_NULLABLE shared_node_map,
    bool auto_half_close_on_peer_close, a11_service_t* A11_NONNULL out_service);
A11_C_API a11_status_t a11_service_init_with_callbacks(
    const a11_action_registry_t* A11_NONNULL registry,
    const a11_node_map_t* A11_NULLABLE shared_node_map,
    bool auto_half_close_on_peer_close,
    a11_on_service_connection_fn A11_NULLABLE on_connection,
    void* A11_NULLABLE on_connection_ctx,
    a11_destroy_ctx_fn A11_NULLABLE on_connection_destroy,
    a11_on_session_stream_message_fn A11_NULLABLE on_message,
    void* A11_NULLABLE on_message_ctx,
    a11_destroy_ctx_fn A11_NULLABLE on_message_destroy,
    a11_on_session_stream_done_fn A11_NULLABLE on_done,
    void* A11_NULLABLE on_done_ctx,
    a11_destroy_ctx_fn A11_NULLABLE on_done_destroy,
    a11_service_t* A11_NONNULL out_service);
A11_C_API a11_status_t a11_service_serve(
    a11_service_t* A11_NONNULL service,
    const a11_wire_stream_t* A11_NONNULL stream, bool accept_mode,
    a11_future_unit_t* A11_NONNULL out_future);
A11_C_API a11_status_t a11_service_describe_copy(
    const a11_service_t* A11_NONNULL service, a11_string_view_t action_name,
    a11_string_view_t query, char* A11_NULLABLE dst, size_t cap,
    size_t* A11_NULLABLE out_len);
A11_C_API size_t
a11_service_session_count(const a11_service_t* A11_NULLABLE service);
A11_C_API a11_status_t
a11_service_stop_accepting(a11_service_t* A11_NONNULL service);
A11_C_API a11_status_t a11_service_abort(a11_service_t* A11_NONNULL service,
                                         a11_status_t status);
A11_C_API void a11_service_destroy(a11_service_t* A11_NULLABLE service);

#ifdef __cplusplus
}  // extern "C"
#endif

#endif  // A11_C_API_SERVICE_H_
