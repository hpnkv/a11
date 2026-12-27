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

#ifndef A11_C_API_NODES_H_
#define A11_C_API_NODES_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "a11/c_api/concurrency.h"
#include "a11/c_api/core.h"
#include "a11/c_api/data.h"
#include "a11/c_api/io.h"
#include "a11/c_api/stores.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Inline 16-byte std::shared_ptr handles mirroring a11::nodes. */
typedef struct a11_node_map {
  uintptr_t _opaque[2];
} a11_node_map_t;

typedef struct a11_async_node {
  uintptr_t _opaque[2];
} a11_async_node_t;

typedef struct a11_put_bytes_item {
  a11_bytes_view_t data;
  a11_string_view_t mimetype;
  bool final_chunk;
  uint8_t reserved[7];
} a11_put_bytes_item_t;

/* --- a11::nodes::NodeMap ------------------------------------------------- */

A11_C_API a11_status_t a11_node_map_init(a11_node_map_t* A11_NONNULL out_map);
A11_C_API a11_status_t a11_node_map_init_with_sqlite_factory(
    const a11_sqlite_chunk_store_factory_t* A11_NONNULL factory,
    a11_node_map_t* A11_NONNULL out_map);
A11_C_API a11_status_t a11_node_map_init_with_redis_client(
    const a11_redis_client_t* A11_NONNULL client, a11_string_view_t key_prefix,
    a11_node_map_t* A11_NONNULL out_map);
A11_C_API a11_status_t a11_node_map_get(a11_node_map_t* A11_NONNULL map,
                                        a11_string_view_t node_id,
                                        a11_async_node_t* A11_NONNULL out_node);
A11_C_API a11_status_t a11_node_map_get_if_exists(
    a11_node_map_t* A11_NONNULL map, a11_string_view_t node_id,
    bool* A11_NONNULL out_found, a11_async_node_t* A11_NONNULL out_node);
A11_C_API bool a11_node_map_contains(const a11_node_map_t* A11_NULLABLE map,
                                     a11_string_view_t node_id);
A11_C_API size_t a11_node_map_size(const a11_node_map_t* A11_NULLABLE map);
A11_C_API void a11_node_map_destroy(a11_node_map_t* A11_NULLABLE map);

/* --- a11::nodes::AsyncNode ----------------------------------------------- */

A11_C_API a11_status_t a11_async_node_get_id_copy(
    const a11_async_node_t* A11_NONNULL node, char* A11_NULLABLE dst,
    size_t cap, size_t* A11_NULLABLE out_len);
A11_C_API a11_status_t a11_async_node_put_chunk(
    a11_async_node_t* A11_NONNULL node, const a11_chunk_t* A11_NONNULL chunk,
    bool final_chunk, a11_future_unit_t* A11_NONNULL out_future);
A11_C_API a11_status_t a11_async_node_put_chunk_move(
    a11_async_node_t* A11_NONNULL node, a11_chunk_t* A11_NONNULL chunk,
    bool final_chunk, a11_future_unit_t* A11_NONNULL out_future);
A11_C_API a11_status_t a11_async_node_put_buffer(
    a11_async_node_t* A11_NONNULL node, const a11_buffer_t* A11_NONNULL buffer,
    a11_string_view_t mimetype, bool final_chunk,
    a11_future_unit_t* A11_NONNULL out_future);
A11_C_API a11_status_t a11_async_node_put_bytes(
    a11_async_node_t* A11_NONNULL node, a11_bytes_view_t data,
    a11_string_view_t mimetype, bool final_chunk,
    a11_future_unit_t* A11_NONNULL out_future);

/*
 * Submits up to `count` ready items synchronously in one C crossing.
 * If an item's Future is still pending, stops at that item, writes its
 * Future to `out_pending_future` (if non-NULL), and sets *out_has_pending = true.
 */
A11_C_API a11_status_t a11_async_node_put_bytes_batch(
    a11_async_node_t* A11_NONNULL node,
    const a11_put_bytes_item_t* A11_NULLABLE items, size_t count,
    size_t* A11_NULLABLE out_submitted, bool* A11_NONNULL out_has_pending,
    a11_future_unit_t* A11_NULLABLE out_pending_future);

A11_C_API a11_status_t a11_async_node_finalize(
    a11_async_node_t* A11_NONNULL node, bool wait, bool close_writer,
    a11_future_unit_t* A11_NONNULL out_future);
A11_C_API a11_status_t a11_async_node_next_chunk(
    a11_async_node_t* A11_NONNULL node, int64_t timeout_nanos,
    a11_future_optional_chunk_t* A11_NONNULL out_future);

/*
 * Takes up to `max_chunks` already-ready chunks synchronously without creating
 * a pending Future. If zero chunks are ready and `out_pending_future` is
 * non-NULL, initializes `out_pending_future` with the pending read Future and
 * sets *out_has_pending = true.
 */
A11_C_API a11_status_t a11_async_node_try_take_chunks(
    a11_async_node_t* A11_NONNULL node, a11_chunk_t* A11_NULLABLE out_chunks,
    size_t max_chunks, int64_t pending_timeout_nanos,
    size_t* A11_NONNULL out_count, bool* A11_NONNULL out_eof,
    bool* A11_NULLABLE out_has_pending,
    a11_future_optional_chunk_t* A11_NULLABLE out_pending_future);

A11_C_API a11_status_t a11_async_node_wait_for_buffer_to_drain(
    a11_async_node_t* A11_NONNULL node,
    a11_future_unit_t* A11_NONNULL out_future);
A11_C_API void a11_async_node_cancel_reader(
    a11_async_node_t* A11_NULLABLE node);
A11_C_API void a11_async_node_abort_with_status(
    a11_async_node_t* A11_NULLABLE node, a11_status_t status);
A11_C_API void a11_async_node_close(a11_async_node_t* A11_NULLABLE node);
A11_C_API void a11_async_node_destroy(a11_async_node_t* A11_NULLABLE node);

#ifdef __cplusplus
}  // extern "C"
#endif

#endif  // A11_C_API_NODES_H_
