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

#ifndef A11_C_API_FLOW_H_
#define A11_C_API_FLOW_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "a11/c_api/actions.h"
#include "a11/c_api/concurrency.h"
#include "a11/c_api/core.h"
#include "a11/c_api/net.h"
#include "a11/c_api/service.h"

#ifdef __cplusplus
extern "C" {
#endif

A11_C_API a11_status_t a11_register_flow_actions(
    a11_action_registry_t* A11_NONNULL registry, a11_string_view_t root_dir,
    bool writable);

A11_C_API a11_status_t a11_flow_service_handle(
    a11_string_view_t request_json,
    a11_owned_string_t* A11_NONNULL out_response_json);

A11_C_API a11_status_t a11_flow_service_handle_copy(
    a11_string_view_t request_json, char* A11_NULLABLE dst, size_t cap,
    size_t* A11_NULLABLE out_len);

A11_C_API a11_status_t a11_flow_interpreter_run(
    a11_string_view_t source_text, a11_string_view_t source_name,
    const a11_action_registry_t* A11_NULLABLE registry,
    a11_string_view_t root_dir, bool writable,
    const a11_wire_stream_t* A11_NULLABLE dispatch_stream,
    const a11_session_t* A11_NULLABLE session, int64_t timeout_nanos,
    a11_future_int64_t* A11_NONNULL out_future);

#ifdef __cplusplus
}  // extern "C"
#endif

#endif  // A11_C_API_FLOW_H_
