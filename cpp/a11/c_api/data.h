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

#ifndef A11_C_API_DATA_H_
#define A11_C_API_DATA_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "a11/c_api/core.h"
#include "a11/c_api/io.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Inline value holding a11::data::Chunk directly (no eager attribute copy). */
typedef struct a11_chunk {
  A11_ALIGNAS(8) uint8_t _opaque[96];
} a11_chunk_t;

/* Inline value holding a11::data::WireMessage directly. */
typedef struct a11_wire_message {
  A11_ALIGNAS(8) uint8_t _opaque[96];
} a11_wire_message_t;

/* Inline value holding a11::Future<std::optional<a11::data::Chunk>>. */
typedef struct a11_future_optional_chunk {
  A11_ALIGNAS(8) uint8_t _opaque[128];
} a11_future_optional_chunk_t;

/* Inline value holding a11::Future<std::optional<a11::data::WireMessage>>. */
typedef struct a11_future_optional_wire_message {
  A11_ALIGNAS(8) uint8_t _opaque[128];
} a11_future_optional_wire_message_t;

/*
 * Callback receives owned `status` (destroy if !ok) and, when `has_value` is
 * true, an owned `value` initialized in caller storage (destroy with
 * a11_chunk_destroy / a11_wire_message_destroy or move out).
 */
typedef void (*a11_future_optional_chunk_cb)(void* A11_NULLABLE user_ctx,
                                             a11_status_t status,
                                             bool has_value,
                                             a11_chunk_t* A11_NULLABLE value);

typedef void (*a11_future_optional_wire_message_cb)(
    void* A11_NULLABLE user_ctx, a11_status_t status, bool has_value,
    a11_wire_message_t* A11_NULLABLE value);

/* --- Chunks and status chunks -------------------------------------------- */

A11_C_API a11_status_t a11_chunk_init(
    a11_bytes_view_t data, a11_string_view_t mimetype,
    const a11_kv_bytes_t* A11_NULLABLE attributes, size_t attribute_count,
    a11_chunk_t* A11_NONNULL out_chunk);
A11_C_API a11_status_t a11_chunk_clone(const a11_chunk_t* A11_NONNULL chunk,
                                       a11_chunk_t* A11_NONNULL out_chunk);
A11_C_API a11_bytes_view_t a11_chunk_data(const a11_chunk_t* A11_NULLABLE chunk);
A11_C_API a11_string_view_t
a11_chunk_mimetype(const a11_chunk_t* A11_NULLABLE chunk);
A11_C_API size_t
a11_chunk_attribute_count(const a11_chunk_t* A11_NULLABLE chunk);

/*
 * Populates caller-provided view array directly from chunk metadata without
 * allocating. Writes total attribute count to *out_total if non-NULL and
 * returns the number of entries written (up to cap).
 */
A11_C_API size_t a11_chunk_read_attributes(
    const a11_chunk_t* A11_NULLABLE chunk,
    a11_kv_bytes_t* A11_NULLABLE out_attrs, size_t cap,
    size_t* A11_NULLABLE out_total);

A11_C_API a11_status_t a11_chunk_to_msgpack(
    const a11_chunk_t* A11_NONNULL chunk, a11_buffer_t* A11_NONNULL out_bytes);
A11_C_API a11_status_t a11_chunk_to_msgpack_copy(
    const a11_chunk_t* A11_NONNULL chunk, uint8_t* A11_NULLABLE dst, size_t cap,
    size_t* A11_NULLABLE out_len);
A11_C_API a11_status_t a11_chunk_from_msgpack(
    a11_bytes_view_t bytes, a11_chunk_t* A11_NONNULL out_chunk);

A11_C_API a11_status_t a11_status_to_chunk(a11_status_t status,
                                           a11_chunk_t* A11_NONNULL out_chunk);
A11_C_API bool a11_chunk_is_status(const a11_chunk_t* A11_NULLABLE chunk);
A11_C_API a11_status_t a11_chunk_to_status(
    const a11_chunk_t* A11_NONNULL chunk,
    a11_status_t* A11_NONNULL out_decoded_status);

A11_C_API void a11_chunk_destroy(a11_chunk_t* A11_NULLABLE chunk);
A11_C_API void a11_chunk_destroy_batch(a11_chunk_t* A11_NULLABLE chunks,
                                       size_t count);

/* --- WireMessage codecs -------------------------------------------------- */

A11_C_API a11_status_t a11_wire_message_init_empty(
    a11_wire_message_t* A11_NONNULL out_message);
A11_C_API a11_status_t a11_wire_message_from_msgpack(
    a11_bytes_view_t bytes, a11_wire_message_t* A11_NONNULL out_message);
A11_C_API a11_status_t a11_wire_message_to_msgpack(
    const a11_wire_message_t* A11_NONNULL message,
    a11_buffer_t* A11_NONNULL out_bytes);
A11_C_API a11_status_t a11_wire_message_set_header(
    a11_wire_message_t* A11_NONNULL message, a11_string_view_t key,
    a11_bytes_view_t value);
A11_C_API a11_status_t a11_wire_message_add_node_fragment(
    a11_wire_message_t* A11_NONNULL message, a11_string_view_t node_id,
    const a11_chunk_t* A11_NONNULL chunk, int32_t seq, bool continued);
A11_C_API size_t a11_wire_message_header_count(
    const a11_wire_message_t* A11_NULLABLE message);
A11_C_API size_t a11_wire_message_fragment_count(
    const a11_wire_message_t* A11_NULLABLE message);
A11_C_API size_t a11_wire_message_action_count(
    const a11_wire_message_t* A11_NULLABLE message);
A11_C_API void a11_wire_message_destroy(
    a11_wire_message_t* A11_NULLABLE message);

/* --- a11::Future<std::optional<Chunk>> ----------------------------------- */

A11_C_API bool a11_future_optional_chunk_valid(
    const a11_future_optional_chunk_t* A11_NULLABLE future);
A11_C_API bool a11_future_optional_chunk_is_ready(
    const a11_future_optional_chunk_t* A11_NULLABLE future);
A11_C_API bool a11_future_optional_chunk_try_take(
    a11_future_optional_chunk_t* A11_NONNULL future,
    a11_status_t* A11_NONNULL out_status, bool* A11_NONNULL out_has_value,
    a11_chunk_t* A11_NONNULL out_chunk);
A11_C_API a11_status_t a11_future_optional_chunk_await(
    a11_future_optional_chunk_t* A11_NONNULL future, a11_time_t deadline,
    bool* A11_NONNULL out_has_value, a11_chunk_t* A11_NONNULL out_chunk);
A11_C_API void a11_future_optional_chunk_on_ready(
    const a11_future_optional_chunk_t* A11_NONNULL future,
    a11_future_optional_chunk_cb A11_NONNULL cb, void* A11_NULLABLE user_ctx);
A11_C_API a11_status_t a11_future_optional_chunk_cancel(
    const a11_future_optional_chunk_t* A11_NONNULL future);
A11_C_API void a11_future_optional_chunk_destroy(
    a11_future_optional_chunk_t* A11_NULLABLE future);

/* --- a11::Future<std::optional<WireMessage>> ----------------------------- */

A11_C_API bool a11_future_optional_wire_message_valid(
    const a11_future_optional_wire_message_t* A11_NULLABLE future);
A11_C_API bool a11_future_optional_wire_message_is_ready(
    const a11_future_optional_wire_message_t* A11_NULLABLE future);
A11_C_API bool a11_future_optional_wire_message_try_take(
    a11_future_optional_wire_message_t* A11_NONNULL future,
    a11_status_t* A11_NONNULL out_status, bool* A11_NONNULL out_has_value,
    a11_wire_message_t* A11_NONNULL out_message);
A11_C_API a11_status_t a11_future_optional_wire_message_await(
    a11_future_optional_wire_message_t* A11_NONNULL future, a11_time_t deadline,
    bool* A11_NONNULL out_has_value,
    a11_wire_message_t* A11_NONNULL out_message);
A11_C_API void a11_future_optional_wire_message_on_ready(
    const a11_future_optional_wire_message_t* A11_NONNULL future,
    a11_future_optional_wire_message_cb A11_NONNULL cb,
    void* A11_NULLABLE user_ctx);
A11_C_API a11_status_t a11_future_optional_wire_message_cancel(
    const a11_future_optional_wire_message_t* A11_NONNULL future);
A11_C_API void a11_future_optional_wire_message_destroy(
    a11_future_optional_wire_message_t* A11_NULLABLE future);

#ifdef __cplusplus
}  // extern "C"
#endif

#endif  // A11_C_API_DATA_H_
