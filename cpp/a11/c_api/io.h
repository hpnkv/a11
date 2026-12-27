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

#ifndef A11_C_API_IO_H_
#define A11_C_API_IO_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "a11/c_api/core.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Inline value holding a11::io::Buffer (absl::Cord). */
typedef struct a11_buffer {
  A11_ALIGNAS(8) uint8_t _opaque[32];
} a11_buffer_t;

/* Inline value holding a11::io::BufferBuilder (zero-coalesce slab builder). */
typedef struct a11_buffer_builder {
  A11_ALIGNAS(8) uint8_t _opaque[96];
} a11_buffer_builder_t;

A11_C_API a11_status_t a11_buffer_init_copy(
    a11_bytes_view_t bytes, a11_buffer_t* A11_NONNULL out_buffer);
A11_C_API a11_status_t a11_buffer_clone(
    const a11_buffer_t* A11_NONNULL buffer,
    a11_buffer_t* A11_NONNULL out_buffer);
A11_C_API size_t a11_buffer_size(const a11_buffer_t* A11_NULLABLE buffer);
A11_C_API size_t
a11_buffer_segment_count(const a11_buffer_t* A11_NULLABLE buffer);

/* Enumerates contiguous segments starting at start_index without copying. */
A11_C_API size_t a11_buffer_segments(
    const a11_buffer_t* A11_NULLABLE buffer, size_t start_index,
    a11_bytes_view_t* A11_NULLABLE out_segments, size_t max_segments);

/* Copies [offset, offset + dst_size) directly into caller storage. */
A11_C_API a11_status_t a11_buffer_copy_to(
    const a11_buffer_t* A11_NONNULL buffer, size_t offset,
    uint8_t* A11_NULLABLE dst, size_t dst_size);

/* Creates a retained slice [offset, offset + length) in caller storage. */
A11_C_API a11_status_t a11_buffer_slice(
    const a11_buffer_t* A11_NONNULL buffer, size_t offset, size_t length,
    bool detach, a11_buffer_t* A11_NONNULL out_slice);

A11_C_API void a11_buffer_destroy(a11_buffer_t* A11_NULLABLE buffer);
A11_C_API void a11_buffer_destroy_batch(a11_buffer_t* A11_NULLABLE buffers,
                                        size_t count);

/* Zero-init slab builder for single-copy host writes into native storage. */
A11_C_API a11_status_t a11_buffer_builder_init(
    size_t slab_bytes, a11_buffer_builder_t* A11_NONNULL out_builder);
A11_C_API a11_status_t a11_buffer_builder_append(
    a11_buffer_builder_t* A11_NONNULL builder, a11_bytes_view_t bytes);
A11_C_API a11_status_t a11_buffer_builder_append_buffer(
    a11_buffer_builder_t* A11_NONNULL builder,
    a11_buffer_t* A11_NONNULL move_buffer);
A11_C_API a11_status_t a11_buffer_builder_reserve(
    a11_buffer_builder_t* A11_NONNULL builder, size_t min_bytes,
    size_t max_bytes, uint8_t* A11_NULLABLE* A11_NONNULL out_writable,
    size_t* A11_NONNULL out_capacity);
A11_C_API a11_status_t a11_buffer_builder_advance(
    a11_buffer_builder_t* A11_NONNULL builder, size_t written_bytes);
A11_C_API a11_status_t a11_buffer_builder_commit(
    a11_buffer_builder_t* A11_NONNULL builder,
    a11_buffer_t* A11_NONNULL out_buffer);
A11_C_API void a11_buffer_builder_destroy(
    a11_buffer_builder_t* A11_NULLABLE builder);

#ifdef __cplusplus
}  // extern "C"
#endif

#endif  // A11_C_API_IO_H_
