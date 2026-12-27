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

#ifndef A11_C_API_STORES_H_
#define A11_C_API_STORES_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "a11/c_api/core.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Inline 16-byte std::shared_ptr handles mirroring a11::stores / a11::redis. */
typedef struct a11_sqlite_chunk_store_factory {
  uintptr_t _opaque[2];
} a11_sqlite_chunk_store_factory_t;

typedef struct a11_redis_client {
  uintptr_t _opaque[2];
} a11_redis_client_t;

A11_C_API a11_status_t a11_sqlite_chunk_store_factory_init(
    a11_string_view_t db_path,
    a11_sqlite_chunk_store_factory_t* A11_NONNULL out_factory);
A11_C_API void a11_sqlite_chunk_store_factory_destroy(
    a11_sqlite_chunk_store_factory_t* A11_NULLABLE factory);

A11_C_API a11_status_t a11_redis_client_connect_url(
    a11_string_view_t url, a11_redis_client_t* A11_NONNULL out_client);
A11_C_API a11_status_t
a11_redis_client_close(a11_redis_client_t* A11_NONNULL client);
A11_C_API void a11_redis_client_destroy(
    a11_redis_client_t* A11_NULLABLE client);

#ifdef __cplusplus
}  // extern "C"
#endif

#endif  // A11_C_API_STORES_H_
