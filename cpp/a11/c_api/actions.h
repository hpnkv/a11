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

#ifndef A11_C_API_ACTIONS_H_
#define A11_C_API_ACTIONS_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "a11/c_api/concurrency.h"
#include "a11/c_api/core.h"
#include "a11/c_api/nodes.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct a11_wire_stream a11_wire_stream_t;
typedef struct a11_session a11_session_t;

/* Inline value holding a11::actions::ActionSchema directly. */
typedef struct a11_action_schema {
  A11_ALIGNAS(8) uint8_t _opaque[192];
} a11_action_schema_t;

/* Inline 16-byte std::shared_ptr handles mirroring a11::actions. */
typedef struct a11_action_registry {
  uintptr_t _opaque[2];
} a11_action_registry_t;

typedef struct a11_action {
  uintptr_t _opaque[2];
} a11_action_t;

/*
 * Direct Action handler callback. Receives owned `action` and `promise`
 * handles; the handler settles `promise` via a11_promise_unit_set_ok /
 * a11_promise_unit_set_status and destroys both handles when done.
 */
typedef void (*a11_action_handler_fn)(void* A11_NULLABLE user_ctx,
                                      a11_action_t* A11_NONNULL action,
                                      a11_promise_unit_t* A11_NONNULL promise);

A11_C_API a11_status_t a11_action_schema_init(
    a11_string_view_t name, a11_string_view_t description,
    a11_action_schema_t* A11_NONNULL out_schema);
A11_C_API a11_status_t a11_action_schema_add_input(
    a11_action_schema_t* A11_NONNULL schema, a11_string_view_t name,
    a11_string_view_t type, bool required, bool unary);
A11_C_API a11_status_t a11_action_schema_add_output(
    a11_action_schema_t* A11_NONNULL schema, a11_string_view_t name,
    a11_string_view_t type, bool required, bool unary);
A11_C_API void a11_action_schema_destroy(
    a11_action_schema_t* A11_NULLABLE schema);

A11_C_API a11_status_t
a11_action_registry_init(a11_action_registry_t* A11_NONNULL out_registry);
A11_C_API a11_status_t a11_action_registry_register_handler(
    a11_action_registry_t* A11_NONNULL registry,
    const a11_action_schema_t* A11_NONNULL schema,
    a11_action_handler_fn A11_NONNULL handler, void* A11_NULLABLE user_ctx,
    a11_destroy_ctx_fn A11_NULLABLE destroy_ctx);
A11_C_API a11_status_t a11_action_registry_unregister(
    a11_action_registry_t* A11_NONNULL registry, a11_string_view_t action_name);
A11_C_API bool a11_action_registry_is_registered(
    const a11_action_registry_t* A11_NULLABLE registry,
    a11_string_view_t action_name);
A11_C_API a11_status_t a11_action_registry_make_action(
    a11_action_registry_t* A11_NONNULL registry, a11_string_view_t action_name,
    a11_string_view_t action_id, const a11_node_map_t* A11_NULLABLE node_map,
    const a11_wire_stream_t* A11_NULLABLE stream,
    const a11_session_t* A11_NULLABLE session,
    a11_action_t* A11_NONNULL out_action);
A11_C_API void a11_action_registry_destroy(
    a11_action_registry_t* A11_NULLABLE registry);

A11_C_API a11_status_t a11_action_get_id_copy(
    const a11_action_t* A11_NONNULL action, char* A11_NULLABLE dst, size_t cap,
    size_t* A11_NULLABLE out_len);
A11_C_API a11_status_t a11_action_get_name_copy(
    const a11_action_t* A11_NONNULL action, char* A11_NULLABLE dst, size_t cap,
    size_t* A11_NULLABLE out_len);
A11_C_API a11_status_t a11_action_get_input(
    a11_action_t* A11_NONNULL action, a11_string_view_t port_name,
    a11_async_node_t* A11_NONNULL out_node);
A11_C_API a11_status_t a11_action_get_output(
    a11_action_t* A11_NONNULL action, a11_string_view_t port_name,
    a11_async_node_t* A11_NONNULL out_node);
A11_C_API a11_status_t a11_action_run(a11_action_t* A11_NONNULL action);
A11_C_API a11_status_t a11_action_call(
    a11_action_t* A11_NONNULL action,
    a11_future_unit_t* A11_NONNULL out_future);
A11_C_API a11_status_t a11_action_wait_for_dispatch(
    a11_action_t* A11_NONNULL action,
    a11_future_status_t* A11_NONNULL out_future);
A11_C_API a11_status_t a11_action_wait(
    a11_action_t* A11_NONNULL action,
    a11_future_unit_t* A11_NONNULL out_future);
A11_C_API a11_status_t a11_action_wait_for_cleanup(
    a11_action_t* A11_NONNULL action,
    a11_future_unit_t* A11_NONNULL out_future);
A11_C_API a11_status_t a11_action_cancel(a11_action_t* A11_NONNULL action);
A11_C_API void a11_action_destroy(a11_action_t* A11_NULLABLE action);

#ifdef __cplusplus
}  // extern "C"
#endif

#endif  // A11_C_API_ACTIONS_H_
